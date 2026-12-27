#include <analysis.h>

#include <algorithm>
#include <iterator>
#include <set>

namespace jvav {
    using namespace mamba;

    namespace {
        std::string call_parameters(const machine::instruction& ins, bool implicit_output, auto type_at) {
            std::string parameters = "(";
            std::string result = "void";
            for (std::size_t i = 0; i < ins.operands.size(); ++i) {
                const auto& operand = ins.operands[i];
                if (operand.direction == machine::access::temporary) continue;
                if (implicit_output && operand.direction == machine::access::output) {
                    result = type_at(i);
                    continue;
                }
                if (parameters.size() > 1) parameters += ", ";
                if (operand.direction == machine::access::output) parameters += "out ";
                if (operand.direction == machine::access::update) parameters += "inout ";
                parameters += operand.id.text + ": ";
                parameters += type_at(i);
            }
            return parameters + "): " + result;
        }
    }

    std::string analysis::instruction_call_signature(std::size_t index, std::size_t node) const {
        const auto& file = context.files[index];
        const auto& call = file.instruction_calls.at(node);
        const auto& ins = context.instruction_syntax(call.form);
        const auto parameters = call_parameters(ins, call.result.has_value(), [&](std::size_t i) {
            // A literal may have a wider type than the immediate field it fills.
            const auto& type = ins.operands[i].type;
            if (machine::width(type.text)) return std::string(type.span.text(*files[call.form.function.file_index].text));
            const auto* expression = file.expression_for(call.arguments[i].value_or(node_id{ node }));
            return expression ? context.declarations.spelling(expression->type) : type.text;
        });
        return "instruction(" + ins.target.text + ") " + ins.id.text + parameters;
    }

    void analysis::suggest_instruction_calls(json::array& result, machine::instruction_form form, const json::object& item) const {
        const auto& ins = context.instruction_syntax(form);
        if (!ins.stack.empty()) return;
        const auto target = context.machines.find(ins.target.text);
        const auto* layout = target == context.machines.end() ? nullptr : std::get_if<machine::register_file>(&target->second.storage);
        unsigned outputs = 0;
        bool updates = false;
        for (const auto& operand : ins.operands) {
            if (operand.direction == machine::access::temporary) continue;
            const auto& type = operand.type.text;
            if (type == "stack_slot" || type == "local_slot") return;
            if (operand.direction == machine::access::input && machine::width(type)) continue;
            if (!machine::lookup_register_array(context, ins.target.text, type)) return;
            if (layout) {
                const auto bits = layout->widths.find(type);
                if (bits == layout->widths.end() || bits->second > 64) return;
            }
            if (operand.direction == machine::access::output) ++outputs;
            if (operand.direction == machine::access::update) updates = true;
        }
        const auto source = form.function.file_index;
        auto add = [&](bool implicit_output) {
            const auto signature = call_parameters(ins, implicit_output, [&](std::size_t i) {
                return ins.operands[i].type.span.text(*files[source].text);
            });
            auto candidate = item;
            auto& label = candidate["labelDetails"];
            if (!label.is_object()) label = json::object{};
            label.as_object()["detail"] = signature;
            candidate["detail"] = "instruction(" + ins.target.text + ") " + ins.id.text + signature;
            auto docs = documentation(source, ins.span);
            if (implicit_output) {
                if (!docs.empty()) docs += "\n\n";
                docs += instructions.localized("Returns the output as an unsigned integer, or as the first input register's integer type when the widths match.");
            }
            if (updates || (outputs && !implicit_output)) {
                if (!docs.empty()) docs += "\n\n";
                docs += instructions.localized("Each `out` and `inout` argument must name a distinct writable variable.");
            }
            if (!docs.empty()) candidate["documentation"] = json::object{ { "kind", "markdown" }, { "value", std::move(docs) } };
            result.push_back(std::move(candidate));
        };
        if (outputs == 1) add(true);
        add(false);
    }

