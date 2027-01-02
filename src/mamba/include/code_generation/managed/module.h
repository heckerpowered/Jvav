#pragma once

#include <code_generation/managed.h>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace mamba::managed {
    enum class opcode {
        null_reference, trap, constant, small_integer, load, store, load_static, store_static, call, thread_fence,
        new_array, load_element, store_element, array_length, load_text_unit, text_boundary, text_slice, double_to_bits, bits_to_double,
        duplicate, discard, to_float, to_double, truncate_i32, truncate_i64, widen, narrow, normalize, negate, complement, logical_not,
        add, subtract, multiply, divide, modulo, left_shift, right_shift, bit_and, bit_or, bit_xor,
        equal, unequal, less, less_equal, greater, greater_equal,
        allocate_bytes, load_memory, store_memory, copy_memory, element_address, checked_address,
        label, jump, if_true, if_false, ret, explicit_instruction
    };

    // Index refers to a constant, immediate, slot, field, method, order or label, depending on
    // the operation. Comparison instructions carry the type of the operands.
    struct instruction {
        opcode op;
        type_symbol type = type_symbol::void_type;
        std::size_t index = 0;
    };

    // Keep method-relative operands symbolic until after inline expansion.
    struct immediate { std::uint64_t bits; unsigned width; };
    enum class slot_access { load, store, increment, address };
    struct local_access {
        std::size_t slot;
        slot_access access;
        std::int32_t increment = 0;
        bool temporary = false; // Word offset after the JVM frame's declared locals.
    };
    struct pool_literal { std::size_t index; };
    struct array_shape { type_symbol type; unsigned dimensions; };
    // System.IntPtr is a metadata operand. Array dimensions use the same
    // representation as a declared element.
    struct metadata_type {
        enum class primitive { declared, native_integer };
        type_symbol type;
        primitive scalar;

        metadata_type(type_symbol type = type_symbol::void_type, primitive scalar = primitive::declared) : type(type), scalar(scalar) {}
        bool operator==(const metadata_type&) const = default;
        metadata_type array() const { return { array_of(type), scalar }; }
        metadata_type element() const { return { element_type(type), scalar }; }
        bool reference() const { return is_reference_type(type); }
    };
    enum class member_kind { field, method, signature };
    struct member_operand { member_kind kind; std::size_t index; };

    // The source instruction belongs to the compilation and survives layout
    // retries. Short-branch range errors are known only once labels are placed.
    struct branch_target {
        std::size_t label;
        unsigned width;
        std::size_t file;
        const assembly_instruction* source;
    };
    struct branch_limit : std::length_error {
        explicit branch_limit(const branch_target& target) : std::length_error("branch range"), target(target) {}
        branch_target target;
    };
    struct branch_table {
        // JVM tables start with the default label. CIL uses fallthrough.
        std::vector<std::size_t> labels;
        std::vector<std::int32_t> keys;
    };
    struct vm_instruction {
        std::uint16_t encoding;
        std::variant<std::monostate, immediate, local_access, pool_literal, branch_target, branch_table, metadata_type, array_shape, member_operand> operand;
    };

    enum class method_kind { function, file_initializer, type_initializer, host_import };

    struct method {
        std::string name;
        method_kind kind;
        type_symbol result;
        std::vector<type_symbol> parameters;
        std::vector<type_symbol> locals;
        std::vector<constant_value> constants;
        std::vector<instruction> code;
        std::size_t labels = 0;
        // Upper bound in JVM words, also sufficient for the CIL evaluation stack.
        std::size_t max_stack = 0;
        bool expanded_required_call = false;
        bool file_private = false;
        std::vector<vm_instruction> explicit_code;
        std::size_t temporary_words = 0;
        inline_policy inlining = inline_policy::none;
        // References the embedded source, independent of the import's link name.
        std::string_view wasm_instruction{};
    };

    // A method can overflow even if the rest of the output fits. Keep the
    // caller's index so a retry can preserve expansions in unrelated methods.
    struct method_limit : std::length_error {
        method_limit(std::size_t index, const method& body) : std::length_error("method size limit"), index(index) {
            if (body.expanded_required_call) caller = body.name;
        }
        std::size_t index;
        std::string caller;
    };

    struct module {
        std::string name;
        std::vector<type_symbol> fields;
        std::vector<method> methods;
    };

    std::u16string utf16(std::string_view value);
    std::string class_file(const module& program);
    std::string assembly(const module& program);
    std::string wasm(const module& program);
} // namespace mamba::managed
