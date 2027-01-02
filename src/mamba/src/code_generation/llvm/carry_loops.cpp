#include "carry_loops.h"

#include <llvm/ADT/MapVector.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/CodeGen/LiveRegUnits.h>
#include <llvm/CodeGen/MachineFrameInfo.h>
#include <llvm/CodeGen/MachineFunctionPass.h>
#include <llvm/CodeGen/MachineRegisterInfo.h>
#include <llvm/CodeGen/TargetInstrInfo.h>
#include <llvm/CodeGen/TargetRegisterInfo.h>
#include <llvm/CodeGen/TargetSubtargetInfo.h>
#include <iterator>

namespace mamba::codegen {
    namespace {
        using llvm::MachineBasicBlock;
        using llvm::MachineInstr;

        struct spill_pair {
            MachineInstr* load = nullptr;
            MachineInstr* store = nullptr;
            unsigned accesses = 0;
        };

        // A loop-carried word only needs a register from its producer to
        // the next iteration's consumer. A temporary used entirely between
        // the consumer and producer can share that register.
        llvm::Register find_carry_register(MachineBasicBlock& loop, MachineBasicBlock& entry, MachineInstr& consumer, MachineInstr& producer, const llvm::TargetInstrInfo& instructions, const llvm::TargetRegisterInfo& registers) {
            llvm::LiveRegUnits busy(registers);
            busy.addLiveOuts(loop);
            for (auto& op : entry.terminators()) busy.accumulate(op);
            for (auto it = loop.instr_begin(); it != std::next(consumer.getIterator()); ++it) busy.accumulate(*it);
            for (auto it = std::next(producer.getIterator()); it != loop.instr_end(); ++it) busy.accumulate(*it);

            // ADC can also overwrite a source whose lifetime ends here.
            for (auto& operand : producer.uses())
                if (operand.isReg() && operand.getReg() && !operand.isKill()) busy.addReg(operand.getReg());

            auto* gpr = producer.getRegClassConstraint(0, &instructions, &registers);
            if (!gpr) return {};
            const auto& info = loop.getParent()->getRegInfo();
            for (auto it = std::next(consumer.getIterator()); it != std::next(producer.getIterator()); ++it) {
                for (auto& operand : it->operands()) {
                    if (!operand.isReg() || !operand.getReg() || !operand.isRenamable()) continue;
                    const auto reg = operand.getReg();
                    if (gpr->contains(reg) && !info.isReserved(reg) && busy.available(reg)) return reg;
                }
            }
            return {};
        }

        bool promote_word(const spill_pair& pair, MachineBasicBlock& loop, MachineBasicBlock& entry, MachineBasicBlock& exit, const llvm::TargetInstrInfo& instructions, const llvm::TargetRegisterInfo& registers) {
            if (pair.accesses != 2 || !pair.load || !pair.store) return false;
            auto& load = *pair.load;
            auto& store = *pair.store;
            auto& consumer = *std::next(load.getIterator());
            auto& producer = *std::prev(store.getIterator());
            if (instructions.getName(consumer.getOpcode()) != "ADCSXr" || &consumer == &producer) return false;
            auto name = instructions.getName(producer.getOpcode());
            if (name != "ADCSXr" && name != "ADCXr") return false;

            // Restrict renaming to a single full-width use and definition.
            auto& input = load.getOperand(0);
            auto& output = store.getOperand(0);
            auto& def = producer.getOperand(0);
            if (!input.isRenamable() || !output.isRenamable() || output.isUndef() || !output.isKill()) return false;
            if (!def.isRenamable() || def.getReg() != output.getReg()) return false;
            if (consumer.getOperand(1).getReg() == consumer.getOperand(2).getReg()) return false;
            auto& use = consumer.getOperand(consumer.getOperand(1).getReg() == input.getReg() ? 1 : 2);
            if (use.getReg() != input.getReg() || use.isUndef() || !use.isKill() || !use.isRenamable()) return false;

            auto reg = find_carry_register(loop, entry, consumer, producer, instructions, registers);
            if (!reg) return false;
            input.setReg(reg);
            use.setReg(reg);
            def.setReg(reg);
            output.setReg(reg);
            entry.splice(entry.getFirstTerminator(), &loop, load.getIterator());
            exit.splice(exit.begin(), &loop, store.getIterator());
            loop.addLiveIn(reg);
            exit.addLiveIn(reg);
            loop.sortUniqueLiveIns();
            exit.sortUniqueLiveIns();
            return true;
        }