    void analysis::index_instruction_commands(std::size_t index, const machine::instruction& ins) const {
        const auto& unit = context.files[index];
        auto& names = files[index].names;
        const auto source = std::string_view(*files[index].text);
        // The parser removes these declarations before binding the encoding body.
        // Their arguments still refer to the same registers and parameters.
        auto command = [&](std::string_view spelling, const machine::name& argument) {
            const auto open = source.find_last_not_of(" \t\r\n", argument.span.offset - 1);
            if (open == source.npos || source[open] != '(') return;
            const auto end = source.find_last_not_of(" \t\r\n", open - 1) + 1;
            if (end < spelling.size() || !source.substr(0, end).ends_with(spelling)) return;
            const auto entry = std::ranges::find(commands, spelling, &instruction_command::name);
            if (entry != std::end(commands)) names.push_back({ { end - spelling.size(), spelling.size() }, entry, false });
        };
        auto parameter = [&](const machine::name& arg) {
            if (!ins.code.function) return;
            const auto id = unit.symbol_for(*ins.code.function);
            if (!id) return;
            const auto& params = std::get<function_symbol>(context[*id].value).parameters;
            const auto found = std::ranges::find_if(params, [&](symbol_id param) { return context[param].name == arg.text; });
            if (found != params.end()) names.push_back({ arg.span, *found, false });
        };
        for (const auto& rule : ins.constraints) {
            command(rule.kind == machine::constraint_kind::consecutive ? "consecutive" : "distinct", rule.first);
            parameter(rule.first);
            parameter(rule.second);
        }
        for (const auto& access : ins.memory) {
            command(access.writes ? "memory_write" : "memory_read", access.base);
            parameter(access.base);
        }
        auto registers = [&](std::string_view spelling, const auto& operands) {
            for (const auto& reg : operands) {
                command(spelling, reg);
                const auto id = machine::lookup_register(context, ins.target.text, reg.text);
                if (id) names.push_back({ reg.span, *id, false });
            }
        };
        registers("read", ins.reads);
        registers("invalidate", ins.invalidates);
        for (const auto& action : ins.stack) command(action.push ? "push" : "pop", action.type);
    }

    bool analysis::uses_operand_stack(std::span<const architecture_entry> bases) {
        for (const auto& entry : bases) {
            for (const auto& hook : entry.syntax->hooks) {
                for (const auto& arg : hook.parameters) if (arg.type.text == "local_slot") return true;
            }
        }
        return false;
    }

