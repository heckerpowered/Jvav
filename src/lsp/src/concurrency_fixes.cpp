#include <library_roles.h>
#include <quick_fixes.h>
#include <code_analysis/binding/atomics.h>

#include <algorithm>
#include <array>

namespace jvav {
    using namespace mamba;

    void analysis::quick_fixes::atomic_orders(const diagnostic_site& site, const binding_diagnostic::atomic_order& orders) {
        using enum fence_order;
        constexpr std::array alternatives{sequentially_consistent, acquire_release, acquire, release, relaxed};
        static_assert(std::size(library_roles::atomic_orders) == alternatives.size());
        const auto& types = project.context.declarations;
        const auto a = orders.success;
        const auto b = orders.failure;
        if (a.index >= tree.root.index || (b && b->index >= tree.root.index)) return;
        const auto* success = unit.expression_for(a);
        const auto* failure = b ? unit.expression_for(*b) : nullptr;
        if (!success || (b && !failure)) return;
        auto order_type = [&](const bound_expression* value) {
            return value && is_enum_type(value->type) && types.definition(value->type).members.size() == alternatives.size() ?
                value->type : type_symbol::error;
        };
        auto type = order_type(success);
        if (type == type_symbol::error) type = order_type(failure);
        const bool standard_type = type == type_symbol::error;
        const auto path = standard_type ? std::string(library_roles::atomic_order) : types.definition(type).name;
        if (path.empty() || path.contains('$')) return;
        const auto qualifier = visible_type(path);
        const auto member = [&](fence_order value) -> std::string {
            const auto i = static_cast<std::size_t>(value);
            if (standard_type) return library_roles::atomic_orders[i];
            return types.definition(type).members[i];
        };
        const auto current = [&](const bound_expression& value) -> std::optional<fence_order> {
            if (standard_type || value.type != type) return {};
            const auto* ordinal = std::get_if<std::int32_t>(&value.constant);
            if (!ordinal || *ordinal < 0 || std::size_t(*ordinal) >= alternatives.size()) return {};
            return static_cast<fence_order>(*ordinal);
        };
        const auto old_a = current(*success);
        const auto old_b = failure ? current(*failure) : std::optional{relaxed};
        auto editable = [&](node_id id) {
            const auto& node = tree[id];
            return node.span.length && end_of(node.span) <= text.size() && !node.move_prefix && !node.ref_prefix &&
                !node.unsafe_prefix && !has_comment(node.span) && (std::holds_alternative<literal_expression>(node.value) ||
                std::holds_alternative<name_expression>(node.value) || std::holds_alternative<qualified_name_expression>(node.value));
        };
        auto change = [&](node_id id, fence_order value) {
            const auto& node = tree[id];
            const auto* name = std::get_if<qualified_name_expression>(&node.value);
            if (name && !standard_type && unit.expression_for(id)->type == type && name->member.length) {
                const auto prefix = path_name(name->qualifier.text(text));
                if (prefix == path || prefix == qualifier) return edit({name->member, member(value), {}});
            }
            return edit({node.span, qualifier + "." + member(value), {}});
        };
        auto suggest = [&](std::optional<fence_order> next, std::optional<fence_order> failed) {
            if (next && (!editable(a) || next == old_a)) return;
            if (failed && (!b || !editable(*b) || failed == old_b)) return;
            // Keep dynamic success orders intact only with a universally
            // valid failure order. Never evaluate a dynamic expression twice.
            if (!next && (standard_type || success->type != type || (!old_a && failed != relaxed))) return;
            if (b && !failed && !old_b) return;
            if (!valid_atomic_order(orders.operation, next.value_or(old_a.value_or(relaxed)), failed.value_or(old_b.value_or(relaxed)))) return;
            json::array edits;
            std::string title;
            if (next) {
                edits.push_back(change(a, *next));
                title = b ? (chinese ? "将成功内存序改为 " : "Set success order to ") : (chinese ? "将内存序改为 " : "Set memory order to ");
                title += member(*next);
            }
            if (failed) {
                edits.push_back(change(*b, *failed));
                if (!title.empty()) title += chinese ? "，失败内存序改为 " : " and failure order to ";
                else title = chinese ? "将失败内存序改为 " : "Set failure order to ";
                title += member(*failed);
            }
            action(site, title, workspace(std::move(edits)), false);
        };
        if (b) for (auto value : alternatives) suggest({}, value);
        for (auto value : alternatives) suggest(value, {});
        if (b && old_a && old_b) {
            suggest(acquire_release, acquire);
            suggest(sequentially_consistent, sequentially_consistent);
        } else if (b && !old_a && !old_b) {
            suggest(sequentially_consistent, sequentially_consistent);
            suggest(acquire_release, acquire);
            suggest(release, relaxed);
            suggest(relaxed, relaxed);
        }
    }

