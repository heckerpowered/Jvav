#pragma once

#include <boost/json.hpp>
#include <string>
#include <string_view>

namespace jvav::microsoft {
    // Resolve explicit imports by DLL and export. Only the bundled Windows
    // declarations may also use a header or an unambiguous SDK/DDI name.
    struct article {
        boost::json::object english, localized;
        std::string_view section(std::string_view name) const;
        std::string parameter(std::string_view label, std::size_t index, std::size_t count) const;
        std::string_view field(std::string_view name) const;
        const char* attribution() const;
    };

    article lookup(std::string_view key, bool chinese);
    article lookup_system(bool kernel, std::string_view category, std::string_view header, std::string_view name, bool chinese);
    void resolve_completion(boost::json::value& item);
} // namespace jvav::microsoft
