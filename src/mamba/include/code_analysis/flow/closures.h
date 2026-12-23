#pragma once

#include <code_analysis/compilation.h>

namespace mamba::detail {
    // Track only values that actually meet. Two unrelated uses of the same
    // function type need not carry the same captures or change a native ABI.
    struct closure_plan {
        using key = std::size_t;
        struct producer {
            symbol_id function;
            std::size_t expression;
            std::size_t file;
            // Conversion of an existing closure value, not a fresh capture.
            type_symbol source_record = type_symbol::error;
        };
        struct family {
            type_symbol signature;
            std::vector<producer> producers;
            // Position 0 is the result. Higher positions are parameters.
            std::map<key, key> components;
            bool carries_environment = false;
            std::optional<template_source> native_use;
        };
        struct unit {
            std::map<key, key> bindings;
            std::map<key, key> values;
            std::map<key, key> calls;
            // Presence tests and type tests have Boolean results, but use the
            // representation of the function being tested.
            std::map<key, key> operations;
        };
        std::vector<family> families;
        std::vector<unit> units;
        std::vector<key> order;
        std::vector<key> captureless;
    };

    void analyze_closures(compilation_context& context);
    // Preserve source-level types and bindings in the interactive compiler.
    enum class closure_target { native, managed };
    std::unique_ptr<compilation_context> lower_closures(const compilation_context& source, closure_target target = closure_target::native);
}
