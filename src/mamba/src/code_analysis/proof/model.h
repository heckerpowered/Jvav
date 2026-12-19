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
        const std::string& name() const { return context[id].name; }
        const symbol& parameter(std::size_t i) const { return context[signature.parameters.at(i)]; }
        type_symbol type(std::size_t i) const { return std::get<parameter_symbol>(parameter(i).value).type; }
        const language_pack& language() const { return file.syntax.language; }
        const named_scalar* scalar(const symbol& item) const;
        std::size_t arity() const { return signature.parameters.size(); }
        bool effect_free() const;
    };

    using arguments = std::vector<word>;
    std::string display(const word& value, const diagram::model& model, type_symbol type);
    std::vector<argument> inputs_for(const function& fn, const arguments& inputs, const diagram::model& model);
    std::string_view spelling(token_kind operation);
    std::string limitation(const language_pack& language, incomplete cause);
    word constant(type_symbol type, std::uint64_t bits);
    word convert(const word& value, type_symbol type);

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
        struct path {
            block_id block;
            bit active;
            std::unordered_map<std::size_t, word> locals;
        };
        struct frame {
            const function& fn;
            const arguments& inputs;
            std::size_t depth;
        };

        integers& math;
        const function& root;
        std::size_t remaining_blocks = 512;
        std::size_t remaining_expressions = 8192;
        obligation goal;
        node_id site;

        bit condition(const comparison_contract& clause, const arguments& inputs, const word* result = nullptr);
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
        execution(integers& math, const function& fn, obligation goal = {}, node_id site = {});
        arguments parameters(unsigned copies = 1, unsigned copy = 0);
        bit domain(const function& fn, const arguments& inputs);
        word run(const arguments& inputs, bit domain);
    };
} // namespace mamba::proof
