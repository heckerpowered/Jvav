#pragma once

#include <code_analysis/binding/semantics.h>
#include <algorithm>
#include <deque>
#include <functional>
#include <set>
#include <vector>

namespace mamba::detail {
    // Parameter types may be available before a recursive result permits
    // publishing the symbol. Use the normal argument mapping and ranking.
    struct signature_input {
        std::string_view source;
        std::vector<parameter> parameters;
        std::vector<type_symbol> types;
    };
    std::optional<std::size_t> select_input_signature(const file_semantics& owner, call_expression call, std::span<const bound_expression> inputs, std::span<const signature_input> candidates);

    // Looking ahead at a sibling must not bind it, reorder it or evaluate
    // an initializer. Only use facts independent of the missing context.
    bound_expression known_input(const file_semantics& owner, std::span<const syntax_node> nodes, node_id id);

    // A rule reads the types it needs through read(). Dependencies can change
    // as more information becomes available (e.g. selecting a specialization).
    // An unknown input may leave a rule pending or still allow a partial join.
    class type_constraints {
    public:
        using variable = std::size_t;
        using rule = std::function<bound_expression()>;

        variable add(rule evaluate) {
            const auto id = slots.size();
            slots.push_back({ std::move(evaluate) });
            enqueue(id);
            return id;
        }

        const bound_expression& read(variable id) {
            auto& input = slots[id];
            if (current && !std::ranges::contains(input.users, *current)) input.users.push_back(*current);
            return input.value;
        }

        // An unresolved annotation is authoritative unless it depends on
        // this very result. Wait for ordinary propagation before opening
        // a cycle to evidence from the declaration's body.
        bool allow_body_or_defer(variable annotation) {
            const auto edge = std::pair{ *current, annotation };
            if (recursive.contains(edge)) return true;
            deferred.insert(edge);
            return false;
        }

        bound_expression solve(variable root) {
            do {
                while (!pending.empty()) {
                    const auto id = pending.front();
                    pending.pop_front();
                    auto& slot = slots[id];
                    slot.queued = false;
                    current = id;
                    auto next = slot.evaluate();
                    current.reset();
                    if (next.type == slot.value.type && next.scalar == slot.value.scalar) continue;
                    if (++slot.revisions > slots.size() + 1) return {};
                    slot.value = std::move(next);
                    for (const auto user : slot.users) enqueue(user);
                }
                for (const auto& edge : deferred) {
                    const auto [body, annotation] = edge;
                    if (slots[annotation].value.type != type_symbol::error || recursive.contains(edge)) continue;
                    if (!depends_on(annotation, body)) continue;
                    recursive.insert(edge);
                    enqueue(body);
                }
            } while (!pending.empty());
            return slots[root].value;
        }

    private:
        bool depends_on(variable result, variable input) const {
            std::vector<variable> work{ input };
            std::vector<bool> seen(slots.size());
            while (!work.empty()) {
                const auto id = work.back();
                work.pop_back();
                if (id == result) return true;
                if (seen[id]) continue;
                seen[id] = true;
                for (const auto user : slots[id].users) work.push_back(user);
            }
            return false;
        }

        std::set<std::pair<variable, variable>> deferred, recursive;
        struct entry {
            rule evaluate;
            bound_expression value{};
            std::vector<variable> users{};
            std::size_t revisions = 0;
            bool queued = false;
        };

        void enqueue(variable id) {
            if (slots[id].queued) return;
            slots[id].queued = true;
            pending.push_back(id);
        }

        // Evaluating a rule may discover new declarations and append slots.
        std::deque<entry> slots;
        std::deque<variable> pending;
        std::optional<variable> current;
    };
}
