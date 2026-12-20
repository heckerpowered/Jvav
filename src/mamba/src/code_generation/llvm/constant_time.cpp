#include <code_generation/llvm/constant_time.h>
#include <messages.h>

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/CodeGen/MachineFunctionPass.h>
#include <llvm/CodeGen/TargetInstrInfo.h>
#include <llvm/CodeGen/TargetSubtargetInfo.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Target/TargetMachine.h>

#include <algorithm>
#include <set>
#include <stdexcept>

namespace mamba::codegen {
    namespace {
        bool checked(const llvm::Function& fn) {
            return !fn.isDeclaration() && fn.hasFnAttribute("jvav.constant_time");
        }

        bool permitted_callee(const llvm::Function* fn) {
            return fn && (checked(*fn) || (!fn->isDeclaration() && fn->hasFnAttribute("jvav.crypto_primitive")));
        }

        bool permitted_call(const llvm::CallBase& call) {
            if (const auto* code = llvm::dyn_cast<llvm::InlineAsm>(call.getCalledOperand()))
                return code->getAsmString().empty() && code->getConstraintString() == "=r,0";
            const auto* fn = call.getCalledFunction();
            if (!fn) return false;
            switch (fn->getIntrinsicID()) {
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
                    require(op.getOperand(1));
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

        // Windows ARM64 emits unwind directives as target pseudos, not
        // generic CFI instructions. The corresponding executable prologue
        // and epilogue instructions must still pass the ordinary checks.
        bool windows_arm_unwind(const llvm::MachineInstr& op, llvm::StringRef name) {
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
                const bool windows_arm = target.isOSWindows() && target.isAArch64();
                std::set<const llvm::BasicBlock*> used;
                for (const auto& block : machine) {
                    for (const auto& op : block) {
                        if (op.isMetaInstruction()) continue;
                        const auto name = instructions->getName(op.getOpcode());
                        if (windows_arm && windows_arm_unwind(op, name)) continue;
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
        public:
            explicit object_pipeline(audit_result& result) : result(result) {}
            void add(llvm::Pass* pass) override {
                if (!result.pending.empty() && (pass->getPassName() == "X86 Assembly Printer" ||
                                                pass->getPassName() == "AArch64 Assembly Printer"))
                    llvm::legacy::PassManager::add(new instruction_check(result));
                llvm::legacy::PassManager::add(pass);
            }
        };
    }

    void check_constant_time_ir(const llvm::Module& module, const language_pack& language) {
        for (const auto& fn : module) {
            if (!checked(fn)) continue;
            public_dependencies flow;
            for (const auto& block : fn) {
                for (const auto& op : block) {
                    if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&op); call && !permitted_call(*call))
                        throw std::invalid_argument(language(msg::constant_time_call));
                    switch (op.getOpcode()) {
                        case llvm::Instruction::Mul: case llvm::Instruction::SDiv: case llvm::Instruction::UDiv:
                        case llvm::Instruction::SRem: case llvm::Instruction::URem:
                            throw std::invalid_argument(language(msg::constant_time_operator));
                        case llvm::Instruction::Select:
                            throw std::invalid_argument(language(msg::constant_time_control));
                        default: break;
                    }
                    if (!flow.collect(op))
                        throw std::invalid_argument(language(msg::constant_time_ir_flow, fn.getName().str()));
                }
                const auto* end = block.getTerminator();
                if (llvm::isa<llvm::ReturnInst>(end) || llvm::isa<llvm::UnreachableInst>(end)) continue;
#if LLVM_VERSION_MAJOR >= 23
                if (llvm::isa<llvm::UncondBrInst>(end)) continue;
                if (!llvm::isa<llvm::CondBrInst>(end) || !public_test(&block))
#else
                if (!llvm::isa<llvm::BranchInst>(end) || (end->getNumSuccessors() == 2 && !public_test(&block)))
#endif
                    throw std::invalid_argument(language(msg::constant_time_control));
            }
            if (!flow.verify()) throw std::invalid_argument(language(msg::constant_time_ir_flow, fn.getName().str()));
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
        const bool use_dag = target.getTargetTriple().isAArch64() && target.Options.EnableGlobalISel && uses_wide_integers(module);
        if (use_dag) target.setGlobalISel(false);
        object_pipeline passes(result);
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
        if (!result.error.empty()) throw std::invalid_argument(language(msg::constant_time_machine, result.error));
        if (!result.pending.empty()) throw std::invalid_argument(language(msg::constant_time_machine, *result.pending.begin()));
    }
} // namespace mamba::codegen
