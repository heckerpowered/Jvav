#include <code_analysis/binding/evaluation.h>
#include <code_generation/machine/program.h>
#include <messages.h>

#include <algorithm>
#include <stdexcept>

namespace mamba::machine {
    namespace {
        class selector {
            program& code;
            const target& machine;
            const register_file& registers;
            const language_pack& language;
            const operation& op;
            std::vector<selected_instruction> sequence;
            std::optional<value_id> destination;
            std::size_t last_write = 0;

            const operation* producer(value_id id) const {
                if (id == op.result) return nullptr;
                const auto index = code.values[id].producer;
                if (!index) return nullptr;
                const auto* source = std::get_if<operation>(&code.steps[*index]);
                return source && source->right && !source->carry_chain ? source : nullptr;
            }

            constant_value inspect(operand_reference operand, operand_property property) const {
                const auto id = operand.index;
                if (property == operand_property::bit_width) return static_cast<std::int32_t>(code.values[id].bits);
                if (property == operand_property::is_signed) return operand.is_signed;
                const auto& literal = code.values[id].literal;
                if (property == operand_property::is_constant) return literal.has_value();
                if (property == operand_property::constant) {
                    if (!literal) throw std::invalid_argument(language(msg::machine_no_constant, op.hook));
                    return sized_integer{ integer_type(64, true), std::to_string(*literal) };
                }
                const auto* source = producer(id);
                if (property == operand_property::operation) {
                    const auto& declarations = code.context.declarations;
                    const auto type = declarations.types.find(operation_type);
                    if (type == declarations.types.end()) throw std::invalid_argument(language(msg::unknown_type, operation_type));
                    const auto& members = declarations.definition(type->second).members;
                    const auto name = source ? source->hook : std::string_view("none");
                    const auto found = std::ranges::find(members, name);
                    if (found == members.end()) throw std::invalid_argument(language(msg::unknown_member, operation_type, name));
                    return static_cast<std::int32_t>(found - members.begin());
                }
                if (!source) throw std::invalid_argument(language(msg::machine_no_producer, op.hook));
                return source->input(property == operand_property::right);
            }

            value_id read(value_id id) const {
                if (id != op.result) return id;
                if (!destination) throw std::invalid_argument(language(msg::machine_result, op.hook));
                return *destination;
            }

            bool accepts(const function_declaration& fn, std::span<const constant_value> operands) const {
                for (std::size_t i = 0; i < operands.size(); ++i) {
                    const auto* ref = std::get_if<operand_reference>(&operands[i]);
                    if (!ref) continue;
                    const auto& array = fn.parameters[fn.parameter_index(i)].machine_type;
                    const auto width = registers.widths.find(array);
                    if (width == registers.widths.end() || width->second != code.values[ref->index].bits) return false;
                    const auto request = ref->register_request;
                    if (request.empty() || request == array) continue;
                    const auto fixed = registers.choices.find(request);
                    if (fixed == registers.choices.end() || fixed->second.size() != 1 || !registers.registers.contains(std::string(request))) return false;
                    if (!std::ranges::contains(registers.choices.at(array), fixed->second.front())) return false;
                }
                return true;
            }

            symbol_id resolve(std::span<const symbol_id> candidates, std::span<const constant_value> operands) const {
                std::optional<symbol_id> selected;
                const auto& name = code.context[candidates.front()].name;
                for (const auto id : candidates) {
                    const auto& fn = code.context.function_syntax(id);
                    if (!accepts(fn, operands)) continue;
                    if (selected) throw std::invalid_argument(language(msg::machine_ambiguous, name));
                    selected = fn.is_instruction ? id : machine.members.at(member_key(name, fn));
                }
                if (!selected) throw std::invalid_argument(language(msg::machine_overload, name));
                return *selected;
            }

            void record(std::span<const symbol_id> candidates, std::span<const constant_value> operands) {
                const auto function = resolve(candidates, operands);
                const auto& syntax = code.context.function_syntax(function);
                const auto& name = code.context[function].name;
                const auto* effects = syntax.is_instruction ? &machine.effects.at({ function.file_index, function.index }) : nullptr;
                selected_instruction instruction{ function, effects ? op.hook : "copy" };
                bool writes_destination = false;
                std::size_t source = 0;
                for (std::size_t i = 0; i < syntax.parameters.size(); ++i) {
                    auto& arg = instruction.arguments.emplace_back();
                    const auto direction = effects ? effects->directions[i] : (i ? access::input : access::output);
                    if (direction == access::temporary) continue;
                    const auto& operand = operands[source++];
                    if (const auto* immediate = std::get_if<sized_integer>(&operand)) {
                        if (direction != access::input) throw std::invalid_argument(language(msg::machine_input_write, name));
                        arg.immediate = immediate->low_bits();
                        continue;
                    }
                    const auto* ref = std::get_if<operand_reference>(&operand);
                    if (!ref) throw std::invalid_argument(language(msg::machine_register_choices, name));
                    arg.register_request = ref->register_request;
                    if (direction != access::output) arg.input = read(ref->index);
                    if (direction != access::input) {
                        if (ref->index != op.result || writes_destination) throw std::invalid_argument(language(msg::machine_input_write, name));
                        writes_destination = true;
                        arg.output = op.result;
                    }
                }
                // Copying into an as-yet unassigned destination only ties its
                // next read to the old value. Allocation can often reuse it.
                if (!effects && instruction.arguments[0].register_request.empty() && instruction.arguments[1].register_request.empty()) {
                    destination = instruction.arguments[1].input;
                    return;
                }
                if (writes_destination) {
                    last_write = sequence.size();
                    destination = op.result;
                }
                sequence.push_back(std::move(instruction));
            }