    analysis::instruction_position analysis::suggest_instruction_syntax(json::array& result, std::size_t index, std::string_view before_word) const {
        using enum instruction_position;
        const auto& syntax = context.files[index].syntax;
        // An unfinished signature or a missing ')' in a constraint can keep
        // the entire instruction out of the tree. Lex just that declaration.
        const auto& declarations = syntax.machines.instructions;
        const auto after = std::ranges::upper_bound(declarations, before_word.size(), {}, [](const auto& ins) { return ins.span.offset; });
        const auto previous = after == declarations.begin() ? source_span{} : std::prev(after)->span;
        auto start = previous.offset;
        if (before_word.size() >= previous.offset + previous.length) {
            start = before_word.substr(previous.offset + previous.length).rfind("instruction");
            if (start == before_word.npos) return outside;
            start += previous.offset + previous.length;
            if (start && std::string_view(" \t\r\n;}").find(before_word[start - 1]) == before_word.npos) return outside;
            if (!machine::starts_declaration(before_word, { token_kind::identifier, start, std::string_view("instruction").size() })) return outside;
            const auto& comments = syntax.lexical.comments;
            const auto next = std::ranges::upper_bound(comments, start, {}, &comment_span::offset);
            if (next != comments.begin() && start < std::prev(next)->offset + std::prev(next)->length) return outside;
        }
        const auto source = before_word.substr(start);
        std::vector<std::string_view> tokens;
        std::visit([&](const auto& columns) {
            tokens.reserve(columns.kinds.size());
            for (std::size_t i = 0; i < columns.kinds.size(); ++i) tokens.push_back(source.substr(columns.starts[i], columns.lengths[i]));
        }, lex({ start, source }));
        if (tokens.size() < 6 || tokens[1] != "(" || tokens[3] != ")" || tokens[5] != "(") return outside;

        auto suggest = [&](std::string_view name, int kind, std::string_view detail) {
            result.push_back(json::object{ { "label", name }, { "kind", kind }, { "detail", detail } });
        };
        auto suggest_unsigned = [&] {
            for (const auto& type : builtin_types) if (is_unsigned_integer(type.type)) suggest(type.name, 7, type.name);
            suggest("ubitint", 7, "ubitint(N)");
        };
        const auto target = tokens[2];
        struct parameter { std::string_view name, type, direction; };
        std::vector<parameter> parameters;
        std::size_t first = 6, cursor = first;
        unsigned depth = 1;
        for (; cursor < tokens.size() && depth; ++cursor) {
            const auto token = tokens[cursor];
            if (token == "{" || token == "}") return outside;
            if (token == "(") ++depth;
            if (token == ")") --depth;
            if (depth != 1) continue;
            if (token == ",") first = cursor + 1;
            if (token == ":" && cursor > first && cursor + 1 < tokens.size()) {
                const auto direction = tokens[first] == "early" ? first + 1 : first;
                parameters.push_back({ tokens[cursor - 1], tokens[cursor + 1], tokens[direction] });
            }
        }
        if (depth) {
            if (depth > 1) return outside;
            const auto bases = lineage(target);
            const bool stack = uses_operand_stack(bases);
            const bool early = first < tokens.size() && tokens[first] == "early";
            if (first == tokens.size() || (early && first + 1 == tokens.size())) {
                if (!early) suggest("in", 14, "Input operand");
                suggest("out", 14, "Output operand");
                suggest("inout", 14, "Read and then update the operand");
                if (!early && !stack) {
                    suggest("early", 14, "Write an out or inout operand before all inputs have been read");
                    suggest("temporary", 14, "Allocate a scratch register for this instruction");
                }
            } else if (tokens.back() == ":") {
                if (!stack) suggest_storage(result, bases, storage_context::parameter_type);
                if (!early && tokens[first] != "temporary") {
                    const auto slot = stack ? "local_slot" : "stack_slot";
                    suggest(slot, 7, slot);
                    if (tokens[first] == "in") suggest_unsigned();
                }
            }
            return argument;
        }
        if (cursor == tokens.size() || tokens[cursor] != "{") return outside;
        const auto brace = cursor;
        for (; cursor < tokens.size(); ++cursor) {
            if (tokens[cursor] == "{") ++depth;
            if (tokens[cursor] == "}" && !--depth) return outside;
        }
        if (depth != 1) return body;
        const auto last = tokens.size() - 1;
        if (tokens.back() == "(" || tokens.back() == ",") {
            const bool second = tokens.back() == ",";
            if (last < brace + (second ? 4 : 2)) return body;
            const auto name = last - (second ? 3 : 1);
            if (tokens[name + 1] != "(") return body;
            const auto command = std::ranges::find(commands, tokens[name], &instruction_command::name);
            if (command == std::end(commands)) return body;
            if (command->stack) {
                suggest_unsigned();
            } else if (command->name == "read" || command->name == "invalidate") {
                for (const auto& entry : lineage(target)) {
                    for (const auto& reg : entry.syntax->registers) suggest(reg.id.text, 21, reg.span.text(*files[entry.file_index].text));
                }
            } else {
                const bool memory = command->name == "memory_read" || command->name == "memory_write";
                if (memory && second) {
                    suggest("scalable", 3, "scalable(bytes)");
                    return argument;
                }
                const auto other = second ? tokens[last - 1] : std::string_view{};
                const auto peer = std::ranges::find(parameters, other, &parameter::name);
                for (const auto& param : parameters) {
                    if (param.name == other || !machine::lookup_register_array(context, target, param.type)) continue;
                    if (memory && param.direction != "in" && param.direction != "inout") continue;
                    if (command->name == "consecutive" && peer != parameters.end() && peer->type != param.type) continue;
                    suggest(param.name, 6, param.type);
                }
            }
            return argument;
        }
        const auto trailing = source.substr(tokens.back().data() + tokens.back().size() - source.data());
        if (tokens.back() != "{" && tokens.back() != ";" && trailing.find_first_of("\r\n") == source.npos) return body;
        const bool stack = uses_operand_stack(lineage(target));
        for (const auto& command : commands) {
            if (command.stack != stack) continue;
            result.push_back(json::object{
                { "label", command.name }, { "kind", 3 }, { "labelDetails", json::object{ { "detail", command.parameters } } },
                { "detail", std::string(command.name) + std::string(command.parameters) }, { "documentation", instructions.localized(command.description) }
            });
        }
        return body;
    }

