#include <code_analysis/binding/evaluation.h>
#include <code_analysis/binding/templates.h>
#include <messages.h>

#include <type_traits>
#include <utility>

namespace mamba::detail {
    namespace {
        // Preserve source spans while remapping children to postorder nodes
        // in the new instance. Pack expansion may change the subtree size.
        void visit_children(syntax_value& syntax, auto move) {
            auto optional = [&](std::optional<node_id>& id) { if (id) move(*id); };
            std::visit([&]<class T>(T& node) {
                if constexpr (std::is_same_v<T, function_declaration>) {
                    for (auto& parameter : node.parameters) optional(parameter.default_value);
                    for (auto& condition : node.contracts.conditions)
                        for (auto* term : { &condition.left, &condition.right })
                            if (auto* call = std::get_if<contract_call>(term)) move(call->expression);
                    move(std::get<node_id>(node.implementation));
                    node.patterns.clear();
                } else if constexpr (std::is_same_v<T, lambda_expression>) {
                    move(node.declaration);
                    move(node.body);
                } else if constexpr (std::is_same_v<T, block_statement>) {
                    for (auto& id : node.statements) move(id);
                } else if constexpr (std::is_same_v<T, variable_declaration>) {
                    move(node.initializer);
                } else if constexpr (std::is_same_v<T, match_statement>) {
                    optional(node.subject);
                    for (auto& arm : node.arms) {
                        for (auto& test : arm.tests) move(test);
                        for (auto& binding : arm.bindings) move(binding);
                        optional(arm.guard);
                        move(arm.body);
                    }
                    optional(node.fallback);
                } else if constexpr (std::is_same_v<T, if_statement>) {
                    move(node.condition);
                    move(node.then_branch);
                    optional(node.else_branch);
                } else if constexpr (std::is_same_v<T, while_statement>) {
                    move(node.condition);
                    move(node.body);
                } else if constexpr (std::is_same_v<T, do_while_statement>) {
                    move(node.body);
                    move(node.condition);
                } else if constexpr (std::is_same_v<T, range_initializer>) {
                    move(node.counter);
                    move(node.limit);
                } else if constexpr (std::is_same_v<T, for_statement>) {
                    move(node.initializer);
                    move(node.condition);
                    optional(node.last_iteration);
                    move(node.update);
                    move(node.body);
                } else if constexpr (std::is_same_v<T, return_statement>) {
                    optional(node.expression);
                } else if constexpr (std::is_same_v<T, throw_statement> || std::is_same_v<T, expression_statement> ||
                                     std::is_same_v<T, parenthesized_expression>) {
                    move(node.expression);
                } else if constexpr (std::is_same_v<T, try_expression>) {
                    move(node.body);
                    for (auto& handler : node.handlers) {
                        optional(handler.pattern);
                        optional(handler.binding);
                        move(handler.body);
                    }
                } else if constexpr (std::is_same_v<T, noexcept_expression>) {
                    move(node.operand);
                } else if constexpr (std::is_same_v<T, layout_expression>) {
                    optional(node.operand);
                } else if constexpr (std::is_same_v<T, array_expression>) {
                    for (auto& id : node.elements) move(id);
                } else if constexpr (std::is_same_v<T, subscript_expression>) {
                    move(node.array);
                    move(node.index);
                } else if constexpr (std::is_same_v<T, call_expression>) {
                    for (auto& id : node.template_arguments) move(id);
                    if (node.implicit_receiver) move(node.implicit_receiver->argument);
                    for (auto& id : node.arguments) move(id);
                } else if constexpr (std::is_same_v<T, unary_expression>) {
                    move(node.operand);
                    if (node.interval) {
                        move(node.interval->begin);
                        move(node.interval->end);
                    }
                } else if constexpr (std::is_same_v<T, binary_expression>) {
                    move(node.left);
                    move(node.right);
                } else if constexpr (std::is_same_v<T, assignment_expression>) {
                    move(node.target);
                    move(node.value);
                }
            }, syntax);
        }

        // Expansion builds ordinary postorder syntax. Each occurrence is a
        // distinct node even when several elements share one source span.
        struct pack_expander {
            file_semantics& owner;
            substitutions& bindings;
            syntax_tree& tree;
            std::size_t first;
            struct iteration { std::string_view name; source_span pack; std::size_t index; };
            std::vector<iteration> loops;
            unsigned depth = 0;
            struct limit {};

            bool pack(std::string_view text) const {
                return !text.empty() && (text == bindings.pack_name || text == bindings.parameter_pack);
            }

