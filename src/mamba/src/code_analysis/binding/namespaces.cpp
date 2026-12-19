#include <code_analysis/binding/namespaces.h>

#include <algorithm>

namespace mamba {
    std::string path_name(std::string_view spelling) {
        std::string result(spelling);
        std::erase_if(result, [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; });
        return result;
    }

    std::string qualify(std::string_view space, std::string_view name) {
        if (space.empty()) return std::string(name);
        return std::string(space).append(".").append(name);
    }

    std::string_view short_name(std::string_view name) {
        return name.substr(name.rfind('.') + 1);
    }

    void declaration_index::collect(std::size_t index, std::string_view source, const syntax_tree& tree) {
        std::string space;
        for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
            const auto& value = tree[node].value;
            if (const auto* directive = std::get_if<namespace_directive>(&value)) {
                if (!directive->is_import) {
                    space = path_name(directive->name.text(source));
                    if (!space.empty()) namespaces.insert(space);
                }
                continue;
            }
            const auto* decl = std::get_if<enum_declaration>(&value);
            if (!decl || !decl->name.length) continue;
            auto name = qualify(space, decl->name.text(source));
            const auto type = static_cast<type_symbol>(first_enum_type + enums.size());
            if (!types.emplace(name, type).second) continue;
            auto& entry = enums.emplace_back(enumeration{ std::move(name), {}, index, node.index });
            for (const auto span : decl->members) entry.members.emplace_back(span.text(source));
        }
    }

    type_symbol declaration_index::resolve(const namespace_scope& scope, std::string_view name, bool& ambiguous) const {
        const auto builtin = lookup_type(name);
        if (builtin != type_symbol::error) return builtin;
        const auto found = scope.lookup(types, name, ambiguous);
        return found == types.end() ? type_symbol::error : found->second;
    }

    const enumeration& declaration_index::definition(type_symbol type) const {
        return enums.at(static_cast<std::size_t>(type) - first_enum_type);
    }

    std::string_view declaration_index::spelling(type_symbol type) const {
        if (is_enum_type(type)) return definition(type).name;
        for (const auto& builtin : builtin_types) {
            if (builtin.type == type) return builtin.name;
        }
        return "<error>";
    }
} // namespace mamba
