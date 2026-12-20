#pragma once

#include "model.h"

namespace mamba::proof {
    // Symbolically execute a single iteration with independent values at
    // the loop header. Only explicitly supplied slots are live at entry.
    struct loop_step {
        using path = execution::path;
        const function& fn;
        integers math{ 90000 };
        execution query{ math, fn };
        arguments inputs;
        execution::frame scope{ fn, inputs, 0 };

        loop_step(const function& fn, unsigned copies) : fn(fn), inputs(query.parameters(copies, 0)) {
            query.bounded_calls = true;
        }

        word evaluate(path& state, node_id node) { return query.evaluate(scope, state, node, 0); }

        bool matches(bit active, const word& value, const word& expected) {
            if (value.width() != expected.width()) return false;
            for (std::size_t i = 0; i < value.width(); ++i)
                if (math.both(active, math.differ(value.digits[i], expected.digits[i]))) return false;
            return true;
        }

        template<class T>
        const T* get(node_id node) const { return std::get_if<T>(&fn.file.syntax.tree[node].value); }

        bool always(bit domain, bit predicate) { return !math.both(domain, invert(predicate)); }

        bit test(path& current, node_id node) {
            const auto saved = current.locals;
            const auto value = query.evaluate(scope, current, node, 0);
            if (value.width() != 1) throw incomplete::unsupported;
            for (const auto& [id, old] : saved)
                if (!always(current.active, math.same(old, current.locals.at(id)))) throw incomplete::unsupported;
            return value.digits.front();
        }

        // Keep branch conditions on paths. Merging words after every if
        // creates large selectors that hide simple register permutations.
        void execute(std::vector<path>& paths, node_id node, unsigned depth = 0) {
            if (paths.empty()) return;
            if (query.remaining_blocks < paths.size() || depth >= 48) throw incomplete::budget;
            query.remaining_blocks -= paths.size();
            if (const auto* block = get<block_statement>(node)) {
                if (block->requires_constant || block->architecture_scope) throw incomplete::unsupported;
                for (auto stmt : block->statements) execute(paths, stmt, depth + 1);
            } else if (const auto* branch = get<if_statement>(node)) {
                if (branch->constant_begin) throw incomplete::unsupported;
                std::vector<path> taken, skipped;
                for (auto& state : paths) {
                    const auto yes = test(state, branch->condition);
                    if (auto active = math.both(state.active, yes)) taken.push_back({ {}, active, state.locals });
                    if (auto active = math.both(state.active, invert(yes))) skipped.push_back({ {}, active, std::move(state.locals) });
                }
                execute(taken, branch->then_branch, depth + 1);
                if (branch->else_branch) execute(skipped, *branch->else_branch, depth + 1);
                paths = std::move(taken);
                for (auto& state : skipped) paths.push_back(std::move(state));
            } else {
                if (const auto* stmt = get<expression_statement>(node); stmt && !stmt->requires_constant)
                    node = stmt->expression;
                else if (const auto* decl = get<variable_declaration>(node); !decl || decl->requires_constant)
                    throw incomplete::unsupported;
                for (auto& state : paths) query.evaluate(scope, state, node, 0);
            }
        }
    };
} // namespace mamba::proof
