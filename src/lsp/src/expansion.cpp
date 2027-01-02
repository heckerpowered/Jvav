#include <analysis.h>

#include <algorithm>
#include <functional>
#include <stdexcept>

namespace jvav {
    using namespace mamba;

    std::optional<template_source> analysis::primary_of(const name_target& target) const {
        const auto origin = template_origin(target);
        if (!origin) return {};
        const auto& defs = context.files[origin->file_index].template_definitions;
        const auto found = defs.find(origin->node_index);
        if (found == defs.end()) return {};
        return found->second.primary;
    }

    std::string analysis::instance_title(const name_target& target) const {
        if (const auto* id = std::get_if<symbol_id>(&target)) {
            const auto& unit = context.files[id->file_index];
            const auto arguments = call_template_arguments(*id);
            const auto name = context[*id].name_span.text(*files[id->file_index].text);
            std::string title;
            if (context.function_syntax(*id).has_receiver() && unit.function_arguments.at(id->index).size() > arguments.size()) {
                const auto& method = std::get<function_symbol>(context[*id].value);
                title = context.declarations.spelling(std::get<parameter_symbol>(context[method.parameters.front()].value).type) + ".";
            }
            return title + (arguments.empty() ? std::string(name) : instance_name(name, arguments));
        }
        const auto type = std::get<type_symbol>(target);
        const auto& record = context.declarations.native_definition(type);
        const auto& syntax = std::get<native_type_declaration>(definition({ record.file_index, record.node_index }).value);
        return instance_name(syntax.name.text(*files[record.file_index].text), context.files[record.file_index].record_arguments.at(type));
    }

    std::vector<analysis::name_target> analysis::instances(const occurrence& name) const {
        const auto origin = template_origin(name.target);
        const auto primary = primary_of(name.target);
        if (!origin || !primary) return {};
        if (!name.selections.empty()) return name.selections;
        if (!name.declaration) {
            if (std::holds_alternative<type_symbol>(name.target)) return { name.target };
            if (const auto* id = std::get_if<symbol_id>(&name.target); id && context.files[id->file_index].function_arguments.contains(id->index))
                return { name.target };
            return {};
        }
        std::vector<name_target> result;
        auto include = [&](name_target target) {
            if (primary_of(target) == primary && (origin == primary || template_origin(target) == origin))
                result.push_back(std::move(target));
        };
        for (std::size_t i = 0; i < context.files.size(); ++i) {
            const auto& unit = context.files[i];
            for (const auto& [id, args] : unit.function_arguments) include(symbol_id{ i, id });
            for (const auto& [type, args] : unit.record_arguments) include(type);
        }
        std::ranges::sort(result, {}, [&](const auto& target) { return instance_title(target); });
        return result;
    }

    std::string analysis::evaluation_trace(std::size_t index, std::size_t node, std::string_view prefix) const {
        const auto& traces = context.files[index].evaluation_steps;
        const auto it = traces.find(node);
        if (it == traces.end()) return {};
        std::string result;
        for (const auto& step : it->second) {
            if (result.size() >= 8192) {
                result += prefix;
                result += "...\n";
                break;
            }
            result += prefix;
            if (const auto* id = std::get_if<symbol_id>(&step.operation)) {
                const auto& fn = std::get<function_symbol>(context[*id].value);
                result += context.files[id->file_index].function_arguments.contains(id->index) ? instance_title(*id) : context[*id].name;
                result += " => " + constant_text(fn.return_type, step.result) + "\n";
            } else {
                const auto& fold = std::get<fold_step>(step.operation);
                const auto& unit = context.files[fold.file_index];
                const auto& op = std::get<binary_expression>(unit.syntax.tree[fold.expression].value);
                result += constant_text(unit.expression_for(op.left)->converted_type(), fold.left) + " ";
                result += op.operator_span.text(*files[fold.file_index].text);
                result += " " + constant_text(unit.expression_for(op.right)->converted_type(), fold.right);
                result += " => " + constant_text(unit.expression_for(fold.expression)->type, step.result) + "\n";
            }
        }
        return result;
    }

