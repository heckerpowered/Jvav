#include <code_generation/llvm/emitter.h>
#include <messages.h>

#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

#include <stdexcept>

namespace mamba::codegen {
    namespace {
        using builder = llvm::IRBuilder<>;
        using value = llvm::Value;

        llvm::Function* procedure(llvm::Module& module, llvm::StringRef name, llvm::Type* result,
                                  llvm::ArrayRef<llvm::Type*> parameters = {}) {
            auto* type = llvm::FunctionType::get(result, parameters, false);
            return llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage, name, module);
        }

        // On both supported LP64 platforms RLIMIT_CORE is 4 and rlim_t is
        // 64 bits. Leave signal dispositions and system core routing intact.
        void enable_core_files(llvm::Function& setup) {
            auto& module = *setup.getParent();
            auto block = [&](auto name) { return llvm::BasicBlock::Create(module.getContext(), name, &setup); };
            builder ir(block("entry"));
            auto* check = block("limit");
            auto* raise = block("enable");
            auto* unavailable = block("unavailable");
            auto* done = block("done");
            auto* word = ir.getInt64Ty();
            auto* limits = ir.CreateAlloca(word, ir.getInt32(2));
            auto get = module.getOrInsertFunction("getrlimit", ir.getInt32Ty(), ir.getInt32Ty(), ir.getPtrTy());
            auto set = module.getOrInsertFunction("setrlimit", ir.getInt32Ty(), ir.getInt32Ty(), ir.getPtrTy());
            auto* resource = ir.getInt32(4);
            ir.CreateCondBr(ir.CreateIsNull(ir.CreateCall(get, { resource, limits })), check, unavailable);

            ir.SetInsertPoint(check);
            auto* hard = ir.CreateLoad(word, ir.CreateConstGEP1_64(word, limits, 1));
            ir.CreateCondBr(ir.CreateIsNull(hard), unavailable, raise);
            ir.SetInsertPoint(raise);
            ir.CreateStore(hard, limits);
            ir.CreateCondBr(ir.CreateIsNull(ir.CreateCall(set, { resource, limits })), done, unavailable);

            ir.SetInsertPoint(unavailable);
            constexpr llvm::StringLiteral warning = "Jvav: cannot enable core dumps within the process resource limits.\n";
            auto write = module.getOrInsertFunction("write", word, ir.getInt32Ty(), ir.getPtrTy(), word);
            ir.CreateCall(write, { ir.getInt32(2), ir.CreateGlobalString(warning), ir.getInt64(warning.size()) });
            ir.CreateBr(done);
            ir.SetInsertPoint(done);
            ir.CreateRetVoid();
        }

        // The executable can be linked without a CRT or Windows SDK. Resolve
        // DbgHelp during startup and reserve a separate stack for the writer.
        class windows_dump {
            llvm::Module& module;
            builder ir;
            llvm::IntegerType* dword = ir.getInt32Ty();
            llvm::IntegerType* handle = ir.getInt64Ty();
            llvm::PointerType* ptr = ir.getPtrTy();
            llvm::Constant* null = llvm::ConstantPointerNull::get(ptr);
            llvm::Constant* zero = ir.getInt32(0);
            static constexpr unsigned capacity = 260;
            static constexpr std::string_view prefix = "\\jvav-crash-";
            static constexpr std::string_view extension = ".dmp";
            static constexpr unsigned suffix_size = prefix.size() + 8 + 1 + 16 + extension.size() + 1;
            llvm::GlobalVariable* path = storage("path", llvm::ArrayType::get(ir.getInt16Ty(), capacity));
            llvm::GlobalVariable* request = storage("request", handle);
            llvm::GlobalVariable* worker = storage("worker", handle);
            llvm::GlobalVariable* previous = storage("previous", ptr);
            llvm::GlobalVariable* started = storage("started", dword);
            // minidumpapiset.h uses 4-byte packing, including on Win64.
            llvm::StructType* info_type = llvm::StructType::get(module.getContext(), { dword, ptr, dword }, true);
            llvm::GlobalVariable* info = storage("exception", info_type);

            llvm::GlobalVariable* storage(llvm::StringRef name, llvm::Type* type) {
                return new llvm::GlobalVariable(module, type, false, llvm::GlobalValue::InternalLinkage,
                    llvm::Constant::getNullValue(type), ".jvav.dump." + name);
            }

            llvm::BasicBlock* block(llvm::Function* fn, const char* name) {
                return llvm::BasicBlock::Create(module.getContext(), name, fn);
            }

            value* wide(llvm::StringRef ascii) {
                std::string bytes;
                for (char c : ascii) {
                    bytes.push_back(c);
                    bytes.push_back(0);
                }
                bytes.push_back(0);
                auto* text = ir.CreateGlobalString(bytes);
                text->setAlignment(llvm::Align(2));
                return text;
            }

