#include <code_generation/machine/program.h>
#include <messages.h>

#include <stdexcept>

namespace mamba::machine {
    namespace {
        class stack_emitter {
            program& code;
            const stack_layout& layout;
            const language_pack& language;
            encoder output;
            std::vector<unsigned> free_slots;
            unsigned next_slot;

            unsigned acquire_slot() {
                if (!free_slots.empty()) {
                    const auto slot = free_slots.back();
                    free_slots.pop_back();
                    return slot;
                }
                if (next_slot == layout.locals) throw std::invalid_argument(language(msg::machine_locals));
                return next_slot++;
            }

            void push(value_id id, unsigned below) {
                auto& value = code.values[id];
                const auto role = value.literal ? "materialize" : "load";
                const auto& hook = output.lookup(role);
                // The right input is evaluated with the left input still live.
                if (below + hook.stack_peak > layout.depth) throw std::invalid_argument(language(msg::machine_stack_overflow, role));
                output.emit(hook, { value.literal ? *value.literal : value.slot.value() }, below);
                if (--value.uses == 0 && value.slot) free_slots.push_back(*value.slot);
            }

            void save(value_id id) {
                auto& value = code.values[id];
                const auto slot = acquire_slot();
                output.emit(output.lookup("store"), { slot });
                if (value.uses) value.slot = slot;
                else free_slots.push_back(slot);
            }

        public:
            stack_emitter(program& code, const target& machine, const stack_layout& layout, const language_pack& language) :
                code(code), layout(layout), language(language), output(code, machine, language), next_slot(code.output_slot) {}

            std::string run() {
                for (const auto& step : code.steps) {
                    const auto& op = std::get<operation>(step);
                    ++code.values[op.left].uses;
                    ++code.values[*op.right].uses;
                }
                for (const auto& value : code.values) {
                    if (value.slot && !value.uses) free_slots.push_back(*value.slot);
                }
                // At an operation boundary the stack is empty or contains
                // exactly the next left operand. Shared values live in locals.
                bool retained = false;
                for (std::size_t i = 0; i < code.steps.size(); ++i) {
                    const auto& op = std::get<operation>(code.steps[i]);
                    if (!retained) push(op.left, 0);
                    push(*op.right, 1);
                    output.emit(output.lookup(op.hook), {});

                    const auto next = i + 1 < code.steps.size() ? std::get<operation>(code.steps[i + 1]).left : code.output.front();
                    retained = next == op.result && code.values[op.result].uses == 1;
                    if (!retained) save(op.result);
                }
                if (!retained) push(code.output.front(), 0);
                return output.finish();
            }
        };
    }

    std::string emit_stack(program& code, const target& machine, const stack_layout& layout, const language_pack& language) {
        return stack_emitter(code, machine, layout, language).run();
    }
}
