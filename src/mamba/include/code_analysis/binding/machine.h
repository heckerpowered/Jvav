#pragma once

#include <code_analysis/binding/symbols.h>
#include <code_analysis/parser/machine.h>

#include <map>
#include <set>
#include <string>
#include <variant>
#include <vector>

namespace mamba {
    struct compilation_context;
    struct compilation_unit_result;
    struct bound_expression;
}

namespace mamba::machine {
    struct instruction_form {
        symbol_id function;
        std::size_t declaration;
    };

    struct instruction_call {
        instruction_form form;
        // Indexed by instruction operand. A result or temporary has no source argument.
        std::vector<std::optional<node_id>> arguments;
        std::optional<std::size_t> result;
    };

    bound_expression bind_instruction_call(const compilation_context& context, compilation_unit_result& file, node_id node, const call_expression& call, std::span<const instruction_form> candidates);

    struct record_definition {
        std::size_t file_index;
        std::string target;
        record syntax;
        std::vector<type_symbol> field_types;
    };

    struct overload_set {
        std::string base;
        std::map<std::string, std::vector<symbol_id>, std::less<>> functions;
        std::map<std::string, symbol_id, std::less<>> register_arrays;
        std::map<std::string, symbol_id, std::less<>> registers;
        std::map<std::string, type_symbol, std::less<>> records;
        type_symbol cpu_feature = type_symbol::error;
    };

    void index_functions(compilation_context& context);
    type_symbol value_type(std::string_view name);
    std::string member_key(std::string_view name, const function_declaration& fn);
    std::vector<symbol_id> lookup(const compilation_context& context, std::string_view target, std::string_view name);
    std::optional<symbol_id> lookup_register_array(const compilation_context& context, std::string_view target, std::string_view name);
    std::optional<symbol_id> lookup_register(const compilation_context& context, std::string_view target, std::string_view name);
    type_symbol cpu_feature_type(const compilation_context& context, std::string_view target);
    type_symbol lookup_record(const compilation_context& context, std::string_view target, std::string_view name);

    struct cpu_feature_set {
        type_symbol type;
        std::vector<bool> enabled; // Indexed by the target enum's ordinal.
    };

    // Only signatures and effects are needed before register allocation.
    // The selected function computes the program words with concrete operands.
    struct encoded_hook {
        std::size_t arity;
        symbol_id function;
        unsigned stack_peak = 0;
        unsigned inputs = 0;
        unsigned outputs = 0;
        bool selects_instructions = false;
    };

    inline constexpr std::string_view write_mode_type = "std.intrinsic.write_mode";
    inline constexpr std::string_view operation_type = "std.intrinsic.operation";

    struct binary_hook {
        token_kind operation;
        std::string_view integer, floating, upper;
    };

    // Binding and lowering share the same set of overridable operations.
    // An empty upper member limits the operation to one component.
    inline constexpr binary_hook binary_hooks[] = {
        { token_kind::plus, "add", "floating_add", "add_carry" },
        { token_kind::minus, "subtract", "floating_subtract", "subtract_borrow" },
        { token_kind::star, "multiply", "floating_multiply" },
        { token_kind::slash, "divide", "floating_divide" },
        { token_kind::percent, "remainder" },
        { token_kind::ampersand, "bit_and", {}, "bit_and" },
        { token_kind::pipe, "bit_or", {}, "bit_or" },
        { token_kind::hat, "bit_xor", {}, "bit_xor" },
        { token_kind::shift_left, "shift_left" },
        { token_kind::shift_right, "shift_right" },
        { token_kind::double_equals, "equal", "floating_equal" },
        { token_kind::bang_equals, "not_equal", "floating_not_equal" },
        { token_kind::less, "less", "floating_less" },
        { token_kind::less_equals, "less_equal", "floating_less_equal" },
        { token_kind::greater, "greater", "floating_greater" },
        { token_kind::greater_equals, "greater_equal", "floating_greater_equal" }
    };

    inline bool consumes_carry(std::string_view role) {
        return role == "add_carry" || role == "subtract_borrow";
    }

    inline bool is_storage_hook(std::string_view role) {
        return role == "copy" || role == "load" || role == "store" || role == "materialize";
    }

    enum class write_mode { preserving, zero_extending, sign_extending, undefined_upper };

    struct register_storage {
        std::string root;
        unsigned begin, end;
        std::optional<unsigned> encoding;
        // Only a low slice can affect higher bits of its immediate parent.
        std::optional<unsigned> parent_end;
        write_mode mode = write_mode::preserving;
        register_extent extent = register_extent::fixed;

        bool overlaps_until(const register_storage& other, unsigned limit) const {
            return root == other.root && begin < other.end && other.begin < limit;
        }

        bool overlaps(const register_storage& other) const {
            return overlaps_until(other, end);
        }

        bool writes_into(const register_storage& other) const {
            return overlaps_until(other, mode == write_mode::preserving ? end : parent_end.value());
        }
    };

    struct instruction_effects {
        std::vector<access> directions;
        std::vector<stack_action> stack;
        std::vector<name> reads, invalidates;
        std::map<std::size_t, write_mode> write_overrides;
        std::set<std::size_t> early;
        struct constraint {
            constraint_kind kind;
            std::size_t first, second;
            unsigned alignment;
        };
        std::vector<constraint> constraints;
        std::vector<memory_access> memory;
    };

    struct register_bank {
        std::string group;
        std::map<std::string, encoded_hook, std::less<>> hooks;
    };

    struct register_location {
        unsigned encoding, bits;
        // Includes this view and all other views that cannot be live with it.
        std::vector<std::size_t> conflicts;
    };

    struct register_file {
        unsigned stack_bits = 0;
        std::map<unsigned, register_bank> banks;
        std::map<std::string, unsigned, std::less<>> widths;
        std::vector<register_location> locations;
        // Array membership indexes register views, not their encodings.
        std::map<std::string, std::vector<std::size_t>, std::less<>> choices;
        std::map<std::string, std::vector<std::size_t>, std::less<>> temporary_choices;
        // Explicit operands may name views outside the allocation banks.
        std::map<std::string, std::set<std::string, std::less<>>, std::less<>> members;
        std::map<std::string, register_storage> registers;
        // An implicit input, such as a frame base, can stay live across the
        // entire image when no instruction can change its storage.
        std::set<std::string, std::less<>> mutable_implicit;

        unsigned component_bits(unsigned width) const {
            for (auto it = banks.rbegin(); it != banks.rend(); ++it) {
                if (width % it->first == 0) return it->first;
            }
            return 0;
        }

        unsigned slot_count(unsigned bits) const {
            return (bits + stack_bits - 1) / stack_bits;
        }
    };

    struct stack_layout {
        unsigned depth;
        unsigned locals;
    };

    struct target {
        unsigned data_bits;
        unsigned program_bits;
        std::variant<register_file, stack_layout> storage;
        std::string architecture;
        std::map<std::string, encoded_hook, std::less<>> hooks;
        std::map<std::string, symbol_id, std::less<>> members;
        std::map<std::pair<std::size_t, std::size_t>, instruction_effects> effects;
    };

    void bind_declarations(compilation_context& context);
}
