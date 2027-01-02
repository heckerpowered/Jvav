#include "fault_access.h"
#include <code_analysis/binding/native_faults.h>
#include <code_generation/llvm/emitter.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Instructions.h>
#include <messages.h>
#include <status_abi.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

#include <algorithm>
#include <array>
#include <stdexcept>
#include <string>

namespace mamba::codegen {
    bool uses_kernel_faults(const llvm::Triple& target) {
        return (target.isUEFI() || (target.isOSUnknown() && target.isOSBinFormatELF())) &&
            (target.getArch() == llvm::Triple::x86_64 || target.getArch() == llvm::Triple::aarch64);
    }

    namespace {
        using builder = llvm::IRBuilder<>;
        using value = llvm::Value;

        // Offsets in bytes from the OS-supplied register save area. The leaf
        // keeps both current byte addresses in the original argument registers.
        struct registers {
            unsigned pc, result, dst, src;
        };

        registers saved_registers(const llvm::Triple& target) {
            const bool arm = target.isAArch64();
            // CONTEXT: Pc/X0/X1 or Rip/Rax/Rcx/Rdx.
            if (target.isOSWindows()) return arm ? registers{264, 8, 8, 16} : registers{248, 120, 128, 136};
            // Darwin mcontext64 begins with the 16-byte exception state.
            if (target.isMacOSX()) return arm ? registers{272, 16, 16, 24} : registers{144, 16, 48, 56};
            // Linux ucontext: mcontext at 176 (arm64) or gregs at 40 (amd64).
            return arm ? registers{440, 184, 184, 192} : registers{168, 144, 104, 112};
        }

        // Keep the fault sites and the sole recovery instruction in one leaf.
        // An ordinary memcpy could be widened, folded or moved into another
        // image, leaving no way to identify the exact operation at signal time.
        enum class access_kind { mapping, read, write };

        struct transfer_site {
            access_kind kind;
            const char* name;
            llvm::Function* transfer;
            llvm::Function* leaf = nullptr;
            llvm::GlobalVariable* offsets = nullptr;
        };

        // SHF_GNU_RETAIN keeps the metadata under --gc-sections. The linker
        // supplies __start_jvav_faults and __stop_jvav_faults for this name.
        constexpr auto elf_table = ".pushsection jvav_faults,\"aR\",%progbits\n.balign 8\n";
        // COFF sorts the contributions by suffix. LLVM inline asm needs a
        // doubled dollar sign while module assembly takes the literal name.
        constexpr auto coff_table = ".pushsection .jvf$M,\"dr\"\n.balign 8\n";
        constexpr auto coff_inline_table = ".pushsection .jvf$$M,\"dr\"\n.balign 8\n";
        constexpr auto table_end = ".popsection\n";

        std::string copy_leaf(const llvm::Triple& target, const std::string& symbol, access_kind kind) {
            const bool win = target.isOSWindows();
            const std::string prefix = target.isMacOSX() ? "_" : "";
            const auto name = prefix + symbol + "_bytes";
            std::string code = ".text\n.p2align 4\n";
            if (win) code += ".seh_proc " + name + "\n";
            code += name + ":\n";
            if (win) {
                if (target.isAArch64()) code += "nop\n.seh_nop\n";
                code += ".seh_handler __jvav_fault_handler, @except\n.seh_endprologue\n";
            }
            if (target.isAArch64()) {
                code += R"(
    cmp x2, #8
    b.lo 3f
1:  ldr x3, [x1]
2:  str x3, [x0]
    add x1, x1, #8
    add x0, x0, #8
    sub x2, x2, #8
    cmp x2, #8
    b.hs 1b
3:  cbz x2, 6f
4:  ldrb w3, [x1]
5:  strb w3, [x0]
    add x1, x1, #1
    add x0, x0, #1
    subs x2, x2, #1
    b.ne 4b
6:  mov x0, #0
7:  ret
)";
            } else {
                const bool ms_abi = win || target.isUEFI();
                const std::string dst = ms_abi ? "%rcx" : "%rdi";
                const std::string src = ms_abi ? "%rdx" : "%rsi";
                const std::string count = ms_abi ? "%r8" : "%rdx";
                code += "cmpq $8, " + count + "\njb 3f\n"
                        "1: movq (" + src + "), %rax\n"
                        "2: movq %rax, (" + dst + ")\n"
                        "addq $8, " + src + "\naddq $8, " + dst + "\n"
                        "subq $8, " + count + "\ncmpq $8, " + count + "\njae 1b\n"
                        "3: testq " + count + ", " + count + "\njz 6f\n"
                        "4: movb (" + src + "), %al\n"
                        "5: movb %al, (" + dst + ")\n"
                        "incq " + src + "\nincq " + dst + "\ndecq " + count + "\njnz 4b\n"
                        "6: xorl %eax, %eax\n7: retq\n";
            }
            if (win) code += ".seh_endproc\n";
            if (uses_kernel_faults(target)) {
                // A fault in the compiler-owned scratch operand must never
                // qualify. The handler writes the result register and skips
                // the success assignment at 6, returning through the same ret.
                code += target.isUEFI() ? coff_table : elf_table;
                if (kind == access_kind::read)
                    code += ".quad 1b, 1b+1, 7b, 1\n.quad 4b, 4b+1, 7b, 1\n";
                else
                    code += ".quad 2b, 2b+1, 7b, 2\n.quad 5b, 5b+1, 7b, 2\n";
                return code + table_end;
            }
            // Offsets from the leaf entry, fixed up by the target assembler.
            code += ".p2align 2\n" + prefix + symbol + "_sites:\n";
            for (int label : {1, 2, 4, 5, 7}) code += ".long " + std::to_string(label) + "b - " + name + "\n";
            return code;
        }

