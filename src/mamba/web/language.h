#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace jvav {
    struct source_part {
        std::string_view name;
        std::string_view text;
    };

    // The playground represents a small project in one editable document.
    // Names are diagnostic labels only. No host paths are opened.
    inline std::vector<source_part> split_sources(std::string_view source) {
        constexpr std::string_view marker = "\n// file: ";
        std::vector<source_part> result;
        std::string_view name = "main.jvav";
        for (;;) {
            const auto pos = source.find(marker);
            const auto end = pos == source.npos ? source.npos : source.find('\n', pos + marker.size());
            if (end == source.npos) break;
            result.push_back({ name, source.substr(0, pos) });
            name = source.substr(pos + marker.size(), end - pos - marker.size());
            source.remove_prefix(end + 1);
        }
        result.push_back({ name, source });
        return result;
    }

    // One document and incremental analysis per language worker. The caller
    // sends the method and parameters of an LSP message, without transport IDs.
    std::string language_request(std::string_view message);
}