    std::string_view analysis::address_space_description(std::string_view name) {
        if (name == "program") return "The unsigned word type used to emit instructions.";
        if (name == "data") return "The unsigned integer type of one addressable data unit.";
        return "The unsigned integer type of one stack slot. When omitted, a slot has the same width as one data unit.";
    }

    std::string_view analysis::machine_signature(std::string_view declaration) {
        const auto header = declaration.substr(0, declaration.find('{'));
        return header.substr(0, header.find_last_not_of(" \t\r\n") + 1);
    }

    std::span<const analysis::machine_name> analysis::occurrence::machine_targets() const {
        if (const auto* one = std::get_if<machine_name>(&target)) return { one, 1 };
        if (const auto* call = std::get_if<instruction_site>(&target)) return { &call->callee, 1 };
        if (const auto* many = std::get_if<machine_overloads>(&target)) return *many;
        return {};
    }

    bool analysis::occurrence::refers_to(const occurrence& other) const {
        // A call selected by component width is a reference to each viable overload.
        const auto candidates = machine_targets();
        if (candidates.empty()) return target == other.target;
        const auto matches = other.machine_targets();
        return std::ranges::any_of(candidates, [&](const auto& candidate) { return std::ranges::contains(matches, candidate); });
    }

    std::vector<analysis::architecture_entry> analysis::lineage(std::string_view architecture) const {
        std::vector<architecture_entry> result;
        std::set<std::string_view> seen;
        while (seen.insert(architecture).second) {
            const auto count = result.size();
            for (std::size_t i = 0; i < files.size(); ++i) {
                const auto& declarations = context.files[i].syntax.machines.architectures;
                const auto found = std::ranges::find_if(declarations, [&](const auto& arch) { return arch.id.text == architecture; });
                if (found == declarations.end()) continue;
                result.push_back({ i, &*found });
                if (!found->base) return result;
                architecture = found->base->text;
                break;
            }
            if (result.size() == count) break;
        }
        return result;
    }

    std::span<const machine::architecture> analysis::architectures(std::size_t index) const {
        return context.files[index].syntax.machines.architectures;
    }

    const machine::register_file* analysis::register_layout(std::span<const architecture_entry> bases) const {
        // A partially written override can leave only its base bound.
        for (const auto& entry : bases) {
            const auto target = context.machines.find(entry.syntax->id.text);
            if (target == context.machines.end()) continue;
            if (const auto* registers = std::get_if<machine::register_file>(&target->second.storage)) return registers;
        }
        return nullptr;
    }

