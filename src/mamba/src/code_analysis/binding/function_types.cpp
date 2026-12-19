#include <code_analysis/binding/namespaces.h>

#include <algorithm>

namespace mamba {
    namespace {
        // A callback has one native entry address and no hidden parameters.
        // Each source parameter must have a direct ABI representation.
        type_symbol component(const declaration_index& declarations, const namespace_scope& scope, std::string_view name) {
            bool ambiguous = false;
            const auto type = declarations.resolve(scope, name, ambiguous);
            if (ambiguous || declarations.scalar(scope, name)) return type_symbol::error;
            if (has_layout(type) || is_opaque_type(type) || type == type_symbol::boolean || type == type_symbol::void_type) return type;
            return type_symbol::error;
        }

        type_symbol intern(declaration_index& declarations, const namespace_scope& scope, const pending_types::signature_reference& ref) {
            if (ref.abi == external_abi::invalid) return type_symbol::error;
            function_signature signature;
            signature.abi = ref.abi;
            signature.result = component(declarations, scope, ref.result);
            if (signature.result == type_symbol::error) return type_symbol::error;
            for (const auto& name : ref.parameters) {
                const auto type = component(declarations, scope, name);
                if (type == type_symbol::error || type == type_symbol::void_type) return type_symbol::error;
                signature.parameters.push_back(type);
            }
            const auto id = static_cast<type_symbol>(first_function_type + declarations.signatures.size());
            const auto [entry, inserted] = declarations.signature_types.try_emplace(signature, id);
            if (inserted) declarations.signatures.push_back(std::move(signature));
            return entry->second;
        }
    }

    type_symbol declaration_index::function_type(const function_signature& signature) const {
        const auto found = signature_types.find(signature);
        return found == signature_types.end() ? type_symbol::error : found->second;
    }

    void declaration_index::resolve_function_types(pending_types& pending) {
        // A callback may mention a later alias, including one imported from
        // another file. A cycle never produces a callable type.
        while (!pending.function_types.empty()) {
            const auto progress = std::erase_if(pending.function_types, [&](const pending_types::signature_reference& ref) {
                const auto type = intern(*this, pending.scopes[ref.file_index], ref);
                if (type == type_symbol::error) return false;
                written_signatures.emplace(std::pair{ ref.file_index, ref.spelling }, type);
                return true;
            });
            if (!progress) break;
            std::erase_if(pending.aliases, [&](const auto& alias) {
                const auto& ref = alias.second;
                const auto found = written_signatures.find({ ref.file_index, ref.target });
                if (found == written_signatures.end()) return false;
                auto& scalar = scalars[alias.first];
                scalar.base = found->second;
                types.at(scalar.name) = found->second;
                return true;
            });
        }
        for (const auto& ref : pending.functions) intern(*this, pending.scopes[ref.file_index], ref);
    }
} // namespace mamba