        value* field(builder& ir, value* base, unsigned offset) {
            return ir.CreateConstGEP1_64(ir.getInt8Ty(), base, offset);
        }

        value* word(builder& ir, value* base, unsigned offset) {
            return ir.CreateLoad(ir.getInt64Ty(), field(ir, base, offset));
        }

        // Windows calls an EXCEPTION_ROUTINE with four arguments. POSIX passes
        // siginfo_t and ucontext_t to the three-argument SA_SIGINFO handler.
        llvm::Function* make_handler(llvm::Module& module, const llvm::Triple& target, const std::array<transfer_site, 3>& sites, llvm::GlobalVariable* boundary) {
            const bool win = target.isOSWindows();
            const bool mac = target.isMacOSX();
            builder ir(module.getContext());
            auto* ptr = ir.getPtrTy();
            auto* i32 = ir.getInt32Ty();
            auto* type = win ? llvm::FunctionType::get(i32, {ptr, ptr, ptr, ptr}, false)
                             : llvm::FunctionType::get(ir.getVoidTy(), {i32, ptr, ptr}, false);
            auto* handler = llvm::Function::Create(type, win ? llvm::GlobalValue::ExternalLinkage : llvm::GlobalValue::InternalLinkage, "__jvav_fault_handler", module);
            handler->setDoesNotThrow();
            if (win) llvm::appendToCompilerUsed(module, {handler});
            auto block = [&](auto name) { return llvm::BasicBlock::Create(module.getContext(), name, handler); };
            ir.SetInsertPoint(block("entry"));
            auto* inspect = block("inspect");
            auto* recover = block("recover");
            auto* reject = block("reject");
            auto* info = handler->getArg(win ? 0 : 1);
            auto* context = handler->getArg(2);
            auto* cause = ir.CreateLoad(i32, field(ir, info, win ? 0 : 8));
            value* access = nullptr;
            if (win) {
                auto* in_page = ir.CreateICmpEQ(cause, ir.getInt32(0xc0000006));
                access = ir.CreateICmpEQ(cause, ir.getInt32(0xc0000005));
                auto* flags = ir.CreateLoad(i32, field(ir, info, 4));
                auto* params = ir.CreateLoad(i32, field(ir, info, 24));
                auto* page_record = ir.CreateAnd(in_page, ir.CreateICmpUGE(params, ir.getInt32(3)));
                auto* access_record = ir.CreateAnd(access, ir.CreateICmpUGE(params, ir.getInt32(2)));
                ir.CreateCondBr(ir.CreateAnd(ir.CreateIsNull(flags), ir.CreateOr(page_record, access_record)), inspect, reject);
            } else {
                // Only hardware MAPERR/ACCERR deliveries may report an access
                // violation. Exclude user signals, tag faults and machine checks.
                access = ir.CreateICmpEQ(handler->getArg(0), ir.getInt32(11));
                auto* segv = ir.CreateICmpULE(ir.CreateSub(cause, ir.getInt32(1)), ir.getInt32(1));
                // XNU reports BUS_ADRALN for all arm64 SIGBUS deliveries.
                auto* bus = mac && target.isAArch64() ? ir.CreateICmpEQ(cause, ir.getInt32(1))
                                                      : ir.CreateICmpULE(ir.CreateSub(cause, ir.getInt32(2)), ir.getInt32(1));
                auto* is_bus = ir.CreateICmpEQ(handler->getArg(0), ir.getInt32(mac ? 10 : 7));
                ir.CreateCondBr(ir.CreateSelect(access, segv, ir.CreateAnd(is_bus, bus)), inspect, reject);
            }

            ir.SetInsertPoint(inspect);
            value* frame = context;
            if (mac) frame = ir.CreateLoad(ptr, field(ir, context, 48));
            const auto regs = saved_registers(target);
            auto* pc = word(ir, frame, regs.pc);
            auto* address = word(ir, info, win ? 40 : mac ? 24 : 16);
            value* resume = ir.getInt64(0);
            for (const auto& site : sites) {
                if (!site.leaf) continue;
                auto* base = ir.CreatePtrToInt(site.leaf, ir.getInt64Ty());
                auto location = [&](unsigned index) {
                    auto* delta = ir.CreateLoad(i32, field(ir, site.offsets, index * 4));
                    return ir.CreateAdd(base, ir.CreateZExt(delta, ir.getInt64Ty()));
                };
                value* match = ir.getFalse();
                for (unsigned i = 0; i != 4; ++i) {
                    const bool write = i % 2;
                    // Never recover a stack fault in the compiler's scratch slot.
                    if (site.kind != access_kind::mapping && write != (site.kind == access_kind::write)) continue;
                    auto* start = word(ir, frame, write ? regs.dst : regs.src);
                    auto* within = ir.CreateICmpULT(ir.CreateSub(address, start), ir.getInt64(i < 2 ? 8 : 1));
                    auto* exact = ir.CreateAnd(ir.CreateICmpEQ(pc, location(i)), within);
                    if (win) exact = ir.CreateAnd(exact, ir.CreateICmpEQ(word(ir, info, 32), ir.getInt64(write)));
                    match = ir.CreateOr(match, exact);
                }
                if (site.kind == access_kind::mapping) match = ir.CreateAnd(match, ir.CreateNot(access));
                resume = ir.CreateSelect(match, location(4), resume);
            }
            value* matches = ir.CreateIsNotNull(resume);
            if (mac && target.isAArch64()) {
                auto* esr = ir.CreateLoad(i32, field(ir, frame, 8));
                auto* data_abort = ir.CreateICmpEQ(ir.CreateLShr(esr, 26), ir.getInt32(0x24));
                auto* aligned = ir.CreateICmpNE(ir.CreateAnd(esr, ir.getInt32(0x3f)), ir.getInt32(0x21));
                matches = ir.CreateAnd(matches, ir.CreateAnd(data_abort, aligned));
            }
            ir.CreateCondBr(matches, recover, reject);

            ir.SetInsertPoint(recover);
            // Resume at ret. The leaf has neither a stack frame nor resources
            // to unwind. Only its caller constructs and propagates an exception.
            // Access violations carry ExceptionCode itself, not the third
            // information word (present only in an in-page exception).
            auto* status = win ? ir.CreateLoad(i32, ir.CreateSelect(access, info, field(ir, info, 48))) : cause;
            const auto access_tag = win ? 0ULL : std::uint64_t{jvav::host::segmentation_fault.marker()} << 32;
            auto* tag = ir.CreateSelect(access, ir.getInt64(access_tag), ir.getInt64(jvav::host::fault_tag(target)));
            ir.CreateStore(ir.CreateOr(tag, ir.CreateZExt(status, ir.getInt64Ty())), field(ir, frame, regs.result));
            ir.CreateStore(resume, field(ir, frame, regs.pc));
            if (win) ir.CreateRet(ir.getInt32(0)); // ExceptionContinueExecution
            else ir.CreateRetVoid();

            ir.SetInsertPoint(reject);
            if (win) ir.CreateRet(ir.getInt32(1)); // ExceptionContinueSearch
            else {
                // A callback can re-enter Jvav. Give an exact protected
                // transfer priority over an enclosing foreign call boundary.
                if (boundary) {
                    auto* signal = handler->getArg(0);
                    auto* general = block("native");
                    auto* fatal = block("unhandled");
                    value* state = context;
                    if (mac) state = ir.CreateLoad(ptr, field(ir, context, 48));
                    auto* ip = word(ir, state, regs.pc);
                    value* valid = ir.CreateICmpULT(cause, ir.getInt32(65536));
                    if (auto* trap = module.getFunction("__jvav_fatal_trap"))
                        valid = ir.CreateAnd(valid, ir.CreateICmpNE(ip, ir.CreatePtrToInt(trap, ir.getInt64Ty())));
                    value* key = ir.CreateOr(ir.CreateShl(signal, 16), cause);
                    // Darwin arm64 can deliver BRK with si_code == 0. Require
                    // the processor's breakpoint syndrome before accepting it.
                    if (mac && target.isAArch64()) {
                        auto* syndrome = ir.CreateLoad(i32, field(ir, state, 8));
                        auto* brk = ir.CreateICmpEQ(ir.CreateLShr(syndrome, 26), ir.getInt32(0x3c));
                        auto* unspecified = ir.CreateICmpEQ(key, ir.getInt32(5 << 16));
                        key = ir.CreateSelect(ir.CreateAnd(brk, unspecified), ir.getInt32((5 << 16) | 1), key);
                    }
                    if (target.isOSLinux() && target.getArch() == llvm::Triple::x86_64) {
                        auto* int3 = ir.CreateICmpEQ(key, ir.getInt32((5 << 16) | 128));
                        key = ir.CreateSelect(int3, ir.getInt32((5 << 16) | 1), key);
                    }
                    auto* select = block("classify");
                    ir.CreateCondBr(valid, select, fatal);
                    ir.SetInsertPoint(select);
                    auto* dispatch = ir.CreateSwitch(key, fatal);
                    for (const auto& item : detail::native_fault_codes)
                        if (auto code = mac ? item.darwin_signal : item.linux_signal) dispatch->addCase(ir.getInt32(code), general);
                    ir.SetInsertPoint(general);
                    auto* current = ir.CreateLoad(ptr, boundary, true);
                    auto* resume_native = block("resume.native");
                    ir.CreateCondBr(ir.CreateIsNull(current), fatal, resume_native);
                    ir.SetInsertPoint(resume_native);
                    ir.CreateCall(module.getOrInsertFunction("siglongjmp", ir.getVoidTy(), ptr, i32), {current, key});
                    ir.CreateUnreachable();
                    ir.SetInsertPoint(fatal);
                }
                // We only take ownership of SIG_DFL. Re-deliver unrelated
                // faults to the same thread with the original disposition.
                auto* empty = llvm::ConstantAggregateZero::get(llvm::ArrayType::get(ir.getInt64Ty(), mac ? 2 : 19));
                auto* action = new llvm::GlobalVariable(module, empty->getType(), true, llvm::GlobalValue::PrivateLinkage, empty, ".fault.default");
                auto reset = module.getOrInsertFunction("sigaction", i32, i32, ptr, ptr);
                auto* signal = handler->getArg(0);
                auto* reset_ok = block("default");
                auto* fail = block("fatal");
                ir.CreateCondBr(ir.CreateIsNull(ir.CreateCall(reset, {signal, action, llvm::ConstantPointerNull::get(ptr)})), reset_ok, fail);
                ir.SetInsertPoint(reset_ok);
                auto* raised = ir.CreateCall(module.getOrInsertFunction("raise", i32, i32), {signal});
                auto* done = block("redeliver");
                ir.CreateCondBr(ir.CreateIsNull(raised), done, fail);
                ir.SetInsertPoint(done);
                ir.CreateRetVoid();
                ir.SetInsertPoint(fail);
                ir.CreateCall(module.getOrInsertFunction("_exit", ir.getVoidTy(), i32), {ir.CreateAdd(signal, ir.getInt32(128))});
                ir.CreateUnreachable();
            }
            return handler;
        }