    std::map<std::string_view, unsigned> analysis::register_banks(std::span<const architecture_entry> bases) const {
        const auto* layout = register_layout(bases);
        std::map<std::string_view, unsigned> arrays;
        for (const auto& entry : bases) {
            for (const auto& group : entry.syntax->groups) {
                const auto* value = context.files[entry.file_index].expression_for(group.initializer);
                const auto* array = value ? std::get_if<constant_array>(&value->constant) : nullptr;
                if (array && *array && (*array)->elements.size() < 2) continue;
                if (layout) {
                    const auto width = layout->widths.find(group.id.text);
                    if (width == layout->widths.end()) continue;
                    const auto bank = layout->banks.find(width->second);
                    if (bank == layout->banks.end() || bank->second.group == group.id.text) arrays.emplace(group.id.text, width->second);
                    continue;
                }
                // Before all required overrides exist, the layout can be missing
                // but the array may already be a compile-time value.
                if (!array || !*array) continue;
                const auto* first = std::get_if<register_literal>(&(*array)->elements.front());
                if (!first || first->index >= entry.syntax->registers.size()) continue;
                const auto& reg = entry.syntax->registers[first->index];
                const auto bits = reg.alias ? reg.alias->end - reg.alias->begin : reg.bits;
                if (bits && bits <= 64) arrays.emplace(group.id.text, bits);
            }
        }
        if (layout) return arrays;
        // Only one array per width supplies storage operations. A narrower
        // choice of registers for an instruction need not define another copy.
        for (const auto& entry : bases) {
            for (const auto& hook : entry.syntax->hooks) {
                if (hook.id.text != "copy" || hook.parameters.empty()) continue;
                const auto chosen = arrays.find(hook.parameters.front().type.text);
                if (chosen == arrays.end()) continue;
                std::erase_if(arrays, [&](const auto& item) { return item.second == chosen->second && item.first != chosen->first; });
            }
        }
        return arrays;
    }

    void analysis::suggest_records(json::array& result, std::string_view target) const {
        for (const auto& entry : lineage(target)) {
            for (const auto& record : entry.syntax->records) {
                if (record.id.text.empty()) continue;
                std::string arguments = "(";
                for (const auto& field : record.fields) {
                    if (&field != &record.fields.front()) arguments += ", ";
                    arguments += field.id.text + ": ";
                    arguments += field.type.span.text(*files[entry.file_index].text);
                }
                arguments += ")";
                result.push_back(json::object{
                    { "label", record.id.text }, { "kind", 22 }, { "labelDetails", json::object{ { "detail", arguments } } },
                    { "detail", "struct " + record.id.text + arguments }
                });
            }
        }
    }

    void analysis::suggest_hooks(json::array& result, std::span<const architecture_entry> bases, const function_declaration* caller) const {
        std::map<std::string_view, unsigned> arrays;
        if (!caller) arrays = register_banks(bases);
        std::set<std::string> supplied;
        for (const auto& entry : bases) {
            const std::string_view source = *files[entry.file_index].text;
            auto add = [&](const machine::hook& hook, bool specialized) {
                const auto key = machine::is_storage_hook(hook.id.text) ? machine::signature(hook) : hook.id.text;
                if (!supplied.insert(key).second) return;
                if (caller) {
                    if (!hook.code.function) return;
                    const auto& tree = context.files[entry.file_index].syntax.tree;
                    if (caller->selects_instructions() && std::get_if<function_declaration>(&tree[*hook.code.function].value) == caller) return;
                } else if (hook.is_final || entry.syntax == bases.front().syntax) return;
                const auto text = hook.span.text(source);
                std::string detail = specialized ? "fun " + hook.id.text + "(" : std::string(machine_signature(text));
                std::string parameters = "(";
                for (const auto& arg : hook.parameters) {
                    if (&arg != &hook.parameters.front()) {
                        parameters += ", ";
                        if (specialized) detail += ", ";
                    }
                    if (!specialized) {
                        parameters += arg.type.span.text(source);
                        continue;
                    }
                    const auto bits = machine::width(arg.type.text);
                    const auto type = bits ? context.declarations.spelling(integer_type(bits, true)) : arg.type.text;
                    parameters += type;
                    detail += arg.id.text + ": " + type;
                }
                parameters += ")";
                if (specialized) detail += ")";
                result.push_back(json::object{
                    { "label", hook.id.text }, { "kind", 2 }, { "labelDetails", json::object{ { "detail", parameters } } }, { "detail", detail }
                });
            };
            for (const auto& hook : entry.syntax->hooks) {
                const bool contract = !hook.code.function && machine::is_storage_hook(hook.id.text) && std::ranges::any_of(hook.parameters, [](const auto& param) { return param.type.text == "register[]"; });
                if (!contract || arrays.empty()) {
                    add(hook, false);
                    continue;
                }
                for (const auto& [name, bits] : arrays) {
                    auto specialized = hook;
                    for (auto& param : specialized.parameters) {
                        if (param.type.text == "register[]") param.type.text = name;
                        else if (param.type.text == "data_type") param.type.text = "uint" + std::to_string(bits);
                    }
                    add(specialized, true);
                }
            }
        }
    }

