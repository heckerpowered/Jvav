#pragma once

#include <code_analysis/binding/symbols.h>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mamba {
    struct compilation_context;
}

namespace mamba::proof {
    struct argument {
        std::string name;
        std::string value;
    };

    struct counterexample {
        std::vector<argument> inputs;
        std::string before;
        std::string after;
    };

    enum class verdict { equivalent, different, unknown };

    struct comparison {
        verdict status;
        std::string explanation;
        std::optional<counterexample> example{};
    };

    // Compares the domains and the observable results for every admitted
    // argument. Changes outside the supported effect model yield unknown.
    [[nodiscard]] comparison compare(const compilation_context& before, symbol_id previous,
                                     const compilation_context& after, symbol_id current);

    struct report {
        // Display the inferred conditions with redundant bounds removed.
        // Explicit conditions remain on the declaration.
        std::vector<comparison_contract> conditions;
        // Additional proved relations. These are display formulas, never
        // parsed back into source or used as unchecked assumptions.
        std::vector<std::string> ensures;
        std::vector<std::string> properties;
        std::vector<std::string> observations;
        std::string limitation;
    };

    enum class detail_level { hover, full };

    // Hover skips expensive self-comparisons. Neither mode mutates bindings.
    [[nodiscard]] report analyze(const compilation_context& context, symbol_id id, detail_level level = detail_level::full);

    // The source-level name omits implementation keys for private functions
    // and extension receivers. The view lives as long as the bound symbol.
    [[nodiscard]] std::string_view function_name(const compilation_context& context, symbol_id id);
    [[nodiscard]] std::string format_arguments(const std::vector<argument>& inputs);
} // namespace mamba::proof