            value* call(llvm::StringRef name, llvm::Type* result, llvm::ArrayRef<value*> args = {}) {
                llvm::SmallVector<llvm::Type*, 8> types;
                for (auto* arg : args) types.push_back(arg->getType());
                auto callee = module.getOrInsertFunction(name, llvm::FunctionType::get(result, types, false));
                return ir.CreateCall(callee, args);
            }

            // An alloca outside the entry block can require __chkstk even for
            // a single word. The standalone Windows linker has no CRT.
            llvm::AllocaInst* stack_slot(llvm::Type* type) {
                auto& entry = ir.GetInsertBlock()->getParent()->getEntryBlock();
                return builder(&entry, entry.begin()).CreateAlloca(type);
            }

            void message(llvm::StringRef text) {
                auto* error = call("GetStdHandle", handle, { ir.getInt32(-12) });
                auto* sent = stack_slot(dword);
                call("WriteFile", dword, { error, ir.CreateGlobalString(text), ir.getInt32(text.size()), sent, null });
            }

            // Prepare the complete filename before registering the exception
            // filter. CREATE_NEW also protects against collisions after PID reuse.
            void filename(value* length) {
                auto* time = stack_slot(handle);
                call("GetSystemTimeAsFileTime", ir.getVoidTy(), { time });
                auto* timestamp = ir.CreateLoad(handle, time);
                auto* pid = call("GetCurrentProcessId", dword);
                unsigned offset = 0;
                auto append = [&](value* c) {
                    auto* index = ir.CreateAdd(length, ir.getInt32(offset++));
                    ir.CreateStore(c, ir.CreateGEP(ir.getInt16Ty(), path, index));
                };
                auto hex = [&](value* number, unsigned digits) {
                    while (digits) {
                        auto* bits = ir.CreateLShr(number, 4 * --digits);
                        auto* n = ir.CreateAnd(ir.CreateTrunc(bits, ir.getInt16Ty()), ir.getInt16(15));
                        auto* base = ir.CreateSelect(ir.CreateICmpULT(n, ir.getInt16(10)), ir.getInt16('0'), ir.getInt16('a' - 10));
                        append(ir.CreateAdd(n, base));
                    }
                };
                for (char c : prefix) append(ir.getInt16(c));
                hex(pid, 8);
                append(ir.getInt16('-'));
                hex(timestamp, 16);
                for (char c : extension) append(ir.getInt16(c));
                append(ir.getInt16(0));
            }

            llvm::Function* writer() {
                auto* fn = procedure(module, ".jvav.dump.write", dword, { ptr });
                ir.SetInsertPoint(block(fn, "entry"));
                auto* open = block(fn, "open");
                auto* write = block(fn, "write");
                auto* success = block(fn, "success");
                auto* failed = block(fn, "failed");
                auto* event = ir.CreateLoad(handle, request);
                auto* wait = call("WaitForSingleObject", dword, { event, ir.getInt32(-1) });
                ir.CreateCondBr(ir.CreateIsNull(wait), open, failed);

                ir.SetInsertPoint(open);
                auto* file = call("CreateFileW", handle, { path, ir.getInt32(0x40000000), zero, null,
                    ir.getInt32(1), ir.getInt32(128), ir.getInt64(0) });
                ir.CreateCondBr(ir.CreateICmpEQ(file, ir.getInt64(-1)), failed, write);

                ir.SetInsertPoint(write);
                auto* process = call("GetCurrentProcess", handle);
                auto* pid = call("GetCurrentProcessId", dword);
                // Full memory, memory map, thread information and permission
                // to skip inaccessible pages instead of losing the whole dump.
                auto* flags = ir.getInt32(0x2 | 0x800 | 0x1000 | 0x20000);
                auto* type = llvm::FunctionType::get(dword, { handle, dword, handle, dword, ptr, ptr, ptr }, false);
                auto* ok = ir.CreateCall(type, fn->getArg(0), { process, pid, file, flags, info, null, null });
                auto* closed = call("CloseHandle", dword, { file });
                ir.CreateCondBr(ir.CreateAnd(ir.CreateIsNotNull(ok), ir.CreateIsNotNull(closed)), success, failed);
                ir.SetInsertPoint(success);
                message("Jvav: crash dump saved under %LOCALAPPDATA%\\jvav-crash-*.dmp\r\n");
                ir.CreateRet(zero);
                ir.SetInsertPoint(failed);
                message("Jvav: crash dump failed or incomplete.\r\n");
                ir.CreateRet(ir.getInt32(1));
                return fn;
            }