    void analysis::suggest_storage(json::array& result, std::span<const architecture_entry> bases, storage_context use) const {
        const auto* allocation = register_layout(bases);
        auto available = [&](std::string_view name) {
            if (!allocation || use != storage_context::register_request) return true;
            const auto choices = allocation->choices.find(name);
            return choices != allocation->choices.end() && !choices->second.empty();
        };
        for (const auto& entry : bases) {
            if (use != storage_context::parameter_type) {
                for (const auto& reg : entry.syntax->registers) {
                    if (use == storage_context::register_request && !reg.encoding) continue;
                    if (!available(reg.id.text)) continue;
                    const auto detail = reg.span.text(*files[entry.file_index].text);
                    result.push_back(json::object{ { "label", reg.id.text }, { "kind", 21 }, { "detail", detail } });
                }
            }
            for (const auto& array : entry.syntax->groups) {
                if (!available(array.id.text)) continue;
                json::object item{ { "label", array.id.text }, { "kind", 21 }, { "detail", "register[]" } };
                if (allocation) {
                    const auto bits = allocation->widths.find(array.id.text);
                    if (bits != allocation->widths.end()) item["labelDetails"] = json::object{ { "description", std::to_string(bits->second) + " bits" } };
                }
                result.push_back(std::move(item));
            }
        }
    }

    std::optional<analysis::machine_definition> analysis::resolve(const machine_name& name, bool follow_override) const {
        // An edit can move a definition without changing its caller.
        auto definition = [&](std::size_t i, const auto& decl) {
            const auto text = decl.span.text(*files[i].text);
            return machine_definition{ i, decl.id.span, machine_signature(text), decl.span };
        };
        const machine::hook* overriding = nullptr;
        for (const auto& [index, arch] : lineage(name.architecture)) {
            if (name.kind == machine_kind::architecture) return definition(index, *arch);
            if (name.kind == machine_kind::address_space) {
                for (const auto& space : arch->spaces) {
                    if (space.id.text != name.signature) continue;
                    const auto last = space.type.text.empty() ? space.id.span : space.type.span;
                    const source_span span{ space.id.span.offset, last.offset + last.length - space.id.span.offset };
                    return machine_definition{ index, space.id.span, span.text(*files[index].text), span };
                }
                continue;
            }
            if (name.kind == machine_kind::instruction) {
                for (std::size_t i = 0; i < files.size(); ++i) {
                    for (const auto& ins : context.files[i].syntax.machines.instructions) {
                        if (ins.target.text == arch->id.text && machine::signature(ins) == name.signature) return definition(i, ins);
                    }
                }
                continue;
            }
            for (const auto& hook : arch->hooks) {
                if (machine::signature(hook) == name.signature) {
                    if (!follow_override || !hook.overrides || overriding) return definition(index, hook);
                    overriding = &hook;
                    break;
                }
                if (!overriding || hook.code.function || hook.id.text != overriding->id.text) continue;
                // A register contract uses placeholders for the array and its scalar type.
                if (std::ranges::equal(hook.parameters, overriding->parameters, [](const auto& base, const auto& actual) {
                    return base.type.text == "register[]" || base.type.text == "data_type" || base.type.text == actual.type.text;
                })) return definition(index, hook);
            }
        }
        return {};
    }
} // namespace jvav
