#pragma once

#include <code_analysis/compilation.h>
#include <unordered_set>

namespace mamba::detail {
    // A replacement matters when it contributes to the implementation's
    // namespace or one of its transitive imports. Include all translation
    // units of a namespace, since they can add overloads and specializations.
    template<class IsOriginal>
    bool original_library_dependencies(const compilation_context& context, const namespace_scope& root, IsOriginal original, std::span<const std::string_view> extra = {}) {
        std::unordered_set<std::string_view> visited;
        std::vector<std::string_view> pending(extra.begin(), extra.end());
        pending.push_back(root.name);
        while (!pending.empty()) {
            const auto name = pending.back();
            pending.pop_back();
            if (!visited.insert(name).second) continue;
            for (const auto& unit : context.files) {
                if (unit.scope.name != name) continue;
                if (!original(unit.scope.file_index)) return false;
                pending.insert(pending.end(), unit.scope.imports.begin(), unit.scope.imports.end());
            }
        }
        return true;
    }
}
