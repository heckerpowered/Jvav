#include "carry_loops.h"
#include "dit.h"
#include "fault_access.h"
#include <code_generation/llvm/constant_time.h>
#include <messages.h>

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/AssumptionCache.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/ScalarEvolution.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Analysis/TargetTransformInfo.h>
#include <llvm/CodeGen/MachineFunctionPass.h>
#include <llvm/CodeGen/Passes.h>
#include <llvm/CodeGen/TargetInstrInfo.h>
#include <llvm/CodeGen/TargetSubtargetInfo.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/IntrinsicsAArch64.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Transforms/Scalar/SROA.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/Local.h>
#include <llvm/Transforms/Utils/LoopUtils.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>
#include <llvm/Transforms/Utils/UnrollLoop.h>

#include <algorithm>
#include <set>
#include <stdexcept>

namespace mamba::codegen {
    namespace {
        bool checked(const llvm::Function& fn) {
            return !fn.isDeclaration() && fn.hasFnAttribute("jvav.constant_time");
        }

        // Integer multiply is never enabled for ordinary checked functions.
        // Only compiler-generated AArch64 kernels can use it. Require direct
        // calls with no instruction separating the call from its DIT guards.
        bool guarded_kernel(const llvm::Function& fn) {
            if (!fn.hasLocalLinkage() || !fn.doesNotThrow() || !fn.hasFnAttribute(llvm::Attribute::NoInline) ||
                !fn.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                !llvm::Triple(fn.getParent()->getTargetTriple()).isAArch64()) return false;
            auto matches = [](const llvm::CallInst* call, llvm::StringRef body, llvm::StringRef constraints) {
                if (!call) return false;
                const auto* code = llvm::dyn_cast<llvm::InlineAsm>(call->getCalledOperand());
                return code && code->hasSideEffects() && code->getAsmString() == body &&
                       code->getConstraintString() == constraints;
            };
            for (const auto* user : fn.users()) {
                const auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                if (!call || call->getCalledFunction() != &fn) return false;
                const auto* gate = call->getFunction();
                if (!gate->hasLocalLinkage() || !gate->hasFnAttribute("jvav.dit.dispatch") ||
                    !gate->hasFnAttribute(llvm::Attribute::NoInline) ||
                    !gate->hasFnAttribute(llvm::Attribute::OptimizeNone)) return false;
                auto* enter = llvm::dyn_cast_or_null<llvm::CallInst>(call->getPrevNode());
                auto* leave = llvm::dyn_cast_or_null<llvm::CallInst>(call->getNextNode());
                if (!matches(enter, enter_dit, "=r,~{memory}") || !enter->arg_empty() ||
                    !matches(leave, leave_dit, "r,~{memory}") || leave->arg_size() != 1 ||
                    leave->getArgOperand(0) != enter) return false;
            }
            return true;
        }

        bool permitted_callee(const llvm::Function* fn) {
            if (!fn) return false;
            if (!fn->isDeclaration()) return checked(*fn) || fn->hasFnAttribute("jvav.crypto_primitive");
            // Native fault isolation moves llvm.trap into module assembly.
            // A user declaration with the same symbol has no compiler marker.
            return fn->hasFnAttribute(fatal_trap_attribute) && fn->doesNotReturn() && fn->doesNotThrow() &&
                fn->getReturnType()->isVoidTy() && fn->arg_empty() && !fn->isVarArg();
        }