            node_id append(syntax_node node) {
                if (tree.nodes.size() - first >= 65536) throw limit{};
                const node_id id{ tree.nodes.size() };
                tree.nodes.push_back(std::move(node));
                if (!loops.empty()) bindings.expansion_steps.emplace(id.index, loops.back().index);
                return id;
            }

            node_id invalid(source_span span, invalid_pack::reason cause = invalid_pack::reason::expansion) {
                // Defer errors until after an enclosing if constexpr is selected.
                return append({ span, invalid_pack{ cause } });
            }

            node_id element(source_span name, std::size_t i, bool type = false) {
                const auto result = append({ name, name_expression{ type } });
                bindings.elements.emplace(result.index, i);
                return result;
            }

            void arguments(std::vector<node_id>& ids, bool types) {
                std::vector<node_id> expanded;
                for (const auto id : ids) {
                    const auto* ref = std::get_if<name_expression>(&tree[id].value);
                    if (!ref || !ref->expand) {
                        expanded.push_back(copy(id));
                        continue;
                    }
                    const auto name = tree[id].span;
                    if (!pack(name.text(owner.source))) {
                        expanded.push_back(invalid(name));
                        continue;
                    }
                    for (std::size_t i = 0; i < bindings.pack.size(); ++i)
                        expanded.push_back(element(name, i, types));
                }
                ids = std::move(expanded);
            }

            node_id fold(source_span span, binary_expression operation, node_id operand, bool left,
                         std::optional<node_id> seed = {}) {
                const auto name = tree[operand].span;
                const auto op = operation.operation;
                if (op == token_kind::coalesce || !pack(name.text(owner.source))) return invalid(span, invalid_pack::reason::fold);
                if (bindings.pack.empty()) {
                    if (seed) return copy(*seed);
                    if (op == token_kind::double_ampersand || op == token_kind::double_pipe)
                        return append({ span, literal_expression{ op == token_kind::double_ampersand } });
                    return append({ span, invalid_pack{ invalid_pack::reason::empty_fold, operation.operator_span, name, left } });
                }
                operation.expanded_fold = true;
                auto combine = [&](node_id a, node_id b) {
                    operation.left = a;
                    operation.right = b;
                    const auto result = append({ span, operation });
                    const auto item = left ? b : a;
                    bindings.expansion_steps.insert_or_assign(result.index, bindings.elements.at(item.index));
                    return result;
                };
                if (left) {
                    node_id result = seed ? copy(*seed) : element(name, 0);
                    for (std::size_t i = seed ? 0 : 1; i < bindings.pack.size(); ++i)
                        result = combine(result, element(name, i));
                    return result;
                }
                std::vector<node_id> items;
                for (std::size_t i = 0; i < bindings.pack.size(); ++i) items.push_back(element(name, i));
                if (seed) items.push_back(copy(*seed));
                auto result = items.back();
                for (auto i = items.size() - 1; i; --i) result = combine(items[i - 1], result);
                return result;
            }

            node_id copy(node_id id) {
                if (++depth > 512) throw limit{};
                const auto result = expand(tree[id]);
                --depth;
                return result;
            }