        // Install lazily. Never silently displace a debugger or an application's
        // handler. Signal disposition changes must be externally serialized.
        // Each signal has independent installation state: a host SIGSEGV
        // handler cannot disable the existing SIGBUS-only mapping operations.
        llvm::Function* signal_ready(llvm::Module& module, llvm::Function* handler, bool mac, unsigned number) {
            builder ir(module.getContext());
            auto* check = llvm::Function::Create(llvm::FunctionType::get(ir.getInt1Ty(), false), llvm::GlobalValue::InternalLinkage, ".fault.check", module);
            ir.SetInsertPoint(llvm::BasicBlock::Create(module.getContext(), "entry", check));
            auto* i32 = ir.getInt32Ty();
            auto* ptr = ir.getPtrTy();
            auto* word_type = ir.getInt64Ty();
            auto* ready = new llvm::GlobalVariable(module, i32, false, llvm::GlobalValue::InternalLinkage, ir.getInt32(0), ".fault.ready");
            auto* init = llvm::Function::Create(llvm::FunctionType::get(ir.getVoidTy(), false), llvm::GlobalValue::InternalLinkage, ".fault.install", module);
            auto* signal = ir.getInt32(number);
            auto* nil = llvm::ConstantPointerNull::get(ptr);
            {
                llvm::IRBuilderBase::InsertPointGuard guard(ir);
                auto block = [&](auto name) { return llvm::BasicBlock::Create(module.getContext(), name, init); };
                ir.SetInsertPoint(block("entry"));
                auto* inspect = block("inspect");
                auto* install = block("install");
                auto* success = block("success");
                auto* done = block("done");
                auto action = module.getOrInsertFunction("sigaction", i32, i32, ptr, ptr);
                auto* storage = llvm::ArrayType::get(word_type, mac ? 2 : 19);
                auto* current = ir.CreateAlloca(storage);
                ir.CreateCondBr(ir.CreateIsNull(ir.CreateCall(action, {signal, nil, current})), inspect, done);
                ir.SetInsertPoint(inspect);
                ir.CreateCondBr(ir.CreateIsNull(word(ir, current, 0)), install, done);
                ir.SetInsertPoint(install);
                // LP64 sigaction = handler, sigset_t, flags, [restorer].
                ir.CreateStore(llvm::ConstantAggregateZero::get(storage), current);
                ir.CreateStore(handler, current);
                ir.CreateStore(ir.getInt32(mac ? 0x40 : 4), field(ir, current, mac ? 12 : 136));
                ir.CreateCondBr(ir.CreateIsNull(ir.CreateCall(action, {signal, current, nil})), success, done);
                ir.SetInsertPoint(success);
                ir.CreateStore(ir.getInt32(1), ready)->setAtomic(llvm::AtomicOrdering::Release);
                ir.CreateBr(done);
                ir.SetInsertPoint(done);
                ir.CreateRetVoid();
            }
            auto* current = ir.GetInsertBlock()->getParent();
            auto* setup = llvm::BasicBlock::Create(module.getContext(), "setup", current);
            auto* proceed = llvm::BasicBlock::Create(module.getContext(), "transfer", current);
            auto* unavailable = llvm::BasicBlock::Create(module.getContext(), "unavailable", current);
            auto installed = [&] {
                auto* state = ir.CreateLoad(i32, ready);
                state->setAtomic(llvm::AtomicOrdering::Acquire);
                return ir.CreateIsNotNull(state);
            };
            ir.CreateCondBr(installed(), proceed, setup);
            ir.SetInsertPoint(setup);
            // PTHREAD_ONCE_INIT: Darwin's signature plus opaque storage,
            // or the zero-initialized Linux pthread_once_t.
            auto* initial = llvm::ConstantArray::get(llvm::ArrayType::get(word_type, 2), {ir.getInt64(mac ? 0x30b1bcba : 0), ir.getInt64(0)});
            auto* once = new llvm::GlobalVariable(module, initial->getType(), false, llvm::GlobalValue::InternalLinkage, initial, ".fault.once");
            ir.CreateCall(module.getOrInsertFunction("pthread_once", i32, ptr, ptr), {once, init});
            ir.CreateCondBr(installed(), proceed, unavailable);
            ir.SetInsertPoint(unavailable);
            ir.CreateRet(ir.getFalse());
            ir.SetInsertPoint(proceed);
            ir.CreateRet(ir.getTrue());
            return check;
        }

