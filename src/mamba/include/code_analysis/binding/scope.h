#pragma once

#include <code_analysis/binding/symbols.h>

#include <string_view>
#include <unordered_map>

namespace mamba::detail {
    // A scope borrows spellings from the input file. The parent outlives its
    // children, and only symbol IDs escape into the completed compilation.
    class scope {
    public:
        scope() = default;
        explicit scope(const scope* parent) : parent(parent) {}

        void reserve(std::size_t additional) {
            names.reserve(names.size() + additional);
        }

        // Keep the first declaration available for recovery after a duplicate.
        [[nodiscard]] bool declare(std::string_view name, symbol_id id) {
            return names.emplace(name, id).second;
        }

        void bind_local(std::string_view name, symbol_id id) {
            names.insert_or_assign(name, id);
        }

        [[nodiscard]] std::optional<symbol_id> lookup(std::string_view name) const {
            for (auto current = this; current; current = current->parent) {
                const auto found = current->names.find(name);
                if (found != current->names.end()) {
                    return found->second;
                }
            }
            return std::nullopt;
        }

    private:
        const scope* parent = nullptr;
        std::unordered_map<std::string_view, symbol_id> names;
    };
} // namespace mamba::detail