    json::value analysis::template_request(std::size_t index, std::size_t byte, const json::value& params) const {
        const auto* hit = files[index].name_at(byte);
        if (!hit) return nullptr;
        const auto primary = primary_of(hit->target);
        if (!primary) return nullptr;
        const auto choices = instances(*hit);
        if (const auto* selected = params.as_object().if_contains("instance")) {
            const auto ordinal = selected->to_number<std::size_t>();
            if (ordinal >= choices.size() || instance_title(choices[ordinal]) != std::string_view(params.at("label").as_string())) return nullptr;
            auto result = expanded_source(choices[ordinal]);
            const auto& unit = context.files[index];
            for (const auto& [j, steps] : unit.evaluation_steps) {
                if (j >= unit.syntax.tree.root.index) continue;
                const auto* call = std::get_if<call_expression>(&unit.syntax.tree.nodes[j].value);
                if (call && call->name.offset + call->name.length == hit->span.offset + hit->span.length) {
                    result += "\n// " + std::string(instructions.localized("Compile-time evaluation (return order)")) + "\n" + evaluation_trace(index, j, "// ");
                    break;
                }
            }
            return json::value(result);
        }
        json::array items;
        std::map<type_symbol, json::object> record_uses;
        if (!choices.empty() && std::holds_alternative<type_symbol>(choices.front())) {
            for (std::size_t i = 0; i < files.size(); ++i) {
                for (const auto& name : files[i].names) {
                    if (name.declaration) continue;
                    const auto* type = std::get_if<type_symbol>(&name.target);
                    if (type && !record_uses.contains(*type) && primary_of(*type) == primary)
                        record_uses.emplace(*type, location(i, name.span));
                }
            }
        }
        for (const auto& target : choices) {
            auto where = selected_location(target);
            if (const auto* id = std::get_if<symbol_id>(&target)) {
                const auto& sites = context.files[id->file_index].instantiation_sites;
                if (const auto it = sites.find(id->index); it != sites.end())
                    where = location(it->second.file_index, it->second.call);
            } else if (const auto* type = std::get_if<type_symbol>(&target); type && record_uses.contains(*type)) {
                where = record_uses.at(*type);
            }
            items.push_back(json::object{ { "label", instance_title(target) }, { "location", std::move(where) },
                { "description", template_header(*template_origin(target)) } });
        }
        json::array declarations;
        for (std::size_t i = 0; i < files.size(); ++i) {
            for (const auto& name : files[i].names) {
                if (!name.declaration || primary_of(name.target) != primary) continue;
                const auto source = *template_origin(name.target);
                declarations.push_back(json::object{ { "label", template_header(source) }, { "location", location(i, name.span) },
                    { "description", instructions.localized(source == *primary ? "Primary template" : "Specialization") } });
            }
        }
        return json::object{ { "instances", std::move(items) }, { "declarations", std::move(declarations) } };
    }

    std::optional<analysis::expression_hint> analysis::hint_at(std::size_t index, const hint_site& site) const {
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        const auto& node = tree[site.expression];
        if (site.kind == hint_kind::arguments) {
            const auto& call = std::get<call_expression>(node.value);
            const auto id = unit.symbol_for(site.expression);
            if (!id) return {};
            const auto args = call_template_arguments(*id);
            const auto supplied = call.template_arguments.size();
            if (supplied >= args.size()) return {};
            const auto anchor = supplied ? tree[call.template_arguments.back()].span : call.name;
            return expression_hint{ site.kind, anchor.offset + anchor.length,
                instance_name("", args.subspan(supplied)), {}, supplied != 0 };
        }

        const auto* value = unit.expression_for(site.expression);
        if (!value || std::holds_alternative<std::monostate>(value->constant)) return {};
        const auto offset = node.span.offset + node.span.length;
        if (site.kind == hint_kind::constraint) {
            const auto* result = std::get_if<bool>(&value->constant);
            if (!result) return {};
            return expression_hint{ site.kind, offset, *result ? "true" : "false" };
        }
        const auto text = std::holds_alternative<call_expression>(node.value)
            ? constant_text(value->type, value->constant)
            : constant_text(value->converted_type(), value->converted_constant());
        return expression_hint{ site.kind, offset, text, evaluation_trace(index, site.expression.index, "") };
    }