        void lower_posix_invoke(llvm::Module& module, llvm::Function& invoke, llvm::GlobalVariable* boundary, llvm::ArrayRef<llvm::Function*> checks, bool mac) {
            builder ir(module.getContext());
            auto block = [&](auto name) { return llvm::BasicBlock::Create(module.getContext(), name, &invoke); };
            ir.SetInsertPoint(block("entry"));
            auto* ptr = ir.getPtrTy();
            auto* i32 = ir.getInt32Ty();
            // Oversized, aligned storage for the supported LP64 sigjmp_buf ABIs.
            auto* state = ir.CreateAlloca(llvm::ArrayType::get(ir.getInt64Ty(), 64));
            state->setAlignment(llvm::Align(16));
            auto* unavailable = block("unavailable");
            for (auto* check : checks) {
                auto* next = block("ready");
                ir.CreateCondBr(ir.CreateCall(check), next, unavailable);
                ir.SetInsertPoint(next);
            }
            auto* previous = ir.CreateLoad(ptr, boundary, true);
            auto save = module.getOrInsertFunction(mac ? "sigsetjmp" : "__sigsetjmp", i32, ptr, i32);
            auto* status = ir.CreateCall(save, {state, ir.getInt32(1)});
            status->addFnAttr(llvm::Attribute::ReturnsTwice);
            auto* run = block("invoke");
            auto* done = block("done");
            ir.CreateCondBr(ir.CreateIsNull(status), run, done);
            ir.SetInsertPoint(run);
            ir.CreateStore(state, boundary, true);
            auto* callback = llvm::FunctionType::get(ir.getVoidTy(), {ptr}, false);
            ir.CreateCall(callback, invoke.getArg(0), {invoke.getArg(1)});
            ir.CreateBr(done);
            ir.SetInsertPoint(done);
            ir.CreateStore(previous, boundary, true);
            ir.CreateRet(status);
            ir.SetInsertPoint(unavailable);
            ir.CreateRet(ir.getInt32(~0u));
        }

