#pragma once

#include <code_analysis/binding/expressions.h>

#include <map>
#include <set>
#include <span>

namespace mamba {
    std::string path_name(std::string_view spelling);
    std::string applied_type_name(source_span name, std::span<const template_pattern> patterns, std::string_view source);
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

    // Only the runtime can call a destructor. '$' cannot occur in a source identifier.
    inline constexpr std::string_view destructor_name = "$deinit";
    inline constexpr std::string_view constructor_name = "$constructor";
    inline constexpr std::string_view field_defaults_name = "$fields";

    inline std::string_view method_name(const function_declaration& fn, std::string_view source) {
        if (!fn.accessor_name.empty()) return fn.accessor_name;
        if (fn.destructor) return destructor_name;
        if (fn.constructor == constructor_kind::copy) return "$copy";
        if (fn.constructor == constructor_kind::move) return "$move";
        if (fn.constructor == constructor_kind::field_defaults || fn.constructor == constructor_kind::inherited_fields) return field_defaults_name;
        if (fn.constructor != constructor_kind::none) return constructor_name;
        return fn.name.text(source);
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
            return find_qualified(entries, imported, path.substr(dot + 1));
        }

        // An enum case may name its enclosing type through an import.
        // Only the last component belongs to the case.
        template<class Table>
        auto lookup_type_path(const Table& entries, std::string_view path, bool& ambiguous) const {
            auto found = lookup(entries, path, ambiguous);
            if (found != entries.end() || ambiguous || path.find('.') == path.npos || path.find('.') != path.rfind('.')) return found;
            return lookup_relative(entries, path, ambiguous);
        }

        // A qualified path is absolute. Current-namespace declarations take
        // precedence over imports. Never use import order to resolve a tie.
        template<class Table>
        auto lookup(const Table& entries, std::string_view path, bool& ambiguous) const {
            if (entries.empty()) return entries.end();
            if (path.contains('.')) {
                const auto exact = entries.find(path);
                if (exact != entries.end() || !path.starts_with("cpp.") || !path.substr(4).contains('.')) return exact;
                return entries.find("cpp." + cpp_import_name(path.substr(4)));
            }
            return lookup_relative(entries, path, ambiguous);
        }

    private:
        // Transparent lookup only needs the qualified spelling for the
        // duration of find. Long generated names still use the full spelling.
        template<class Table>
        static auto find_qualified(const Table& entries, std::string_view space, std::string_view path) {
            if (space.empty()) return entries.find(path);
            char key[128];
            if (space.size() + 1 + path.size() > sizeof(key)) return entries.find(qualify(space, path));
            space.copy(key, space.size());
            key[space.size()] = '.';
            path.copy(key + space.size() + 1, path.size());
            return entries.find(std::string_view(key, space.size() + 1 + path.size()));
        }

        template<class Table>
        auto lookup_relative(const Table& entries, std::string_view path, bool& ambiguous) const {
            auto result = find_qualified(entries, name, path);
            if (result != entries.end()) return result;
            for (const auto& imported : imports) {
                const auto candidate = find_qualified(entries, imported, path);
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
        type = inline_element(type);
        return is_descriptor(type) || (owns_handle(type) && !contains_string_view(type)) || has_layout(type) || type == type_symbol::boolean || type == type_symbol::exception_type || is_enum_type(type) || is_struct_type(type);
    }

    struct enum_variant {
        std::string name;
        std::size_t arity;
        bool operator==(const enum_variant&) const = default;
    };

    struct mapped_field {
        std::string name;
        type_symbol type;
        std::size_t storage;
        std::size_t declaration;
        std::vector<storage_step> path{};
        type_symbol bit_storage = type_symbol::error;
        unsigned bit_offset = 0;
        bool operator==(const mapped_field&) const = default;
    };

    struct float_format {
        std::int32_t width;
        std::int32_t exponent;
        bool operator==(const float_format&) const = default;

        // Software division reserves four words for the shifted numerator.
        bool supported() const {
            return width >= 4 && width <= static_cast<int>(max_integer_width / 4) &&
                   exponent >= 2 && exponent <= 60 && exponent <= width - 2;
        }
        type_symbol builtin() const {
            if (width == 32 && exponent == 8) return type_symbol::single;
            if (width == 64 && exponent == 11) return type_symbol::real;
            return type_symbol::error;
        }
    };

    enum class frame_kind { none, awaitable, coroutine, generator, async_generator, generator_iterator, async_generator_iterator };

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
        bool closure_environment = false;
        bool is_interface = false;
        std::vector<type_symbol> implemented_interfaces{};
        type_symbol base = type_symbol::error;
        bool final_ = false;
        bool abstract = false;
        bool polymorphic = false;
        bool has_derived = false;
        bool object = false;
        std::vector<variance> variances{};
        std::vector<template_argument> type_arguments{};
        frame_kind frame = frame_kind::none;
        std::optional<float_format> binary_format{};
        bool hierarchy() const { return base != type_symbol::error || has_derived || polymorphic; }
        bool erased() const { return object || is_interface; }
        bool implicit_copy = false;
        special_member copy = special_member::implicit;
        special_member move = special_member::implicit;
        bool explicit_copy = false;
        bool has_destructor = false;
        std::vector<std::vector<initialization_step>> field_initializers{};
        // A sum stores one active case at a shared payload offset. A
        // standalone case record stores its own fields without a tag.
        std::vector<enum_variant> variants{};
        std::string enum_owner{};
        std::size_t variant_index = 0;
        std::vector<std::size_t> enum_parameters{};
        std::vector<member_visibility> visibility{};
        // Only the generated binding may assemble or inspect the owner/address pair.
        bool cpp_object = false;
        bool reference(std::size_t index) const { return index < access.size() && reference_field(access[index]); }
        type_symbol storage_type(std::size_t index) const {
            return reference(index) ? pointer_to(type_symbol::void_type) : fields.at(index).second;
        }
        std::vector<mapped_field> mapped_fields{};
        std::map<std::string, std::size_t, std::less<>> properties{};
        // A concrete lambda has a unique record identity and a separately
        // interned call signature. Its declaration site identifies the body.
        type_symbol closure_signature = type_symbol::error;
        bool deferred = false;
        bool memoized = false;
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
        // Only aliases of a range need a separate constraint.
        std::optional<std::size_t> alias_of{};
        callback_paths callbacks{};
        bool read_only = false;
        std::vector<template_argument> type_arguments{};
        bool distinct() const { return kind == scalar_kind::distinct; }
        bool operator==(const named_scalar&) const = default;
    };

