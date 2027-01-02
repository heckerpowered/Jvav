#include <code_analysis/binding/evaluation.h>
#include <code_analysis/flow/lowering.h>
#include <code_analysis/binding/construction.h>
#include <code_analysis/parser/syntax_children.h>
#include <code_analysis/binding/templates.h>
#include <messages.h>

#include <type_traits>
#include <utility>

namespace mamba::detail {
    namespace {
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
                if (const auto* each = std::get_if<pack_iteration>(&node.value); each && !each->input) {
                    if (!pack(each->pack.text(owner.source))) return invalid(span);
                    block_statement body;
                    body.expanded_loop = true;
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
                    if (call->implicit_receiver) call->implicit_receiver = copy(*call->implicit_receiver);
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
                        // Keep the view qualifier on expanded call-scoped pointer parameters.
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
                    auto& copy = tree.nodes.emplace_back(tree.nodes[i]);
                    auto move = [&](node_id& id) { id.index += first - original.first; };
                    visit_children(copy.value, move);
                    if (auto* fn = std::get_if<function_declaration>(&copy.value)) fn->patterns.clear();
                    if (auto* branch = std::get_if<if_statement>(&copy.value); branch && branch->constant_begin)
                        move(*branch->constant_begin);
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
        // A specialization shared by two candidates only emits diagnostics
        // at its first instantiation. Follow actual bound calls in later
        // bodies, after if constexpr has removed any discarded branches.
        if (checks && !checks->failed.empty()) {
            const auto& file = owner.semantics.file;
            for (auto i = copy.first; i < copy.root.index; ++i) {
                if (!std::holds_alternative<call_expression>(file.syntax.tree.nodes[i].value)) continue;
                const auto target = file.symbol_for({i});
                if (target && checks->rejected(*target)) {
                    checks->reject(context, next.instance);
                    break;
                }
            }
        }
        for (auto i = first; i < diagnostics.size(); ++i) {
            if (!diagnostics[i].instance) diagnostics[i].instance = next.instance;
        }
        return copy;
    }

    constant_value template_registry::evaluate_constant(const compilation_unit_result& file, node_id expression, const constant_iteration* iteration) {
        // An imported predicate can be needed before the normal queue drains.
        // Appending to any active caller's syntax vector would invalidate its binder.
        const auto& tree = file.syntax.tree;
        const auto start = tree[expression].span.offset;
        // Constraints bind an independent copy of their expression nodes.
        // They share the namespace index, but not the owner's syntax vector.
        const bool active = published || &file == &context.files[file.scope.file_index];
        if (active) evaluating_files.push_back(file.scope.file_index);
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
        // An initializer can reach an ordinary constructor or a collection
        // method indirectly. Wait until the interpreter has unwound before
        // appending the missing body, then retry with a fresh heap.
        constant_value result;
        for (;;) {
            bind_projections();
            std::optional<symbol_id> missing;
            result = checks ? probe_constant(context, file, expression, &missing, iteration) : template_constant(context, file, expression, &missing, iteration);
            if (!missing) break;
            // A lazy cursor may call a lambda before closure publication.
            // Its body is already bound, so lowering needs no new syntax.
            if (context.function_syntax(*missing).is_lambda) {
                auto& owner = context.files[missing->file_index];
                const auto declaration = std::get<function_symbol>(context[*missing].value).declaration;
                if (owner.flow_for(declaration)) break;
                lower_function(owner, owner.syntax.tree.nodes, declaration);
                continue;
            }
            if (std::ranges::contains(evaluating_files, missing->file_index)) break;
            const auto found = std::ranges::find(pending, *missing, &request::instance);
            if (found == pending.end()) {
                // An ordinary iterator, constructor or destructor can live in
                // a later file. The normal binding pass skips completed flows.
                if (!iteration || !published || !owners.contains(missing->file_index)) break;
                auto& binding = *owners.at(missing->file_index);
                auto& unit = binding.semantics.file;
                const auto root = std::get<function_symbol>(context[*missing].value).declaration;
                const auto member = std::ranges::find_if(binding.deferred_members, [&](member_range m) { return m.root.index == root.index; });
                if (member == binding.deferred_members.end() || unit.flow_for(root)) break;
                evaluating_files.push_back(missing->file_index);
                binding.analyze_member(unit.syntax.tree.nodes, *member);
                evaluating_files.pop_back();
                if (!unit.flow_for(root)) break;
                continue;
            }
            auto next = std::move(*found);
            pending.erase(found);
            bind_body(std::move(next));
        }
        if (active) evaluating_files.pop_back();
        if (checks && std::holds_alternative<std::monostate>(result)) checks->incomplete = true;
        return result;
    }

    bool template_registry::resolve_result(symbol_id id, bool for_evaluation) {
        if (result_depth >= 64) return false;
        if (!owners.contains(id.file_index)) return true; // Unchanged incremental input.
        auto& owner = *owners.at(id.file_index);
        ++result_depth;
        if (const auto it = owner.pending_results.find(id.index); it != owner.pending_results.end()) {
            if (!published && !owner.pending_calls.empty()) {
                // An early result query must not resolve unrelated calls from
                // the streaming parser against a partial overload index.
                auto calls = std::exchange(owner.pending_calls, {});
                auto receivers = std::exchange(owner.qualified_receivers, {});
                auto lambdas = std::exchange(owner.lambda_lookups, {});
                owner.analyze_member(owner.semantics.file.syntax.tree.nodes, it->second);
                owner.pending_calls = std::move(calls);
                owner.qualified_receivers = std::move(receivers);
                owner.lambda_lookups = std::move(lambdas);
            } else owner.analyze_member(owner.semantics.file.syntax.tree.nodes, it->second);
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

    void template_registry::bind_pending() {
        while (!pending.empty()) {
            auto next = std::move(pending.front());
            pending.pop_front();
            bind_body(std::move(next));
        }
    }

    void template_registry::bind_bodies() {
        // Ordinary instances have an exact node count. Plan the initial
        // queue per file before binding can append more specializations.
        if (pending.size() > 1) {
            std::vector<std::size_t> extra(context.files.size());
            for (const auto& item : pending) {
                if (!item.bindings.pack_name.empty()) continue;
                const auto range = item.declaration.range;
                extra[item.declaration.owner->semantics.file.scope.file_index] += range.root.index + 1 - range.first;
            }
            for (std::size_t i = 0; i < extra.size(); ++i) {
                if (!extra[i]) continue;
                auto& file = context.files[i];
                auto& tree = file.syntax.tree;
                const auto size = tree.nodes.size() + tree.pending_defaults.size() + extra[i];
                tree.nodes.reserve(size);
                file.expressions.reserve(size);
            }
        }
        do {
            bind_pending();
            bind_projections();
        } while (!pending.empty());
        while (!deferred_copies.empty()) {
            for (const auto type : required_copies(context)) {
                auto request = deferred_copies.extract(type);
                if (!request) continue;
                auto& [caller, site, method] = request.mapped();
                if (const auto id = concrete_method(*caller, site, type, method)) context.copy_constructors.emplace(type, *id);
            }
            if (pending.empty()) break;
            bind_pending();
        }
        // The generated bodies participate in whole-program analyses, but
        // are never candidates during source name lookup.
        for (const auto& file : context.files)
            for (const auto id : file.default_evaluators) context.functions.try_emplace(context[id].name, id);
    }
}