        // A foreign call can re-enter Jvav. Give fatal compiler traps a
        // distinct PC so even an enclosing native boundary must reject them.
        void isolate_fatal_traps(llvm::Module& module, const llvm::Triple& target) {
            auto* trap = module.getFunction("llvm.trap");
            if (!trap || trap->use_empty()) return;
            auto* fatal = llvm::Function::Create(trap->getFunctionType(), llvm::GlobalValue::ExternalLinkage, "__jvav_fatal_trap", module);
            fatal->addFnAttr(fatal_trap_attribute);
            fatal->setDSOLocal(true);
            fatal->setDoesNotReturn();
            fatal->setDoesNotThrow();
            const std::string label = target.isMacOSX() ? "___jvav_fatal_trap" : "__jvav_fatal_trap";
            module.appendModuleInlineAsm(".text\n.p2align 4\n" + label + ":\n" + (target.isAArch64() ? "brk #1\n" : "ud2\n"));
            trap->replaceAllUsesWith(fatal);
        }

        void lower_seh_invoke(llvm::Module& module, llvm::Function& invoke) {
            auto& context = module.getContext();
            builder ir(context);
            auto* ptr = ir.getPtrTy();
            auto* i32 = ir.getInt32Ty();
            auto* filter = llvm::Function::Create(llvm::FunctionType::get(i32, {ptr, ptr}, false), llvm::GlobalValue::InternalLinkage, ".fault.filter", module);
            ir.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", filter));
            auto* record = ir.CreateLoad(ptr, filter->getArg(0));
            auto* code = ir.CreateLoad(i32, record);
            auto* flags = ir.CreateLoad(i32, field(ir, record, 4));
            auto* accept = llvm::BasicBlock::Create(context, "accept", filter);
            auto* reject = llvm::BasicBlock::Create(context, "search", filter);
            auto* classify = ir.CreateSwitch(code, reject);
            for (const auto& item : detail::native_fault_codes)
                if (item.seh) classify->addCase(ir.getInt32(item.seh), accept);
            ir.SetInsertPoint(accept);
            value* allowed = ir.CreateIsNull(flags);
            if (auto* fatal = module.getFunction("__jvav_fatal_trap"))
                allowed = ir.CreateAnd(allowed, ir.CreateICmpNE(ir.CreateLoad(ptr, field(ir, record, 16)), fatal));
            ir.CreateRet(ir.CreateZExt(allowed, i32));
            ir.SetInsertPoint(reject);
            ir.CreateRet(ir.getInt32(0));

            auto personality = module.getOrInsertFunction("__C_specific_handler", llvm::FunctionType::get(i32, true));
            invoke.setPersonalityFn(llvm::cast<llvm::Constant>(personality.getCallee()));
            module.getOrInsertNamedMetadata("llvm.linker.options")->addOperand(llvm::MDNode::get(context, llvm::MDString::get(context, "/DEFAULTLIB:ntdll.lib")));
            auto block = [&](auto name) { return llvm::BasicBlock::Create(context, name, &invoke); };
            ir.SetInsertPoint(block("entry"));
            auto* success = block("done");
            auto* dispatch = block("dispatch");
            auto* handler = block("handler");
            auto* failure = block("failed");
            auto* callback = llvm::FunctionType::get(ir.getVoidTy(), {ptr}, false);
            ir.CreateInvoke(callback, invoke.getArg(0), success, dispatch, {invoke.getArg(1)});
            ir.SetInsertPoint(success);
            ir.CreateRet(ir.getInt32(0));
            ir.SetInsertPoint(dispatch);
            auto* select = ir.CreateCatchSwitch(llvm::ConstantTokenNone::get(context), nullptr, 1);
            select->addHandler(handler);
            ir.SetInsertPoint(handler);
            auto* pad = ir.CreateCatchPad(select, {filter});
            auto* result = ir.CreateIntrinsic(llvm::Intrinsic::eh_exceptioncode, llvm::ArrayRef<llvm::Type*>{}, {pad});
            ir.CreateCatchRet(pad, failure);
            ir.SetInsertPoint(failure);
            ir.CreateRet(result);
        }
    }

    llvm::Function* native_fault_decoder(llvm::Module& module, const compilation_context& compilation, const fault_access_plan& faults) {
        if (auto* existing = module.getFunction(".jvav.fault.decode")) return existing;
        builder ir(module.getContext());
        auto* i32 = ir.getInt32Ty();
        const llvm::Triple target(module.getTargetTriple());
        auto* decode = llvm::Function::Create(llvm::FunctionType::get(i32, {i32}, false), llvm::GlobalValue::InternalLinkage, ".jvav.fault.decode", module);
        const auto& members = compilation.declarations.definition(faults.page.type).members;
        auto block = [&](auto name) { return llvm::BasicBlock::Create(module.getContext(), name, decode); };
        ir.SetInsertPoint(block("entry"));
        auto* unknown = block("unknown");
        auto* select = ir.CreateSwitch(decode->getArg(0), unknown);
        ir.SetInsertPoint(unknown);
        if (uses_kernel_faults(target)) {
            ir.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
            ir.CreateUnreachable();
        } else ir.CreateRet(ir.getInt32(exception_code(compilation, faults.unavailable)));
        for (const auto& item : detail::native_fault_codes) {
            const auto key = uses_kernel_faults(target) ? item.standalone : target.isOSWindows() ? item.seh : target.isMacOSX() ? item.darwin_signal : item.linux_signal;
            if (!key) continue;
            const auto it = std::ranges::find(members, item.name);
            if (it == members.end()) continue;
            auto* matched = block("matched");
            select->addCase(ir.getInt32(key), matched);
            ir.SetInsertPoint(matched);
            ir.CreateRet(ir.getInt32(exception_code(compilation, {faults.page.type, static_cast<std::int32_t>(it - members.begin())})));
        }
        return decode;
    }

    // The protected island contains only the native operation. Argument
    // evaluation, binding the result and all Jvav ownership stay in the caller.
    llvm::Value* function_emitter::protect_native(llvm::Instruction* operation) {
        if (!protects_faults()) return operation;
        auto& context = module.getContext();
        auto* ptr = builder.getPtrTy();
        auto* i32 = builder.getInt32Ty();
        const llvm::Triple target(module.getTargetTriple());
        const bool bare = uses_kernel_faults(target);
        // A raw foreign call has no registered recovery point in its body.
        auto* call = llvm::dyn_cast<llvm::CallInst>(operation);
        if (bare && call && !call->isInlineAsm() && !llvm::isa<llvm::IntrinsicInst>(call)) return operation;
        llvm::Type* status = bare ? static_cast<llvm::Type*>(i32) : builder.getVoidTy();
        auto* callback = llvm::Function::Create(llvm::FunctionType::get(status, {ptr}, false), llvm::GlobalValue::InternalLinkage, ".fault.operation", module);
        callback->addFnAttr(llvm::Attribute::NoInline);
        callback->addFnAttr(llvm::Attribute::NoRedZone);
        if (function.hasFnAttribute("target-features")) callback->addFnAttr(function.getFnAttribute("target-features"));
        if (function.hasFnAttribute(llvm::Attribute::StrictFP)) callback->addFnAttr(llvm::Attribute::StrictFP);
        llvm::IRBuilder<> body(llvm::BasicBlock::Create(context, "entry", callback));
        llvm::SmallVector<unsigned, 8> inputs;
        llvm::SmallVector<llvm::Type*, 8> types;
        for (unsigned i = 0; i < operation->getNumOperands(); ++i) {
            auto* operand = operation->getOperand(i);
            if (llvm::isa<llvm::Constant, llvm::InlineAsm, llvm::MetadataAsValue>(operand)) continue;
            types.push_back(operand->getType());
            inputs.push_back(i);
        }
        auto* result = operation->getType();
        if (!result->isVoidTy()) types.push_back(result);
        auto* layout = llvm::StructType::get(context, types);
        llvm::IRBuilder<> entry(&function.getEntryBlock(), function.getEntryBlock().begin());
        llvm::Value* data = types.empty() ? static_cast<llvm::Value*>(llvm::ConstantPointerNull::get(ptr)) : entry.CreateAlloca(layout, nullptr, "native.args");
        for (unsigned i = 0; i < inputs.size(); ++i) {
            builder.CreateStore(operation->getOperand(inputs[i]), builder.CreateStructGEP(layout, data, i));
            auto* slot = body.CreateStructGEP(layout, callback->getArg(0), i);
            operation->setOperand(inputs[i], body.CreateLoad(types[i], slot));
        }
        operation->setDebugLoc({});
        operation->removeFromParent();
        // An isolated operation has no live results on the failure edge.
        // Resume at the status output, then use the normal compiler epilogue.
        auto marker = [&](llvm::Type* type, const std::string& text, const char* constraints) {
            auto* signature = llvm::FunctionType::get(type, false);
            return body.CreateCall(llvm::InlineAsm::get(signature, text, constraints, true));
        };
        const bool inline_asm = call && call->isInlineAsm();
        if (bare) {
            callback->addFnAttr(llvm::Attribute::OptimizeNone);
            if (inline_asm) {
                // Keep register shuffles and compiler spills outside the
                // assembly interval, even with the fast register allocator.
                const auto* code = llvm::cast<llvm::InlineAsm>(call->getCalledOperand());
                const auto text = "901:\n" + std::string(code->getAsmString()) + "\n902:\n";
                call->setCalledOperand(llvm::InlineAsm::get(call->getFunctionType(), text, code->getConstraintString(), true, code->isAlignStack(), code->getDialect(), code->canThrow()));
            } else marker(builder.getVoidTy(), "901:", "~{memory}");
        }
        body.Insert(operation);
        if (bare && !inline_asm) marker(builder.getVoidTy(), "902:", "~{memory}");
        if (!result->isVoidTy()) body.CreateStore(operation, body.CreateStructGEP(layout, callback->getArg(0), inputs.size()));
        llvm::Value* raw;
        if (bare) {
            const bool arm = target.isAArch64();
            std::string finish = arm ? "mov w0, wzr\n" : "xorl %eax, %eax\n";
            finish += "903:\n";
            finish += target.isUEFI() ? coff_inline_table : elf_table;
            finish += ".quad 901b, 902b, 903b, 4\n";
            finish += table_end;
            auto* code = marker(i32, finish, arm ? "={w0},~{memory}" : "={ax},~{memory},~{flags}");
            body.CreateRet(code);
            raw = builder.CreateCall(callback, {data});
        } else {
            body.CreateRetVoid();
            auto invoke = module.getOrInsertFunction(".jvav.fault.invoke", i32, ptr, ptr);
            raw = builder.CreateCall(invoke, {callback, data});
        }
        auto* success = llvm::BasicBlock::Create(context, "native.ok", &function);
        auto* failed = llvm::BasicBlock::Create(context, "native.failed", &function);
        builder.CreateCondBr(builder.CreateIsNull(raw), success, failed);
        builder.SetInsertPoint(failed);
        const auto& faults = *file.source.fault_accesses;
        auto* decode = native_fault_decoder(module, compilation, faults);
        llvm::Value* code = builder.CreateCall(decode, {raw});
        auto* word = builder.getIntNTy(integer_width(usize_type));
        // Standalone return codes are internal and carry no OS payload.
        llvm::Value* payload = llvm::ConstantInt::get(word, 0);
        if (!bare) {
            // The dispatch key is internal. Expose the signal domain and
            // cause separately, just as for protected memory transfers.
            llvm::Value* tag = llvm::ConstantInt::get(word, jvav::host::fault_tag(target));
            llvm::Value* cause = raw;
            if (!target.isOSWindows()) {
                auto* signal = builder.CreateLShr(raw, 16);
                cause = builder.CreateAnd(raw, 0xffff);
                auto provider = [&](unsigned number, jvav::host::status_provider status) {
                    auto* value = llvm::ConstantInt::get(word, std::uint64_t{status.marker()} << 32);
                    tag = builder.CreateSelect(builder.CreateICmpEQ(signal, builder.getInt32(number)), value, tag);
                };
                provider(11, jvav::host::segmentation_fault);
                provider(4, jvav::host::illegal_instruction);
                provider(5, jvav::host::trace_trap);
                provider(8, jvav::host::arithmetic_fault);
                if (target.isOSLinux()) provider(31, jvav::host::bad_system_call);
            }
            payload = builder.CreateOr(builder.CreateZExtOrTrunc(cause, word), tag);
            payload = builder.CreateSelect(builder.CreateICmpEQ(raw, builder.getInt32(~0u)), llvm::ConstantInt::get(word, 0), payload);
        }
        propagate(code, payload, true);
        builder.SetInsertPoint(success);
        if (result->isVoidTy()) return nullptr;
        return builder.CreateLoad(result, builder.CreateStructGEP(layout, data, inputs.size()));
    }

    void lower_fault_transfers(llvm::Module& module, const language_pack& language, bool hosted) {
        std::array<transfer_site, 3> sites{{
            {access_kind::mapping, "__jvav_fault", module.getFunction(".jvav.fault.transfer")},
            {access_kind::read, "__jvav_fault_read", module.getFunction(".jvav.fault.read")},
            {access_kind::write, "__jvav_fault_write", module.getFunction(".jvav.fault.write")}
        }};
        const llvm::Triple target(module.getTargetTriple());
        const bool bare = uses_kernel_faults(target);
        if (bare && module.getNamedValue("__start_jvav_faults")) {
            // Keep both boundaries defined even for an empty table. COFF
            // relocates the absolute PC fields with the rest of the image.
            if (target.isUEFI()) {
                module.appendModuleInlineAsm(std::string(R"(
.pushsection .jvf$A,"dr"
.balign 8
.quad 0
.globl __start_jvav_faults
__start_jvav_faults:
.popsection
.pushsection .jvf$Z,"dr"
.balign 8
.globl __stop_jvav_faults
__stop_jvav_faults:
.quad 0
.popsection
)"));
            } else module.appendModuleInlineAsm(std::string(elf_table) + ".quad 0, 0, 0, 0\n" + table_end);
        }
        bool used = false, guarded = false;
        builder ir(module.getContext());
        for (auto& site : sites) {
            auto* transfer = site.transfer;
            if (!transfer || !transfer->isDeclaration() || transfer->use_empty()) continue;
            const bool desktop = hosted && !target.isAndroid() && !target.isUEFI() && (target.isOSWindows() || target.isMacOSX() || target.isOSLinux());
            if ((!desktop && !(bare && site.kind != access_kind::mapping)) ||
                (target.getArch() != llvm::Triple::x86_64 && target.getArch() != llvm::Triple::aarch64) ||
                !transfer->getReturnType()->isIntegerTy(64)) throw std::invalid_argument(language(msg::fault_transfer_target));
            used = true;
            guarded |= site.kind != access_kind::mapping;
            const std::string name = site.name;
            module.appendModuleInlineAsm(copy_leaf(target, name, site.kind));
            site.leaf = llvm::Function::Create(transfer->getFunctionType(), llvm::GlobalValue::ExternalLinkage, name + "_bytes", module);
            site.leaf->setDSOLocal(true);
            site.leaf->setDoesNotThrow();
            if (bare) continue;
            site.offsets = new llvm::GlobalVariable(module, llvm::ArrayType::get(ir.getInt32Ty(), 5), true, llvm::GlobalValue::ExternalLinkage, nullptr, name + "_sites");
            site.offsets->setDSOLocal(true);
        }
        auto* invoke = module.getFunction(".jvav.fault.invoke");
        if (invoke && (invoke->use_empty() || !invoke->isDeclaration())) invoke = nullptr;
        if (!used && !invoke) return;
        const bool mac = target.isMacOSX();
        const bool win = target.isOSWindows();
        llvm::GlobalVariable* boundary = nullptr;
        if (invoke) {
            if (!hosted || (!win && !mac && !target.isOSLinux()) || target.isAndroid() || target.isUEFI() ||
                (target.getArch() != llvm::Triple::x86_64 && target.getArch() != llvm::Triple::aarch64))
                throw std::invalid_argument(language(msg::fault_transfer_target));
            isolate_fatal_traps(module, target);
            invoke->setLinkage(llvm::GlobalValue::InternalLinkage);
            invoke->addFnAttr(llvm::Attribute::NoInline);
            if (win) lower_seh_invoke(module, *invoke);
            else boundary = new llvm::GlobalVariable(module, ir.getPtrTy(), false, llvm::GlobalValue::InternalLinkage,
                llvm::ConstantPointerNull::get(ir.getPtrTy()), ".jvav.fault.boundary", nullptr, llvm::GlobalVariable::GeneralDynamicTLSModel);
        }
        if (!used && win) return;
        auto* handler = bare ? nullptr : make_handler(module, target, sites, boundary);
        auto* bus = win || bare ? nullptr : signal_ready(module, handler, mac, mac ? 10 : 7);
        auto* segv = bus && (guarded || invoke) ? signal_ready(module, handler, mac, 11) : nullptr;
        if (boundary) {
            llvm::SmallVector<llvm::Function*, 6> checks{bus, segv};
            for (auto number : {4, 5, 8}) checks.push_back(signal_ready(module, handler, mac, number));
            if (!mac) checks.push_back(signal_ready(module, handler, false, 31));
            lower_posix_invoke(module, *invoke, boundary, checks, mac);
        }
        for (const auto& site : sites) {
            if (!site.leaf) continue;
            auto* transfer = site.transfer;
            transfer->setLinkage(llvm::GlobalValue::InternalLinkage);
            transfer->setDoesNotThrow();
            auto block = [&](auto name) { return llvm::BasicBlock::Create(module.getContext(), name, transfer); };
            ir.SetInsertPoint(block("entry"));
            auto* empty = block("empty");
            auto* nonempty = block("nonempty");
            ir.CreateCondBr(ir.CreateIsNull(transfer->getArg(2)), empty, nonempty);
            ir.SetInsertPoint(empty);
            ir.CreateRet(ir.getInt64(0));
            ir.SetInsertPoint(nonempty);
            if (bus) {
                auto* unavailable = block("unavailable");
                auto* ready = block("ready");
                if (site.kind != access_kind::mapping) {
                    auto* next = block("check.bus");
                    ir.CreateCondBr(ir.CreateCall(segv), next, unavailable);
                    ir.SetInsertPoint(next);
                }
                ir.CreateCondBr(ir.CreateCall(bus), ready, unavailable);
                ir.SetInsertPoint(unavailable);
                ir.CreateRet(ir.getInt64(~0ULL));
                ir.SetInsertPoint(ready);
            }
            ir.CreateRet(ir.CreateCall(site.leaf, {transfer->getArg(0), transfer->getArg(1), transfer->getArg(2)}));
        }
    }
}
