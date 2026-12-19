#pragma once

#include <code_generation/managed.h>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace mamba::managed {
    enum class opcode {
        constant, load, store, load_static, store_static, call, thread_fence,
        duplicate, discard, to_double, negate, complement, logical_not,
        add, subtract, multiply, divide, bit_and, bit_or, bit_xor,
        equal, unequal, less, less_equal, greater, greater_equal,
        label, jump, if_true, if_false, ret
    };

    // Index refers to a constant, slot, field, method, order or label, depending on
    // the operation. Comparison instructions carry the type of the operands.
    struct instruction {
        opcode op;
        type_symbol type = type_symbol::void_type;
        std::size_t index = 0;
    };

    enum class method_kind { function, file_initializer, type_initializer };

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
} // namespace mamba::managed