        bool permitted_call(const llvm::CallBase& call) {
            if (const auto* code = llvm::dyn_cast<llvm::InlineAsm>(call.getCalledOperand()))
                return code->getAsmString().empty() && code->getConstraintString() == "=r,0";
            const auto* fn = call.getCalledFunction();
            if (!fn) return false;
            switch (fn->getIntrinsicID()) {
                case llvm::Intrinsic::aarch64_neon_umull:
                    if (call.getFunction()->hasFnAttribute("jvav.dit.modular_lanes") && call.getFunction()->hasFnAttribute("jvav.dit")) return true;
                    [[fallthrough]];
                case llvm::Intrinsic::aarch64_neon_ld4:
                    return call.getFunction()->hasFnAttribute("jvav.dit.widen_reduce") &&
                           call.getFunction()->hasFnAttribute("jvav.dit");
                case llvm::Intrinsic::aarch64_crypto_eor3u:
                    return call.getFunction()->hasFnAttribute("jvav.dit.byte_lookup") && call.getFunction()->hasFnAttribute("jvav.dit") &&
                           call.getFunction()->getFnAttribute("target-features").getValueAsString().contains("+sha3");
                case llvm::Intrinsic::aarch64_neon_tbl4:
                    return call.getFunction()->hasFnAttribute("jvav.dit.byte_lookup") && call.getFunction()->hasFnAttribute("jvav.dit") &&
                           llvm::isa<llvm::ConstantDataVector>(call.getArgOperand(0)) &&
                           llvm::isa<llvm::ConstantDataVector>(call.getArgOperand(1)) &&
                           llvm::isa<llvm::ConstantDataVector>(call.getArgOperand(2)) &&
                           llvm::isa<llvm::ConstantDataVector>(call.getArgOperand(3));
                case llvm::Intrinsic::aarch64_neon_vsri:
                    return (call.getFunction()->hasFnAttribute("jvav.dit.rotate_zip") || call.getFunction()->hasFnAttribute("jvav.dit.byte_lookup")) &&
                           call.getFunction()->hasFnAttribute("jvav.dit") &&
                           llvm::isa<llvm::ConstantInt>(call.getArgOperand(2));
                case llvm::Intrinsic::trap:
                case llvm::Intrinsic::memset_inline:
                case llvm::Intrinsic::lifetime_start:
                case llvm::Intrinsic::lifetime_end: return true;
                default: return permitted_callee(fn);
            }
        }

        bool public_test(const llvm::BasicBlock* block) {
            if (!block) return false;
            const auto* end = block->getTerminator();
            return end && end->getNumSuccessors() == 2 && end->getMetadata("jvav.public");
        }

        bool span_argument(const llvm::Argument& arg) {
            return arg.getParent()->getAttributes().hasParamAttr(arg.getArgNo(), "jvav.span");
        }

        // Reconstruct dependencies in linked IR independently of the source
        // check. A public branch marker identifies an allowed kind of branch,
        // but its condition must still be derived entirely from public inputs.
        class public_dependencies {
            llvm::SmallVector<const llvm::Value*, 32> pending;
            llvm::SmallPtrSet<const llvm::Value*, 32> visited;
            llvm::SmallPtrSet<const llvm::AllocaInst*, 16> slots;

            void require(const llvm::Value* value) {
                if (visited.insert(value).second) pending.push_back(value);
            }

            // A stack address is public regardless of its contents. Only
            // direct, nonescaping slots let us enumerate all possible writes.
            bool load_dependencies(const llvm::LoadInst& load) {
                const auto* address = load.getPointerOperand();
                if (const auto* arg = llvm::dyn_cast<llvm::Argument>(address))
                    return span_argument(*arg) && load.getType()->isStructTy();
                const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(address);
                if (!slot || load.getType() != slot->getAllocatedType()) return false;
                if (!slots.insert(slot).second) return true;
                bool initialized = false;
                for (const auto* user : slot->users()) {
                    if (llvm::isa<llvm::LoadInst>(user)) continue;
                    if (const auto* call = llvm::dyn_cast<llvm::CallBase>(user)) {
                        const auto id = call->getIntrinsicID();
                        if (id == llvm::Intrinsic::lifetime_start || id == llvm::Intrinsic::lifetime_end) continue;
                    }
                    const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    if (!store || store->getPointerOperand() != slot ||
                        store->getValueOperand()->getType() != slot->getAllocatedType()) return false;
                    require(store->getValueOperand());
                    initialized = true;
                }
                return initialized;
            }