    namespace {
        bool suspension(const syntax_node& node) {
            const auto* op = std::get_if<unary_expression>(&node.value);
            return op && (op->operation == token_kind::await_expression || op->operation == token_kind::yield_pause ||
                          op->operation == token_kind::yield_value);
        }
    }

    void analysis::quick_fixes::guard_scope(const diagnostic_site& site, const binding_diagnostic::suspended_lock& lock) {
        if (lock.guard.index >= tree.root.index || lock.block.index >= tree.root.index || lock.suspension.index >= tree.root.index) return;
        const auto* block = std::get_if<block_statement>(&tree[lock.block].value);
        const auto& guard = tree[lock.guard];
        const auto* decl = std::get_if<variable_declaration>(&guard.value);
        if (!block || !decl || decl->argument_storage || decl->iteration_parameter || decl->binding_source ||
            !tree[lock.block].span.text(text).starts_with('{') || end_of(guard.span) > text.size()) return;
        const auto& statements = block->statements;
        const auto first = std::ranges::find(statements, lock.guard.index, &node_id::index);
        if (first == statements.end()) return;
        // A block can have more than one suspension. End the guard before
        // the first one, even if a later suspension owns the diagnostic.
        auto point = lock.suspension;
        for (auto i = lock.guard.index + 1; i < point.index; ++i)
            if (suspension(tree.nodes[i])) point = node_id{i};
        const auto until = std::find_if(std::next(first), statements.end(), [&](node_id statement) {
            return statement.index >= point.index;
        });
        if (until == statements.end()) return;
        const auto& pause = tree[*until];
        const auto start = guard.span.offset;
        const auto stop = pause.span.offset;
        if (stop <= end_of(guard.span) || end_of(pause.span) > text.size()) return;
        const auto name = std::string(decl->name.text(text));
        const auto id = unit.binding_for(lock.guard);
        if (!id) return;
        std::set<std::size_t> locals;
        for (auto it = first; it != until; ++it) {
            if (tree[*it].span.offset < start || end_of(tree[*it].span) > stop) return;
            if (!std::holds_alternative<variable_declaration>(tree[*it].value)) continue;
            const auto local = unit.binding_for(*it);
            if (!local || local->file_index != index) return;
            locals.insert(local->index);
        }
        bool escapes = false, used = false;
        visit_uses([&](std::size_t i, symbol_id symbol) {
            if (i >= tree.root.index || symbol.file_index != index || !locals.contains(symbol.index)) return;
            const auto at = tree.nodes[i].span.offset;
            if (at >= stop) escapes = true;
            if (symbol == *id && at >= stop && at < end_of(pause.span)) used = true;
        });
        const std::string newline = text.contains("\r\n") ? "\r\n" : "\n";
        const auto indent = indent_at(start);
        const auto extra = indent.contains('\t') ? "\t" : "    ";
        const bool multiline = text.substr(start, stop - start).contains('\n');
        if (!escapes) {
            json::array edits{edit({{start, 0}, multiline ? "{" + newline + indent + extra : "{ ", {}})};
            if (multiline) {
                auto line = end_of(guard.span);
                for (auto it = std::next(first); it != until; ++it) {
                    const auto at = tree[*it].span.offset;
                    if (at > line && text.substr(line, at - line).contains('\n')) edits.push_back(edit({{at, 0}, extra, {}}));
                    line = end_of(tree[*it].span);
                }
            }
            edits.push_back(edit({{stop, 0}, multiline ? "}" + newline + indent_at(stop) : "} ", {}}));
            const auto title = (chinese ? "缩小锁的作用域，在挂起前释放 " : "End the lock scope before suspension: ") + name;
            action(site, title, workspace(std::move(edits)), false);
        }

        if (used || until != std::next(first) || (!std::holds_alternative<expression_statement>(pause.value) &&
            !std::holds_alternative<variable_declaration>(pause.value))) return;
        if (std::holds_alternative<variable_declaration>(pause.value) &&
            guard.span.text(text).contains(std::get<variable_declaration>(pause.value).name.text(text))) return;
        for (auto i = until->index + 1; i < lock.block.index; ++i)
            if (suspension(tree.nodes[i])) return;
        const source_span original{start, stop - start};
        if (has_comment(original) || text.substr(end_of(guard.span), stop - end_of(guard.span)).find_first_not_of(" ;\t\r\n") != text.npos) return;
        // Swapping the statements would attach a trailing comment to the lock.
        const auto line_end = std::min(text.find('\n', end_of(pause.span)), text.size());
        if (has_comment({end_of(pause.span), line_end - end_of(pause.span)})) return;
        const auto separator = text.substr(end_of(guard.span), stop - end_of(guard.span));
        if (!multiline && !separator.contains(';')) return;
        const auto change = std::string(pause.span.text(text)) + std::string(separator) + std::string(guard.span.text(text));
        const auto title = (chinese ? "推迟到恢复后再加锁 " : "Acquire the lock after resuming: ") + name;
        offer(site, {{start, end_of(pause.span) - start}, change, title}, false);
    }

