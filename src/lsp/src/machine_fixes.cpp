#include <quick_fixes.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    bool analysis::quick_fixes::register_fixes(const diagnostic_site& site, const binding_diagnostic::register_request* request) {
        const auto owner = project.caller_at(index, site.span.offset);
        if (!owner) return false;
        const auto& target = project.context.function_syntax(*owner).machine_target;
        if (target.empty()) return false;
        const auto bases = project.lineage(target);
        if (request && !request->bank.empty()) {
            if (request->operand.index >= tree.root.index) return false;
            const auto& value = tree[request->operand];
            if ((!std::holds_alternative<name_expression>(value.value) && !std::holds_alternative<literal_expression>(value.value)) ||
                value.move_prefix || value.ref_prefix || value.unsafe_prefix || has_comment(site.span)) return false;
            const auto* layout = project.register_layout(bases);
            if (!layout) return false;
            const auto bank = layout->members.find(request->bank);
            if (bank == layout->members.end()) return false;
            const auto visible = project.bindings_at(index, site.span.offset);
            std::set<std::pair<bool, std::string_view>> names;
            for (const auto& name : bank->second) {
                const auto id = machine::lookup_register(project.context, target, name);
                const auto local = visible.names.find(name);
                if (!id || (local != visible.names.end() && local->second != *id) || name == site.span.text(text)) continue;
                names.emplace(!one_edit(site.span.text(text), name), name);
            }
            unsigned count = 0;
            for (const auto& [rank, name] : names) {
                const auto title = (chinese ? "使用寄存器组 " : "Use register from ") + request->bank + " → " + std::string(name);
                offer(site, {site.span, std::string(name), title}, false);
                if (++count == 6) break;
            }
            return !names.empty();
        }
        for (const auto& node : tree.nodes) {
            const auto* call = std::get_if<call_expression>(&node.value);
            if (!call || call->instruction != instruction_kind::use_register || call->arguments.size() != 2) continue;
            if (request && call->arguments.back().index != request->operand.index) continue;
            const auto& operand = tree[call->arguments.back()];
            if (operand.span.offset != site.span.offset || operand.span.length != site.span.length ||
                (!std::holds_alternative<name_expression>(operand.value) && !std::holds_alternative<literal_expression>(operand.value)) ||
                operand.move_prefix || operand.unsafe_prefix || operand.ref_prefix || has_comment(operand.span)) continue;

            // Use the same allocation and encoding filters as completion. Rank
            // close spellings before banks and individual physical registers.
            json::array available;
            project.suggest_storage(available, bases, storage_context::register_request);
            const auto word = operand.span.text(text);
            const auto visible = project.bindings_at(index, operand.span.offset);
            std::set<std::pair<int, std::string_view>> choices;
            for (const auto& item : available) {
                const std::string_view name = item.at("label").as_string();
                if (name == word || name.empty()) continue;
                const auto array = machine::lookup_register_array(project.context, target, name);
                const auto id = array ? array : machine::lookup_register(project.context, target, name);
                if (!id) continue;
                const auto found = visible.names.find(name);
                if (found != visible.names.end() && found->second != *id) continue;
                choices.emplace(one_edit(word, name) ? 0 : name.starts_with(word) ? 1 : array ? 2 : 3, name);
            }
            unsigned count = 0;
            for (const auto& [rank, name] : choices) {
                const auto title = (chinese ? "将寄存器约束改为 " : "Change register constraint to ") + std::string(name);
                offer(site, {operand.span, std::string(name), title}, false);
                if (++count == 6) break;
            }
            const auto start = end_of(tree[call->arguments.front()].span);
            if (start < call->name.offset && end_of(node.span) <= text.size() && end_of(node.span) > end_of(operand.span)) {
                const source_span suffix{start, end_of(node.span) - start};
                if (!has_comment(suffix) && path_name(suffix.text(text)).starts_with(".use_register("))
                    offer(site, {suffix, {}, chinese ? "移除 use_register 约束，让分配器选择寄存器" : "Remove use_register and let the allocator choose"}, false);
            }
            return true;
        }
        return false;
    }

    void analysis::quick_fixes::feature_argument(const diagnostic_site& site, const binding_diagnostic::feature_argument& problem) {
        if (!is_enum_type(problem.type) || problem.operand.index >= tree.root.index) return;
        const auto& node = tree[problem.operand];
        if (node.move_prefix || node.ref_prefix || node.unsafe_prefix || has_comment(node.span) ||
            (!std::holds_alternative<name_expression>(node.value) && !std::holds_alternative<literal_expression>(node.value) &&
             !std::holds_alternative<qualified_name_expression>(node.value))) return;
        const auto& features = project.context.declarations.definition(problem.type);
        const auto type = visible_type(features.name);
        auto word = short_name(node.span.text(text));
        if (word.size() >= 2 && word.front() == '"' && word.back() == '"') word = word.substr(1, word.size() - 2);
        std::set<std::pair<unsigned, std::string_view>> names;
        for (const auto& name : features.members)
            names.emplace(word == name ? 0 : one_edit(word, name) ? 1 : name.starts_with(word) ? 2 : 3, name);
        unsigned count = 0;
        for (const auto& [rank, member] : names) {
            const auto choice = type + "." + std::string(member);
            const auto title = (chinese ? "检查处理器特性 " : "Check CPU feature ") + choice;
            offer(site, {node.span, choice, title}, false);
            if (++count == 6) break;
        }
    }

    void analysis::quick_fixes::native_operands(const diagnostic_site& site, node_id instruction) {
        if (instruction.index >= tree.root.index) return;
        const auto* code = std::get_if<assembly_expression>(&tree[instruction].value);
        if (!code || !code->bound_operands || code->instructions.size() != 1) return;
        const auto& op = code->instructions.front();
        const auto count = register_operand_count(code->target, op.mnemonic);
        if (!count || end_of(op.span) > text.size()) return;
        // The parser normalizes the assembler spelling. Locate only the name
        // token, preserving register_of(...), whitespace and operand comments.
        std::vector<source_span> operands;
        std::optional<std::size_t> excess_separator;
        const auto spelling = op.span.text(text);
        if (!std::visit([&](const auto& tokens) {
            using enum token_kind;
            const auto& kinds = tokens.kinds;
            if (kinds.size() < 3 || kinds[1] != open_parenthesis || kinds.back() != close_parenthesis) return false;
            const auto token = [&](std::size_t i) { return source_span{op.span.offset + tokens.starts[i], tokens.lengths[i]}; };
            std::size_t i = 2;
            while (i < kinds.size() - 1) {
                const bool wrapper = token(i).text(text) == register_operand_name && kinds[i + 1] == open_parenthesis;
                if (wrapper) i += 2;
                if (i >= kinds.size() - 1 || (kinds[i] != identifier && kinds[i] != number)) return false;
                operands.push_back(token(i++));
                if (wrapper && (i >= kinds.size() - 1 || kinds[i++] != close_parenthesis)) return false;
                if (i < kinds.size() - 1) {
                    if (kinds[i] != comma) return false;
                    if (operands.size() == count) excess_separator = token(i).offset;
                    ++i;
                }
            }
            return operands.size() == op.operands.size();
        }, lex({0, spelling}))) return;

        const auto visible = project.bindings_at(index, op.span.offset, operand_scope::register_);
        auto binding = [&](std::size_t position) -> std::optional<symbol_id> {
            const auto found = unit.instruction_values.find({instruction.index, position});
            if (found == unit.instruction_values.end()) return {};
            return found->second;
        };
        auto accepts = [&](symbol_id id, std::size_t position, unsigned bits) {
            const auto& symbol = project.context[id];
            if (register_operand_width(symbol, op.mnemonic) != bits) return false;
            const auto* variable = std::get_if<variable_symbol>(&symbol.value);
            return position || (variable && !variable->read_only);
        };
        if (operands.size() > count) {
            const auto first = binding(0);
            if (!first) return;
            const auto width = register_operand_width(project.context[*first], op.mnemonic);
            if (!width) return;
            for (std::size_t i = 0; i < count; ++i) {
                const auto id = binding(i);
                if (!id || !accepts(*id, i, width)) return;
            }
            if (!excess_separator) return;
            const source_span tail{*excess_separator, end_of(op.span) - 1 - *excess_separator};
            if (!has_comment(tail)) offer(site, {tail, {}, chinese ? "移除多余的寄存器操作数" : "Remove extra register operands"}, false);
            return;
        }
        if (count > operands.size() + 1) return;
        for (std::size_t i = 0; i < count; ++i) {
            const bool missing = i == operands.size();
            if (!missing && operands.size() < count) continue;
            const auto target = missing ? source_span{end_of(op.span) - 1, 0} : operands[i];
            unsigned width = 0;
            bool valid = true;
            for (std::size_t j = 0; j < operands.size(); ++j) {
                if (i == j) continue;
                const auto id = binding(j);
                if (!id) {
                    valid = false;
                    break;
                }
                if (!width) width = register_operand_width(project.context[*id], op.mnemonic);
                if (!width || !accepts(*id, j, width)) {
                    valid = false;
                    break;
                }
            }
            if (!valid || !width) continue;
            const auto previous = binding(i);
            if (previous && accepts(*previous, i, width)) continue;
            const bool wrapped = !missing && op.operands[i].starts_with("register_of(");
            auto operand = [&](const std::string& name) {
                return wrapped ? name : "register_of(" + name + ")";
            };
            if (!i && previous && previous->file_index == index && register_operand_width(project.context[*previous], op.mnemonic) == width) {
                if (const auto keyword = local_val(*previous)) {
                    const auto title = (chinese ? "将指令输出声明改为 var " : "Make instruction output writable: var ") + project.context[*previous].name;
                    offer(site, {*keyword, "var", title}, false);
                }
            }
            if (previous && previous->file_index == index && register_operand_width(project.context[*previous], op.mnemonic) && operands.size() == count) {
                const auto statement = enclosing_statement(instruction);
                const auto& original = project.context[*previous].name;
                const auto name = original + (i ? "Input" : "Output");
                if (statement && tree[*statement].span.offset == op.span.offset && !text.contains(name) &&
                    !original.empty() && original.find_first_not_of(identifier_characters) == text.npos) {
                    const auto input = project.binding_type(*previous);
                    const auto type = input == type_symbol::real || input == type_symbol::single
                        ? (width == 32 ? type_symbol::single : type_symbol::real)
                        : integer_type(width, is_unsigned_integer(input));
                    auto declaration = (i ? "val " : "var ") + name + " = " + original;
                    if (register_operand_width(project.context[*previous], op.mnemonic) != width)
                        declaration += " as " + project.context.declarations.spelling(type);
                    const auto title = (chinese ? "为指令创建局部变量 " : "Create an instruction local: ") + declaration;
                    const auto gap = (text.contains("\r\n") ? "\r\n" : "\n") + indent_at(op.span.offset);
                    action(site, title, workspace(json::array{edit({{op.span.offset, 0}, declaration + gap, {}}), edit({target, operand(name), {}})}), false);
                }
            }
            unsigned offered = 0;
            for (const auto& [name, id] : visible.names) {
                if (!accepts(id, i, width) || name.empty() || name == "_" || name.find_first_not_of(identifier_characters) != text.npos) continue;
                const auto change = (missing ? ", " : "") + operand(name);
                const auto title = (chinese ? "将第 " : "Use ") + (chinese ? std::to_string(i + 1) + " 个寄存器操作数改为 " + name :
                    name + " for register operand " + std::to_string(i + 1));
                offer(site, {target, change, title}, false);
                if (++offered == 4) break;
            }
        }
    }

    void analysis::quick_fixes::write_modes(const diagnostic_site& site, const binding_diagnostic::register_write& problem) {
        using enum binding_diagnostic::register_write::kind;
        if (problem.mode.index >= tree.root.index) return;
        const auto expression = tree[problem.mode].span;
        const auto& arguments = unit.syntax.machines.write_arguments;
        const auto arg = std::ranges::find_if(arguments, [&](source_span range) {
            return range.offset <= expression.offset && end_of(expression) <= end_of(range);
        });
        if (arg == arguments.end() || !arg->offset || end_of(*arg) >= text.size() ||
            text[arg->offset - 1] != '(' || text[end_of(*arg)] != ')') return;
        const source_span clause{arg->offset - 1, arg->length + 2};
        if (!has_comment(clause)) {
            const auto next = end_of(clause);
            const bool separate = text.find_first_not_of(" \t\r\n", next) == next;
            offer(site, {clause, separate ? " " : "", chinese ? "移除显式写入模式" : "Remove explicit write mode"}, false);
        }
        if (problem.reason == invalid_operand) return;
        const auto& types = project.context.declarations.types;
        const auto found = types.find(machine::write_mode_type);
        if (found == types.end() || !is_enum_type(found->second)) return;
        if (problem.reason == input_register) {
            const auto* value = unit.expression_for(problem.mode);
            const auto end = text.substr(0, clause.offset).find_last_not_of(" \t");
            if (value && value->type == found->second && end != text.npos && end >= 1 && text.substr(end - 1, 2) == "in")
                offer(site, {{end - 1, 2}, "inout", chinese ? "将寄存器操作数从只读 in 改为读写 inout" : "Change register input from in to inout"}, false);
            return;
        }
        if (has_comment(expression)) return;
        const auto path = visible_type(machine::write_mode_type);
        for (const auto& member : project.context.declarations.definition(found->second).members) {
            if (member != "preserving" && (problem.reason != low_slice_mode ||
                (member != "zero_extending" && member != "sign_extending" && member != "undefined_upper"))) continue;
            const auto value = path + "." + member;
            if (value == expression.text(text)) continue;
            const auto title = (chinese ? "将写入模式改为 " : "Change write mode to ") + value;
            offer(site, {expression, value, title}, false);
        }
    }
} // namespace jvav
