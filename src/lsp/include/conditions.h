#pragma once

#include <code_analysis/conditional.h>
#include <boost/json.hpp>

namespace jvav {
    struct condition_view {
        mamba::definitions initial;
        mamba::conditional_source selection;
        std::vector<std::size_t> starts;

        condition_view(std::string_view text, mamba::definitions values, const mamba::language_pack& language);
        void diagnostics(boost::json::array& result, std::string_view text) const;
        std::optional<boost::json::array> complete(std::string_view text, const boost::json::value& position) const;
    };

    mamba::definitions editor_definitions(const boost::json::value& settings);
}
