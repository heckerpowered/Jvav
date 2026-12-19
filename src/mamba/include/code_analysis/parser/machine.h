#pragma once

#include <code_analysis/parser/syntax_tree.h>

#include <span>

namespace mamba {
    struct parse_result;
}

namespace mamba::machine {
    struct name {
        std::string text;
        source_span span;
    };

    struct slice {
        name parent;
        unsigned begin, end;
    };

    struct write_argument {
        std::vector<token> tokens;
        node_id expression{};
    };

    enum class register_extent { fixed, scalable, matrix };

    struct register_declaration {
        name id;
        unsigned bits = 0;
        std::optional<unsigned> encoding;
        std::optional<slice> alias;
        std::optional<write_argument> mode;
        source_span span{};
        node_id declaration{};
        register_extent extent = register_extent::fixed;
    };

    struct group {
        name id;
        std::vector<token> tokens;
        node_id initializer{};
        node_id declaration{};
    };

    enum class access { input, output, update, temporary };

    struct operand {
        name id, type;
        access direction;
        std::optional<write_argument> mode;
        bool early = false;
    };

    enum class constraint_kind { distinct, consecutive };

    struct register_constraint {
        constraint_kind kind;
        name first, second;
        unsigned alignment = 1;
    };

    struct memory_access {
        name base;
        unsigned bytes, alignment;
        bool writes;
        bool scalable = false;
    };

    struct invocation {
        name callee;
        std::vector<name> arguments;
    };

    struct body {
        // Tokens are released as soon as the statement parser consumes them.
        std::vector<token> tokens;
        std::optional<node_id> function;
    };

    struct hook {
        name id;
        std::vector<operand> parameters;
        std::vector<invocation> calls;
        bool overrides = false;
        bool is_final = false;
        source_span span{};
        std::optional<name> result;
        body code;
    };

    enum class architecture_kind { registers, stack };

    struct address_space {
        name id, type;
    };

    struct record_field {
        name id, type;
        bool read_only;
        source_span span;
    };

    struct record {
        name id;
        source_span span;
        std::vector<record_field> fields;
    };

    struct architecture {
        name id;
        source_span span;
        std::optional<name> base;
        std::optional<unsigned> stack_limit, local_limit;
        unsigned program_bits = 0;
        unsigned data_bits = 0;
        unsigned stack_bits = 0;
        std::vector<address_space> spaces;
        std::vector<record> records;
        std::vector<register_declaration> registers;
        std::vector<group> groups;
        std::vector<hook> hooks;
        bool complete = false;
    };

    struct bit_range {
        unsigned begin, end;
    };

    struct field {
        name value;
        bool encoding;
        unsigned shift;
        std::optional<node_id> placement;
        std::optional<bit_range> range;
    };

    struct word {
        unsigned bits;
        unsigned fixed = 0;
        std::vector<field> fields;
    };

    struct stack_action {
        bool push;
        name type;
    };

    struct instruction {
        name target, id;
        source_span span;
        std::vector<operand> operands;
        std::vector<word> words;
        std::vector<name> reads, invalidates;
        std::vector<stack_action> stack;
        body code;
        std::vector<register_constraint> constraints;
        std::vector<memory_access> memory;
    };

    struct declarations {
        std::vector<architecture> architectures;
        std::vector<instruction> instructions;
        // Includes an unfinished argument while the editor is waiting for ')'.
        std::vector<source_span> write_arguments;
    };

    void inspect_body(hook& member, const syntax_tree& tree, std::string_view source);
    void inspect_body(instruction& ins, syntax_tree& tree, std::string_view source);

    // Matching keys use explicit operand types in instruction order.
    std::string signature(const instruction& ins);
    std::string signature(const hook& member);
    std::string signature(const hook& hook, const invocation& call);
    unsigned width(std::string_view type);
    bool starts_declaration(std::string_view source, token first);
    void parse_declaration(parse_result& output, std::string_view source, std::span<const token> tokens);
}
