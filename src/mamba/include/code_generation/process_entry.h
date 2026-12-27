#pragma once

#include <code_analysis/compilation.h>

namespace mamba {
    // The process ABI is distinct from the source function ABI. Calls from
    // Jvav always target the original body, never its startup or cleanup.
    struct process_entry {
        symbol_id body;
        std::optional<symbol_id> arguments;
        std::vector<symbol_id> cleanup;
        bool returns_void;
    };

    // Lower process startup and reachable hosted functions to word operations.
    // Return no program for entries handled by the native ABI lowering path.
    [[nodiscard]] std::optional<std::string> lower_hosted_program(const compilation_context& context,
        symbol_id entry, std::span<const std::string_view> sources);

    inline std::optional<process_entry> plan_process_entry(const compilation_context& context, symbol_id entry) {
        if (context.find_function("main") != entry || !context.runtime_parameters(entry).empty() ||
            context.function_syntax(entry).external()) return {};
        const auto result = std::get<function_symbol>(context[entry].value).return_type;
        if (result != type_symbol::void_type && result != type_symbol::integer) return {};
        process_entry plan{entry, {}, {}, result == type_symbol::void_type};
        for (const auto& file : context.files) {
            if (file.main_arguments) plan.arguments = file.main_arguments;
            if (file.main_cleanup) plan.cleanup.push_back(*file.main_cleanup);
        }
        if (!plan.returns_void && !plan.arguments && plan.cleanup.empty()) return {};
        return plan;
    }
}
