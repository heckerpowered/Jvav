#pragma once

#include <code_analysis/binding/construction.h>

#include <algorithm>
#include <array>

namespace mamba::detail {
    // A new specialization can append callees in several providers. Existing
    // bodies keep their IDs and have no edges into this private call graph.
    struct template_extension {
        std::size_t consumer;
        std::map<std::size_t, std::set<std::size_t>> declarations;
    };

    struct lifetime_scope {
        std::optional<std::size_t> consumer;
        const template_extension* extension = nullptr;

        bool includes(std::size_t i) const {
            return !consumer || *consumer == i || (extension && extension->declarations.contains(i));
        }
    };

    // A pass appends diagnostics to the binding result. Replay them at the
    // same boundary: later passes may skip a file once it has an error.
    struct pass_diagnostics {
        struct entry {
            bool valid = false;
            std::vector<binding_diagnostic> messages;
        };
        std::vector<entry> files;

        template<class Run>
        void update(compilation_context& context, std::optional<std::size_t>& changed, Run run, const template_extension* extension = nullptr) {
            const auto affected = [&](std::size_t i) { return lifetime_scope{changed, extension}.includes(i); };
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
                if (!affected(i) && files[i].valid != valid) changed.reset();
                files[i].valid = valid;
            }
            run(changed);
            for (std::size_t i = 0; i < files.size(); ++i) {
                auto& output = context.files[i].binding_diagnostics;
                auto& messages = files[i].messages;
                if (affected(i)) messages.assign(output.begin() + starts[i], output.end());
                else output.insert(output.end(), messages.begin(), messages.end());
            }
        }
    };

    // Only stable IDs cross the revision boundary. Bind them to the current
    // parameter and analysis objects before propagating access requirements.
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

    struct exception_work {
        std::vector<std::size_t> bodies;
        std::vector<std::size_t> contracts;
        std::vector<node_id> queries;
    };

    struct memory_work {
        std::size_t bodies = 0;
        std::vector<std::size_t> summaries;
    };

    struct reused_bodies {
        std::unordered_map<std::size_t, inferred_contracts> contracts;
        decltype(compilation_unit_result::integer_values) integers;
    };

    // Index only failed proofs. A super call bypasses virtual overrides,
    // so keep failures in the implementation distinct from dispatch failures.
    enum class effect_failure { dispatch_only, body };
    using effect_failures = std::vector<std::unordered_map<std::size_t, effect_failure>>;

    // A single consumer with no inbound references can use the completed
    // results of its dependencies. All other revisions rebuild these entries.
    struct incremental_analysis {
        std::vector<unsigned char> static_imports;
        std::vector<std::vector<std::pair<type_symbol, bool>>> erased_inputs;
        pass_diagnostics receivers;
        std::vector<exception_work> exceptions;
        pass_diagnostics references, transfers, paths, purity, constants, memory, views;
        std::vector<memory_work> memory_files;
        std::array<effect_failures, 4> unproven;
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
            std::size_t symbols = 0;
            std::size_t nodes = 0;
        };
        std::vector<saved_evaluation> saved;
        std::optional<template_extension> extension;
        reused_bodies leaves;

        // A private specialization may add bodies to several files. Recheck
        // each provider as a unit so its local lifetime dependencies and diagnostics agree.
        lifetime_scope lifetime_files(std::optional<std::size_t> changed) const {
            if (extension) return {extension->consumer, &*extension};
            return {changed};
        }

        template<class Run>
        void update_lifetimes(pass_diagnostics& pass, compilation_context& context, std::optional<std::size_t>& changed, Run run) {
            auto scope = lifetime_files(changed);
            pass.update(context, scope.consumer, [&](auto) { run(scope); }, scope.extension);
            if (!scope.consumer) {
                changed.reset();
                extension.reset();
            }
        }
    };

    struct file_effects;
    struct analysis_functions;
    void check_purity(compilation_context& context, std::span<const file_effects> files, std::span<const symbol_id> flows, incremental_analysis& cache, std::optional<std::size_t> changed);
    void finish_control_flow(compilation_context& context, const analysis_functions& functions, std::size_t worker_count, std::optional<std::size_t> changed);
    void plan_runtime_checks(compilation_context& context, lifetime_scope scope);
    void infer_exceptions(compilation_context& context, incremental_analysis& cache, std::optional<std::size_t> changed, std::span<const symbol_id> resumable);
    void check_references(compilation_context& context, lifetime_scope scope);
    void check_borrow_requirements(compilation_context& context, const restricted_copies& restrictions, std::vector<borrow_sites>& sites, lifetime_scope scope, std::size_t worker_count = 0);
    void bind_lifetimes(compilation_context& context, const source_lookup& source, incremental_analysis& cache, std::optional<std::size_t>& changed);
    void check_lifetime_paths(compilation_context& context, incremental_analysis& cache, std::optional<std::size_t>& changed);
    struct analysis_functions;
    void evaluate_constants(compilation_context& context, const analysis_functions& functions, incremental_analysis& cache, std::optional<std::size_t>& changed, bool reuse_allocations, std::span<const symbol_id> inactive_assertions);
    void check_memory(compilation_context& context, incremental_analysis& cache, std::optional<std::size_t>& changed);
    void check_view_lifetimes(compilation_context& context, incremental_analysis& cache, std::optional<std::size_t>& changed);
}