            node_id expand(syntax_node node) {
                const auto span = node.span;
                if (const auto* each = std::get_if<pack_iteration>(&node.value)) {
                    if (!pack(each->pack.text(owner.source))) return invalid(span);
                    block_statement body;
                    for (std::size_t i = 0; i < bindings.pack.size(); ++i) {
                        loops.push_back({ each->element.text(owner.source), each->pack, i });
                        const auto statement = copy(each->body);
                        body.statements.push_back(append({ span, block_statement{ { statement } } }));
                        loops.pop_back();
                    }
                    node.value = std::move(body);
                    return append(std::move(node));
                }
                if (const auto* ref = std::get_if<name_expression>(&node.value)) {
                    const auto text = span.text(owner.source);
                    for (auto it = loops.rbegin(); it != loops.rend(); ++it) {
                        if (it->name == text) return element(it->pack, it->index, ref->template_argument);
                    }
                    if (ref->expand || pack(text)) return invalid(span);
                }
                if (const auto* path = std::get_if<qualified_name_expression>(&node.value)) {
                    if (pack(path->qualifier.text(owner.source)) && path->member.text(owner.source) == "length")
                        return append({ span, literal_expression{ static_cast<std::uint64_t>(bindings.pack.size()) } });
                    for (auto it = loops.rbegin(); it != loops.rend(); ++it) {
                        if (it->name == path->qualifier.text(owner.source)) {
                            const auto receiver = element(it->pack, it->index);
                            return append({ span, unary_expression{ token_kind::dot, receiver, path->member } });
                        }
                    }
                }
                if (auto* binary = std::get_if<binary_expression>(&node.value)) {
                    auto marker = [&](node_id n) { return std::holds_alternative<fold_marker>(tree[n].value); };
                    if (marker(binary->left)) return fold(span, *binary, binary->right, true);
                    if (marker(binary->right)) return fold(span, *binary, binary->left, false);
                    const auto* inner = std::get_if<binary_expression>(&tree[binary->left].value);
                    if (inner && marker(inner->right)) {
                        if (inner->operation != binary->operation) return invalid(span, invalid_pack::reason::fold);
                        const auto lhs = inner->left;
                        if (pack(tree[lhs].span.text(owner.source))) return fold(span, *binary, lhs, false, binary->right);
                        return fold(span, *binary, binary->right, true, lhs);
                    }
                }
                if (std::holds_alternative<fold_marker>(node.value)) return invalid(span, invalid_pack::reason::fold);
                if (auto* call = std::get_if<call_expression>(&node.value)) {
                    arguments(call->template_arguments, true);
                    if (call->implicit_receiver) call->implicit_receiver->argument = copy(call->implicit_receiver->argument);
                    arguments(call->arguments, false);
                } else if (auto* array = std::get_if<array_expression>(&node.value)) {
                    arguments(array->elements, false);
                } else {
                    const node_id begin{ tree.nodes.size() };
                    if (auto* fn = std::get_if<function_declaration>(&node.value)) {
                        for (auto& p : fn->parameters) {
                            if (!p.default_value) continue;
                            const auto start = tree.nodes.size();
                            p.default_value = copy(*p.default_value);
                            p.default_nodes = tree.nodes.size() - start;
                        }
                        fn->implementation = copy(*fn->body());
                        fn->patterns.clear();
                    } else if (auto* lambda = std::get_if<lambda_expression>(&node.value)) {
                        lambda->declaration = copy(lambda->declaration);
                        const auto& fn = std::get<function_declaration>(tree[lambda->declaration].value);
                        lambda->body = *fn.body();
                        lambda->body_nodes = lambda->body.index + 1 - begin.index;
                    } else visit_children(node.value, [&](node_id& child) { child = copy(child); });
                    if (auto* branch = std::get_if<if_statement>(&node.value); branch && branch->constant_begin)
                        branch->constant_begin = begin;
                    if (auto* fn = std::get_if<function_declaration>(&node.value); fn && !fn->parameters.empty() && fn->parameters.back().pack) {
                        auto param = fn->parameters.back();
                        param.pack = false;
                        param.view_pack = false;
                        fn->parameters.pop_back();
                        fn->parameters.insert(fn->parameters.end(), bindings.pack.size(), param);
                    }
                }
                return append(std::move(node));
            }
        };

        member_range copy_instance(file_semantics& owner, member_range original, substitutions& bindings) {
            auto& tree = owner.file.syntax.tree;
            const auto first = tree.nodes.size();
            if (!bindings.pack_name.empty()) {
                try {
                    pack_expander{ owner, bindings, tree, first, {} }.copy(original.root);
                } catch (pack_expander::limit) {
                    tree.nodes.resize(first);
                    auto fn = std::get<function_declaration>(tree[original.root].value);
                    owner.file.binding_diagnostics.push_back({ fn.name, owner.file.syntax.language(msg::template_limit, fn.name.text(owner.source)) });
                    fn.patterns.clear();
                    fn.implementation = node_id{ first };
                    tree.nodes.push_back({ fn.name, block_statement{} });
                    tree.nodes.push_back({ fn.name, std::move(fn) });
                }
            } else {
                for (auto i = original.first; i <= original.root.index; ++i) {
                    auto copy = tree.nodes[i];
                    auto move = [&](node_id& id) { id.index += first - original.first; };
                    visit_children(copy.value, move);
                    if (auto* branch = std::get_if<if_statement>(&copy.value); branch && branch->constant_begin)
                        move(*branch->constant_begin);
                    tree.nodes.push_back(std::move(copy));
                }
            }
            const node_id root{ tree.nodes.size() - 1 };
            std::get<function_declaration>(tree.nodes.back().value).template_origin = original.root;
            std::get<compilation_unit>(tree.nodes[tree.root.index].value).members.push_back(root);
            return { first, root };
        }
    }

