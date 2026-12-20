#pragma once

#include <code_analysis/parser/syntax_tree.h>

namespace mamba::detail {
    // Statement matches have CFG edges. Walk the same edges for analyses
    // within a value expression, keeping failed tests separate from exits.
    template<class State>
    void analyze_match(const match_statement& selection, State& state, auto evaluate, auto refine, auto merge, auto finish) {
        if (selection.subject) evaluate(state, *selection.subject);
        std::optional<State> exits;
        auto complete = [&](State& path, node_id body) {
            finish(path, body);
            if (exits) merge(*exits, path);
            else exits = path;
        };
        for (const auto& arm : selection.arms) {
            std::optional<State> hits;
            for (auto test : arm.tests) {
                evaluate(state, test);
                auto hit = state;
                refine(hit, test, true);
                if (hits) merge(*hits, hit);
                else hits = std::move(hit);
                refine(state, test, false);
            }
            auto path = hits ? std::move(*hits) : state;
            for (auto field : arm.bindings) evaluate(path, field);
            if (arm.guard) {
                evaluate(path, *arm.guard);
                auto failed = path;
                refine(failed, *arm.guard, false);
                if (arm.tests.empty()) state = std::move(failed);
                else merge(state, failed);
                refine(path, *arm.guard, true);
            }
            complete(path, arm.body);
        }
        if (selection.fallback) complete(state, *selection.fallback);
        if (exits) state = std::move(*exits);
    }
}
