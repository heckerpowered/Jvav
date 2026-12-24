#pragma once

#include <code_analysis/binding/construction.h>

#include <algorithm>

namespace mamba::detail {
    // A pass appends diagnostics to the binding result. Replay them at the
    // same boundary: later passes may skip a file once it has an error.
    struct pass_diagnostics {
        struct entry {
            bool valid = false;
            std::vector<binding_diagnostic> messages;
        };
        std::vector<entry> files;

        template<class Run>
        void update(compilation_context& context, std::optional<std::size_t>& changed, Run run) {
            std::vector<std::size_t> starts;
            starts.reserve(context.files.size());
            if (files.size() != context.files.size()) {
                files.resize(context.files.size());
                changed.reset();
            }
            for (std::size_t i = 0; i < files.size(); ++i) {
                const auto& file = context.files[i];
                starts.push_back(file.binding_diagnostics.size());
                const bool valid = !file.syntax.has_errors() && std::ranges::none_of(file.binding_diagnostics, [](const auto& d) { return d.severity == diagnostic_severity::error; });
                if (changed && i != *changed && files[i].valid != valid) changed.reset();
                files[i].valid = valid;
            }
            run(changed);
            for (std::size_t i = 0; i < files.size(); ++i) {
                auto& output = context.files[i].binding_diagnostics;
                auto& messages = files[i].messages;
                if (!changed || i == *changed) messages.assign(output.begin() + starts[i], output.end());
                else output.insert(output.end(), messages.begin(), messages.end());
            }
        }
    };

    // Only stable IDs cross the revision boundary. Bind them to the current
    // parameter and analysis objects before propagating borrow requirements.
    struct borrow_requirement {
        enum action { copy, replace, whole_value, escape } operation;
        type_symbol base = type_symbol::error;
        borrow_requirement(action operation, type_symbol base = type_symbol::error) : operation(operation), base(base) {}
        auto operator<=>(const borrow_requirement&) const = default;
    };

    struct borrow_sites {
        std::vector<std::pair<node_id, borrow_requirement>> pending;
        std::vector<std::pair<symbol_id, node_id>> inputs;
        std::set<std::size_t> explicit_copies;
    };

    struct view_summary {
        using parameters = std::set<std::size_t>;
        parameters returned;
        std::map<std::size_t, parameters> writes;

        bool merge(const view_summary& other);
    };
    using view_summaries = std::map<std::pair<std::size_t, std::size_t>, view_summary>;

    // A single consumer with no inbound references can use the completed
    // results of its dependencies. All other revisions rebuild these entries.
    struct incremental_analysis {
        pass_diagnostics references, transfers, paths, constants, memory, views;
        view_summaries view_results;
        std::vector<borrow_sites> borrows;
        bool has_restricted_copies = false;
        bool memory_converged = false;

        // Keep late values out of binding and exception inference. Reinstall
        // them only at the evaluation boundary, never the old control flow.
        struct saved_evaluation {
            evaluation_result evaluated;
            decltype(compilation_unit_result::evaluation_steps) steps;
            decltype(compilation_unit_result::instances) instances;
        };
        std::vector<saved_evaluation> saved;
    };

    void check_references(compilation_context& context, std::optional<std::size_t> changed);
    void check_borrow_requirements(compilation_context& context, const restricted_copies& restrictions, std::vector<borrow_sites>& sites, std::optional<std::size_t> changed, std::size_t worker_count = 0);
    void bind_lifetimes(compilation_context& context, const source_lookup& source, incremental_analysis& cache, std::optional<std::size_t>& changed);
    void check_lifetime_paths(compilation_context& context, incremental_analysis& cache, std::optional<std::size_t>& changed);
    struct analysis_functions;
    void evaluate_constants(compilation_context& context, const analysis_functions& functions, incremental_analysis& cache, std::optional<std::size_t>& changed);
    void check_memory(compilation_context& context, incremental_analysis& cache, std::optional<std::size_t>& changed);
    void check_view_lifetimes(compilation_context& context, incremental_analysis& cache, std::optional<std::size_t>& changed);
}