    void analysis::quick_fixes::await_expression(const diagnostic_site& site, node_id expression) {
        if (expression.index >= tree.root.index) return;
        const auto& node = tree[expression];
        const auto* op = std::get_if<unary_expression>(&node.value);
        if (!op || op->operation != token_kind::await_expression || op->operator_span.text(text) != "await" ||
            op->operand.index >= tree.nodes.size()) return;
        const auto& input = tree[op->operand];
        if (input.span.offset < end_of(op->operator_span) || end_of(input.span) != end_of(node.span)) return;
        const auto* value = unit.expression_for(op->operand);
        if (!value || value->type == type_symbol::error) return;
        const auto gap = text.substr(end_of(op->operator_span), input.span.offset - end_of(op->operator_span));
        if (gap.find_first_not_of(" \t") != text.npos) return;
        const source_span prefix{op->operator_span.offset, input.span.offset - op->operator_span.offset};
        offer(site, {prefix, {}, chinese ? "移除 await，直接使用表达式" : "Remove await and use the expression directly"}, false);
        const auto result_type = project.context.declarations.awaited_type(value->type);
        if (result_type == type_symbol::error) return;
        const auto owner = project.caller_at(index, site.span.offset);
        if (!owner) return;
        const auto& fn = project.context.function_syntax(*owner);
        if (fn.resumable()) return;
        async_return(site, fn.name, result_type);
        // Operator await may have synthesized a different receiver. Only a
        // written awaitable exposes join() on the original source expression.
        if (op->operand.index >= expression.index || input.move_prefix || input.ref_prefix || input.unsafe_prefix ||
            has_comment(node.span) || (!std::holds_alternative<call_expression>(input.value) &&
            !std::holds_alternative<name_expression>(input.value) && !std::holds_alternative<qualified_name_expression>(input.value) &&
            !std::holds_alternative<parenthesized_expression>(input.value))) return;
        offer(site, {node.span, std::string(input.span.text(text)) + ".join()",
            chinese ? "改用 join() 阻塞当前线程等待结果" : "Wait synchronously with join() (blocks the current thread)"}, false);
    }

    void analysis::quick_fixes::yield_expression(const diagnostic_site& site, const binding_diagnostic::yield_operand& problem) {
        if (problem.expression.index >= tree.root.index) return;
        const auto& node = tree[problem.expression];
        const auto* op = std::get_if<unary_expression>(&node.value);
        if (!op || op->operator_span.text(text) != "yield" || node.span.offset != site.span.offset || node.span.length != site.span.length) return;
        const auto& types = project.context.declarations;
        const auto element = types.generator_element(problem.handle);
        if (op->operation == token_kind::yield_pause && element != type_symbol::error) {
            if (!types.can_copy(element)) return;
            auto options = values_for(project.bindings_at(index, site.span.offset), element);
            if (is_enum_type(element)) {
                const auto& definition = types.definition(element);
                for (const auto& member : definition.members) {
                    if (options.size() >= 6) break;
                    options.push_back(visible_type(definition.name) + "." + member);
                }
            }
            for (const auto& value : options) {
                const auto title = (chinese ? "生成元素 yield " : "Yield ") + value;
                offer(site, {{end_of(op->operator_span), 0}, " " + value, title}, false);
            }
            return;
        }
        if (op->operation != token_kind::yield_value || op->operand.index >= tree.root.index || has_comment(node.span)) return;
        const auto& input = tree[op->operand];
        const auto* value = unit.expression_for(op->operand);
        if (!value || value->type == type_symbol::error || input.move_prefix || input.ref_prefix || input.unsafe_prefix ||
            input.span.offset <= end_of(op->operator_span) || end_of(input.span) != end_of(node.span)) return;
        const bool simple = std::holds_alternative<literal_expression>(input.value) || std::holds_alternative<name_expression>(input.value);
        if (simple) offer(site, {node.span, "yield", chinese ? "仅挂起协程，移除 yield 的值" : "Suspend with a bare yield"}, false);
        const auto statement = enclosing_statement(problem.expression);
        if (!statement) return;
        const auto* direct = std::get_if<expression_statement>(&tree[*statement].value);
        if (!direct || direct->expression.index != problem.expression.index) return;
        const auto gap = (text.contains("\r\n") ? "\r\n" : "\n") + indent_at(site.span.offset);
        if (!simple && std::holds_alternative<call_expression>(input.value)) {
            const auto change = (value->type == type_symbol::void_type ? "" : "discard ") + std::string(input.span.text(text)) + gap + "yield";
            offer(site, {node.span, change, chinese ? "先执行调用，再挂起协程" : "Keep the call and suspend afterward"}, false);
        }
        if (!simple || types.coroutine_result(problem.handle) != value->type || !types.can_copy(value->type)) return;
        const auto list = siblings(*statement, false);
        if (list.empty() || list.back().index != statement->index) return;
        const auto change = "yield" + gap + "return " + std::string(input.span.text(text));
        offer(site, {node.span, change, chinese ? "挂起协程，恢复后返回该值" : "Suspend and return the value after resuming"}, false);
    }

