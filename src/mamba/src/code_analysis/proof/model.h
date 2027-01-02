#pragma once

#include "decision.h"
#include "verify.h"

#include <code_analysis/proof.h>

#include <span>
#include <unordered_map>

namespace mamba::proof {
    struct function {
        const compilation_context& context;
        symbol_id id;
        const function_symbol& signature;
        const function_declaration& syntax;
        const compilation_unit_result& file;

        function(const compilation_context& compilation, symbol_id symbol);
        std::string_view name() const { return function_name(context, id); }
        const symbol& parameter(std::size_t i) const { return context[signature.parameters.at(i)]; }
        type_symbol type(std::size_t i) const { return std::get<parameter_symbol>(parameter(i).value).type; }
        const language_pack& language() const { return file.syntax.language; }
        const named_scalar* scalar(const symbol& item) const;
        bool is_literal(node_id node) const;
        std::size_t arity() const { return signature.parameters.size(); }
        bool well_formed() const;
        bool effect_free() const;
        bool concrete() const;
        bool unrestricted_integer_parameters() const;
    };

    [[nodiscard]] std::optional<complexity_bounds> analyze_complexity(const function& fn, detail_level level);
    [[nodiscard]] bool constant_cost_without_heap(const function& fn);

    using arguments = std::vector<word>;
    std::string display(const word& value, const diagram::model& model, type_symbol type);
    arguments concrete_inputs(arguments inputs, const diagram::model& model);
    std::vector<argument> inputs_for(const function& fn, const arguments& inputs, const diagram::model& model);
    // Concrete boundary cases are a last chance to refute a claim.
    // Passing these cases never establishes a universal fact.
    std::vector<arguments> boundary_inputs(const function& fn);
    std::string_view spelling(token_kind operation);
    std::string limitation(const language_pack& language, incomplete cause);
    word constant(type_symbol type, std::uint64_t bits);
    word convert(const word& value, type_symbol type);
    bool same_polynomial(const function& before, const function& after);
    bool equivalent_sum(const function& loop, const function& formula);
    std::optional<std::string> sum_formula(const function& fn);
    std::vector<std::string> simplified_polynomials(const function& fn);
    bool polynomial_bound(const function& fn, node_id site, const comparison_contract& clause, const function* helper);
    enum class polynomial_result { unavailable, exact, may_wrap };
    polynomial_result infer_polynomial(const function& fn, report& output);
    struct linear_check {
        bool proved = false;
        arguments candidate;
    };
    linear_check linear_postcondition(const function& fn, node_id site, const comparison_contract& clause);

    struct proof_result {
        bool established;
        std::string explanation;
    };

    struct failure {
        bit predicate;
        std::optional<word> value;
    };

    struct wrap {
        source_span span;
        bit predicate;
        token_kind operation;
        word left, right, result;
        std::string describe(const diagram::model& model) const;
    };

    struct predicate {
        bit value;
        std::string text;
    };

    // Each query owns its diagram. Sharing within a query gives both versions
    // of a function the very same input bits, including signed high bits.
    class execution {
        friend struct euclidean_proof;
        friend struct loop_step;
        friend struct state_proof;
        bool bounded_calls = false;
        // For a single loop transition the quotient and remainder can be
        // independent symbols, subject only to exact division identities.
        struct abstract_division {
            word dividend, divisor, quotient, remainder;
        };
        std::span<const abstract_division> divisions;
        struct path {
            block_id block;
            bit active;
            std::unordered_map<std::size_t, word> locals;
        };
        struct frame {
            const function& fn;
            const arguments& inputs;
            std::size_t depth;
            const word* contract_result = nullptr;
            const arguments* fields = nullptr;
        };

        integers& math;
        const function& root;
        std::size_t remaining_blocks = 512;
        std::size_t remaining_expressions = 8192;
        unsigned contract_depth = 0;
        obligation goal;
        node_id site;
        // Set only for a replay with concrete arguments. A diagnostic can
        // then describe the actual path without retaining every symbolic path.
        std::vector<binding_note>* trace;
        std::vector<symbol_id>* dependencies = nullptr;

        bit condition(const function& owner, const comparison_contract& clause, const arguments& inputs, bit active, const word* result = nullptr);
        bit in_range(const named_scalar& range, const word& value);
        bool at(const frame& scope, node_id node, check kind) const;
        void check_range(const frame& scope, node_id node, bit active, const word& result);
        void remember_comparison(const frame& scope, token_kind op, const word& left, const word& right, bit result);
        word operate(const frame& scope, node_id node, node_id rhs, bit active, token_kind op, const word& left, const word& right);
        word invoke(const frame& scope, path& state, node_id node, const call_expression& call, unsigned depth);
        word evaluate(const frame& scope, path& state, node_id node, unsigned depth);
        word execute(const frame& scope, bit domain);

    public:
        bool observed = false;
        bool has_arithmetic = false;
        bool may_wrap = false;
        std::vector<wrap> wraps;
        std::vector<predicate> predicates;
        execution(integers& math, const function& fn, obligation goal = {}, node_id site = {},
                  std::vector<binding_note>* trace = nullptr);
        void record_dependencies(std::vector<symbol_id>& calls) { dependencies = &calls; }
        arguments parameters(unsigned copies = 1, unsigned copy = 0);
        bit domain(const function& fn, const arguments& inputs, bool inferred = true, bit active = 1);
        word run(const arguments& inputs, bit domain);
        proof_result explain_at(const control_flow_graph& graph, const control_flow_graph::query_point& point, binding_diagnostic& diagnostic);
    };
} // namespace mamba::proof
