#pragma once

#include <code_analysis/binding/types.h>

#include <map>
#include <set>
#include <span>

namespace mamba {
    std::string path_name(std::string_view spelling);
    // In a normalized type name a final view qualifies the pointer slot.
    // A view followed by another star qualifies that star's pointee instead.
    inline bool read_only_pointer(std::string_view name) { return name.ends_with("*view"); }
    inline bool pointer_spelling(std::string_view name) { return name.ends_with('*') || read_only_pointer(name); }
    std::string qualify(std::string_view space, std::string_view name);
    std::string_view short_name(std::string_view name);
    // Generated C++ declarations share one source namespace. A qualified
    // spelling gets a distinct local identifier without flattening scopes.
    std::string cpp_import_name(std::string_view path);
    std::string cpp_import_spelling(std::string_view local);

    inline std::string private_name(std::string_view name, std::size_t file_index) {
        return std::string(name) + "$private" + std::to_string(file_index);
    }

    // All instances of a record template share the same member declarations.
    inline std::string method_key(std::string_view owner, std::string_view member) {
        return std::string(owner.substr(0, owner.find('<'))).append("$").append(member);
    }

    // Keep the receiver in a single path component so ordinary namespace
    // lookup also handles imports and file-private extensions.
    inline std::string extension_key(std::string_view member, type_symbol type, std::optional<std::size_t> scalar) {
        const auto receiver = scalar ? "scalar" + std::to_string(*scalar) : "type" + std::to_string(static_cast<std::size_t>(type));
        return "$ext$" + receiver + "$" + std::string(member);
    }

    inline std::string extension_key(std::string_view member, std::string_view record = {}) {
        std::string receiver(record);
        for (auto& c : receiver) if (c == '.') c = '$';
        return "$ext$record$" + receiver + "$" + std::string(member);
    }

    struct namespace_scope {
        std::string name;
        std::vector<std::string> imports;
        std::size_t file_index = 0;

        // A short qualifier denotes one directly imported namespace.
        std::string_view imported_namespace(std::string_view qualifier, bool& ambiguous) const;

        template<class Table>
        auto lookup_function(const Table& entries, std::string_view path, bool& ambiguous) const {
            auto local = lookup(entries, private_name(path, file_index), ambiguous);
            if (local != entries.end()) return local;
            auto found = lookup(entries, path, ambiguous);
            const auto dot = path.rfind('.');
            if (found != entries.end() || ambiguous || dot == path.npos) return found;
            const auto imported = imported_namespace(path.substr(0, dot), ambiguous);
            if (imported.empty()) return entries.end();
            return entries.find(qualify(imported, path.substr(dot + 1)));
        }

        // A qualified path is absolute. Current-namespace declarations take
        // precedence over imports. Never use import order to resolve a tie.
        template<class Table>
        auto lookup(const Table& entries, std::string_view path, bool& ambiguous) const {
            if (path.contains('.')) {
                const auto exact = entries.find(path);
                if (exact != entries.end() || !path.starts_with("cpp.") || !path.substr(4).contains('.')) return exact;
                return entries.find("cpp." + cpp_import_name(path.substr(4)));
            }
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
        // Zero denotes successful completion. Enum members occupy consecutive
        // codes, shared by all files in this compilation.
        std::int32_t first_exception = 1;
        bool operator==(const enumeration&) const = default;
    };

    struct storage_layout {
        std::size_t size = 0;
        std::size_t alignment = 1;
        std::vector<std::size_t> offsets{};
        bool explicit_padding = false;
        bool operator==(const storage_layout&) const = default;
    };

    inline bool native_field_type(type_symbol type) {
        if (is_fixed_array(type)) type = fixed_element(type);
        return has_layout(type) || type == type_symbol::boolean || is_enum_type(type) || is_struct_type(type);
    }

    struct native_type {
        std::string name;
        std::size_t file_index;
        std::size_t node_index;
        std::vector<std::pair<std::string, type_symbol>> fields;
        std::vector<field_access> access{};
        type_symbol span_pointer = type_symbol::error;
        bool opaque_class = false;
        bool incomplete = false;
        bool is_union = false;
        std::size_t alignment = 0;
        std::size_t packing = 0;
        storage_layout layout{};
        bool recursive = false;
        bool invalid_layout = false;
        type_symbol vector_element = type_symbol::error;
        type_symbol vector_allocator = type_symbol::error;
        bool closure_environment = false;
        bool implicit_copy = false;
        // Only the generated binding may assemble or inspect the owner/address pair.
        bool cpp_object() const {
            return name.starts_with("cpp.") && fields.size() == 2 &&
                fields[0].first == "_cpp_owner" && fields[1].first == "_cpp_address";
        }
        bool operator==(const native_type&) const = default;
    };

