#pragma once

#include <code_analysis/conditional.h>
#include <boost/json.hpp>

namespace jvav {
    struct condition_view {
        mamba::definitions initial;
        mamba::conditional_source selection;
        // A whole-file conditional can exclude an implementation entirely.
        std::optional<unsigned> targets;
        std::vector<std::size_t> starts;

        // Without a target, retain a consistent binding view but only dim
        // regions and report directive failures common to all configurations.
        condition_view(std::string_view text, mamba::definitions values, std::optional<std::string_view> target, bool release, const mamba::language_pack& language);
        std::vector<mamba::line_range> inactive;
        // The suffix after the last directive is editable without choosing
        // another branch when it is active in every retained configuration.
        struct body {
            std::size_t line, offset;
            bool accepts(std::string_view text, std::size_t unchanged) const;
        };
        std::optional<body> plain_body() const;
        bool update_body(std::string_view text, std::size_t unchanged);
        bool select_line(std::size_t line);
        void diagnostics(boost::json::array& result, std::string_view text) const;
        void quick_fixes(boost::json::array& result, const boost::json::value& params, std::string_view text, bool chinese) const;
        std::optional<boost::json::array> complete(std::string_view text, const boost::json::value& position) const;

    private:
        std::vector<std::string> target_names;
        std::vector<mamba::conditional_source> alternatives;
    };

    mamba::definitions editor_definitions(const boost::json::value& settings);
}
