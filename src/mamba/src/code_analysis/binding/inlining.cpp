#include <code_analysis/binding/inlining.h>
#include <code_analysis/parser/syntax_children.h>
#include <messages.h>

#include <unordered_set>

namespace mamba::detail {
    namespace {
        struct call {
            std::size_t target;
            source_span span;
        };

        struct function {
            symbol_id id;
            bool required;
            std::vector<call> calls;
            std::vector<std::size_t> callers;
        };

        // Group recursive functions before reordering their required calls.
        // Without this step a forced edge could move a caller ahead of a
        // nonrecursive inline dependency outside its cycle.
        std::vector<std::size_t> group_cycles(const std::vector<function>& graph, const std::vector<std::size_t>& order) {
            std::vector<bool> seen(graph.size());
            std::vector<std::size_t> grouped;
            std::vector<std::size_t> pending;
            for (auto root = order.rbegin(); root != order.rend(); ++root) {
                if (seen[*root]) continue;
                pending.push_back(*root);
                while (!pending.empty()) {
                    const auto index = pending.back();
                    pending.pop_back();
                    if (seen[index]) continue;
                    seen[index] = true;
                    grouped.push_back(index);
                    const auto& callers = graph[index].callers;
                    pending.insert(pending.end(), callers.begin(), callers.end());
                }
            }
            return { grouped.rbegin(), grouped.rend() };
        }

        // Walk the complete source graph, including calls in folded branches.
        // The first pass orders acyclic calls. In a cycle the second pass gives
        // priority to required edges, leaving only ordinary inline calls unexpanded.
        std::vector<std::size_t> postorder(compilation_context& context, const std::vector<function>& graph, const std::vector<std::size_t>& roots, bool required_only) {
            enum class state { unseen, visiting, done };
            struct frame {
                std::size_t index;
                std::size_t next = 0;
            };
            std::vector<state> states(graph.size());
            std::vector<frame> stack;
            std::vector<std::size_t> order;
            for (const auto root : roots) {
                if (states[root] == state::done) continue;
                stack.push_back({ root });
                while (!stack.empty()) {
                    auto& [index, next] = stack.back();
                    const auto& caller = graph[index];
                    states[index] = state::visiting;
                    if (next == caller.calls.size()) {
                        states[index] = state::done;
                        order.push_back(index);
                        stack.pop_back();
                        continue;
                    }

                    const auto edge = caller.calls[next++];
                    const auto& target = graph[edge.target];
                    if (required_only && !target.required) continue;
                    if (states[edge.target] == state::unseen) {
                        stack.push_back({ edge.target });
                    } else if (required_only && states[edge.target] == state::visiting) {
                        auto& file = context.files[caller.id.file_index];
                        file.binding_diagnostics.push_back({ edge.span, file.syntax.language(msg::forceinline_cycle, context[target.id].name) });
                    }
                }
            }
            return order;
        }
    } // namespace

    void plan_inlining(compilation_context& context, std::span<const symbol_id> definitions) {
        context.inline_order.clear();
        std::vector<function> graph;
        std::vector<std::size_t> roots;
        std::unordered_map<std::string_view, std::size_t> indices;
        for (const auto id : definitions) {
            const auto& syntax = context.function_syntax(id);
            if (!syntax.patterns.empty() || syntax.evaluation == evaluation_policy::immediate || syntax.inlining == inline_policy::none) continue;
            indices.emplace(context.linkage_name(id), graph.size());
            roots.push_back(graph.size());
            graph.push_back({ id, syntax.inlining == inline_policy::required, {}, {} });
        }

        for (const auto index : roots) {
            auto& caller = graph[index];
            const auto& file = context.files[caller.id.file_index];
            const auto& tree = file.syntax.tree;
            const auto body = *context.function_syntax(caller.id).body();
            const auto add_call = [&](symbol_id id, source_span span) {
                const auto found = indices.find(context.linkage_name(id));
                if (found == indices.end()) return;
                caller.calls.push_back({ found->second, span });
                graph[found->second].callers.push_back(index);
            };
            // Template instances retain source offsets even when appended after
            // their callers. Only nodes reachable from this body belong to it.
            std::vector<node_id> pending{body};
            std::unordered_set<std::size_t> visited;
            while (!pending.empty()) {
                const auto node = pending.back();
                pending.pop_back();
                if (!visited.insert(node.index).second) continue;
                const auto& syntax = tree[node].value;
                if (std::holds_alternative<unevaluated_expression>(syntax) || std::holds_alternative<layout_expression>(syntax) ||
                    std::holds_alternative<lambda_expression>(syntax)) continue;
                visit_children(syntax, [&](node_id child) { pending.push_back(child); });
                if (const auto* expression = std::get_if<call_expression>(&syntax)) {
                    if (const auto id = file.symbol_for(node)) {
                        add_call(*id, expression->name);
                    }
                } else if (const auto* code = std::get_if<assembly_expression>(&syntax)) {
                    if (code->target != instruction_set::jvm && code->target != instruction_set::msil) continue;
                    for (const auto& ins : code->instructions) {
                        if (ins.operands.size() != 1) continue;
                        if (code->target == instruction_set::jvm && ins.mnemonic != "invokestatic") continue;
                        if (code->target == instruction_set::msil && ins.mnemonic != "call" && ins.mnemonic != "jmp") continue;
                        bool ambiguous = false;
                        const auto call = file.scope.lookup_function(context.functions, ins.operands.front(), ambiguous);
                        if (!ambiguous && call != context.functions.end() && context.function_overloads(call->second).empty())
                            add_call(call->second, ins.span);
                    }
                }
            }
        }
        const auto preferred = group_cycles(graph, postorder(context, graph, roots, false));
        for (const auto index : postorder(context, graph, preferred, true)) {
            context.inline_order.push_back(graph[index].id);
        }
    }
} // namespace mamba::detail
