#include <code_analysis/binding/namespaces.h>

#include <algorithm>
#include <set>

namespace mamba {
    namespace {
        // Only the source signature participates in function type identity.
        type_symbol component(const declaration_index& declarations, const namespace_scope& scope, std::string_view name) {
            bool ambiguous = false;
            const auto type = declarations.resolve(scope, name, ambiguous);
            if (ambiguous || declarations.incomplete(type) || declarations.scalar(scope, name)) return type_symbol::error;
            if (function_value_type(type) || type == type_symbol::void_type) return type;
            return type_symbol::error;
        }

        type_symbol intern(declaration_index& declarations, const namespace_scope& scope, const pending_types::signature_reference& ref) {
            if (ref.abi == external_abi::invalid) return type_symbol::error;
            function_signature signature;
            signature.abi = ref.abi;
            signature.receiver = ref.receiver;
            signature.result = component(declarations, scope, ref.result);
            if (signature.result == type_symbol::error) return type_symbol::error;
            for (const auto& name : ref.parameters) {
                const auto type = component(declarations, scope, name);
                if (type == type_symbol::error || type == type_symbol::void_type) return type_symbol::error;
                signature.parameters.push_back(type);
            }
            const auto type = declarations.intern_signature(std::move(signature));
            if (ref.spelling.starts_with("extern\"") && !declarations.native_callback_type(type)) return type_symbol::error;
            return type;
        }
    }

    bool declaration_index::native_callback_type(type_symbol type) const {
        // A nested callback can hide a Jvav-only parameter behind a type alias.
        std::vector<type_symbol> pending{ type };
        std::set<type_symbol> visited;
        while (!pending.empty()) {
            const auto item = pending.back();
            pending.pop_back();
            if (!is_function_pointer(item)) {
                if (item != type_symbol::void_type && item != type_symbol::boolean && !has_native_scalar_layout(item)) return false;
                continue;
            }
            if (!visited.insert(item).second) continue;
            const auto& fn = signature(item);
            if (fn.receiver) return false;
            pending.push_back(fn.result);
            pending.insert(pending.end(), fn.parameters.begin(), fn.parameters.end());
        }
        return true;
    }

    type_symbol declaration_index::function_type(const function_signature& signature) const {
        const auto found = signature_types.find(signature);
        return found == signature_types.end() ? type_symbol::error : found->second;
    }

    type_symbol declaration_index::intern_signature(function_signature signature) {
        const auto id = static_cast<type_symbol>(first_function_type + signatures.size());
        const auto [entry, inserted] = signature_types.try_emplace(signature, id);
        if (inserted) signatures.push_back(std::move(signature));
        return entry->second;
    }

    callback_paths declaration_index::callback_requirements(const namespace_scope& scope, const std::string& spelling) const {
        if (spelling.ends_with('?') && !written_signatures.contains({ scope.file_index, spelling }))
            return callback_requirements(scope, spelling.substr(0, spelling.size() - 1));
        if (spelling.starts_with('(') && spelling.ends_with(')') && !written_signatures.contains({ scope.file_index, spelling }))
            return callback_requirements(scope, spelling.substr(1, spelling.size() - 2));
        if (spelling.starts_with("extern\"")) return { {} };
        if (const auto alias = named_type(scope, spelling)) return scalars[*alias].callbacks;
        const auto found = written_callbacks.find({ scope.file_index, spelling });
        return found == written_callbacks.end() ? callback_paths{} : found->second;
    }

    void declaration_index::resolve_signatures_and_aliases(pending_types& pending) {
        // Aliases and callback signatures can depend on each other across files.
        // Leave cycles and references to unpublished specializations pending.
        while (!pending.function_types.empty() || !pending.aliases.empty()) {
            const auto signatures_added = std::erase_if(pending.function_types, [&](const pending_types::signature_reference& ref) {
                const auto type = intern(*this, pending.scopes[ref.file_index], ref);
                if (type == type_symbol::error) return false;
                written_signatures.emplace(std::pair{ ref.file_index, ref.spelling }, type);
                callback_paths paths;
                auto append = [&](std::size_t position, const std::string& component) {
                    for (auto& path : callback_requirements(pending.scopes[ref.file_index], component)) {
                        path.insert(path.begin(), position);
                        paths.push_back(std::move(path));
                    }
                };
                append(0, ref.result);
                for (std::size_t i = 0; i < ref.parameters.size(); ++i) append(i + 1, ref.parameters[i]);
                if (!paths.empty()) written_callbacks.emplace(std::pair{ ref.file_index, ref.spelling }, std::move(paths));
                return true;
            });
            const auto aliases_added = std::erase_if(pending.aliases, [&](const auto& alias) {
                const auto& ref = alias.second;
                const auto& scope = pending.scopes[ref.file_index];
                bool ambiguous = false;
                const auto type = resolve(scope, ref.target, ambiguous);
                if (type == type_symbol::error || ambiguous) return false;
                auto& entry = scalars[alias.first];
                entry.base = type;
                entry.alias_of = scalar(scope, ref.target);
                entry.read_only = read_only_pointer(ref.target) || read_only_alias(scope, ref.target);
                entry.callbacks = callback_requirements(scope, ref.target);
                types.at(entry.name) = type;
                return true;
            });
            if (!signatures_added && !aliases_added) break;
        }
        for (const auto& ref : pending.functions) intern(*this, pending.scopes[ref.file_index], ref);
    }
} // namespace mamba
