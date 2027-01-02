#include <quick_fixes.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    void analysis::quick_fixes::release_options(const diagnostic_site& site, const binding_diagnostic::unreleased_access& problem) {
        if (automatic || !remaining_previews || problem.function.file_index != index || problem.resource.file_index != index ||
            problem.exit.index >= tree.root.index) return;
        const auto& context = project.context;
        const auto& fn = context.function_syntax(problem.function);
        const auto& symbol = std::get<function_symbol>(context[problem.function].value);
        if (!fn.body() || fn.is_lambda || fn.template_origin || !fn.patterns.empty() || fn.expression_body || fn.resumable()) return;
        const auto body = tree[*fn.body()].span;
        if (!body.text(text).starts_with('{') || !body.text(text).ends_with('}')) return;
        const auto& resource = context[problem.resource];
        const auto& name = resource.name;
        const auto type = project.binding_type(problem.resource);
        if (type == type_symbol::error || name.empty() || name == "_" || name.find_first_not_of(identifier_characters) != name.npos) return;
        // Returning ownership is meaningful only for a parameter the caller
        // still holds. Check every exit against the proposed postcondition.
        if (problem.normal && !fn.modifiers.dispatch() && symbol.overrides.empty() && std::ranges::contains(symbol.parameters, problem.resource)) {
            const auto clause = "ensures __exclusive(" + name + ")";
            const auto title = (chinese ? "修改契约，将独占访问权交给调用方 " : "Transfer exclusive access to the caller with ") + clause;
            const auto space = body.offset && !std::string_view(" \t\r\n").contains(text[body.offset - 1]) ? " " : "";
            checked_option(site, {{body.offset, 0}, space + clause + " ", title});
        }
        const bool at_end = problem.exit.index == symbol.declaration.index;
        auto position = end_of(body) - 1;
        if (!at_end) {
            auto statement = problem.exit;
            if (!std::holds_alternative<return_statement>(tree[statement].value)) {
                const auto parent = enclosing_statement(problem.exit);
                if (!parent) return;
                statement = *parent;
            }
            if (siblings(statement, false).empty()) return;
            if (problem.normal) {
                const auto* ret = std::get_if<return_statement>(&tree[statement].value);
                if (!ret || (ret->expression && !project.effect_free(index, *ret->expression))) return;
            } else {
                const auto* raised = std::get_if<throw_statement>(&tree[statement].value);
                if (!raised || raised->expression.index != problem.exit.index || !project.effect_free(index, raised->expression)) return;
            }
            position = tree[statement].span.offset;
        }
        const auto visible = project.bindings_at(index, position);
        const auto found = visible.names.find(name);
        if (found == visible.names.end() || found->second != problem.resource) return;
        // Match an explicit release contract. A suggestive name alone does
        // not say which resource a function releases.
        for (const auto& [path, id] : context.functions) {
            if (!remaining_previews) break;
            const auto* candidate = std::get_if<function_symbol>(&context[id].value);
            if (!candidate || candidate->parameters.size() != 1 || candidate->return_type != type_symbol::void_type ||
                (!problem.normal && !candidate->is_noexcept()) || id == problem.function || context.files[id.file_index].syntax.tree.nodes.empty()) continue;
            const auto& param = std::get<parameter_symbol>(context[candidate->parameters.front()].value);
            if (param.type != type || param.reference || param.requires_constant) continue;
            const auto& decl = context.function_syntax(id);
            if (decl.owner.length || !decl.patterns.empty() || decl.template_origin || decl.resumable() ||
                !std::ranges::any_of(decl.contracts.ownership, [](const auto& clause) {
                    return clause.parameter == 0 && clause.effect == ownership_effect::release;
                })) continue;
            bool ambiguous = false;
            const auto callee = context.lookup_call(unit.scope, short_name(path), ambiguous);
            if (ambiguous || callee == context.functions.end() || callee->second != id) continue;
            const auto call = std::string(short_name(path)) + "(" + name + ")";
            const auto title = (chinese ? "离开函数前释放独占访问权 " : "Release exclusive access before exiting with ") + call;
            const auto newline = text.contains("\r\n") ? "\r\n" : "\n";
            const auto insertion = at_end ? append_statement(body, call) : call + newline + indent_at(position);
            checked_option(site, {{position, 0}, insertion, title});
        }
    }

    void analysis::quick_fixes::resource_options(const diagnostic_site& site, const binding_diagnostic::unavailable_resource& problem) {
        if (automatic || !remaining_previews || problem.operation.index >= tree.root.index || problem.previous.index >= tree.root.index) return;
        const auto* call = std::get_if<call_expression>(&tree[problem.operation].value);
        if (!call || call->arguments.empty()) return;
        const auto& resource = tree[call->arguments.front()];
        if (!std::holds_alternative<name_expression>(resource.value) || resource.move_prefix || resource.ref_prefix || resource.unsafe_prefix) return;
        const auto current = enclosing_statement(problem.operation);
        if (!current) return;
        const auto& statement = tree[*current];
        const auto* expr = std::get_if<expression_statement>(&statement.value);
        const bool standalone = expr && expr->expression.index == problem.operation.index;
        const auto span = statement.span;
        if (!problem.guard.empty()) {
            const auto test = std::string(resource.span.text(text)) + "." + std::string(problem.guard) + "()";
            if (standalone && !span.text(text).contains('\n')) {
                const auto code = "if (" + test + ") { " + std::string(span.text(text)) + " }";
                checked_option(site, {span, code, chinese ? "仅在资源可用时执行" : "Run only when the resource is available"});
            }
            const auto owner = project.caller_at(index, site.span.offset);
            if (owner && problem.operation.index < current->index && (standalone || std::holds_alternative<variable_declaration>(statement.value)) &&
                std::get<function_symbol>(project.context[*owner].value).return_type == type_symbol::void_type) {
                const auto line = (text.contains("\r\n") ? "\r\n" : "\n") + indent_at(span.offset);
                checked_option(site, {{span.offset, 0}, "if (!" + test + ") { return }" + line, chinese ? "资源不可用时提前返回" : "Return early when the resource is unavailable"});
            }
        }
        if (!standalone) return;
        const auto previous = enclosing_statement(problem.previous);
        if (!previous) return;
        const auto* earlier = std::get_if<expression_statement>(&tree[*previous].value);
        const auto id = unit.symbol_for(problem.previous);
        const auto* callee = id ? std::get_if<function_symbol>(&project.context[*id].value) : nullptr;
        if (!earlier || earlier->expression.index != problem.previous.index || !callee ||
            callee->resource.action != resource_action::close_on_zero) return;
        const auto list = siblings(*current, false);
        const auto it = std::ranges::find(list, current->index, &node_id::index);
        if (it == list.begin() || it == list.end() || std::prev(it)->index != previous->index) return;
        const auto closing = tree[*previous].span;
        if (end_of(closing) >= span.offset) return;
        const auto gap = text.substr(end_of(closing), span.offset - end_of(closing));
        if (gap.find_first_not_of(" \t\r\n;") != text.npos) return;
        const auto code = std::string(span.text(text)) + std::string(gap) + std::string(closing.text(text));
        checked_option(site, {{closing.offset, end_of(span) - closing.offset}, code, chinese ? "将本次操作移到关闭之前" : "Move this operation before closing the resource"});
    }

    std::optional<source_span> analysis::quick_fixes::local_val(symbol_id id) const {
        if (id.file_index != index) return {};
        const auto* variable = std::get_if<variable_symbol>(&project.context[id].value);
        if (!variable || !variable->read_only || variable->declaration.index >= tree.root.index) return {};
        const auto& node = tree[variable->declaration];
        const auto* binding = std::get_if<variable_declaration>(&node.value);
        if (!binding || binding->explicit_alias || binding->argument_storage || binding->iteration_parameter ||
            binding->requires_constant || binding->binding_source || binding->match_subject || binding->keyword != token_kind::val_keyword ||
            !node.span.text(text).starts_with("val") || siblings(variable->declaration, false).empty()) return {};
        return source_span{node.span.offset, 3};
    }

    void analysis::quick_fixes::value_parameter(const diagnostic_site& site, source_span name) {
        const auto owner = project.caller_at(index, name.offset);
        if (!owner) return;
        const auto& fn = project.context.function_syntax(*owner);
        const auto& symbol = std::get<function_symbol>(project.context[*owner].value);
        if (fn.is_lambda || fn.template_origin || fn.is_instruction || fn.external() || !symbol.overrides.empty() ||
            fn.parameters.size() != symbol.parameters.size()) return;
        for (std::size_t i = 0; i < fn.parameters.size(); ++i) {
            const auto& param = fn.parameters[i];
            if (param.name.offset != name.offset || param.pack || param.inferred_type) continue;
            const auto type = std::get<parameter_symbol>(project.context[symbol.parameters[i]].value).type;
            if (type == type_symbol::error || is_fixed_array(type) || (fn.resumable() && (is_pointer(type) || is_struct_type(type)))) return;
            json::array edits;
            const auto owned = fn.resumable() && is_string_view(type);
            if (owned) {
                if (has_comment(param.type)) return;
                edits.push_back(edit({param.type, project.context.declarations.spelling(owning_string(type)), {}}));
            }
            std::optional<source_span> prefix;
            if (param.reference) {
                prefix = prefix_before(name, "ref");
                if (!prefix) return;
                if (param.borrow == borrow_kind::mut) {
                    const auto mut = prefix_before(*prefix, "mut");
                    if (!mut) return;
                    prefix = source_span{mut->offset, name.offset - mut->offset};
                }
            } else if (param.borrow != borrow_kind::none) {
                const auto modifier = param.borrow == borrow_kind::mut ? "mut" : "view";
                prefix = prefix_before(name, modifier);
                if (!prefix) prefix = prefix_before(param.type, modifier);
                if (!prefix) return;
            } else if (param.move_parameter) prefix = prefix_before(name, "move");
            if (prefix) edits.push_back(edit({*prefix, {}, {}}));
            if (param.requires_constant && fn.resumable()) {
                const auto constant = prefix_before(prefix && prefix->offset < name.offset ? *prefix : name, "constexpr");
                if (!constant) return;
                edits.push_back(edit({*constant, {}, {}}));
            }
            if (edits.empty()) return;
            auto title = (chinese ? "将参数按值传递 " : "Pass parameter by value: ") + std::string(name.text(text));
            if (owned) title += " (" + project.context.declarations.spelling(owning_string(type)) + ")";
            action(site, title, workspace(std::move(edits)), false);
            return;
        }
    }

    void analysis::quick_fixes::borrow_argument(const diagnostic_site& site, const binding_diagnostic::borrow_argument& problem) {
        if (problem.expression.index >= tree.root.index || problem.type == type_symbol::error) return;
        const auto& node = tree[problem.expression];
        const auto& span = node.span;
        if (site.span.offset != span.offset || site.span.length != span.length) return;
        const bool simple = std::holds_alternative<name_expression>(node.value);
        if (node.move_prefix || node.unsafe_prefix || has_comment(span) || (!simple && !std::holds_alternative<literal_expression>(node.value))) return;
        if (node.ref_prefix && !prefix_before(span, "ref")) return;
        const std::string prefix = problem.reference && !node.ref_prefix ? "ref " : "";
        const auto visible = project.bindings_at(index, span.offset);
        unsigned count = 0;
        for (const auto& [name, id] : visible.names) {
            if (name.empty() || name == "_" || name == span.text(text) || name.find_first_not_of(identifier_characters) != text.npos ||
                project.context[id].scalar || project.binding_type(id) != problem.type) continue;
            const auto* local = std::get_if<variable_symbol>(&project.context[id].value);
            const auto* param = std::get_if<parameter_symbol>(&project.context[id].value);
            if (!local && !param) continue;
            if (problem.writable && ((local && (local->read_only || local->restricted_view || local->read_only_path)) ||
                (param && (param->borrow != borrow_kind::mut || param->view_type)))) continue;
            const auto title = (chinese ? "传入 " : "Pass ") + std::string(problem.reference ? "ref " : "") + name;
            offer(site, {span, prefix + name, title}, false);
            if (++count == 4) break;
        }
        const auto* value = unit.expression_for(problem.expression);
        if (!value || value->scalar || value->type != problem.type || value->operation) return;
        const auto original = std::string(span.text(text));
        if (problem.writable && simple) {
            if (const auto id = unit.binding_for(problem.expression)) {
                if (const auto keyword = local_val(*id)) {
                    json::array edits{edit({*keyword, "var", {}})};
                    if (!prefix.empty()) edits.push_back(edit({{span.offset, 0}, prefix, {}}));
                    const auto title = (chinese ? "将原变量改为可写并传入 " : "Make the original variable writable and pass ") +
                        std::string(problem.reference ? "ref " : "") + original;
                    action(site, title, workspace(std::move(edits)), false);
                }
            }
        }
        if (!project.context.declarations.can_copy(problem.type) || is_class_type(problem.type) ||
            is_fixed_array(problem.type) || project.context.declarations.contains_reference(problem.type)) return;
        const auto statement = enclosing_statement(problem.expression);
        if (!statement || !std::holds_alternative<expression_statement>(tree[*statement].value)) return;
        const auto call = std::get<expression_statement>(tree[*statement].value).expression;
        const auto* invocation = std::get_if<call_expression>(&tree[call].value);
        if (!invocation || invocation->method || invocation->invoke_value || invocation->defaults_used || !invocation->labels.empty()) return;
        const auto argument = std::ranges::find(invocation->arguments, problem.expression.index, &node_id::index);
        if (argument == invocation->arguments.end()) return;
        // Do not move the copy ahead of another argument's side effects.
        for (auto it = invocation->arguments.begin(); it != argument; ++it) {
            const auto& prior = tree[*it];
            if (prior.ref_prefix || prior.move_prefix || prior.unsafe_prefix || !std::holds_alternative<literal_expression>(prior.value)) return;
        }
        auto copy = simple && original.find_first_not_of(identifier_characters) == text.npos ? original + "Copy" : "argumentCopy";
        const auto base = copy;
        for (unsigned n = 2; text.contains(copy); ++n) copy = base + std::to_string(n);
        const auto at = tree[*statement].span.offset;
        const auto declaration = (problem.writable ? "var " : "val ") + copy + " = " + original +
            (text.contains("\r\n") ? "\r\n" : "\n") + indent_at(at);
        const auto title = (chinese ? "传入局部副本 " : "Pass a local copy: ") + copy +
            (problem.writable ? (chinese ? "（写入只影响副本）" : " (writes affect only the copy)") : "");
        action(site, title, workspace(json::array{edit({{at, 0}, declaration, {}}), edit({span, prefix + copy, {}})}), false);
    }

    void analysis::quick_fixes::local_reference(const diagnostic_site& site, node_id declaration) {
        if (declaration.index >= tree.root.index || siblings(declaration, false).empty()) return;
        const auto& node = tree[declaration];
        const auto* local = std::get_if<variable_declaration>(&node.value);
        if (!local || !local->explicit_alias || local->iteration_parameter || local->requires_constant || local->binding_source ||
            local->initializer.index >= tree.root.index) return;
        const auto& input = tree[local->initializer];
        const auto* value = unit.expression_for(local->initializer);
        if (!value || input.unsafe_prefix || value->type == type_symbol::error || input.span.offset != site.span.offset ||
            !std::holds_alternative<name_expression>(input.value)) return;
        const auto ref = prefix_before(local->name, "ref");
        if (!ref) return;
        const auto mut = prefix_before(*ref, "mut");
        const auto start = mut ? mut->offset : ref->offset;
        if (start != node.span.offset) return;
        const auto origin = unit.binding_for(local->initializer);
        const auto alias = unit.binding_for(declaration);
        if (!origin || !alias) return;
        const auto same_type = value->type == project.binding_type(*alias);
        const auto marker = input.move_prefix || input.ref_prefix ? prefix_before(input.span, input.move_prefix ? "move" : "ref") : std::nullopt;
        if ((input.move_prefix || input.ref_prefix) && !marker) return;
        if (!same_type && local->type && !has_comment(*local->type)) {
            const auto actual = visible_type(project.context.declarations.spelling(value->type));
            if (!actual.empty() && !actual.contains('$') && !actual.contains("<error>")) {
                const auto title = (chinese ? "将引用类型改为 " : "Change reference type to ") + actual;
                offer(site, {*local->type, actual, title}, false);
            }
        }
        if (mut && (same_type || project.context.declarations.derives(value->type, project.binding_type(*alias)))) {
            json::array edits{edit({*mut, {}, {}})};
            if (marker) edits.push_back(edit({*marker, {}, {}}));
            action(site, chinese ? "改为只读引用 ref" : "Bind a read-only ref", workspace(std::move(edits)), false);
        }
        if (!same_type) return;
        if (mut) {
            if (const auto keyword = local_val(*origin)) {
                json::array edits{edit({*keyword, "var", {}})};
                if (marker) edits.push_back(edit({*marker, {}, {}}));
                action(site, chinese ? "将被引用的变量改为 var" : "Make the referenced variable writable", workspace(std::move(edits)), false);
            }
        } else if (marker) offer(site, {*marker, {}, chinese ? "直接绑定引用，移除初始化前缀" : "Bind the reference directly without an initializer prefix"}, false);
        if (!input.move_prefix && !project.context.declarations.can_copy(value->type)) return;
        if (input.move_prefix && !project.context.declarations.can_move(value->type)) return;
        json::array edits{edit({{start, local->name.offset - start}, mut ? "var " : "val ", {}})};
        if (input.ref_prefix) edits.push_back(edit({*marker, {}, {}}));
        const auto title = (chinese ? "改为独立的局部绑定 " : "Use an independent local binding: ") +
            std::string(mut ? "var " : "val ") + std::string(local->name.text(text));
        action(site, title, workspace(std::move(edits)), false);
    }

    void analysis::quick_fixes::reference_result(const diagnostic_site& site, node_id expression) {
        const auto owner = project.caller_at(index, site.span.offset);
        if (!owner) return;
        const auto& fn = project.context.function_syntax(*owner);
        const auto& symbol = std::get<function_symbol>(project.context[*owner].value);
        const auto& node = tree[expression];
        if (!fn.body() || !fn.return_type || fn.result_reference == borrow_kind::none || fn.is_lambda || fn.template_origin ||
            fn.resumable() || node.move_prefix || node.unsafe_prefix || has_comment(node.span)) return;
        const auto& sources = fn.contracts.result_sources;
        const auto visible = project.bindings_at(index, node.span.offset);
        if (!sources.condition && symbol.overrides.empty() && std::holds_alternative<name_expression>(node.value)) {
            for (std::size_t i = 0; i < symbol.parameters.size(); ++i) {
                if (!sources.parameters.empty() && !std::ranges::contains(sources.parameters, i)) continue;
                const auto id = symbol.parameters[i];
                const auto& param = std::get<parameter_symbol>(project.context[id].value);
                if (!param.reference || param.type != symbol.return_type ||
                    (fn.result_reference == borrow_kind::mut && param.borrow != borrow_kind::mut)) continue;
                const auto& name = project.context[id].name;
                const auto it = visible.names.find(name);
                if (it == visible.names.end() || it->second != id || name == node.span.text(text) || name == "_") continue;
                const auto title = (chinese ? "返回参数引用 ref " : "Return parameter by reference: ref ") + name;
                offer(site, {node.span, (node.ref_prefix ? "" : "ref ") + name, title}, false);
            }
        }

        // A different result convention also changes every return in the body.
        // Keep the edit local to a single unambiguous return.
        if (fn.owner.length || !sources.parameters.empty() || !symbol.overrides.empty() || !fn.patterns.empty() ||
            fn.overloaded_operator != token_kind::bad_token || project.context.declarations.contains_reference(symbol.return_type)) return;
        const auto* value = unit.expression_for(expression);
        if (!value || value->type != symbol.return_type ||
            (!project.context.declarations.can_copy(value->type) && !project.context.declarations.can_move(value->type))) return;
        const auto body = tree[*fn.body()].span;
        bool direct = false;
        for (const auto& child : tree.nodes) {
            if (child.span.offset < body.offset || end_of(child.span) > end_of(body)) continue;
            if (const auto* jump = std::get_if<return_statement>(&child.value)) {
                if (!jump->expression || jump->expression->index != expression.index) return;
                direct = true;
            }
        }
        if (!direct) return;
        auto qualifier = prefix_before(*fn.return_type, "ref");
        if (!qualifier) return;
        if (fn.result_reference == borrow_kind::mut) {
            const auto mut = prefix_before(*qualifier, "mut");
            if (!mut) return;
            qualifier = source_span{mut->offset, fn.return_type->offset - mut->offset};
        }
        json::array edits{edit({*qualifier, {}, {}})};
        if (node.ref_prefix) {
            const auto ref = prefix_before(node.span, "ref");
            if (!ref) return;
            edits.push_back(edit({*ref, {}, {}}));
        }
        const auto title = (chinese ? "修改函数签名，按值返回 " : "Change function signature to return by value: ") + std::string(fn.return_type->text(text));
        action(site, title, workspace(std::move(edits)), false);
    }

    void analysis::quick_fixes::borrow_local(const diagnostic_site& site, node_id expression, std::optional<source_span> prefix) {
        const auto statement = enclosing_statement(expression);
        if (!statement) return;
        const auto& node = tree[*statement];
        const auto* decl = std::get_if<variable_declaration>(&node.value);
        if (!decl || decl->initializer.index != expression.index || decl->explicit_alias || decl->requires_constant ||
            decl->argument_storage || decl->iteration_parameter || decl->binding_source || decl->match_subject) return;
        const auto origin = unit.binding_for(expression);
        const auto local = unit.symbol_for(*statement);
        const auto* value = unit.expression_for(expression);
        if (!origin || !local || !value || value->operation || project.binding_type(*local) != value->type ||
            !std::holds_alternative<name_expression>(tree[expression].value)) return;
        const auto* target = std::get_if<variable_symbol>(&project.context[*local].value);
        if (!target) return;
        const auto word = node.span.text(text).substr(0, 3);
        if (word != "val" && word != "var") return;
        auto suggest = [&](std::string keyword) {
            json::array edits{edit({{node.span.offset, 3}, keyword, {}})};
            if (prefix) edits.push_back(edit({*prefix, {}, {}}));
            const auto title = (chinese ? "改用局部引用 " : "Refer to the original value with ") + keyword + " " + std::string(decl->name.text(text));
            action(site, title, workspace(std::move(edits)), false);
        };
        if (!target->reassigned) suggest("ref");
        const auto* variable = std::get_if<variable_symbol>(&project.context[*origin].value);
        const auto* parameter = std::get_if<parameter_symbol>(&project.context[*origin].value);
        if (word == "var" && ((variable && !variable->read_only && !variable->restricted_view) ||
            (parameter && parameter->borrow == borrow_kind::mut))) suggest("mut ref");
    }

    void analysis::quick_fixes::earlier_move(const diagnostic_site& site, node_id expression, symbol_id owner) {
        const auto current = enclosing_statement(expression);
        if (!current) return;
        const auto list = siblings(*current, false);
        const auto& types = project.context.declarations;
        std::optional<node_id> previous;
        for (const auto& [i, binding] : unit.bindings) {
            if (binding != owner || i >= tree.root.index) continue;
            const auto& candidate = tree.nodes[i];
            if (!candidate.move_prefix || candidate.span.offset >= site.span.offset || !std::holds_alternative<name_expression>(candidate.value)) continue;
            if (previous) return;
            previous = node_id{i};
        }
        if (!previous) return;
        const auto statement = enclosing_statement(*previous);
        if (!statement || !std::ranges::contains(list, statement->index, &node_id::index)) return;
        const auto& parent = tree[*statement];
        const auto* decl = std::get_if<variable_declaration>(&parent.value);
        if (!decl && !std::holds_alternative<expression_statement>(parent.value) && statement->index != current->index) return;
        const auto span = tree[*previous].span;
        const auto prefix = prefix_before(span, "move");
        const auto* value = unit.expression_for(*previous);
        if (!prefix || !value || value->type == type_symbol::error) return;
        const auto name = std::string(span.text(text));
        if (types.can_copy(value->type)) {
            const auto title = (chinese ? "移除之前的 move，保留 " : "Remove the earlier move and keep ") + name;
            offer(site, {*prefix, {}, title}, false);
        } else if (is_struct_type(value->type) && types.can_copy(value->type, true)) {
            const auto type = visible_type(types.spelling(value->type));
            if (!type.empty() && !type.contains('$') && !type.contains("<error>")) {
                const auto copy = type + "(" + name + ")";
                const auto title = (chinese ? "将之前的移动改为显式复制 " : "Replace the earlier move with an explicit copy: ") + copy;
                offer(site, {{prefix->offset, end_of(span) - prefix->offset}, copy, title}, false);
            }
        }
        if (!decl || decl->initializer.index != previous->index || statement->index == current->index) return;
        borrow_local(site, *previous, prefix);
        const auto holder = unit.symbol_for(*statement);
        if (!holder || project.binding_type(*holder) != value->type || tree[expression].simple_assignment_target ||
            !std::holds_alternative<name_expression>(tree[expression].value) || unit.binding_for(expression) != owner) return;
        const auto* variable = std::get_if<variable_symbol>(&project.context[*holder].value);
        if (!variable || variable->reassigned || variable->alias()) return;
        const auto visible = project.bindings_at(index, site.span.offset);
        const auto new_name = std::string(decl->name.text(text));
        const auto it = visible.names.find(new_name);
        if (it == visible.names.end() || it->second != *holder || new_name == "_") return;
        for (const auto& [i, binding] : unit.bindings)
            if (binding == *holder && i < tree.root.index && tree.nodes[i].move_prefix && tree.nodes[i].span.offset < site.span.offset) return;
        const auto title = (chinese ? "改用接收移动值的变量 " : "Use the new owner ") + new_name;
        offer(site, {site.span, new_name, title}, false);
    }

    void analysis::quick_fixes::transfer_fixes(const diagnostic_site& site, const binding_diagnostic::transfer_error& problem) {
        using enum binding_diagnostic::transfer_error::kind;
        const auto id = problem.expression;
        if (id.index >= tree.root.index) return;
        const auto& node = tree[id];
        if (node.span.offset != site.span.offset || node.span.length != site.span.length || node.unsafe_prefix) return;
        if (problem.reason == local_return || problem.reason == wrong_source) return reference_result(site, id);
        const auto binding = unit.binding_for(id);
        if (problem.reason == use_after_move) {
            if (const auto owner = unit.symbol_for(id)) earlier_move(site, id, *owner);
            return;
        }
        const auto& types = project.context.declarations;
        const auto* value = unit.expression_for(id);
        if (!value || value->type == type_symbol::error || value->scalar) return;
        if (problem.reason == expired_reference) {
            if (!binding || binding->file_index != index || !types.can_copy(value->type) || types.contains_reference(value->type)) return;
            const auto* variable = std::get_if<variable_symbol>(&project.context[*binding].value);
            if (!variable || !variable->alias() || variable->declaration.index >= tree.root.index) return;
            const auto& declaration = tree[variable->declaration];
            const auto* local = std::get_if<variable_declaration>(&declaration.value);
            if (!local || !local->explicit_alias || local->iteration_parameter) return;
            const auto keyword = declaration.span.text(text);
            if (keyword.starts_with("ref "))
                offer(site, {{declaration.span.offset, 3}, "val", chinese ? "用 val 在绑定时复制值" : "Keep a copy with val at the original binding"}, false);
            if (keyword.starts_with("mut ref "))
                offer(site, {{declaration.span.offset, 7}, "var", chinese ? "用 var 保存独立副本，写入不再影响原值" : "Copy into var (writes no longer affect the original)"}, false);
            return;
        }
        const auto span = node.span;
        const auto name = std::string(span.text(text));
        const bool simple = std::holds_alternative<name_expression>(node.value);
        const bool misplaced = problem.reason == misplaced_ref;
        std::optional<source_span> prefix;
        if (node.move_prefix || node.ref_prefix) {
            if (node.move_prefix && node.ref_prefix) return;
            prefix = prefix_before(span, node.ref_prefix ? "ref" : "move");
            if (!prefix) return;
        }
        if (problem.reason == invalid_move || problem.reason == cannot_move || misplaced) {
            if (!prefix || misplaced != node.ref_prefix) return;
            if (misplaced || problem.reason == invalid_move || types.can_copy(value->type))
                offer(site, {*prefix, {}, misplaced ? (chinese ? "移除 ref 前缀" : "Remove ref prefix") :
                    (chinese ? "移除 move 前缀" : "Remove move prefix")}, false);
        }
        if (problem.reason != slice) borrow_local(site, id, prefix);
        if (problem.reason == cannot_copy && problem.movable && binding && !prefix && simple) {
            // No last-use claim when another expression still names this storage.
            bool reused = false;
            visit_uses([&](std::size_t i, symbol_id symbol) {
                if (symbol == *binding && i < tree.root.index && tree.nodes[i].span.offset > span.offset) reused = true;
            });
            // In a loop, the same source occurrence may be the next read.
            // A binding declared inside the loop is recreated on each pass.
            const auto declared = project.context[*binding].name_span.offset;
            const bool repeated = std::ranges::any_of(tree.nodes, [&](const auto& parent) {
                if (parent.span.offset <= declared || parent.span.offset > span.offset || end_of(parent.span) < end_of(span)) return false;
                return std::holds_alternative<while_statement>(parent.value) || std::holds_alternative<do_while_statement>(parent.value) ||
                    std::holds_alternative<for_statement>(parent.value);
            });
            if (!reused && !repeated) {
                const auto title = (chinese ? "转移所有权 move " : "Transfer ownership with move ") + name;
                offer(site, {{span.offset, 0}, "move ", title}, false);
            }
        }
        const auto target = problem.reason == slice ? problem.base : value->type;
        if (!is_struct_type(target) || !types.can_copy(target, true) || has_comment(span) ||
            (problem.reason != slice && (!simple || types.can_copy(target)))) return;
        const auto type = visible_type(types.spelling(target));
        if (type.empty() || type.contains('$')) return;
        const auto start = prefix ? prefix->offset : span.offset;
        const auto copy = type + "(" + name + ")";
        const auto title = (problem.reason == slice ? (chinese ? "显式复制基类部分 " : "Explicitly copy the base subobject with ") :
            (chinese ? "显式复制 " : "Copy explicitly with ")) + copy;
        offer(site, {{start, end_of(span) - start}, copy, title}, false);
    }
} // namespace jvav