            llvm::Function* filter() {
                auto* fn = procedure(module, ".jvav.dump.filter", dword, { ptr });
                ir.SetInsertPoint(block(fn, "entry"));
                auto* signal = block(fn, "signal");
                auto* wait = block(fn, "wait");
                auto* chain = block(fn, "chain");
                auto* delegate = block(fn, "previous");
                auto* done = block(fn, "done");
                auto* first = ir.CreateAtomicCmpXchg(started, zero, ir.getInt32(1), llvm::Align(4),
                    llvm::AtomicOrdering::AcquireRelease, llvm::AtomicOrdering::Acquire);
                ir.CreateCondBr(ir.CreateExtractValue(first, 1), signal, chain);

                ir.SetInsertPoint(signal);
                auto* tid = call("GetCurrentThreadId", dword);
                ir.CreateStore(tid, ir.CreateStructGEP(info_type, info, 0));
                ir.CreateAlignedStore(fn->getArg(0), ir.CreateStructGEP(info_type, info, 1), llvm::Align(4));
                auto* sent = call("SetEvent", dword, { ir.CreateLoad(handle, request) });
                ir.CreateCondBr(ir.CreateIsNull(sent), chain, wait);
                ir.SetInsertPoint(wait);
                // Keep EXCEPTION_POINTERS alive during the write. A damaged
                // loader lock must not hang the faulting thread indefinitely.
                auto* completed = call("WaitForSingleObject", dword, { ir.CreateLoad(handle, worker), ir.getInt32(60000) });
                // Do not allow a previous handler to resume execution while
                // the writer might still be reading the faulting thread's stack.
                ir.CreateCondBr(ir.CreateIsNull(completed), chain, done);

                ir.SetInsertPoint(chain);
                auto* old = ir.CreateLoad(ptr, previous);
                ir.CreateCondBr(ir.CreateIsNull(old), done, delegate);
                ir.SetInsertPoint(delegate);
                ir.CreateRet(ir.CreateCall(fn->getFunctionType(), old, { fn->getArg(0) }));
                ir.SetInsertPoint(done);
                ir.CreateRet(zero); // EXCEPTION_CONTINUE_SEARCH
                return fn;
            }

        public:
            explicit windows_dump(llvm::Module& module) : module(module), ir(module.getContext()) {}

            void install(llvm::Function& setup) {
                info->setAlignment(llvm::Align(4));
                auto* write = writer();
                auto* handler = filter();
                ir.SetInsertPoint(block(&setup, "entry"));
                auto* load = block(&setup, "load");
                auto* lookup = block(&setup, "lookup");
                auto* create = block(&setup, "create");
                auto* launch = block(&setup, "launch");
                auto* ready = block(&setup, "ready");
                auto* close = block(&setup, "close");
                auto* unload = block(&setup, "unload");
                auto* failed = block(&setup, "failed");
                auto* length = call("GetEnvironmentVariableW", dword, { wide("LOCALAPPDATA"), path, ir.getInt32(capacity) });
                auto* fits = ir.CreateICmpULE(length, ir.getInt32(capacity - suffix_size));
                ir.CreateCondBr(ir.CreateAnd(ir.CreateIsNotNull(length), fits), load, failed);

                ir.SetInsertPoint(load);
                filename(length);
                auto* library = call("LoadLibraryExW", handle, { wide("dbghelp.dll"), ir.getInt64(0), ir.getInt32(0x800) });
                ir.CreateCondBr(ir.CreateIsNull(library), failed, lookup);
                ir.SetInsertPoint(lookup);
                auto* dump = call("GetProcAddress", ptr, { library, ir.CreateGlobalString("MiniDumpWriteDump") });
                ir.CreateCondBr(ir.CreateIsNull(dump), unload, create);
                ir.SetInsertPoint(create);
                auto* event = call("CreateEventW", handle, { null, zero, zero, null });
                ir.CreateCondBr(ir.CreateIsNull(event), unload, launch);
                ir.SetInsertPoint(launch);
                ir.CreateStore(event, request);
                auto* thread = call("CreateThread", handle, { null, ir.getInt64(0), write, dump, zero, null });
                ir.CreateCondBr(ir.CreateIsNull(thread), close, ready);

                ir.SetInsertPoint(ready);
                ir.CreateStore(thread, worker);
                ir.CreateStore(call("SetUnhandledExceptionFilter", ptr, { handler }), previous);
                ir.CreateRetVoid();
                ir.SetInsertPoint(close);
                call("CloseHandle", dword, { event });
                ir.CreateBr(unload);
                ir.SetInsertPoint(unload);
                call("FreeLibrary", dword, { library });
                ir.CreateBr(failed);
                ir.SetInsertPoint(failed);
                message("Jvav: failed to initialize Windows crash dumps.\r\n");
                ir.CreateRetVoid();
            }
        };
    }

    void emit_crash_dump(llvm::Module& module, const language_pack& language) {
        const llvm::Triple target(module.getTargetTriple());
        if (module.getDataLayout().getPointerSizeInBits() != 64 ||
            (!target.isOSWindows() && !target.isOSLinux() && !target.isMacOSX()))
            throw std::invalid_argument(language(msg::crash_dump_option));
        auto* setup = procedure(module, ".jvav.dump.install", llvm::Type::getVoidTy(module.getContext()));
        if (target.isOSWindows()) windows_dump(module).install(*setup);
        else enable_core_files(*setup);
        llvm::appendToGlobalCtors(module, setup, 101);
    }
}