    void analysis::quick_fixes::async_signature(const diagnostic_site& site) {
        if (automatic || !remaining_previews) return;
        for (const auto& node : tree.nodes) {
            const auto* fn = std::get_if<function_declaration>(&node.value);
            if (!fn || !fn->asynchronous || fn->yielding || fn->is_lambda || fn->template_origin || !fn->body() ||
                fn->return_type.value_or(fn->name).offset != site.span.offset) continue;
            if (fn->return_type) {
                const auto written = fn->return_type->text(text);
                const auto open = written.find('<');
                if (open != written.npos && written.ends_with('>')) {
                    const auto handle = std::string(written.substr(0, open + 1));
                    for (const auto* payload : {"int", "void", "bool"}) {
                        auto type = handle + payload + ">";
                        const auto title = (chinese ? "将异步返回类型改为 " : "Change the async return type to ") + type;
                        checked_option(site, {*fn->return_type, type, title});
                    }
                }
            }
            if (fn->name.text(text) == "main" && !fn->parameters.empty() && !fn->owner.length) {
                if (const auto parameters = parameter_list(*fn))
                    checked_option(site, {*parameters, "()", chinese ? "移除异步 main 的参数" : "Remove parameters from async main"});
            }
            if (const auto keyword = prefix_before(fn->name, "fun")) {
                if (const auto modifier = prefix_before(*keyword, "async"))
                    checked_option(site, {*modifier, {}, chinese ? "移除 async，将其改为普通函数" : "Make this an ordinary function by removing async"});
            }
            return;
        }
    }