            bool dependencies(const llvm::Value* value) {
                if (llvm::isa<llvm::ConstantInt, llvm::AllocaInst>(value)) return true;
                // Only the address of the compiler's read-only base table
                // is public. GEP indices still require independent proof.
                if (const auto* table = llvm::dyn_cast<llvm::GlobalVariable>(value))
                    return table->hasLocalLinkage() && table->isConstant() &&
                           table->getMetadata("jvav.fixed_base");
                if (const auto* arg = llvm::dyn_cast<llvm::Argument>(value))
                    return arg->getType()->isPointerTy() || span_argument(*arg);
                if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(value)) return load_dependencies(*load);
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(value)) {
                    // The permitted tied-register barrier preserves its input.
                    if (!call->isInlineAsm() || call->arg_size() != 1) return false;
                    require(call->getArgOperand(0));
                    return true;
                }
                if (!llvm::isa<llvm::BinaryOperator, llvm::ICmpInst, llvm::CastInst, llvm::ExtractValueInst,
                               llvm::GetElementPtrInst, llvm::PHINode>(value)) return false;
                for (const auto& operand : llvm::cast<llvm::Instruction>(value)->operands())
                    require(operand.get());
                return true;
            }

        public:
            bool collect(const llvm::Instruction& op) {
#if LLVM_VERSION_MAJOR >= 23
                if (const auto* branch = llvm::dyn_cast<llvm::CondBrInst>(&op)) {
                    require(branch->getCondition());
#else
                if (const auto* branch = llvm::dyn_cast<llvm::BranchInst>(&op)) {
                    if (branch->isConditional()) require(branch->getCondition());
#endif
                } else if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(&op)) {
                    require(load->getPointerOperand());
                } else if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&op)) {
                    require(store->getPointerOperand());
                } else if (const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&op)) {
                    require(slot->getArraySize());
                } else if (llvm::isa<llvm::GetElementPtrInst>(op)) {
                    require(&op);
                } else if (op.isShift()) {
                    const auto* count = op.getOperand(1);
                    if ((!op.getFunction()->hasFnAttribute("jvav.dit.rotate_zip") &&
                         !op.getFunction()->hasFnAttribute("jvav.dit.widen_reduce") &&
                         !op.getFunction()->hasFnAttribute("jvav.dit.byte_lookup") &&
                         !op.getFunction()->hasFnAttribute("jvav.dit.modular_lanes")) ||
                        !llvm::isa<llvm::ConstantDataVector>(count)) require(count);
                } else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&op)) {
                    const auto* callee = call->getCalledFunction();
                    for (unsigned i = 0; i < call->arg_size(); ++i) {
                        const auto* arg = call->getArgOperand(i);
                        if (arg->getType()->isPointerTy() || (callee && callee->getAttributes().hasParamAttr(i, "jvav.span")))
                            require(arg);
                    }
                    if (call->getIntrinsicID() == llvm::Intrinsic::memset_inline) require(call->getArgOperand(2));
                } else if (op.mayReadOrWriteMemory()) return false;
                return true;
            }

            bool verify() {
                while (!pending.empty()) {
                    if (!dependencies(pending.pop_back_val())) return false;
                }
                return true;
            }
        };

        // These are LLVM opcode families, before the assembly printer expands
        // target pseudos. Unknown families require review when upgrading LLVM.
        bool integer_instruction(llvm::StringRef name, bool x86) {
            static constexpr const char* x86_ops[] = {
                "MOV", "VMOV", "LEA", "ADD", "ADC", "SUB", "SBB", "NEG", "INC", "DEC", "NOT",
                "AND", "OR", "XOR", "TEST", "CMP", "SETCC", "CMOV", "SHL", "SHR", "SAR", "SAL",
                "ROL", "ROR", "SHLX", "SHRX", "SARX", "BEXTR", "BT", "BSWAP", "PUSH", "POP",
                "XCHG", "CBW", "CWDE", "CDQE", "CDQ", "CQO", "PXOR", "VPXOR", "XORPS", "VXORPS",
                "VZEROUPPER", "NOOP", "ENDBR", "TRAP", "UD2"
            };
            static constexpr const char* arm_ops[] = {
                "MOV", "FMOV", "ADD", "ADC", "SUB", "SBC", "NEG", "AND", "BIC", "ORR", "ORN",
                "EOR", "EON", "LSL", "LSR", "ASR", "ROR", "UBFM", "SBFM", "BFM", "EXTR",
                "CSEL", "CSINC", "CSINV", "CSNEG", "CCMP", "CCMN", "REV", "LDR", "LDUR",
                "LDP", "STR", "STUR", "STP", "LD1", "ST1", "ADR", "HINT", "BRK", "PACIASP",
                "AUTIASP", "PACIBSP", "AUTIBSP"
            };
            auto matches = [&](const char* prefix) { return name.starts_with(prefix); };
            return x86 ? std::ranges::any_of(x86_ops, matches) : std::ranges::any_of(arm_ops, matches);
        }

        // Windows and UEFI on ARM64 emit unwind directives as target pseudos, not
        // generic CFI instructions. The corresponding executable prologue
        // and epilogue instructions must still pass the ordinary checks.
        bool arm64_unwind_directive(const llvm::MachineInstr& op, llvm::StringRef name) {
            if (!op.isPseudo() || !name.starts_with("SEH_")) return false;
            if (!op.getFlag(llvm::MachineInstr::FrameSetup) && !op.getFlag(llvm::MachineInstr::FrameDestroy))
                return false;
            static constexpr const char* directives[] = {
                "SEH_StackAlloc", "SEH_SaveFPLR", "SEH_SaveFPLR_X",
                "SEH_SaveReg", "SEH_SaveReg_X", "SEH_SaveRegP", "SEH_SaveRegP_X",
                "SEH_SaveFReg", "SEH_SaveFReg_X", "SEH_SaveFRegP", "SEH_SaveFRegP_X",
                "SEH_SetFP", "SEH_AddFP", "SEH_Nop", "SEH_PrologEnd",
                "SEH_EpilogStart", "SEH_EpilogEnd"
            };
            return std::ranges::any_of(directives, [&](const char* directive) { return name == directive; });
        }

        bool uses_wide_integers(const llvm::Module& module) {
            const auto wide = [](const llvm::Type* type) {
                return type->isIntegerTy() && type->getIntegerBitWidth() > 128;
            };
            for (const auto& function : module) {
                if (function.isDeclaration()) continue;
                if (wide(function.getReturnType()) || std::ranges::any_of(function.getFunctionType()->params(), wide)) return true;
                for (const auto& instruction : llvm::instructions(function)) {
                    if (wide(instruction.getType())) return true;
                    // A store or call can consume a wide constant without a defining instruction.
                    for (const auto& operand : instruction.operands()) {
                        if (wide(operand->getType())) return true;
                    }
                }
            }
            return false;
        }

        // Only expand a complete public counted loop. No runtime trip test,
        // remainder loop, nested loop or conditional inside the body.
        bool unroll_fixed_loops(llvm::Function& fn) {
            llvm::DominatorTree tree(fn);
            llvm::LoopInfo loops(tree);
            llvm::SmallVector<llvm::Loop*> candidates;
            for (auto* loop : loops) {
                if (loop->isInnermost() && loop->isLoopSimplifyForm() &&
                    loop->getExitingBlock() == loop->getHeader() && public_test(loop->getHeader()))
                    candidates.push_back(loop);
            }
            if (candidates.empty()) return false;
            llvm::AssumptionCache assumptions(fn);
            llvm::TargetLibraryInfoImpl libraries(llvm::Triple(fn.getParent()->getTargetTriple()));
            libraries.disableAllFunctions();
            llvm::TargetLibraryInfo library(libraries);
            llvm::ScalarEvolution evolution(fn, library, assumptions, tree, loops);
            llvm::TargetTransformInfo target(fn.getParent()->getDataLayout());
            unsigned budget = 1024;
            bool changed = false;
            for (auto* loop : candidates) {
                const unsigned count = evolution.getSmallConstantTripCount(loop);
                if (count < 2 || count > 33) continue;
                unsigned size = 0;
                if (!llvm::all_of(loop->blocks(), [&](const llvm::BasicBlock* block) {
                    if (block != loop->getHeader() && !block->getSingleSuccessor()) return false;
                    size += block->size();
                    return llvm::none_of(*block, [](const llvm::Instruction& op) {
                        const auto* call = llvm::dyn_cast<llvm::CallBase>(&op);
                        return call && !call->isInlineAsm();
                    });
                }) || size > budget / count) continue;
                // The unroller rewrites exit phis. Without LCSSA an
                // accumulator used after the loop can retain its initial value.
                changed |= llvm::formLCSSA(*loop, tree, &loops, &evolution);
                llvm::UnrollLoopOptions options{};
                options.Count = count;
                options.Force = true;
                auto result = llvm::UnrollLoop(loop, options, &loops, &evolution, &tree, &assumptions,
                                               &target, nullptr, true);
                if (result != llvm::LoopUnrollResult::Unmodified) {
                    budget -= size * count;
                    changed = true;
                }
            }
            if (changed) llvm::removeUnreachableBlocks(fn);
            return changed;
        }

        struct audit_result {
            std::set<std::string> pending;
            std::string error;
        };

        class instruction_check final : public llvm::MachineFunctionPass {
            static inline char id;
            audit_result& result;

            bool runOnMachineFunction(llvm::MachineFunction& machine) override {
                const auto& fn = machine.getFunction();
                if (!checked(fn) || !result.error.empty()) return false;
                result.pending.erase(fn.getName().str());
                const auto* instructions = machine.getSubtarget().getInstrInfo();
                const auto& target = machine.getTarget().getTargetTriple();
                const bool x86 = target.isX86();
                const bool arm64_seh = target.isAArch64() && (target.isOSWindows() || target.isUEFI());
                std::set<const llvm::BasicBlock*> used;
                for (const auto& block : machine) {
                    for (const auto& op : block) {
                        if (op.isMetaInstruction()) continue;
                        const auto name = instructions->getName(op.getOpcode());
                        if (arm64_seh && arm64_unwind_directive(op, name)) continue;
                        if (op.isInlineAsm()) {
                            // The only accepted inline assembly is the empty
                            // register barrier already checked in linked IR.
                            if (op.getNumOperands() && op.getOperand(0).isSymbol() &&
                                !*op.getOperand(0).getSymbolName()) continue;
                        } else if (op.isCall()) {
                            const auto direct = [](const llvm::MachineOperand& operand) {
                                return operand.isGlobal() && permitted_callee(llvm::dyn_cast<llvm::Function>(operand.getGlobal()));
                            };
                            if (std::ranges::any_of(op.operands(), direct)) continue;
                        } else if (op.isReturn() || op.isUnconditionalBranch()) {
                            continue;
                        } else if (op.isConditionalBranch()) {
                            const auto* origin = block.getBasicBlock();
                            if (public_test(origin) && used.insert(origin).second) continue;
                        } else if (!op.isBranch() && integer_instruction(name, x86)) {
                            continue;
                        } else if (!x86 && fn.hasFnAttribute("jvav.dit") && fn.hasFnAttribute("jvav.dit.widen_reduce") &&
                                   (name == "INSvi32gpr" || name == "LD4Fourv4s" || name == "DUPi64" ||
                                    name == "DUPv2i32gpr" || name == "UMOVvi32" || name == "UZP1v4i32" ||
                                    name == "UMULLv2i32_v2i64" || name == "UMLALv2i32_v2i64" ||
                                    name == "SHLv4i32_shift" || name == "USHRv4i32_shift" ||
                                    name == "USRAv4i32_shift" || name == "USRAv2i64_shift" ||
                                    name == "SHRNv2i32_shift" || name == "SHRNv4i32_shift")) {
                            continue;
                        } else if (!x86 && fn.hasFnAttribute("jvav.dit") && fn.hasFnAttribute("jvav.dit.modular_lanes") &&
                                   (name == "MULv4i32" || name == "MLAv4i32" || name == "MLSv4i32" ||
                                    name == "UMULLv2i32_v2i64" || name == "UMULLv4i32_v2i64" || name == "DUPi64" || name == "DUPv4i32gpr" ||
                                    name == "CMLTv4i32rz" || name == "TBLv16i8One" ||
                                    name == "INSvi64lane" || name == "UZP1v4i32" || name == "UZP2v4i32" ||
                                    name == "ZIP1v2i64" || name == "ZIP2v2i64" ||
                                    name == "ZIP1v4i32" || name == "ZIP2v4i32")) {
                            continue;
                        } else if (!x86 && fn.hasFnAttribute("jvav.dit") && fn.hasFnAttribute("jvav.dit.byte_lookup") &&
                                   (name == "SRIv4i32_shift" || name == "SHLv4i32_shift" || name == "TBLv16i8Four" || name == "EOR3" ||
                                    name == "DUPi32" || name == "DUPv4i32gpr" || name == "DUPv4i32lane" ||
                                    name == "INSvi32lane" || name == "INSvi32gpr" || name == "UMOVvi32")) {
                            continue;
                        } else if (!x86 && fn.hasFnAttribute("jvav.dit") && fn.hasFnAttribute("jvav.dit.rotate_zip") &&
                                   (name == "INSvi64lane" || name == "DUPv4i32gpr" || name == "SRIv4i32_shift" || name == "SHLv4i32_shift" ||
                                    name == "TBLv16i8One" || name == "ZIP1v4i32" || name == "ZIP2v4i32" ||
                                    name == "ZIP1v2i64" || name == "ZIP2v2i64")) {
                            continue;
                        } else if (!x86 && fn.hasFnAttribute("jvav.dit") &&
                                   (name == "MADDXrrr" || name == "MADDWrrr" || name == "MSUBXrrr" || name == "UMULHrr" || name == "UMADDLrrr")) {
                            // A64 multiply-add and multiply-subtract require the verified DIT
                            // guard. LLVM narrows products used modulo 2^32.
                            continue;
                        }
                        result.error = fn.getName().str() + " (" + name.str() + ")";
                        return false;
                    }
                }
                return false;
            }

            void getAnalysisUsage(llvm::AnalysisUsage& usage) const override {
                llvm::MachineFunctionPass::getAnalysisUsage(usage);
                usage.setPreservesAll();
            }

        public:
            explicit instruction_check(audit_result& result) : MachineFunctionPass(id), result(result) {}
            llvm::StringRef getPassName() const override { return "Jvav constant_time instruction check"; }
        };

        // addPassesToEmitFile owns pass ordering. Interpose at the last point
        // where instruction selection and register allocation are complete
        // and the IR origin of each machine block is still available.
        class object_pipeline final : public llvm::legacy::PassManager {
            audit_result& result;
            bool carry_loops;
        public:
            object_pipeline(audit_result& result, bool carry_loops) : result(result), carry_loops(carry_loops) {}
            void add(llvm::Pass* pass) override {
                if (!result.pending.empty() && (pass->getPassName() == "X86 Assembly Printer" ||
                                                pass->getPassName() == "AArch64 Assembly Printer"))
                    llvm::legacy::PassManager::add(new instruction_check(result));
                // Physical registers and colored spill slots are available
                // here, before frame indices are converted to stack offsets.
                const bool after_sinking = carry_loops && pass->getPassID() == &llvm::PostRAMachineSinkingID;
                llvm::legacy::PassManager::add(pass);
                if (after_sinking) llvm::legacy::PassManager::add(create_carry_loop_pass());
            }
        };
    }

    // Run after the general pipeline. Keep optnone and noinline on every
    // definition so ordinary callers cannot absorb a checked operation.
    bool optimize_constant_time(llvm::Module& module, bool unroll) {
        if (llvm::none_of(module, checked)) return false;
        bool changed = false;
        llvm::SmallPtrSet<llvm::Function*, 16> leaves;
        for (auto& fn : module) {
            if (!checked(fn) || fn.hasFnAttribute("jvav.dit")) continue;
            llvm::SmallVector<llvm::AllocaInst*> slots;
            for (auto& op : fn.getEntryBlock()) {
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&op);
                if (slot && slot->isStaticAlloca() && llvm::isAllocaPromotable(slot)) slots.push_back(slot);
            }
            if (!slots.empty()) {
                llvm::DominatorTree tree(fn);
                llvm::PromoteMemToReg(slots, tree);
                changed = true;
            }
            // Only scalar leaves without memory accesses or conditional
            // control flow. The empty register barrier must survive inlining.
            if (fn.isInterposable() || !fn.getReturnType()->isIntegerTy() || fn.getInstructionCount() > 24 ||
                !llvm::all_of(fn.args(), [](const auto& arg) { return arg.getType()->isIntegerTy(); })) continue;
            if (llvm::all_of(llvm::instructions(fn), [](const auto& op) {
                if (const auto* call = llvm::dyn_cast<llvm::CallInst>(&op))
                    return call->isInlineAsm() && permitted_call(*call);
                if (op.isTerminator()) return llvm::isa<llvm::ReturnInst>(op) || op.getNumSuccessors() == 1;
                return llvm::isa<llvm::BinaryOperator, llvm::CastInst, llvm::ICmpInst>(op);
            })) leaves.insert(&fn);
        }
        llvm::FunctionAnalysisManager analyses;
        if (unroll) llvm::PassBuilder().registerFunctionAnalyses(analyses);
        for (auto& fn : module) {
            if (!checked(fn) || fn.hasFnAttribute("jvav.dit") || leaves.contains(&fn)) continue;
            llvm::SmallVector<llvm::CallInst*> sites;
            unsigned budget = 128;
            for (auto& op : llvm::instructions(fn)) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                if (!call || call->isMustTailCall() || call->hasOperandBundles()) continue;
                auto* leaf = call->getCalledFunction();
                if (!leaf || !leaves.contains(leaf) || leaf->getInstructionCount() > budget) continue;
                budget -= leaf->getInstructionCount();
                sites.push_back(call);
            }
            for (auto* call : sites) {
                llvm::InlineFunctionInfo info;
                changed |= llvm::InlineFunction(*call, info).isSuccess();
            }
            if (unroll) changed |= unroll_fixed_loops(fn);
            // Unrolling exposes constant offsets in local arrays. Keep the
            // control flow intact and recheck the resulting IR as usual.
            if (unroll && llvm::any_of(fn.getEntryBlock(), [](const auto& op) {
                return llvm::isa<llvm::AllocaInst>(op);
            })) {
                llvm::SROAPass split(llvm::SROAOptions::PreserveCFG);
                changed |= !split.run(fn, analyses).areAllPreserved();
            }
        }
        return changed;
    }

    void check_constant_time_ir(const llvm::Module& module, const language_pack& language) {
        for (const auto& fn : module) {
            if (!checked(fn)) continue;
            const bool dit = fn.hasFnAttribute("jvav.dit");
            if (dit && !guarded_kernel(fn))
                throw constant_time_rejection(language(msg::constant_time_ir_flow, fn.getName().str()));
            public_dependencies flow;
            for (const auto& block : fn) {
                for (const auto& op : block) {
                    if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&op); call && !permitted_call(*call))
                        throw constant_time_rejection(language(msg::constant_time_call));
                    switch (op.getOpcode()) {
                        case llvm::Instruction::Mul:
                            if (dit && fn.hasFnAttribute("jvav.dit.modular_lanes")) {
                                const auto* lanes = llvm::dyn_cast<llvm::FixedVectorType>(op.getType());
                                if (lanes && lanes->getNumElements() == 4 &&
                                    lanes->getElementType()->isIntegerTy(32)) break;
                            }
                            if (dit && (op.getType()->isIntegerTy(64) || op.getType()->isIntegerTy(128))) break;
                            [[fallthrough]];
                        case llvm::Instruction::SDiv: case llvm::Instruction::UDiv:
                        case llvm::Instruction::SRem: case llvm::Instruction::URem:
                            throw constant_time_rejection(language(msg::constant_time_operator));
                        case llvm::Instruction::Select:
                            throw constant_time_rejection(language(msg::constant_time_control));
                        default: break;
                    }
                    if (!flow.collect(op))
                        throw constant_time_rejection(language(msg::constant_time_ir_flow, fn.getName().str()));
                }
                const auto* end = block.getTerminator();
                if (llvm::isa<llvm::ReturnInst>(end) || llvm::isa<llvm::UnreachableInst>(end)) continue;
#if LLVM_VERSION_MAJOR >= 23
                if (llvm::isa<llvm::UncondBrInst>(end)) continue;
                if (!llvm::isa<llvm::CondBrInst>(end) || !public_test(&block))
#else
                if (!llvm::isa<llvm::BranchInst>(end) || (end->getNumSuccessors() == 2 && !public_test(&block)))
#endif
                    throw constant_time_rejection(language(msg::constant_time_control));
            }
            if (!flow.verify()) throw constant_time_rejection(language(msg::constant_time_ir_flow, fn.getName().str()));
        }
    }

    void run_object_passes(llvm::Module& module, llvm::TargetMachine& target, llvm::raw_pwrite_stream& output,
                           const language_pack& language) {
        audit_result result;
        for (const auto& fn : module) {
            if (checked(fn)) result.pending.insert(fn.getName().str());
        }
        // GlobalISel recursively selects AArch64 carry chains at -O0. Keep
        // integers wider than a register pair on the SelectionDAG path.
        // Checked functions retain optnone. SelectionDAG folds their
        // shift/mask pairs into UBFX and avoids MADD for scaled stack
        // addresses even when SIMD is disabled. Keep this independent of
        // whether another routine in the module happens to use i608.
        const bool use_dag = target.getTargetTriple().isAArch64() &&
            (!result.pending.empty() || (target.Options.EnableGlobalISel && uses_wide_integers(module)));
        if (use_dag) target.setGlobalISel(false);
        object_pipeline passes(result, target.getTargetTriple().isAArch64() && target.getOptLevel() >= llvm::CodeGenOptLevel::Default);
        if (target.addPassesToEmitFile(passes, output, nullptr, llvm::CodeGenFileType::ObjectFile))
            throw std::runtime_error(language(msg::object_unsupported));
        // Installing the -O0 pipeline turns on FastISel when GlobalISel is
        // off. FastISel can introduce a multiply for a scaled array index
        // in a checked function that shares the module with a wide integer.
        if (use_dag) {
            target.setFastISel(false);
            target.setO0WantsFastISel(false);
        }
        passes.run(module);
        // A changed or missing printer hook must never silently skip a body.
        if (!result.error.empty()) throw constant_time_rejection(language(msg::constant_time_machine, result.error));
        if (!result.pending.empty()) throw constant_time_rejection(language(msg::constant_time_machine, *result.pending.begin()));
    }
} // namespace mamba::codegen
