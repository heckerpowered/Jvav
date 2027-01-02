#pragma once

#include <code_analysis/compilation.h>
#include <limits>

namespace mamba {
    // Built-in failures have no source enum or payload. Catch-all handlers match them.
    inline constexpr exception_value import_failure{ type_symbol::void_type, 0 };
    inline constexpr exception_value empty_optional{ type_symbol::void_type, 1 };
    inline constexpr exception_value bad_cast{ type_symbol::void_type, 2 };
    inline constexpr exception_value check_failure{ type_symbol::void_type, 3 };
    inline constexpr auto import_failure_code = std::numeric_limits<std::int32_t>::max();

    // The code is local to a linked program. Zero means normal completion.
    struct exception_range {
        std::int32_t first;
        std::int32_t last;
        bool contains(std::int32_t code) const { return first <= code && code <= last; }
    };

    inline bool catches_all(const compilation_unit_result& file, std::optional<node_id> pattern) {
        if (!pattern) return true;
        const auto* value = file.expression_for(*pattern);
        return value && value->type == type_symbol::exception_type;
    }

    exception_range exception_pattern(const compilation_context& context, const compilation_unit_result& file, std::optional<node_id> pattern);
    exception_domain exception_filter(const compilation_context& context, const compilation_unit_result& file, std::optional<node_id> pattern);
    std::int32_t exception_code(const compilation_context& context, exception_value value);
    std::string exception_name(const compilation_context& context, exception_value value);

    enum class exception_property { name, type_name, member_name, domain, code, message };
    inline constexpr std::string_view exception_properties[] = { "name", "type_name", "member_name", "domain", "code", "message" };
    // Empty for user-defined exceptions and members without a library description.
    std::string_view exception_description(const compilation_context& context, exception_value value);
    std::string exception_text(const compilation_context& context, exception_value value, exception_property property);
    std::optional<exception_value> decode_exception(const compilation_context& context, std::int32_t code);

    template<class Visitor>
    void for_each_exception(const compilation_context& context, Visitor visit) {
        const auto& enums = context.declarations.enums;
        for (std::size_t i = 0; i < enums.size(); ++i) {
            const auto type = static_cast<type_symbol>(first_enum_type + i);
            for (std::size_t j = 0; j < enums[i].members.size(); ++j)
                visit(exception_value{ type, static_cast<std::int32_t>(j) });
        }
        for (auto value : { import_failure, empty_optional, bad_cast, check_failure }) visit(value);
    }

    namespace detail {
        // Effects of the operation itself, excluding evaluation of operands.
        exception_domain operation_exceptions(const compilation_context& context, const compilation_unit_result& file, node_id node, bool explicit_throw);
        std::string explain_noexcept(const compilation_context& context, const compilation_unit_result& file, node_id operand, bool nonthrowing);
        void plan_runtime_checks(compilation_context& context);
        void infer_exceptions(compilation_context& context, std::size_t worker_count = 0);
    }
}