    void analysis::quick_fixes::async_return(const diagnostic_site& site, source_span name, std::optional<type_symbol> awaited_result) {
        const bool add_async = awaited_result.has_value();
        const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
        const auto declaration = std::ranges::find_if(members, [&](node_id id) {
            const auto* fn = std::get_if<function_declaration>(&tree[id].value);
            return fn && fn->name.offset == name.offset && !fn->is_lambda && !fn->template_origin;
        });
        if (declaration == members.end()) return;
        const auto& fn = std::get<function_declaration>(tree[*declaration].value);
        if (fn.external() || !fn.body() || fn.owner.length || fn.is_instruction || !fn.machine_target.empty() ||
            fn.overloaded_operator != token_kind::bad_token || fn.constructor != constructor_kind::none || fn.destructor ||
            fn.result_reference != borrow_kind::none || fn.naked || fn.declared_pure || fn.contracts.constant_time ||
            fn.contracts.isolated || fn.contracts.noreturn || fn.inlining != inline_policy::none ||
            fn.evaluation != evaluation_policy::ordinary || (add_async && fn.resumable())) return;
        const auto keyword = prefix_before(fn.name, "fun");
        const auto id = unit.symbol_for(*declaration);
        if (!keyword || !id || !std::holds_alternative<function_symbol>(project.context[*id].value)) return;
        const auto& symbol = std::get<function_symbol>(project.context[*id].value);
        const auto& types = project.context.declarations;
        const auto body = tree[*fn.body()].span;
        bool awaits = false, yields = false, pauses = false;
        for (const auto& node : tree.nodes) {
            if (node.span.offset < body.offset || end_of(node.span) > end_of(body) || !suspension(node)) continue;
            const auto op = std::get<unary_expression>(node.value).operation;
            awaits |= op == token_kind::await_expression;
            pauses |= op == token_kind::yield_pause;
            yields |= op == token_kind::yield_value;
        }
        if (!add_async && fn.asynchronous && !fn.yielding && !awaits) {
            if (const auto modifier = prefix_before(*keyword, "async"))
                offer(site, {*modifier, {}, chinese ? "移除 async，保留同步返回类型" : "Remove async and keep the synchronous return type"}, false);
        }
        if (fn.yielding && (pauses == yields || (pauses && fn.asynchronous))) return;
        if (add_async) {
            if (std::ranges::any_of(fn.parameters, [](const auto& p) {
                return p.reference || p.borrow != borrow_kind::none || p.view_pack || p.requires_constant || p.move_parameter;
            })) return;
            for (auto parameter : symbol.parameters) {
                const auto type = std::get<parameter_symbol>(project.context[parameter].value).type;
                if (is_pointer(type) || is_string_view(type) || is_struct_type(type) || is_fixed_array(type)) return;
            }
        }
        auto result = symbol.return_type;
        if (add_async && fn.deduce_result) {
            // A failed await has no bound result. Its operand still tells us
            // the payload when this return is the whole function body.
            const auto* block = std::get_if<block_statement>(&tree[*fn.body()].value);
            if (!block || block->statements.size() != 1) return;
            const auto* jump = std::get_if<return_statement>(&tree[block->statements.front()].value);
            if (!jump || !jump->expression) return;
            const auto span = tree[*jump->expression].span;
            if (span.offset != site.span.offset || span.length != site.span.length) return;
            result = *awaited_result;
        }
        const auto awaited = types.awaited_type(result);
        if (add_async && fn.return_type && awaited != type_symbol::error) {
            offer(site, {{keyword->offset, 0}, "async ", chinese ? "将函数标记为 async" : "Mark function async"}, false);
            return;
        }
        if (result == type_symbol::error || types.generator_element(result) != type_symbol::error ||
            types.coroutine_result(result) != type_symbol::error || (yields && result == type_symbol::void_type) ||
            (is_struct_type(result) && (types.contains_reference(result) || (yields ? !types.can_move(result) : !types.can_copy(result)))) ||
            (!is_struct_type(result) && result != type_symbol::void_type && result != type_symbol::boolean && !is_enum_type(result) &&
             !is_floating(result) && !(is_reference_type(result) && !is_optional(result)) && !(is_integer(result) && integer_width(result) <= 64))) return;
        if (name.text(text) == "main" && unit.scope.name.empty() && (fn.yielding || !fn.parameters.empty() ||
            (result != type_symbol::void_type && result != type_symbol::integer))) return;
        const auto binding = !fn.yielding ? library_roles::frame_awaitable : fn.asynchronous ? library_roles::frame_async_generator :
            yields ? library_roles::frame_generator : library_roles::frame_coroutine;
        const std::string space = binding.space;
        const std::string handle = binding.name;
        const auto full = space + "." + handle;
        std::string payload;
        source_span target{};
        if (fn.return_type) {
            target = *fn.return_type;
            if (has_comment(target) || target.offset < end_of(name) || end_of(target) > body.offset) return;
            payload = target.text(text);
        } else {
            const auto close = text.substr(0, body.offset).find_last_not_of(" \t\r\n");
            if (close == text.npos || close < end_of(name) || text[close] != ')' || fn.constraint || !fn.contracts.conditions.empty()) return;
            target = {close + 1, 0};
            payload = types.spelling(result);
        }
        if (payload.empty() || payload.contains('$')) return;
        const auto visible = unit.scope.name == space || std::ranges::contains(unit.scope.imports, space);
        bool ambiguous = false;
        const auto local = unit.scope.lookup(project.record_templates, handle, ambiguous);
        const bool conflict = ambiguous || (local != project.record_templates.end() && local->first != full);
        auto wrap = [&](const std::string& type, bool import) {
            const auto wrapped = type + "<" + payload + ">";
            json::array edits;
            if (import) edits.push_back(project.import_point(index).text_edit(space));
            if (add_async) edits.push_back(edit({{keyword->offset, 0}, "async ", {}}));
            edits.push_back(edit({target, (fn.return_type ? "" : ": ") + wrapped, {}}));
            auto title = (add_async ? (chinese ? "将函数改为 async，返回 " : "Make function async and return ") :
                (chinese ? "将返回类型改为 " : "Change return type to ")) + wrapped;
            if (import) title += (chinese ? " 并导入 " : " and import ") + space;
            action(site, title, workspace(std::move(edits)), false);
        };
        if (!conflict) wrap(handle, !visible);
        if (!visible || conflict) wrap(full, false);
    }
} // namespace jvav