    json::array analysis::inlay_hints(std::size_t index, const json::value& requested) const {
        const auto first = byte_offset(index, requested.at("start"));
        const auto last = byte_offset(index, requested.at("end"));
        const auto& tree = context.files[index].syntax.tree;
        json::array hints;
        for (const auto& site : files[index].hint_sites) {
            const auto span = tree[site.expression].span;
            if (span.offset > last || span.offset + span.length < first) continue;
            const auto info = hint_at(index, site);
            if (!info || info->offset < first || info->offset > last) continue;
            const bool value = info->kind != hint_kind::arguments;
            auto label = value ? "= " + info->text : info->text;
            if (info->partial_arguments) label = ", " + label.substr(1, label.size() - 2);
            json::object hint{ { "position", range(index, { info->offset, 0 }).at("start") }, { "paddingLeft", value } };
            auto tooltip = label;
            if (!info->trace.empty()) {
                tooltip += "\n\n";
                tooltip += instructions.localized("Compile-time evaluation (return order)");
                tooltip += "\n" + info->trace;
            }
            hint["tooltip"] = std::move(tooltip);
            if (label.size() > 100) {
                auto end = std::size_t{ 96 };
                while (end && (static_cast<unsigned char>(label[end]) & 0xc0) == 0x80) --end;
                label.resize(end);
                label += "...";
            }
            hint["label"] = std::move(label);
            if (!value) hint["kind"] = 1;
            hints.push_back(std::move(hint));
        }
        std::ranges::stable_sort(hints, {}, [](const auto& item) {
            const auto& p = item.at("position");
            return std::pair{ p.at("line").template to_number<std::size_t>(), p.at("character").template to_number<std::size_t>() };
        });
        return hints;
    }

