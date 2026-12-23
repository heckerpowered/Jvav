#include <code_analysis/compilation.h>
#include <messages.h>

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mamba {
    void compilation_context::require_portable_calls() const {
        for (const auto& file : files) {
            if (file.instruction_calls.empty()) continue;
            const auto& call = file.instruction_calls.begin()->second;
            throw std::invalid_argument(file.syntax.language(msg::machine_instruction_target, (*this)[call.form.function].name));
        }
    }
}

namespace mamba::machine {
    namespace {
        // Register arrays have one width. A literal member can establish it
        // even when another file has yet to finish evaluating its initializer.
        unsigned register_bits(const compilation_context& context, std::string_view target, std::string_view name) {
            const auto array = lookup_register_array(context, target, name);
            if (!array) return 0;
            const auto& file = context.files[array->file_index];
            const auto& variable = std::get<variable_symbol>(context[*array].value);
            const auto init = std::get<variable_declaration>(file.syntax.tree[variable.declaration].value).initializer;
            for (const auto& arch : file.syntax.machines.architectures) {
                if (!std::ranges::any_of(arch.groups, [&](const group& g) { return g.declaration.index == variable.declaration.index; })) continue;
                auto bits = [](const register_declaration& reg) { return reg.alias ? reg.alias->end - reg.alias->begin : reg.bits; };
                if (const auto* value = file.expression_for(init)) {
                    const auto* items = std::get_if<constant_array>(&value->constant);
                    if (items && *items && !(*items)->elements.empty()) {
                        const auto* reg = std::get_if<register_literal>(&(*items)->elements.front());
                        if (reg && reg->index < arch.registers.size()) return bits(arch.registers[reg->index]);
                    }
                }
                if (const auto* list = std::get_if<array_expression>(&file.syntax.tree[init].value)) {
                    for (const auto element : list->elements) {
                        const auto id = file.symbol_for(element);
                        if (!id) continue;
                        for (const auto& reg : arch.registers) {
                            if (file.symbol_for(reg.declaration) == id) return bits(reg);
                        }
                    }
                }
            }
            return 0;
        }

        struct match {
            instruction_call call;
            type_symbol result = type_symbol::void_type;
            unsigned cost = 0;
            bool deferred_immediate = false;

            auto rank() const { return std::pair{ deferred_immediate, cost }; }
        };

        std::optional<match> match_arguments(const compilation_context& context, const compilation_unit_result& file, instruction_form form, std::span<const node_id> arguments) {
            const auto& ins = context.instruction_syntax(form);
            if (!ins.stack.empty()) return {};
            const auto arity = ins.operands.size() - std::ranges::count(ins.operands, access::temporary, &operand::direction);
            const bool implicit_result = arguments.size() + 1 == arity;
            if (implicit_result && std::ranges::count(ins.operands, access::output, &operand::direction) != 1) return {};
            if (!implicit_result && arguments.size() != arity) return {};

            match candidate{ { form } };
            auto& call = candidate.call;
            call.arguments.resize(ins.operands.size());
            std::size_t argument = 0;
            std::optional<type_symbol> first_register;
            for (std::size_t i = 0; i < ins.operands.size(); ++i) {
                const auto& p = ins.operands[i];
                if (p.direction == access::temporary) continue;
                const auto bits = register_bits(context, ins.target.text, p.type.text);
                if (implicit_result && p.direction == access::output) {
                    if (!bits || bits > 64) return {};
                    call.result = i;
                    candidate.result = integer_type(bits, true);
                    continue;
                }
                const auto arg = arguments[argument++];
                call.arguments[i] = arg;
                const auto* value = file.expression_for(arg);
                if (!value || !is_integer(value->type)) return {};
                if (bits) {
                    if (integer_width(value->type) != bits) return {};
                    if (!first_register && p.direction != access::output) first_register = value->type;
                    // Prefer the immediate form when the constant fits.
                    if (p.direction == access::input && !std::holds_alternative<std::monostate>(value->constant)) candidate.cost += 2;
                } else {
                    const auto immediate = width(p.type.text);
                    if (!immediate || p.direction != access::input) return {};
                    const auto type = integer_type(immediate, true);
                    if (value->type == type) {
                        // An exact type alone does not supply an immediate.
                        // Defer it to expansion only if no form already fits.
                        if (std::holds_alternative<std::monostate>(value->constant)) candidate.deferred_immediate = true;
                        continue;
                    }
                    if (std::holds_alternative<std::monostate>(resize_integer(value->constant, type))) return {};
                    ++candidate.cost;
                }
            }
            if (call.result && first_register && integer_width(*first_register) == integer_width(candidate.result)) {
                candidate.result = *first_register;
            }
            return candidate;
        }
    }

    bound_expression bind_instruction_call(const compilation_context& context, compilation_unit_result& file, node_id node, const call_expression& call, std::span<const instruction_form> candidates) {
        std::vector<symbol_id> tied;
        std::optional<match> best;
        for (const auto& form : candidates) {
            auto candidate = match_arguments(context, file, form, call.arguments);
            if (!candidate) continue;
            if (!best || candidate->rank() < best->rank()) {
                best = std::move(candidate);
                tied.clear();
            } else if (candidate->rank() == best->rank()) {
                if (tied.empty()) tied.push_back(best->call.form.function);
                tied.push_back(form.function);
            }
        }
        const bool ambiguous = !tied.empty();
        if (!best || ambiguous) {
            const auto& name = context.instruction_syntax(candidates.front()).id.text;
            file.binding_diagnostics.push_back({ call.name, file.syntax.language(ambiguous ? msg::machine_ambiguous : msg::machine_overload, name) });
            auto& declarations = file.binding_diagnostics.back().candidates;
            if (ambiguous) {
                for (const auto id : tied) declarations.push_back(context.function_source(id));
            } else {
                for (const auto& form : candidates) declarations.push_back(context.function_source(form.function));
            }
            return {};
        }
        const auto& ins = context.instruction_syntax(best->call.form);
        std::set<std::size_t> written;
        for (std::size_t i = 0; i < ins.operands.size(); ++i) {
            const auto& p = ins.operands[i];
            const auto arg = best->call.arguments[i];
            if (!arg || p.direction == access::input) continue;
            const auto id = file.symbol_for(*arg);
            const auto* variable = id ? std::get_if<variable_symbol>(&context[*id].value) : nullptr;
            if (!variable || variable->read_only || !std::holds_alternative<name_expression>(file.syntax.tree[*arg].value) || !written.insert(id->index).second) {
                file.binding_diagnostics.push_back({ file.syntax.tree[*arg].span, file.syntax.language(msg::machine_output_argument, p.id.text) });
                file.binding_diagnostics.back().selected = context.function_source(best->call.form.function);
                return {};
            }
        }
        file.bindings.emplace(node.index, best->call.form.function);
        file.instruction_calls.emplace(node.index, std::move(best->call));
        return { best->result, value_category::prvalue };
    }
}
