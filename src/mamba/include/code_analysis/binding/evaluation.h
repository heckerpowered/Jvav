#pragma once

#include <code_analysis/compilation.h>

namespace mamba::detail {
    // A single expansion shares one evaluation budget, including all nested
    // calls. Only the machine encoder can supply a destination for emit.
    struct machine_encoding {
        std::function<void(unsigned, unsigned)> emit;
        std::function<void(symbol_id)> instruction;
    };

    struct instruction_selection {
        std::function<constant_value(operand_reference, operand_property)> inspect;
        std::function<void(std::span<const symbol_id>, std::span<const constant_value>)> record;
    };

    struct machine_expansion {
        const machine::target& target;
        std::variant<instruction_selection, machine_encoding> stage;
        const machine::cpu_feature_set& cpu_features;
        std::int32_t (*choose)(std::int32_t count) = nullptr;
    };

    constant_value expand_machine(const compilation_context& context, const machine_expansion& expansion, symbol_id member, std::span<const constant_value> arguments);

    // Invoke a bound function on constant arguments. The returned storage is
    // frozen and can be passed to a later evaluation without copying it.
    constant_value evaluate_function(const compilation_context& context, symbol_id entry, std::span<const constant_value> arguments);

    // Run after cross-file name resolution. Results are separate from local
    // constant folding because a callee body can change without a signature edit.
    void check_memory(compilation_context& context, std::size_t worker_count = 0);
    void check_view_lifetimes(compilation_context& context);
    bool contains_evaluation_storage(const constant_value& value);
    struct constant_iteration {
        node_id has_next, next;
    };

    constant_value template_constant(const compilation_context& context, const compilation_unit_result& file, node_id node, std::optional<symbol_id>* pending_body = nullptr, const constant_iteration* iteration = nullptr);
    // Completion can bind an intact condition while another function in
    // the same source is mid-edit. Callee files must still be valid.
    constant_value probe_constant(const compilation_context& context, const compilation_unit_result& file, node_id node, std::optional<symbol_id>* pending_body = nullptr, const constant_iteration* iteration = nullptr);
    struct analysis_functions;
    void evaluate_constants(compilation_context& context, const analysis_functions& functions, std::size_t worker_count = 0);
}