    std::string analysis::expanded_source(const name_target& target, bool for_edit) const {
        const auto source = *template_origin(target);
        const auto& unit = context.files[source.file_index];
        const auto& tree = unit.syntax.tree;
        const auto& decls = context.declarations;
        const std::string_view text = *files[source.file_index].text;
        const auto title = instance_title(target);
        std::string out = for_edit ? "" : "// " + title + "\n";
        if (const auto* type = std::get_if<type_symbol>(&target)) {
            const auto& record = decls.native_definition(*type);
            if (for_edit && (record.hierarchy() || record.has_destructor || record.is_interface || !record.variants.empty() || !record.enum_owner.empty())) return {};
            if (record.final_ && record.variants.empty() && record.enum_owner.empty()) out += "final ";
            if (record.abstract && !record.is_interface) out += "abstract ";
            out += record.is_interface ? "interface " : !record.variants.empty() ? "enum " : is_class_type(*type) ? "class " : "struct ";
            if (!record.enum_owner.empty()) out += record.enum_owner + ".";
            out += title;
            if (record.base != type_symbol::error) out += " : " + decls.spelling(record.base);
            out += " {\n";
            for (std::size_t i = 0; i < record.fields.size(); ++i) {
                out += "    ";
                if (i < record.variants.size()) {
                    const auto& variant = record.variants[i];
                    out += variant.name;
                    if (variant.arity) {
                        const auto& payload = decls.native_definition(record.fields[i].second);
                        const auto& fields = payload.fields;
                        const auto& syntax = std::get<native_type_declaration>(definition({payload.file_index, payload.node_index}).value);
                        out += "(";
                        for (std::size_t j = 0; j < fields.size(); ++j) {
                            if (j) out += ", ";
                            if (syntax.fields->at(j).name.length) out += fields[j].first + ": ";
                            out += decls.spelling(fields[j].second);
                        }
                        out += ")";
                    }
                    out += i + 1 < record.fields.size() ? ",\n" : "\n";
                    continue;
                }
                if (i < record.visibility.size() && record.visibility[i] != member_visibility::public_) {
                    out += visibility_spelling(record.visibility[i]);
                    out += " ";
                }
                out += field_specifier(record.access[i]);
                out += " ";
                out += record.fields[i].first + ": " + decls.spelling(record.fields[i].second);
                out += i + 1 < record.fields.size() ? ",\n" : "\n";
            }
            return out + "}\n";
        }

        const auto id = std::get<symbol_id>(target);
        const auto& fn = std::get<function_symbol>(context[id].value);
        const auto& syntax = context.function_syntax(id);
        std::map<std::size_t, std::string> pack_names;
        std::set<std::string> reserved;
        for (const auto& item : unit.symbols) reserved.insert(item.name);
        for (const auto param : fn.parameters) {
            auto name = context[param].name;
            const auto dollar = name.find('$');
            if (dollar == name.npos) continue;
            name.erase(dollar, 1);
            while (reserved.contains(name)) name += "_";
            reserved.insert(name);
            pack_names.emplace(param.index, std::move(name));
        }
        auto local_name = [&](symbol_id symbol) {
            if (symbol.file_index == id.file_index && pack_names.contains(symbol.index)) return pack_names.at(symbol.index);
            return context[symbol].name;
        };
        const auto start = definition(source).span.offset;
        out += text.substr(start, (syntax.extension ? syntax.owner.offset : syntax.name.offset) - start);
        if (syntax.extension) {
            const auto& receiver = context[fn.parameters.front()];
            out += receiver.scalar ? decls.scalars[*receiver.scalar].name :
                decls.spelling(std::get<parameter_symbol>(receiver.value).type);
            out += ".";
        }
        out += title + "(";
        const std::size_t first = syntax.has_receiver();
        for (auto i = first; i < fn.parameters.size(); ++i) {
            const auto param = fn.parameters[i];
            if (i != first) out += ", ";
            const auto& info = std::get<parameter_symbol>(context[param].value);
            if (info.requires_constant) out += "constexpr ";
            if (info.reference) out += info.borrow == borrow_kind::mut ? "mut ref " : "ref ";
            out += local_name(param) + ": ";
            if (i < syntax.parameters.size() && syntax.parameters[i].value_parameter) out += "value ";
            if (!info.reference && info.borrow != borrow_kind::none) out += info.borrow == borrow_kind::mut ? "mut " : "view ";
            const auto scalar = context[param].scalar;
            out += scalar ? decls.scalars[*scalar].name : decls.spelling(info.type);
        }
        out += ")";
        if (syntax.return_type) {
            out += ": ";
            if (syntax.result_reference != borrow_kind::none) out += syntax.result_reference == borrow_kind::mut ? "mut ref " : "ref ";
            out += context[id].scalar ? decls.scalars[*context[id].scalar].name : decls.spelling(fn.return_type);
        }
        out += result_sources_clause(id);
        out += " ";
        if (!syntax.body()) return out;
        // Print the actual post-substitution tree. In particular, many pack
        // elements share a source range but have different symbols or values.
        unsigned indent = 0, depth = 0;
        auto line = [&] { out += '\n'; out.append(indent * 4, ' '); };
        std::function<void(node_id)> print;
        auto list = [&](std::span<const node_id> nodes) {
            for (std::size_t i = 0; i < nodes.size(); ++i) {
                if (i) out += ", ";
                print(nodes[i]);
            }
        };
        auto result_comment = [&](node_id expr) {
            if (for_edit) return;
            const auto& value = tree[expr].value;
            if (!std::holds_alternative<binary_expression>(value) && !std::holds_alternative<call_expression>(value)) return;
            const auto* bound = unit.expression_for(expr);
            if (bound && !std::holds_alternative<std::monostate>(bound->constant))
                out += " // => " + constant_text(bound->type, bound->constant);
        };
        auto render = [&](node_id node) {
            const auto& n = tree[node];
            const auto& v = n.value;
            const auto* bound = unit.expression_for(node);
            const auto symbol = unit.symbol_for(node);
            if (const auto* block = std::get_if<block_statement>(&v)) {
                // Reconstruct an iterable loop from its cursor and while body.
                if (block->statements.size() == 2 || block->statements.size() == 3) {
                    const auto* local = std::get_if<variable_declaration>(&tree[block->statements[block->statements.size() - 2]].value);
                    const auto* cursor = local && local->name.text(text) == "for" ? std::get_if<call_expression>(&tree[local->initializer].value) : nullptr;
                    if (cursor && (cursor->protocol_member == "async_iterator" || cursor->protocol_member == "iterator" ||
                                   cursor->protocol_member == "ref_iterator" || cursor->protocol_member == "move_iterator" ||
                                   cursor->protocol_member == "async_move_iterator")) {
                        const auto& loop = std::get<while_statement>(tree[block->statements.back()].value);
                        const auto& visit = std::get<block_statement>(tree[loop.body].value).statements;
                        const auto& item = std::get<variable_declaration>(tree[visit.front()].value);
                        const auto binding = item.name.text(text);
                        const auto* selection = std::get_if<match_statement>(&tree[visit.back()].value);
                        const bool matching = selection && selection->form == match_form::iteration;
                        out += cursor->protocol_member.starts_with("async_") ? "for await " : "for ";
                        out += matching ? "match " : "(";
                        if (item.explicit_alias) out += item.keyword == token_kind::var_keyword ? "mut ref " : "ref ";
                        else if (cursor->protocol_member.ends_with("move_iterator")) out += "move ";
                        out += binding;
                        out += " in ";
                        if (block->statements.size() == 3) {
                            out += "move ";
                            print(std::get<variable_declaration>(tree[block->statements.front()].value).initializer);
                        } else print(cursor->arguments.front());
                        out += ") ";
                        if (matching) print(selection->arms.front().body);
                        else if (binding.starts_with('(') || binding.starts_with('[')) print(std::get<block_statement>(tree[visit.back()].value).statements.back());
                        else print(visit.back());
                        return;
                    }
                }
                if (block->requires_constant) out += "constexpr ";
                out += "{";
                ++indent;
                if (const auto it = unit.selected_branches.find(node.index); !for_edit && it != unit.selected_branches.end()) {
                    line();
                    out += it->second ? "// if constexpr => true" : "// if constexpr => false";
                }
                for (auto child : block->statements) {
                    if (const auto* local = std::get_if<variable_declaration>(&tree[child].value)) {
                        const auto* field = std::get_if<unary_expression>(&tree[local->initializer].value);
                        if (field && (field->binding_arity || field->named_binding)) continue;
                    }
                    line();
                    print(child);
                }
                --indent;
                line();
                out += "}";
            } else if (const auto* local = std::get_if<variable_declaration>(&v)) {
                if (local->requires_constant) out += "constexpr ";
                if (local->binding_source) out += n.span.text(text).starts_with("var") ? "var " : "val ";
                else if (local->explicit_alias) out += local->keyword == token_kind::val_keyword ? "ref " : "mut ref ";
                else out += local->keyword == token_kind::val_keyword ? "val " : "var ";
                out += local->name.text(text);
                if (local->type && symbol) {
                    const auto& var = std::get<variable_symbol>(context[*symbol].value);
                    if (var.type) out += ": " + (context[*symbol].scalar ? decls.scalars[*context[*symbol].scalar].name : decls.spelling(*var.type));
                }
                out += " = ";
                print(local->initializer);
            } else if (const auto* control = std::get_if<control_expression>(&v)) {
                if (control->kind == control_kind::block) out += "do ";
                print(control->statement);
            } else if (const auto* jump = std::get_if<break_statement>(&v)) {
                out += "break";
                if (jump->expression) { out += " "; print(*jump->expression); }
            } else if (const auto* jump = std::get_if<return_statement>(&v)) {
                out += "return";
                if (jump->expression) {
                    out += " ";
                    print(*jump->expression);
                    result_comment(*jump->expression);
                }
            } else if (const auto* stmt = std::get_if<expression_statement>(&v)) {
                if (stmt->discarded) out += "discard ";
                if (stmt->requires_constant) out += "constexpr ";
                print(stmt->expression);
            } else if (const auto* selection = std::get_if<match_statement>(&v)) {
                if (selection->form == match_form::value && !selection->subject && selection->arms.empty() && selection->fallback) {
                    print(*selection->fallback);
                    return;
                }
                if (selection->form == match_form::value && !selection->subject && selection->arms.size() == 1 && selection->fallback &&
                    selection->arms.front().tests.size() == 1 && !selection->arms.front().guard && !n.span.text(text).starts_with("match")) {
                    const auto& arm = selection->arms.front();
                    out += "(";
                    print(arm.tests.front()); out += " ? "; print(arm.body); out += " : "; print(*selection->fallback);
                    out += ")";
                    return;
                }
                const auto returned = selection->form == match_form::result;
                if (returned) out += "return ";
                if (selection->subject && selection->arms.size() == 1) {
                    const auto& saved = tree[*selection->subject];
                    const auto header = saved.span.text(text);
                    const auto& arm = selection->arms.front();
                    if (header.starts_with("if") || header.starts_with("while")) {
                        // The parser lowers a binding condition to a single match arm.
                        // Preserve the pattern and hide its synthetic fallback.
                        const auto& subject = std::get<variable_declaration>(saved.value);
                        const auto offset = tree[subject.initializer].span.offset;
                        out += text.substr(saved.span.offset, offset - saved.span.offset);
                        print(subject.initializer);
                        out += ") ";
                        auto branch = [&](node_id id) {
                            if (returned) id = *std::get<return_statement>(tree[id].value).expression;
                            print(id);
                        };
                        branch(arm.body);
                        if (header.starts_with("if") && selection->fallback && tree[*selection->fallback].span.length) {
                            out += " else ";
                            branch(*selection->fallback);
                        }
                        return;
                    }
                }
                // A constexpr expansion has one block per element. Render
                // the actual element instead of its synthetic header span.
                const bool iteration = selection->form == match_form::iteration;
                bool implicit_element = false;
                if (iteration) {
                    const auto& saved = std::get<variable_declaration>(tree[*selection->subject].value);
                    const auto id = unit.symbol_for(*selection->subject);
                    implicit_element = id && context[*id].name == "it";
                    if (implicit_element) {
                        out += "val it = ";
                        print(saved.initializer);
                        line();
                    }
                    const auto& arm = selection->arms.front();
                    if (arm.tests.empty() && !arm.pattern.length) {
                        print(arm.body);
                        return;
                    }
                }
                out += "match";
                if (implicit_element) out += " (it)";
                else if (selection->subject) {
                    const auto& subject = std::get<variable_declaration>(tree[*selection->subject].value);
                    out += " ("; print(subject.initializer); out += ")";
                }
                out += " {";
                auto arm_body = [&](node_id body) {
                    out += " -> ";
                    if (returned) {
                        if (const auto* jump = std::get_if<return_statement>(&tree[body].value); jump && jump->expression) body = *jump->expression;
                    }
                    print(body);
                };
                ++indent;
                for (const auto& arm : selection->arms) {
                    line();
                    for (const auto test : arm.tests) {
                        if (test.index != arm.tests.front().index) out += ", ";
                        if (!selection->subject) {
                            print(test);
                            continue;
                        }
                        const auto* comparison = std::get_if<binary_expression>(&tree[test].value);
                        if (!comparison) { out += tree[test].span.text(text); continue; }
                        const auto& op = *comparison;
                        if (op.match_label && tree[test].span.text(text).starts_with("val ")) out += tree[test].span.text(text);
                        else if (op.operation == token_kind::double_equals) print(op.right);
                        else {
                            print(std::get<binary_expression>(tree[op.left].value).right);
                            out += op.operator_span.text(text);
                            print(std::get<binary_expression>(tree[op.right].value).right);
                        }
                    }
                    if (arm.pattern.length && arm.tests.empty()) {
                        out += "val ";
                        out += arm.pattern.text(text);
                    }
                    if (arm.guard) { out += " if "; print(*arm.guard); }
                    arm_body(arm.body);
                }
                if (selection->fallback) {
                    line();
                    if (iteration) out += "else -> {}";
                    else { out += "else"; arm_body(*selection->fallback); }
                }
                --indent;
                line();
                out += "}";
            } else if (const auto* branch = std::get_if<if_statement>(&v)) {
                out += "if ("; print(branch->condition); out += ") "; print(branch->then_branch);
                if (branch->else_branch) { out += " else "; print(*branch->else_branch); }
            } else if (const auto* loop = std::get_if<while_statement>(&v)) {
                if (tree[loop->body].span.offset != n.span.offset) {
                    out += "while ("; print(loop->condition); out += ") ";
                }
                print(loop->body);
            } else if (const auto* loop = std::get_if<do_while_statement>(&v)) {
                out += "do "; print(loop->body); out += " while ("; print(loop->condition); out += ")";
            } else if (const auto* loop = std::get_if<for_statement>(&v)) {
                if (const auto* range = std::get_if<range_initializer>(&tree[loop->initializer].value)) {
                    const auto& visit = std::get<block_statement>(tree[loop->body].value).statements;
                    const auto& item = std::get<variable_declaration>(tree[visit.front()].value);
                    const auto* selection = std::get_if<match_statement>(&tree[visit.back()].value);
                    const bool matching = selection && selection->form == match_form::iteration;
                    out += matching ? "for match " : "for (";
                    out += item.name.text(text);
                    out += " in ";
                    print(std::get<variable_declaration>(tree[range->counter].value).initializer);
                    out += loop->last_iteration ? ".." : "..<";
                    print(std::get<variable_declaration>(tree[range->limit].value).initializer);
                    out += ") ";
                    print(matching ? selection->arms.front().body : visit.back());
                } else {
                    out += "for ("; print(loop->initializer); out += "; "; print(loop->condition); out += "; ";
                    if (loop->discard_update) out += "discard ";
                    print(loop->update); out += ") "; print(loop->body);
                }
            } else if (const auto* attempt = std::get_if<try_expression>(&v)) {
                auto body = [&](node_id expr) {
                    if (attempt->kind == try_kind::value) out += "{ ";
                    print(expr);
                    if (attempt->kind == try_kind::value) out += " }";
                };
                out += "try";
                if (attempt->kind == try_kind::forced) out += "!";
                if (attempt->kind == try_kind::optional) out += "?";
                out += " ";
                body(attempt->body);
                for (const auto& handler : attempt->handlers) {
                    out += " catch ";
                    if (handler.pattern) {
                        out += "(";
                        if (handler.binding) {
                            const auto& var = std::get<variable_declaration>(tree[*handler.binding].value);
                            out += var.name.text(text);
                            if (var.type) {
                                out += ": ";
                                print(*handler.pattern);
                            }
                        } else {
                            print(*handler.pattern);
                            for (auto member : handler.alternatives) {
                                out += ", ";
                                print(member);
                            }
                        }
                        out += ") ";
                    }
                    if (handler.guard) {
                        out += "if (";
                        print(*handler.guard);
                        out += ") ";
                    }
                    body(handler.body);
                }
            } else if (const auto* array = std::get_if<array_expression>(&v)) {
                out += "{ "; list(array->elements); out += " }";
            } else if (const auto* raised = std::get_if<throw_statement>(&v)) {
                out += "throw "; print(raised->expression);
            } else if (const auto* query = std::get_if<unevaluated_expression>(&v)) {
                out += query->query == unevaluated_expression::nonthrowing ? "noexcept(" :
                    query->query == unevaluated_expression::prove ? "proveit(" : "sayswho(";
                if (query->property.length) out += "monotonic(";
                print(query->operand);
                if (query->property.length) out += ")";
                if (query->message) { out += ", "; print(*query->message); }
                out += ")";
            } else if (const auto* op = std::get_if<binary_expression>(&v)) {
                out += "("; print(op->left); out += " "; out += op->operator_text(text); out += " "; print(op->right); out += ")";
            } else if (const auto* assign = std::get_if<assignment_expression>(&v)) {
                if (assign->increment) {
                    if (!assign->postfix) out += assign->operator_span.text(text);
                    print(assign->target);
                    if (assign->postfix) out += assign->operator_span.text(text);
                } else {
                    print(assign->target); out += " "; out += assign->operator_span.text(text); out += " "; print(assign->value);
                }
            } else if (const auto* call = std::get_if<call_expression>(&v)) {
                if (call->is_range_argument()) {
                    print(call->arguments.front());
                    out += call->name.text(text);
                    print(call->arguments[1]);
                    return;
                }
                if (symbol && std::holds_alternative<function_symbol>(context[*symbol].value) &&
                    context.function_syntax(*symbol).overloaded_operator != token_kind::bad_token) {
                    // The name of an implicit conversion is the whole operand.
                    // Keep the written operator form, including [] and []=.
                    out += n.span.text(text);
                    return;
                }
                if (call->invoke_value && !call->arguments.empty()) {
                    print(call->arguments.front());
                    out += "("; list(std::span(call->arguments).subspan(1)); out += ")";
                    return;
                }
                if (text_instruction(call->instruction) && call->instruction != instruction_kind::text_construct && !call->arguments.empty()) {
                    print(call->arguments.front());
                    out += ".";
                    out += call->name.text(text);
                    out += "("; list(std::span(call->arguments).subspan(1)); out += ")";
                    return;
                }
                if (call->method) {
                    if (call->implicit_receiver) out += "this";
                    else print(call->arguments.front());
                    out += ".";
                }
                const auto path = call->name.text(text);
                const auto prefix = path.substr(0, path.size() - short_name(path).size());
                if (symbol && context.files[symbol->file_index].function_arguments.contains(symbol->index)) {
                    out += prefix;
                    const auto arguments = call_template_arguments(*symbol);
                    const auto name = context[*symbol].name_span.text(*files[symbol->file_index].text);
                    out += arguments.empty() ? std::string(name) : instance_name(name, arguments);
                } else if (unit.record_constructors.contains(node.index)) {
                    out += prefix;
                    out += instance_title(unit.record_constructors.at(node.index));
                } else {
                    out += call->name.text(text);
                    if (!call->template_arguments.empty()) { out += "<"; list(call->template_arguments); out += ">"; }
                }
                out += "("; list(std::span(call->arguments).subspan(call->method ? 1 : 0)); out += ")";
            } else if (const auto* group = std::get_if<parenthesized_expression>(&v)) {
                out += "("; print(group->expression); out += ")";
            } else if (const auto* item = std::get_if<subscript_expression>(&v)) {
                print(item->array); out += "["; print(item->index);
                for (auto index : item->additional) { out += ", "; print(index); }
                out += "]";
            } else if (const auto* op = std::get_if<unary_expression>(&v)) {
                if (op->operation == token_kind::dot) {
                    print(op->operand); out += "."; out += op->operator_span.text(text);
                } else if (op->interval) {
                    print(op->operand); out += "["; print(op->interval->begin); out += "..<"; print(op->interval->end); out += "]";
                } else if (op->operation == token_kind::open_parenthesis) {
                    out += "(";
                    print(op->operand);
                    switch (op->cast) {
                        case cast_kind::convert: out += " as "; break;
                        case cast_kind::checked: out += " as? "; break;
                        case cast_kind::test: out += " is "; break;
                        case cast_kind::negated_test: out += " !is "; break;
                    }
                    if (bound && op->cast == cast_kind::convert) out += decls.spelling(bound->type);
                    else if (bound && op->cast == cast_kind::checked && is_optional(bound->type)) out += decls.spelling(optional_base(bound->type));
                    else out += op->operator_span.text(text);
                    out += ")";
                } else if (op->operation == token_kind::unwrap || op->operation == token_kind::safe_unwrap || op->operation == token_kind::safe_chain) {
                    print(op->operand);
                    if (op->operation != token_kind::safe_chain) out += op->operation == token_kind::unwrap ? "!!" : "?";
                } else {
                    out += op->operator_span.text(text);
                    if (op->operation == token_kind::await_expression) out += " ";
                    print(op->operand);
                }
            } else if (std::holds_alternative<literal_expression>(v) &&
                       !n.span.text(text).ends_with("length") && !n.span.text(text).contains("...")) {
                out += n.span.text(text);
            } else if (unit.substituted_types.contains(node.index)) {
                out += decls.spelling(unit.substituted_types.at(node.index));
            } else if (symbol && std::holds_alternative<name_expression>(v)) {
                // Alias resolution can point at the hidden loop element.
                if (context[*symbol].name.starts_with('(') && n.span.text(text) == "it") out += "it";
                else if (context[*symbol].name.starts_with('(') && bound && !std::holds_alternative<std::monostate>(bound->constant))
                    out += constant_text(bound->type, bound->constant);
                else out += local_name(*symbol);
            } else if (!symbol && bound && !std::holds_alternative<std::monostate>(bound->constant) &&
                       (std::holds_alternative<name_expression>(v) || std::holds_alternative<qualified_name_expression>(v) ||
                        std::holds_alternative<layout_expression>(v) || std::holds_alternative<literal_expression>(v))) {
                out += constant_text(bound->type, bound->constant);
            } else out += n.span.text(text);
        };
        print = [&](node_id node) {
            if (++depth > 512 || out.size() > 2 * 1024 * 1024) throw std::length_error("Template preview exceeds display limit");
            const auto& n = tree[node];
            if (n.unsafe_prefix) out += "unsafe ";
            if (n.ref_prefix) out += "ref ";
            if (n.move_prefix) out += "move ";
            render(node);
            --depth;
        };
        const auto& body = tree[*syntax.body()];
        const auto* block = std::get_if<block_statement>(&body.value);
        if (block && body.span.text(text).starts_with("try")) {
            // Only the synthetic outer block starts at the same token as its try statement.
            if (block->statements.size() == 1 && tree[block->statements.front()].span.offset == body.span.offset) {
                print(block->statements.front());
                return out + "\n";
            }
            out += "try ";
        }
        if (block && block->statements.size() == 1 && body.span.text(text).starts_with('=')) {
            const auto* ret = std::get_if<return_statement>(&tree[block->statements.front()].value);
            if (ret && ret->expression) {
                out += "= ";
                print(*ret->expression);
                result_comment(*ret->expression);
                return out + "\n";
            }
        }
        print(*syntax.body());
        return out + "\n";
    }
} // namespace jvav
