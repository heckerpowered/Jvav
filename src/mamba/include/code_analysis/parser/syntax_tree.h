#pragma once

#include <code_analysis/lexer/lexer.h>

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace mamba {
    // Half-open byte range in the original file. Missing syntax has length zero.
    struct source_span {
        std::size_t offset;
        std::size_t length;

        [[nodiscard]] std::string_view text(std::string_view file) const {
            return file.substr(offset, length);
        }
    };

    // An index into one syntax_tree. Appending nodes never invalidates an ID.
    struct node_id {
        std::size_t index;
    };

    struct compilation_unit {
        std::vector<node_id> members;
    };

    struct namespace_directive {
        source_span name;
        bool is_import;
    };

    struct enum_declaration {
        source_span name;
        std::vector<source_span> members;
    };

    struct parameter {
        source_span name;
        source_span type;
    };

    enum class external_abi { c, system, invalid };

    struct external_declaration {
        // Declarations in the same extern block share the quoted ABI span.
        source_span abi_name;
        external_abi abi;
    };

    enum class inline_policy { none, preferred, required };

    struct function_declaration {
        source_span name;
        std::vector<parameter> parameters;
        std::optional<source_span> return_type;
        std::variant<node_id, external_declaration> implementation;
        // A source-level promise. Inferred purity of helpers does not change their declarations.
        bool declared_pure = false;
        inline_policy inlining = inline_policy::none;

        [[nodiscard]] const node_id* body() const { return std::get_if<node_id>(&implementation); }
        [[nodiscard]] const external_declaration* external() const {
            return std::get_if<external_declaration>(&implementation);
        }
    };

    struct variable_declaration {
        token_kind keyword;
        source_span name;
        std::optional<source_span> type;
        node_id initializer;
    };

    struct block_statement {
        std::vector<node_id> statements;
    };

    struct if_statement {
        node_id condition;
        node_id then_branch;
        std::optional<node_id> else_branch;
    };

    struct while_statement {
        node_id condition;
        node_id body;
    };

    struct do_while_statement {
        node_id body;
        node_id condition;
    };

    struct for_statement {
        node_id initializer;
        node_id condition;
        node_id update;
        node_id body;
    };

    struct break_statement {};
    struct continue_statement {};

    struct return_statement {
        std::optional<node_id> expression;
    };

    struct expression_statement {
        node_id expression;
    };

    // The enclosing node's span contains the name or the complete literal.
    struct name_expression {};

    struct qualified_name_expression {
        source_span qualifier;
        std::size_t dot_offset;
        source_span member;
    };

    struct literal_expression {
        // Plain strings reference the unquoted contents by offset. Strings with
        // escapes own the decoded bytes. Neither representation stores a view.
        std::variant<std::uint64_t, bool, source_span, std::string> value;
    };

    struct parenthesized_expression {
        node_id expression;
    };

    enum class instruction_kind { none, fence };

    struct call_expression {
        source_span name;
        std::vector<node_id> arguments;
        instruction_kind instruction = instruction_kind::none;
    };

    struct unary_expression {
        token_kind operation;
        node_id operand;
        source_span operator_span{};
    };

    struct binary_expression {
        node_id left;
        token_kind operation;
        node_id right;
        source_span operator_span{};
    };

    struct assignment_expression {
        node_id target;
        token_kind operation;
        node_id value;
        source_span operator_span{};
    };

    // Retain a child position after a lexical or syntax error.
    struct error_expression {};

    using syntax_value = std::variant<
        compilation_unit, namespace_directive, enum_declaration, function_declaration, variable_declaration,
        block_statement, if_statement, while_statement, do_while_statement, for_statement,
        break_statement, continue_statement, return_statement, expression_statement,
        name_expression, qualified_name_expression, literal_expression, parenthesized_expression, call_expression,
        unary_expression, binary_expression, assignment_expression, error_expression>;

    struct syntax_node {
        source_span span;
        syntax_value value;
    };

    struct syntax_tree {
        std::vector<syntax_node> nodes;
        node_id root{};

        [[nodiscard]] const syntax_node& operator[](node_id id) const {
            return nodes.at(id.index);
        }
    };
} // namespace mamba