    member_range copy_default_body(compilation_unit_result& file, const parameter& param,
                                   function_declaration declaration) {
        auto& tree = file.syntax.tree;
        const auto first = tree.nodes.size();
        const auto root = *param.default_value;
        const auto start = root.index + 1 - param.default_nodes;
        const auto span = tree[root].span;
        // Keep defaults in their defining file. Each body has its own range,
        // so all normal passes see a contiguous expression and a return.
        for (auto i = start; i <= root.index; ++i) {
            auto copy = tree.nodes[i];
            visit_children(copy.value, [&](node_id& child) { child.index += first - start; });
            tree.nodes.push_back(std::move(copy));
        }
        const node_id result{ tree.nodes.size() };
        tree.nodes.push_back({ span, return_statement{ node_id{ result.index - 1 } } });
        declaration.implementation = node_id{ tree.nodes.size() };
        tree.nodes.push_back({ span, block_statement{ { result } } });
        const node_id member{ tree.nodes.size() };
        tree.nodes.push_back({ span, std::move(declaration) });
        std::get<compilation_unit>(tree.nodes[tree.root.index].value).members.push_back(member);
        return { first, member };
    }

    member_range template_registry::bind_body(request next) {
        auto& owner = *next.declaration.owner;
        owner.semantics.file.syntax.tree.publish_defaults();
        auto& diagnostics = owner.semantics.file.binding_diagnostics;
        const auto first = diagnostics.size();
        const auto parent = std::exchange(active_instance, next.instance);
        const auto copy = copy_instance(owner.semantics, next.declaration.range, next.bindings);
        owner.bind_instance(next.instance, copy, next.bindings);
        active_instance = parent;
        for (auto i = first; i < diagnostics.size(); ++i) {
            if (!diagnostics[i].instance) diagnostics[i].instance = next.instance;
        }
        return copy;
    }

    constant_value template_registry::evaluate_constant(const compilation_unit_result& file, node_id expression) {
        // An imported predicate can be needed before the normal queue drains.
        // Appending to any active caller's syntax vector would invalidate its binder.
        const auto& tree = file.syntax.tree;
        const auto start = tree[expression].span.offset;
        evaluating_files.push_back(file.scope.file_index);
        for (auto i = expression.index + 1; i && !pending.empty();) {
            const node_id node{ --i };
            if (tree[node].span.offset < start) break;
            if (!std::holds_alternative<call_expression>(tree[node].value)) continue;
            const auto id = file.symbol_for(node);
            if (!id || std::ranges::contains(evaluating_files, id->file_index)) continue;
            if (!context.files[id->file_index].function_arguments.contains(id->index) ||
                context.function_syntax(*id).evaluation == evaluation_policy::ordinary) continue;
            const auto found = std::ranges::find(pending, *id, &request::instance);
            if (found == pending.end()) continue;
            auto next = std::move(*found);
            pending.erase(found);
            bind_body(std::move(next));
        }
        evaluating_files.pop_back();
        return template_constant(context, file, expression);
    }

    bool template_registry::resolve_result(symbol_id id, bool for_evaluation) {
        if (result_depth >= 64) return false;
        if (!owners.contains(id.file_index)) return true; // Unchanged incremental input.
        auto& owner = *owners.at(id.file_index);
        ++result_depth;
        if (const auto it = owner.pending_results.find(id.index); it != owner.pending_results.end()) {
            owner.analyze_member(owner.semantics.file.syntax.tree.nodes, it->second);
        } else if (!pending.empty()) {
            // A predicate may call another template. Bind only its dependencies,
            // without charging ordinary consteval recursion to result deduction.
            std::vector<symbol_id> needed{ id };
            while (!needed.empty() && !pending.empty()) {
                const auto callee = needed.back();
                needed.pop_back();
                const auto it = std::ranges::find(pending, callee, &request::instance);
                if (it == pending.end()) continue;
                auto next = std::move(*it);
                pending.erase(it);
                const auto body = bind_body(std::move(next));
                if (!for_evaluation || pending.empty()) continue;
                const auto& file = context.files[callee.file_index];
                for (auto i = body.first; i < body.root.index; ++i) {
                    if (!std::holds_alternative<call_expression>(file.syntax.tree.nodes[i].value)) continue;
                    const auto child = file.symbol_for({ i });
                    if (child && context.files[child->file_index].function_arguments.contains(child->index) &&
                        context.function_syntax(*child).evaluation != evaluation_policy::ordinary)
                        needed.push_back(*child);
                }
            }
        }
        --result_depth;
        return true;
    }

    void template_registry::bind_bodies() {
        while (!pending.empty()) {
            auto next = std::move(pending.front());
            pending.pop_front();
            bind_body(std::move(next));
        }
        // The generated bodies participate in whole-program analyses, but
        // are never candidates during source name lookup.
        for (const auto& file : context.files) {
            for (std::size_t i = 0; i < file.symbols.size(); ++i) {
                const auto& symbol = file.symbols[i];
                const auto* fn = std::get_if<function_symbol>(&symbol.value);
                if (fn && fn->default_inputs) context.functions.emplace(symbol.name, symbol_id{ file.scope.file_index, i });
            }
        }
    }
}