            // An inout operand reads the previous definition. Only the final
            // write produces the value used outside the selected sequence.
            void separate_intermediate_writes() {
                if (!last_write) return;
                auto current = op.result;
                for (std::size_t i = 0; i < sequence.size(); ++i) {
                    const auto before = current;
                    for (auto& arg : sequence[i].arguments) {
                        if (arg.input == op.result) arg.input = before;
                        if (!arg.output) continue;
                        current = i == last_write ? op.result : code.create({ code.values[op.result].bits });
                        arg.output = current;
                    }
                }
            }

            void expand(symbol_id member) {
                const operand_reference result{ op.result, !is_unsigned_integer(op.result_type) };
                constant_value args[4] = { result };
                std::size_t count = 1;
                if (op.condition) args[count++] = operand_reference{ *op.condition, false };
                args[count++] = op.input(false);
                if (op.right) args[count++] = op.input(true);
                detail::instruction_selection selection{
                    [&](operand_reference operand, operand_property property) { return inspect(operand, property); },
                    [&](std::span<const symbol_id> candidates, std::span<const constant_value> operands) { record(candidates, operands); }
                };
                detail::expand_machine(code.context, { machine, std::move(selection), code.cpu_features, choose_candidate }, member, { args, count });
                if (!destination) throw std::invalid_argument(language(msg::machine_result, op.hook));

                if (*destination != op.result) {
                    const auto& copy = registers.banks.at(code.values[op.result].bits).hooks.at("copy");
                    last_write = sequence.size();
                    sequence.push_back({ copy.function, "copy", { { {}, op.result }, { destination } } });
                }
                separate_intermediate_writes();
            }

        public:
            selector(program& code, const target& machine, const language_pack& language, const operation& op) :
                code(code), machine(machine), registers(std::get<register_file>(machine.storage)), language(language), op(op) {}

            std::vector<selected_instruction> run() {
                const auto found = machine.hooks.find(op.hook);
                if (found == machine.hooks.end()) throw std::invalid_argument(language(msg::machine_missing, op.hook));
                const auto& hook = found->second;
                if (hook.selects_instructions) {
                    expand(hook.function);
                } else if (const auto& group = code.context.function_syntax(hook.function).parameters.front().machine_type;
                           registers.widths.at(group) != code.values[op.result].bits) {
                    throw std::invalid_argument(language(msg::machine_overload, op.hook));
                } else if (hook.arity == 3) {
                    sequence.push_back({ hook.function, op.hook, { { {}, op.result }, { op.left }, { op.right } } });
                } else {
                    sequence.push_back({ hook.function, op.hook, { { op.left, op.result }, { op.right } } });
                }
                return std::move(sequence);
            }
        };
    }

    std::vector<selected_step> select_instructions(program& code, const target& machine, const language_pack& language) {
        // Visit consumers first. A fused producer is needed only when a
        // selected instruction or the function result still uses its value.
        std::vector<selected_step> operations;
        bool needs_carry = false;
        for (const auto& step : std::views::reverse(code.steps)) {
            if (const auto* action = std::get_if<control>(&step)) {
                if (const auto* store = std::get_if<store_slot>(action)) ++code.values[store->source].uses;
                if (const auto* load = std::get_if<indexed_load>(action)) ++code.values[load->index].uses;
                if (const auto* member = std::get_if<register_action>(action)) {
                    for (const auto id : member->inputs) ++code.values[id].uses;
                }
                if (const auto* fence = std::get_if<thread_fence>(action)) ++code.values[fence->order].uses;
                if (const auto* jump = std::get_if<branch>(action); jump && jump->if_zero) ++code.values[*jump->if_zero].uses;
                if (const auto* call = std::get_if<native_call>(action)) {
                    if (const auto* address = std::get_if<value_id>(&call->target)) ++code.values[*address].uses;
                    for (const auto& [id, location] : call->arguments) ++code.values[id].uses;
                }
                if (const auto* call = std::get_if<system_call>(action)) {
                    for (const auto id : call->arguments) ++code.values[id].uses;
                }
                operations.emplace_back(*action);
                continue;
            }
            if (const auto* direct = std::get_if<selected_instruction>(&step)) {
                for (const auto& arg : direct->arguments) {
                    if (arg.input) ++code.values[*arg.input].uses;
                }
                operations.emplace_back(selected_operation{ direct->role, false, { *direct } });
                continue;
            }
            const auto& op = std::get<operation>(step);
            // A discarded integer quotient or remainder can still trap.
            const bool checks_divisor = op.hook == "divide" || op.hook == "remainder";
            if (!needs_carry && !checks_divisor && !code.values[op.result].uses) continue;
            needs_carry = op.carry_chain && consumes_carry(op.hook);
            auto sequence = selector(code, machine, language, op).run();
            for (const auto& instruction : sequence) {
                for (const auto& arg : instruction.arguments) {
                    if (arg.input) ++code.values[*arg.input].uses;
                }
            }
            operations.emplace_back(selected_operation{ op.hook, op.carry_chain, std::move(sequence) });
        }
        std::ranges::reverse(operations);
        return operations;
    }
}
