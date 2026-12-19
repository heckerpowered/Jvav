#pragma once

#include <code_analysis/binding/types.h>

#include <map>
#include <set>
#include <span>

namespace mamba {
    std::string path_name(std::string_view spelling);
    std::string qualify(std::string_view space, std::string_view name);
    std::string_view short_name(std::string_view name);

    struct namespace_scope {
        std::string name;
        std::vector<std::string> imports;

        // A qualified path is absolute. Current-namespace declarations take
        // precedence over imports. Never use import order to resolve a tie.
        template<class Table>
        auto lookup(const Table& entries, std::string_view path, bool& ambiguous) const {
            if (path.contains('.')) return entries.find(path);
            auto result = entries.find(qualify(name, path));
            if (result != entries.end()) return result;
            for (const auto& imported : imports) {
                const auto candidate = entries.find(qualify(imported, path));
                if (candidate == entries.end()) continue;
                if (result != entries.end() && result != candidate) {
                    ambiguous = true;
                    return entries.end();
                }
                result = candidate;
            }
            return result;
        }
    };

    struct enumeration {
        std::string name;
        std::vector<std::string> members;
        std::size_t file_index;
        std::size_t node_index;
        bool operator==(const enumeration&) const = default;
    };

    struct declaration_index {
        std::set<std::string, std::less<>> namespaces;
        std::map<std::string, type_symbol, std::less<>> types;
        std::vector<enumeration> enums;

        bool operator==(const declaration_index&) const = default;
        void collect(std::size_t index, std::string_view source, const syntax_tree& tree);
        type_symbol resolve(const namespace_scope& scope, std::string_view name, bool& ambiguous) const;
        const enumeration& definition(type_symbol type) const;
        std::string_view spelling(type_symbol type) const;
    };
} // namespace mamba