        // Issue independent multiply halves and reloads ahead of carry
        // consumers. Cross only carry-chain adds, never another memory
        // operation. Even shared reads stay ordered to preserve kill flags.
        void schedule_carries(MachineBasicBlock& loop, const llvm::TargetInstrInfo& instructions, const llvm::TargetRegisterInfo& registers) {
            for (auto& op : llvm::make_early_inc_range(loop)) {
                auto name = instructions.getName(op.getOpcode());
                if (name != "MADDXrrr" && name != "UMULHrr" && name != "LDRXui") continue;
                auto pos = op.getIterator();
                for (unsigned distance = 0; distance < 6 && pos != loop.instr_begin(); ++distance) {
                    auto prev = std::prev(pos);
                    auto add = instructions.getName(prev->getOpcode());
                    if (add != "ADCSXr" && add != "ADDSXrr" && add != "ADCXr") break;
                    if (llvm::any_of(op.operands(), [&](const auto& operand) {
                        if (!operand.isReg() || !operand.getReg()) return false;
                        return prev->readsRegister(operand.getReg(), &registers) || prev->modifiesRegister(operand.getReg(), &registers);
                    })) break;
                    pos = prev;
                }
                if (pos != op.getIterator()) loop.splice(pos, &loop, op.getIterator());
            }
        }

        bool optimize_loop(MachineBasicBlock& loop, const llvm::TargetInstrInfo& instructions, const llvm::TargetRegisterInfo& registers) {
            if (loop.pred_size() != 2 || loop.succ_size() != 2 || !loop.isSuccessor(&loop)) return false;
            auto* entry = *loop.pred_begin() == &loop ? *std::next(loop.pred_begin()) : *loop.pred_begin();
            auto* exit = *loop.succ_begin() == &loop ? *std::next(loop.succ_begin()) : *loop.succ_begin();
            if (entry->succ_size() != 1 || exit->pred_size() != 1 || entry == exit) return false;
            if (loop.isEHPad() || loop.hasAddressTaken() || exit->isEHPad() || exit->hasAddressTaken()) return false;

            // After slot coloring a frame index may serve several values.
            // Count every reference, including ones we cannot promote.
            llvm::SmallMapVector<int, spill_pair, 8> slots;
            unsigned carries = 0;
            for (auto& op : loop) {
                if (op.isBundled() || op.isCall() || op.isInlineAsm() || op.hasUnmodeledSideEffects() || op.isDebugInstr() || op.hasOrderedMemoryRef()) return false;
                const auto name = instructions.getName(op.getOpcode());
                if (name == "ADCSXr") ++carries;
                for (auto& operand : op.operands()) {
                    if (!operand.isFI()) continue;
                    auto& pair = slots[operand.getIndex()];
                    ++pair.accesses;
                    if (name != "LDRXui" && name != "STRXui") continue;
                    if (&operand != &op.getOperand(1) || !op.getOperand(2).isImm() || op.getOperand(2).getImm() != 0) continue;
                    if (name == "LDRXui") pair.load = &op;
                    else if (pair.load) pair.store = &op;
                }
            }
            // Limit the search to long chains. Leave LLVM's original
            // schedule alone if no spill can be moved off the back edge.
            if (carries < 12) return false;
            const auto& frame = loop.getParent()->getFrameInfo();
            bool changed = false;
            for (const auto& [index, pair] : slots) {
                if (index < 0 || !frame.isSpillSlotObjectIndex(index) || frame.getObjectSize(index) != 8) continue;
                changed |= promote_word(pair, loop, *entry, *exit, instructions, registers);
            }
            if (changed) schedule_carries(loop, instructions, registers);
            return changed;
        }

        class carry_loops final : public llvm::MachineFunctionPass {
            static inline char id;

            bool runOnMachineFunction(llvm::MachineFunction& machine) override {
                const auto& fn = machine.getFunction();
                if (fn.getSubprogram() || fn.hasOptSize() || fn.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                    fn.hasFnAttribute("jvav.constant_time") || fn.hasFnAttribute("jvav.crypto_primitive") || !machine.getRegInfo().tracksLiveness()) return false;
                const auto& target = machine.getSubtarget();
                bool changed = false;
                for (auto& loop : machine) changed |= optimize_loop(loop, *target.getInstrInfo(), *target.getRegisterInfo());
                return changed;
            }

            void getAnalysisUsage(llvm::AnalysisUsage& usage) const override {
                llvm::MachineFunctionPass::getAnalysisUsage(usage);
                usage.setPreservesCFG();
            }

        public:
            carry_loops() : MachineFunctionPass(id) {}
            llvm::StringRef getPassName() const override { return "Jvav wide integer carry loops"; }
        };
    }

    llvm::Pass* create_carry_loop_pass() { return new carry_loops(); }
}