    struct function_signature {
        external_abi abi = external_abi::c;
        std::vector<type_symbol> parameters{};
        type_symbol result = type_symbol::void_type;
        bool receiver = false;

        auto operator<=>(const function_signature&) const = default;
    };

    constexpr bool function_type_spelling(std::string_view name) {
        if (name.starts_with('(') || name.starts_with("extern\"")) return true;
        const auto dot = name.find(".(");
        if (dot == name.npos) return false;
        // A receiver function nested in a template argument does not
        // change the enclosing record into a function type.
        std::size_t depth = 0;
        for (const auto c : name.substr(0, dot)) {
            if (c == '<') ++depth;
            else if (c == '>' && depth) --depth;
        }
        return depth == 0;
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
            bool receiver = false;
        };
        std::vector<signature_reference> function_types;
        std::vector<signature_reference> functions;
        std::map<std::size_t, reference> aliases;
        std::map<std::pair<std::size_t, std::size_t>, reference> fields;
        std::size_t worker_count = 0;
    };

    // Per-file inputs can be gathered before global type IDs exist.
    struct file_declarations {
        namespace_scope scope;
        std::vector<token_kind> operators;
        std::vector<node_id> type_directives;
        std::vector<pending_types::signature_reference> function_types;
        std::vector<pending_types::signature_reference> functions;

        file_declarations(std::size_t index, std::string_view source, const syntax_tree& tree);
    };

    struct declaration_index {
        declaration_index();
        std::optional<float_format> floating_format(type_symbol type) const;
        std::set<token_kind> overloaded_operators;
        std::vector<named_scalar> scalars;
        const named_scalar& distinct_definition(type_symbol type) const { return scalars.at(distinct_index(type)); }
        type_symbol representation(type_symbol type) const {
            if (type == type_symbol::exception_type) return type_symbol::integer;
            return is_distinct_type(type) ? distinct_definition(type).base : type;
        }
        std::map<std::string, std::size_t, std::less<>> scalar_names;
        std::set<std::string, std::less<>> scalar_short_names;
        // Navigation follows the written name. Binding follows its target.
        std::optional<std::size_t> named_type(const namespace_scope& scope, std::string_view name) const;
        std::optional<std::size_t> scalar(const namespace_scope& scope, std::string_view name) const;
        std::set<std::string, std::less<>> namespaces;
        std::set<std::string, std::less<>> primitive_namespaces;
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
        type_symbol callable_type(type_symbol type) const {
            if (is_function_pointer(type)) return type;
            return is_struct_type(type) ? native_definition(type).closure_signature : type_symbol::error;
        }
        type_symbol deferred_result(type_symbol type) const {
            if (!is_struct_type(type) || !native_definition(type).deferred) return type_symbol::error;
            return signature(native_definition(type).closure_signature).result;
        }
        bool native_callback_type(type_symbol type) const;
        type_symbol function_type(const function_signature& signature) const;
        type_symbol intern_signature(function_signature signature);
        void publish_signature(const pending_types& pending, const pending_types::signature_reference& ref, type_symbol type);
        void resolve_signatures_and_aliases(pending_types& pending);
        bool read_only_alias(const namespace_scope& scope, std::string_view name) const;

        bool operator==(const declaration_index&) const = default;
        void collect(std::size_t index, std::string_view source, const syntax_tree& tree, pending_types& pending);
        void publish(file_declarations&& file, std::string_view source, const syntax_tree& tree, pending_types& pending, bool cpp_binding = false);
        void resolve_types(pending_types& pending);
        type_symbol resolve(const namespace_scope& scope, std::string_view name, bool& ambiguous) const;
        const enumeration& definition(type_symbol type) const;
        const native_type& native_definition(type_symbol type) const;
        type_symbol awaited_type(type_symbol type) const { return handle_argument(type, frame_kind::awaitable); }
        type_symbol coroutine_result(type_symbol type) const { return handle_argument(type, frame_kind::coroutine); }
        type_symbol async_generator_element(type_symbol type) const { return handle_argument(type, frame_kind::async_generator); }
        type_symbol generator_element(type_symbol type) const {
            if (auto value = async_generator_element(type); value != type_symbol::error) return value;
            return handle_argument(type, frame_kind::generator);
        }

        type_symbol body_result(type_symbol type) const {
            if (const auto result = awaited_type(type); result != type_symbol::error) return result;
            if (generator_element(type) != type_symbol::error) return type_symbol::void_type;
            return coroutine_result(type);
        }

        type_symbol handle_argument(type_symbol type, frame_kind kind) const {
            if (!is_class_type(type)) return type_symbol::error;
            const auto& record = native_definition(type);
            if (record.frame != kind || record.type_arguments.size() != 1)
                return type_symbol::error;
            return record.type_arguments.front().type;
        }
        native_type& mutable_definition(type_symbol type) {
            const auto base = is_class_type(type) ? first_class_type : first_struct_type;
            return native_types.at(static_cast<std::size_t>(type) - base);
        }
        bool subtype(type_symbol type, type_symbol target) const;
        // The declared interface instance before any in/out conversion, or error.
        type_symbol implemented_interface(type_symbol type, type_symbol target) const;
        bool derives(type_symbol type, type_symbol base) const;
        bool reference_conversion(type_symbol from, type_symbol to) const {
            return from == to || (((is_class_type(from) && is_class_type(to)) || (erased(from) && erased(to))) && subtype(from, to));
        }
        bool erased(type_symbol type) const { return is_struct_type(type) && native_definition(type).erased(); }
        bool polymorphic_base(type_symbol type) const {
            if (!is_struct_type(type)) return false;
            const auto& record = native_definition(type);
            return record.polymorphic && record.has_derived;
        }
        type_symbol field_owner(type_symbol type, std::string_view member) const;
        bool can_erase(type_symbol concrete, type_symbol interface_type) const {
            return erased(interface_type) && subtype(concrete, interface_type);
        }
        bool is_data_enum(type_symbol type) const {
            return is_struct_type(type) && !native_definition(type).variants.empty();
        }
        bool is_variant(type_symbol type) const {
            return is_struct_type(type) && !native_definition(type).enum_owner.empty();
        }
        bool has_enumerator_name(type_symbol type) const {
            return is_enum_type(type) || is_data_enum(type) || is_variant(type);
        }
        bool has_enumerator(type_symbol type, std::string_view member) const;
        std::size_t enumerator_count(type_symbol type) const;
        std::string_view enumerator_name(type_symbol type, std::size_t ordinal) const;
        bool accepts_variant(type_symbol parent, type_symbol type) const {
            if (!is_data_enum(parent) || !is_variant(type)) return false;
            const auto index = native_definition(type).variant_index;
            const auto& cases = native_definition(parent).fields;
            return index < cases.size() && cases[index].second == type;
        }
        type_symbol variant_owner(const namespace_scope& scope, std::string_view path) const;
        bool contains_reference(type_symbol type) const;
        bool needs_drop(type_symbol type) const;
        bool trivial_operation(type_symbol type, lifetime_operation operation) const;

        struct field_order {
            // Stored fields with a nontrivial lifetime, in construction order.
            std::vector<std::size_t> fields;
            std::size_t index_bytes = 0;
            std::size_t bytes() const { return fields.size() * index_bytes; }
        };
        field_order initialization_order(type_symbol type) const;
        bool can_copy(type_symbol type, bool explicit_use = false) const;
        bool inline_erased(type_symbol type) const {
            if (owns_handle(type)) return true;
            const auto layout = layout_of(type);
            return layout.size <= sizeof(void*) && layout.alignment <= alignof(void*) && !indirect_result(type);
        }
        bool can_move(type_symbol type) const;
        bool custom_move(type_symbol type) const;
        bool indirect_result(type_symbol type) const;
        bool incomplete(type_symbol type) const {
            type = inline_element(type);
            return is_struct_type(type) && native_definition(type).incomplete;
        }
        bool has_mutable_fields(type_symbol type) const;
        bool contains_pointer(type_symbol type) const;
        bool borrows_region(type_symbol owner, type_symbol field) const;
        type_symbol span_pointer(type_symbol type) const {
            return is_struct_type(type) ? native_definition(type).span_pointer : type_symbol::error;
        }
        storage_layout layout_of(type_symbol type) const;
        // Public layout queries also describe text values which may not be
        // addressable through the ordinary storage operations.
        storage_layout value_layout(type_symbol type) const {
            if (is_text(type)) return { sizeof(void*) * (is_string_view(type) ? 2 : 1), alignof(void*) };
            return layout_of(type);
        }
        std::size_t storage_offset(std::span<const storage_step> path) const;
        void resolve_record_layouts();
        std::string spelling(type_symbol type) const;
    };
} // namespace mamba