    // An explicit foreign convention constrains a use of a function type,
    // including higher-order parameters and results. An empty path denotes
    // the value itself, 0 selects its result and n+1 selects parameter n.
    using callback_paths = std::vector<std::vector<std::size_t>>;

    struct named_scalar {
        std::string name;
        type_symbol base;
        scalar_kind kind;
        std::optional<decimal_bound> lower, upper;
        std::size_t file_index, node_index;
        // Only aliases of a range or distinct type need a scalar identity.
        std::optional<std::size_t> alias_of{};
        callback_paths callbacks{};
        bool read_only = false;
        bool distinct() const { return kind == scalar_kind::distinct; }
        bool operator==(const named_scalar&) const = default;
    };

    struct function_signature {
        external_abi abi = external_abi::c;
        std::vector<type_symbol> parameters{};
        type_symbol result = type_symbol::void_type;

        auto operator<=>(const function_signature&) const = default;
    };

    constexpr bool function_type_spelling(std::string_view name) {
        return name.starts_with('(') || name.starts_with("extern\"");
    }

    // Names can refer to declarations in files collected later.
    struct pending_types {
        struct reference {
            std::size_t file_index;
            std::string target;
        };
        std::vector<namespace_scope> scopes;
        struct signature_reference {
            std::size_t file_index;
            std::string spelling;
            external_abi abi;
            std::vector<std::string> parameters;
            std::string result;
        };
        std::vector<signature_reference> function_types;
        std::vector<signature_reference> functions;
        std::map<std::size_t, reference> aliases;
        std::map<std::pair<std::size_t, std::size_t>, reference> fields;
    };

    struct declaration_index {
        std::vector<named_scalar> scalars;
        std::map<std::string, std::size_t, std::less<>> scalar_names;
        // Navigation follows the written name. Binding follows its target.
        std::optional<std::size_t> named_type(const namespace_scope& scope, std::string_view name) const;
        std::optional<std::size_t> scalar(const namespace_scope& scope, std::string_view name) const;
        std::set<std::string, std::less<>> namespaces;
        std::map<std::string, type_symbol, std::less<>> types;
        std::vector<enumeration> enums;
        std::vector<native_type> native_types;

        // Intern by resolved signature. Source spellings are scoped because
        // two files can import different types under the same short name.
        std::vector<function_signature> signatures;
        std::map<function_signature, type_symbol> signature_types;
        std::map<std::pair<std::size_t, std::string>, type_symbol> written_signatures;
        std::map<std::pair<std::size_t, std::string>, callback_paths> written_callbacks;
        callback_paths callback_requirements(const namespace_scope& scope, const std::string& spelling) const;
        const function_signature& signature(type_symbol type) const {
            return signatures.at(static_cast<std::size_t>(type) - first_function_type);
        }
        type_symbol function_type(const function_signature& signature) const;
        type_symbol intern_signature(function_signature signature);
        void resolve_signatures_and_aliases(pending_types& pending);
        bool read_only_alias(const namespace_scope& scope, std::string_view name) const;

        bool operator==(const declaration_index&) const = default;
        void collect(std::size_t index, std::string_view source, const syntax_tree& tree, pending_types& pending);
        void resolve_types(pending_types& pending);
        type_symbol resolve(const namespace_scope& scope, std::string_view name, bool& ambiguous) const;
        const enumeration& definition(type_symbol type) const;
        const native_type& native_definition(type_symbol type) const;
        bool borrowed_by_default(type_symbol type) const {
            if (!is_struct_type(type)) return is_class_type(type);
            const auto& record = native_definition(type);
            return !record.implicit_copy && !record.is_union && record.span_pointer == type_symbol::error;
        }
        bool incomplete(type_symbol type) const {
            if (is_fixed_array(type)) type = fixed_element(type);
            return is_struct_type(type) && native_definition(type).incomplete;
        }
        type_symbol vector_element(type_symbol type) const {
            return is_class_type(type) ? native_definition(type).vector_element : type_symbol::error;
        }
        type_symbol indexed_element(type_symbol type) const {
            auto element = type_symbol::error;
            if (is_array_type(type)) element = element_type(type);
            else if (is_fixed_array(type)) element = fixed_element(type);
            else if (const auto p = span_pointer(type); p != type_symbol::error) element = pointee(p);
            return pointer_to(element) != type_symbol::error && layout_of(element).size ? element : type_symbol::error;
        }
        bool has_mutable_fields(type_symbol type) const;
        bool borrows_region(type_symbol owner, type_symbol field) const;
        type_symbol span_pointer(type_symbol type) const {
            return is_struct_type(type) ? native_definition(type).span_pointer : type_symbol::error;
        }
        storage_layout layout_of(type_symbol type) const;
        void resolve_record_layouts();
        std::string spelling(type_symbol type) const;
    };
} // namespace mamba
