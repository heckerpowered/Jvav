#pragma once

#include <mamba.h>
#include <cpp_headers.h>
#include <code_analysis/assembly.h>
#include <code_analysis/binding/access.h>
#include <code_analysis/binding/extension_probe.h>
#include <instructions.h>

#include <boost/json.hpp>

#include <functional>
#include <memory>
#include <set>
#include <span>
#include <unordered_map>

namespace jvav {
    namespace json = boost::json;

    using source_text = std::shared_ptr<const std::string>;

    struct buffer {
        source_text text;
        std::int64_t version;
        std::optional<json::array> published;
    };

    struct source_index {
        mamba::namespace_scope scope;
        bool entry_point = false;
        bool declares_types = false;
        bool extensions = false;
        bool open_receiver = false;
        std::set<std::string, std::less<>> qualified_namespaces{};
        unsigned targets = 0;
        bool default_hash = false;
        // Live buffers use offsets into the same revision, never views into
        // an editor string that may already have been replaced. A missing
        // list means this source cannot safely be excluded by spelling.
        std::optional<std::vector<mamba::source_span>> preview_names;
        std::set<std::string, std::less<>> preview_qualifiers;
    };

    unsigned source_targets(std::string_view text);
    std::shared_ptr<const source_index> index_source(std::string_view text);

    struct library_signature {
        std::size_t offset;
        unsigned targets;
        std::string_view name, compact, dot;
        bool unsafe_call;
        // ID-independent proof output for providers bound without bodies.
        std::string_view hover, mathematics, complexity;
    };

    struct library_exclusion {
        std::string_view receiver, function;
        unsigned targets;
    };

    // Offsets refer to the immutable bundled header. Its generated, single-line
    // declarations already contain the exact completion label and detail.
    struct library_constant {
        unsigned offset, length, name_length, detail_length;
    };

    // Labels are searched without touching the serialized completion items.
    // Each item has a shared English payload and an optional localized variant.
    struct library_name {
        unsigned label, length, item, localized, end, targets;
        bool unsafe_call, instruction;
        unsigned char kind;
    };

    struct signature_index {
        std::span<const library_signature> entries{};
        unsigned target = 0;
        std::span<const library_exclusion> exclusions{};
        std::span<const library_constant> constants{};
        std::string_view original{};
        bool static_imports_only = false;
    };

    struct library_page {
        std::span<const library_name> names{};
        std::string_view labels{}, items{};
        unsigned target = 0;
        std::size_t first = 0;
    };

    struct document {
        source_text saved;
        std::optional<buffer> editor;
        std::shared_ptr<const source_index> index;
        std::string project;
        bool index_only = false;
        signature_index signatures{};
        library_page completions{};

        source_text selected;
        const source_text& original() const { return editor ? editor->text : saved; }
        const source_text& text() const { return selected ? selected : original(); }
    };

    using documents = std::map<std::string, document, std::less<>>;
    class header_index;

    // Returns no endpoints for nonintegers and widths above 64 bits.
    mamba::integer_flow::bounds integer_type_bounds(mamba::type_symbol type);

    class analysis {
        struct import_candidate {
            std::string space;
            std::shared_ptr<const json::object> item;
            bool workspace = false;
        };

        struct import_insertion {
            enum class encoding { full, shared, pattern };
            json::object range;
            std::string before, after;
            encoding format = encoding::full;
            void attach(json::object& item, std::string_view space, std::optional<std::size_t> origin = {}) const;
            bool append_matches(json::array& items, std::span<const import_candidate> candidates, std::string_view word) const;
        };

        struct instruction_catalog {
            bool chinese = false;
            std::string_view localized(std::string_view english) const;
            std::string_view description(const instruction_reference& entry) const;
            std::string reference_markdown(const instruction_reference& entry, bool include_encoding) const;
            std::string description(const mamba::assembly_opcode& op, bool include_encoding = false) const;
            json::object assembly_completion(const mamba::namespace_scope& scope, const mamba::assembly_opcode& op, const import_insertion& insertion) const;
            bool suggest_assembly(json::array& items, const mamba::namespace_scope& scope, std::string_view word, const import_insertion& insertion) const;
            json::value references(std::string_view prefix, const mamba::namespace_scope* statement, const import_insertion& insertion, const json::object& replace, json::array items = {}) const;
        };

        enum class receiver_storage { unknown, temporary, read_only, writable, volatile_object };
        struct receiver_argument {
            mamba::type_symbol type;
            std::optional<std::size_t> scalar{};
            receiver_storage storage = receiver_storage::unknown;
            mamba::constant_value constant{};
            bool safe_context = false;
            std::optional<mamba::symbol_id> caller{};
        };
        struct member_key {
            std::string type;
            receiver_storage storage;
            std::string integer;
            bool safe_context;
            std::optional<std::size_t> caller_offset{};
            auto operator<=>(const member_key&) const = default;
        };

    public:
        using purpose = mamba::incremental_compilation::purpose;
        explicit analysis(const mamba::language_pack& language, purpose target = purpose::editor);
        using token_consumer = std::function<void(const std::string&, json::array)>;
        // Observers run synchronously on the background compiler thread.
        // Only the checked phase has a complete set of diagnostics.
        enum class project_phase { bound, checked };
        // Returning false after checks defers occurrence indexing until
        // the next update. The worker must not publish that snapshot.
        using project_observer = std::function<bool(project_phase)>;
        std::optional<json::array> bound_tokens(std::size_t index);
        void update(const documents& inputs, std::string_view edited_uri = {}, const token_consumer& on_tokens = {}, const std::function<void()>& check_current = {}, const project_observer& observe = {});
        void configure_headers(const documents& inputs, std::span<const std::string> flags, std::string_view project, std::span<const std::string> nested_projects);
        static bool needs_headers(const documents& inputs);
        std::unique_ptr<analysis> header_preview(const mamba::language_pack& language) const;
        void update_preview(documents& inputs, const mamba::language_pack& language, std::string_view edited_uri);
        static std::string_view text_before_cursor(std::string_view text, const json::value& params);
        static std::string preview_prefix(std::string_view text, const json::value& params);
        static std::optional<std::string> preview_qualifier(std::string_view text, const json::value& params);
        void select_member_sources(documents& inputs, const std::string& uri, std::string_view qualifier);
        // True if a longer prefix can promote a candidate outside this list.
        bool select_preview_sources(documents& inputs, const std::string& uri, std::string_view prefix);
        enum class header_language { c, cpp };
        void load_system_paths(header_language mode, const mamba::language_pack& language);
        void update_with_headers(documents& inputs, const mamba::language_pack& language, std::span<const std::string> flags, const token_consumer& on_tokens = {}, const std::function<void()>& check_current = {}, const project_observer& observe = {});
        bool headers_changed(const json::array& changes, bool invalidate_index = true);

        static json::object capabilities();
        static std::optional<std::string_view> builtin_source(std::string_view uri);
        std::span<const mamba::machine::architecture> architectures(std::size_t index) const;
        json::array diagnostics(std::size_t index) const;
        static void apply_changes(std::string& text, const json::array& changes);
        json::array test_cases(std::size_t index) const;
        json::array workspace_symbols(std::string_view query) const;
        json::value request(std::string_view method, const json::value& params, std::optional<header_language>* search = nullptr, bool loading_headers = false) const;

        // Owned text and rendered results can be read while the next
        // compilation is replacing symbol IDs on the analysis thread.
        class edit_hovers {
        public:
            json::value lookup(std::string_view text, const json::value& params, const mamba::language_pack& language) const;

        private:
            friend class analysis;
            struct entry {
                mamba::source_span name;
                std::size_t member, body_start;
                std::shared_ptr<const json::value> contents;
            };
            source_text source;
            std::string declarations;
            std::vector<entry> entries;
        };
        edit_hovers capture_hovers(std::string_view uri) const;

        class signature_preview {
        public:
            void prepare(const analysis& snapshot, std::string_view uri, std::string_view text, const json::value& change);
            json::value lookup(std::string_view text, std::size_t cursor) const;
        private:
            friend class analysis;
            bool matches(std::string_view text, std::size_t cursor) const;
            std::string prefix, suffix;
            json::value signature;
        };

        // A single expression site. No symbol IDs or views into the compilation
        // survive here, so typing can continue while diagnostics are computed.
        class name_completion {
        public:
            bool update(std::string_view text);
            bool reusable() const { return (mode == lookup::name || mode == lookup::member) && !pending_headers; }
            bool complete_members() const { return mode == lookup::member && !pending_headers && !names.empty(); }
            std::optional<json::value> complete(const json::value& params) const;

        private:
            friend class analysis;
            name_completion() = default;
            source_text source;
            std::size_t start;
            std::size_t end;
            std::size_t line;
            std::size_t column;
            std::string word;
            std::size_t prefix_length = 1;
            bool ranked_page = false;
            enum class lookup { name, member, native_namespace };
            lookup mode = lookup::name;
            std::shared_ptr<header_index> pending_headers;
            json::array names;
            std::vector<import_candidate> imports;
            instruction_catalog instructions;
            std::optional<mamba::namespace_scope> scope;
            import_insertion insertion;
        };
        // Keep resolved local receivers available while a new statement is
        // being typed and the compiler is still working on an earlier edit.
        class member_preview {
        public:
            void prepare(const analysis& snapshot, std::string_view uri, std::string_view text, const json::value& position);
            std::optional<json::value> lookup(std::string_view text, const json::value& params) const;
        private:
            bool matches(std::string_view text) const;
            source_text source;
            std::size_t start = 0, suffix = 0;
            std::map<std::string, json::array, std::less<>> members;
        };

        // Own the rendered declarations, never pointers into the mutable compiler.
        // Rebind the current editor buffer and its imports for local names.
        struct completion_scope {
            struct entry {
                std::string space;
                std::shared_ptr<const json::object> item;
                bool unsafe_call = false;
                bool workspace = false;
                bool ranked = false;
            };
            std::string declarations, member_declarations, prefix, project;
            source_text source;
            std::map<std::size_t, member_key> receivers;
            std::vector<entry> entries;
            bool ranked_page = false;
            documents dependencies;
            std::map<std::string, documents, std::less<>> modules;
            std::map<std::string, std::vector<entry>, std::less<>> qualified;
            std::map<member_key, json::array> members;
            std::shared_ptr<header_index> headers;
        };
        std::optional<completion_scope> capture_scope(std::string_view uri, std::string_view text, const json::value& params) const;
        std::optional<name_completion> edited_member(std::string_view uri, std::string_view text, const json::value& params) const;
        json::value edited_signature(std::string_view uri, std::string_view text, std::size_t cursor, signature_preview& preview) const;
        std::optional<name_completion> startup_completion(const documents& inputs, const std::string& uri, const json::value& params, const mamba::language_pack& language) const;
        static std::optional<name_completion> complete_edit(const completion_scope& scope, const std::string& uri, std::string_view text, const json::value& params, const mamba::language_pack& language);
        std::optional<name_completion> edited_name(std::string_view uri, std::string_view text, const json::value* request = nullptr, const completion_scope* scope = nullptr, const documents* startup = nullptr) const;

    private:
        friend struct library_index_builder;
        void visit_library_names(const std::function<void(std::size_t, const json::object&, bool, bool)>& offer) const;
        void suggest_library_names(const documents& inputs, const mamba::namespace_scope& scope, std::string_view word, bool safe_call, const std::map<std::string, mamba::symbol_id, std::less<>>& visible, json::array& result, std::vector<import_candidate>& imports) const;
        static constexpr std::size_t import_limit = 128;
        static constexpr std::string_view identifier_characters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";
        static std::string_view qualifier_before_dot(std::string_view owner) {
            return owner.substr(owner.find_last_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.") + 1);
        }
        static bool native_namespace(std::string_view path) {
            return path == "cpp" || path.starts_with("cpp.") || path == "C";
        }
        std::set<std::string_view> child_namespaces(std::string_view path, const completion_scope* peers = nullptr) const;

        struct scalar_name {
            std::size_t index;
            bool operator==(const scalar_name&) const = default;
        };

        struct enum_member {
            mamba::type_symbol type;
            std::size_t ordinal;
            bool operator==(const enum_member&) const = default;
        };

        struct record_member {
            mamba::type_symbol type;
            std::optional<std::size_t> index;
            bool operator==(const record_member&) const = default;
        };

        struct field_name {
            mamba::template_source owner;
            std::size_t ordinal;
            mamba::type_symbol receiver = mamba::type_symbol::error;
            bool mapped = false;
            bool property = false;
            const mamba::native_field& declaration(const mamba::native_type_declaration& record) const {
                if (property) return record.properties.at(ordinal).member;
                return mapped ? record.mapped_fields.at(ordinal).member : record.fields->at(ordinal);
            }
            bool operator==(const field_name&) const = default;
        };

        struct layout_builtin {
            std::string_view name;
            std::string_view signature;
            std::string_view description;
        };

        static constexpr layout_builtin property_storage{ "field", "field", "Accesses the backing field of this property without calling its getter or setter." };
        static constexpr layout_builtin getter{ "get", "get = expression", "Computes the property value on each read. Use field to read its backing storage." };
        static constexpr layout_builtin setter{ "set", "set = expression / set(id) = expression", "Executes the expression on write. The input is it unless named explicitly. Assign to field to update backing storage." };
        static constexpr layout_builtin field_mapping{ "at", "at storage", "Maps a name to existing storage. Select a field, a fixed-array element or bits of an integer." };
        static constexpr layout_builtin layout_operations[] = {
            { "typeof", "typeof(type | expression)", "Describes a static type at compile time without evaluating the expression." },
            { "sizeof", "sizeof(type | expression): usize", "Size in bytes, including padding. A fixed array includes all elements. The expression is not evaluated." },
            { "alignof", "alignof(type | expression): usize", "Required alignment in bytes. The expression is not evaluated." },
            { "offsetof", "offsetof(type, field): usize", "The byte offset of a field from the start of the record. A path can name a field in a nested record." },
            { "alignas", "alignas(bytes)", "Request a minimum byte alignment for a native record." },
            { "pack", "pack(bytes)", "Limit the alignment of each field to this many bytes." },
            { "union", "union", "The fields share storage and start at byte offset zero." }
        };

        struct layout_site {
            const layout_builtin* operation;
            std::optional<std::size_t> node;
            bool operator==(const layout_site&) const = default;
        };

        struct closure_site {
            std::size_t node;
            bool operator==(const closure_site&) const = default;
        };

        enum class binding_kind { type, value, pack_item, local, concept_name, interface_name, alias, closure_parameter };
        struct template_binding {
            mamba::source_span name;
            mamba::source_span scope;
            binding_kind kind;
            std::string detail;
            bool pack = false;
            bool read_only = true;
            std::optional<mamba::instruction_set> label_target;
        };

        struct binding_name {
            std::size_t file_index;
            std::size_t offset;
            bool operator==(const binding_name&) const = default;
        };

        struct instruction_use {
            const instruction_reference* entry;
            mamba::type_symbol operand;
            bool operator==(const instruction_use&) const = default;
        };

        enum class machine_kind { architecture, address_space, member, instruction };

        struct machine_name {
            std::string architecture;
            std::string signature;
            machine_kind kind;
            bool operator==(const machine_name&) const = default;
        };

        using machine_overloads = std::vector<machine_name>;

        struct instruction_site {
            machine_name callee;
            std::size_t node;
            bool operator==(const instruction_site&) const = default;
        };

        struct instruction_command {
            std::string_view name;
            std::string_view parameters;
            std::string_view description;
            bool stack;
        };
        static constexpr instruction_command commands[] = {
            { "distinct", "(first, second)", "The two operands must occupy disjoint registers.", false },
            { "consecutive", "(first, second, alignment)", "Choose consecutive registers from the same array. The optional alignment is a power of two and defaults to 1.", false },
            { "memory_read", "(base, bytes, alignment)", "Read memory through an input or inout register. The optional alignment is in bytes and defaults to 1.", false },
            { "memory_write", "(base, bytes, alignment)", "Write memory through an input or inout register. The optional alignment is in bytes and defaults to 1.", false },
            { "read", "(register)", "Read the named physical register implicitly.", false },
            { "invalidate", "(register)", "Invalidate the previous value of the named physical register.", false },
            { "push", "(type)", "Push a value of this type onto the operand stack.", true },
            { "pop", "(type)", "Consume a value of this type from the operand stack.", true }
        };

        struct contract_parameter {
            std::string type;
            std::optional<std::size_t> callback_type_offset{};
            bool operator==(const contract_parameter&) const = default;
        };

        struct builtin_member {
            std::string_view name;
            std::string_view type;
            std::string_view description;
            std::string_view parameters{};
            mamba::type_symbol argument = mamba::type_symbol::error;

            bool method() const { return !parameters.empty(); }
            std::string signature() const { return std::string(name) + std::string(parameters) + ": " + std::string(type); }
        };

        // A dot with a partial name still has a receiver for completion.
        struct member_access {
            mamba::type_symbol receiver;
            const builtin_member* member;
            bool operator==(const member_access&) const = default;
        };

        struct builtin_document {
            std::string uri;
            std::string text;
            std::map<const builtin_member*, json::object> ranges;
        };

        static const std::map<mamba::type_symbol, builtin_document>& builtin_documents();

        enum class target_access { receiver, supports, choose, incomplete };
        static constexpr std::string_view choose_signature = "target.choose(count: int): int";
        static constexpr std::string_view choose_description = "Picks one index uniformly from 0 through `count - 1` at compile time. Use a positive count and provide equivalent alternatives. Each evaluation makes a new choice.";
        static constexpr std::string_view supports_signature = "target.supports(feature: cpu_feature): bool";
        static constexpr std::string_view supports_description = "True at compile time if the selected target has the requested CPU feature enabled.";

        static std::span<const builtin_member> builtin_members(mamba::type_symbol receiver);
        static mamba::source_span operator_site(mamba::token_kind op, const mamba::call_expression& call, const mamba::syntax_tree& tree, std::string_view text);
        void index_reflection(std::size_t index);
        static std::span<const builtin_member> reflection_members(mamba::reflection_kind kind);
        std::optional<mamba::reflection_kind> reflection_at(std::size_t index, std::size_t end) const;
        static std::span<const builtin_member> integer_type_members();
        std::string integer_member_signature(mamba::type_symbol type, std::string_view name) const;
        static std::string_view address_space_description(std::string_view name);
        static std::string_view machine_signature(std::string_view declaration);
        using name_target = std::variant<mamba::symbol_id, mamba::type_symbol, scalar_name, enum_member, record_member, field_name, layout_site, closure_site, binding_name, mamba::template_source, instruction_use, machine_name, machine_overloads, instruction_site, const instruction_command*, contract_parameter, member_access, target_access, const mamba::assembly_opcode*, const mamba::assembly_register*>;

        struct occurrence {
            mamba::source_span span;
            name_target target;
            bool declaration;
            // One source call or field can select several definitions after expansion.
            std::vector<name_target> selections{};
            bool indirect_call = false;

            std::span<const machine_name> machine_targets() const;
            bool refers_to(const occurrence& other) const;
        };

        enum class call_context { ordinary, register_request, feature_query };

        enum class hint_kind { arguments, result, constraint };
        struct hint_site {
            mamba::source_span anchor;
            mamba::node_id expression;
            hint_kind kind;
        };
        struct expression_hint {
            hint_kind kind;
            std::size_t offset;
            std::string text;
            std::string trace{};
            bool partial_arguments = false;
        };

        // The compiler can propagate effects across unchanged files. Keep
        // the inferred part of a signature alongside its rendered completion.
        struct function_effects {
            bool pure, noalloc, isolated, noreturn, nonthrowing, mutable_receiver;
            bool operator==(const function_effects&) const = default;
        };
        struct cached_completion {
            std::shared_ptr<const json::object> item;
            std::optional<function_effects> effects;
        };

        struct indexed_constant {
            std::string path;
            std::string_view name, detail;
            std::shared_ptr<const json::object> item{};
            const std::shared_ptr<const json::object>& completion();
        };

        // Independent body edits can republish symbols under different IDs.
        // Keep lookup keys, never pointers into Mamba's binding tables.
        struct completion_index {
            struct entry {
                enum source { function, constant, header } origin;
                std::string key;
                std::size_t offset, length, header_index;
                std::string_view path(std::span<const indexed_constant> headers) const {
                    return origin == header ? std::string_view(headers[header_index].path) : std::string_view(key);
                }
                std::string_view label(std::span<const indexed_constant> headers) const { return path(headers).substr(offset, length); }
                std::string_view space(std::span<const indexed_constant> headers) const { return path(headers).substr(0, offset ? offset - 1 : 0); }
            };
            std::vector<entry> entries;
            std::map<std::string, std::vector<std::size_t>, std::less<>> modules;
            struct match {
                std::size_t index;
                unsigned letters;
            };
            std::map<std::pair<bool, std::size_t>, std::vector<match>> ranks;
            void search(const mamba::namespace_scope& scope, std::span<const indexed_constant> headers, std::string_view word, std::string_view exact, const auto& offer) const;
        };

        struct file {
            std::string uri;
            source_text text;
            std::vector<std::size_t> extra_bytes;
            std::vector<occurrence> names;
            std::vector<mamba::source_span> numbers;
            std::vector<hint_site> hint_sites{};
            std::map<std::size_t, template_binding> locals{};
            std::unordered_map<std::size_t, mamba::symbol_id> capture_sources{};
            // End of a failed call's name to a candidate for signature help only.
            std::unordered_map<std::size_t, mamba::template_source> unresolved_overloads{};
            // Declaration offset to the distinct concrete types seen so far.
            std::map<std::size_t, std::set<mamba::type_symbol>> parameter_types{};
            std::unordered_map<std::size_t, mamba::reflection_kind> descriptors{};
            std::vector<mamba::compilation_unit_result::reflection_binding> descriptor_scopes{};
            mutable std::unordered_map<std::size_t, cached_completion> completions{};
            // Bundled signatures are keyed by source offset, not by transient symbol ID.
            mutable std::unordered_map<std::size_t, std::shared_ptr<const json::object>> indexed_completions{};
            bool dependency = false;
            std::string module{};
            bool index_only = false;
            signature_index signatures{};
            bool pending_index = false;

            std::size_t utf16_offset(std::size_t byte) const;
            const occurrence* name_at(std::size_t byte) const;
            call_context call_at(std::size_t open) const;
        };

        // Set only when header imports are enabled for this workspace and target.
        std::optional<std::vector<std::string>> header_paths;
        std::shared_ptr<header_index> available_headers;
        const bool preview;
        std::set<std::string, std::less<>> preview_namespaces;
        using member_names = std::set<std::string, std::less<>>;
        void suggest_header_imports(std::vector<import_candidate>& imports, json::array& visible, std::size_t index, std::string_view qualifier, std::string_view prefix, bool types_only, member_names existing = {}, const receiver_argument* receiver = nullptr) const;
        std::optional<std::vector<std::string>> system_header_paths, cpp_system_header_paths;
        json::array header_completions(std::size_t index, std::size_t byte, std::string_view path, bool cpp, bool angle, std::optional<header_language>* search) const;

        struct header_symbol {
            std::string uri, spelling;
            std::size_t line, character, length;
        };
        struct header_cache {
            std::vector<std::string> includes;
            mamba::c_header_calls calls;
            std::set<std::string> dependencies, direct_headers;
            std::map<std::size_t, header_symbol> origins;
            source_text text;
            std::string error;
            bool dirty = false;
        } headers, cpp_headers;
        std::shared_ptr<mamba::cpp_header_environment> cpp_environment;
        std::vector<mamba::cpp_call_error> cpp_errors;
        void cache_declarations(header_cache& cache, mamba::c_header_index& index);
        static constexpr std::string_view header_uri = "jvav-c:/bindings.jvav";
        static constexpr std::string_view cpp_header_uri = "jvav-cpp:/bindings.jvav";
        json::value header_definition(std::size_t file, std::size_t byte) const;
        const header_symbol* header_at(std::size_t file, mamba::source_span name) const;

        std::vector<file> files;
        void index_templates();
        mutable std::optional<std::vector<indexed_constant>> library_constants;
        std::span<indexed_constant> indexed_constants() const;
        mutable std::optional<completion_index> completion_names;
        const completion_index& indexed_names() const;
        instruction_catalog instructions;
        mamba::incremental_compilation compilation;
        const mamba::compilation_context& context;

        mutable std::vector<mamba::symbol_id> extensions, dot_templates;
        // An overload family can have several first-parameter types. Store
        // the lookup key once and restore declaration order after filtering.
        mutable std::vector<std::pair<std::string_view, mamba::symbol_id>> dot_functions;
        mutable std::map<mamba::type_symbol, std::vector<std::size_t>> by_first_parameter;
        mutable std::vector<std::size_t> generic_receivers;
        void index_dot_function(std::string_view key, mamba::symbol_id id) const;
        std::vector<std::size_t> dot_candidates(const receiver_argument& argument) const;
        mutable std::set<std::size_t> probe_sources;
        mutable std::unique_ptr<mamba::extension_probe> extension_probe;
        mutable std::map<std::pair<std::size_t, std::string>, member_names> rejected_extensions;
        const member_names& excluded_members(std::size_t index, mamba::type_symbol receiver, std::optional<std::size_t> scalar) const;

        using default_arguments = std::unordered_map<std::size_t, std::size_t>;
        default_arguments index_declarations(std::size_t i);
        void index_names(std::size_t i, const default_arguments& default_nodes);
        mutable bool receivers_ready = false;
        void index_receivers() const;
        std::shared_ptr<const json::object> completion_item(mamba::symbol_id id) const;
        void suggest_constants(std::string_view space, const auto& suggest) const;
        void suggest_types(std::string_view word, bool machine_body, std::string_view features, const auto& suggest) const;
        mamba::symbol_id source_binding(mamba::symbol_id id) const;
        std::optional<mamba::source_span> local_rename_scope(mamba::symbol_id id) const;
        void suggest_closure_locals(std::size_t index, std::size_t byte, std::map<std::string, mamba::symbol_id, std::less<>>& visible, const std::function<void(mamba::node_id)>& visit) const;
        std::vector<std::string_view> lambda_parameter_names(std::size_t index, mamba::node_id expression) const;
        std::string closure_signature(std::size_t index, std::size_t node) const;
        static const layout_builtin* layout_operation(std::string_view name);
        void index_layout(std::size_t index, std::size_t node, const mamba::layout_expression& layout);
        void index_layout_modifiers(std::size_t index, mamba::source_span declaration, mamba::source_span identifier);
        std::optional<field_name> find_field(mamba::type_symbol receiver, std::string_view name) const;
        std::optional<name_target> indirect_target(std::size_t index, std::size_t node, const mamba::call_expression& call) const;
        mamba::type_symbol binding_type(const name_target& target) const;
        mamba::type_symbol layout_type(std::size_t index, std::string_view spelling) const;
        void describe_callback(json::object& item, mamba::type_symbol type) const;
        std::vector<std::string_view> callback_parameter_names(const name_target& target) const;
        json::array offset_fields(std::size_t index, std::string_view query) const;
        std::map<std::string, mamba::template_source, std::less<>> record_templates;
        std::map<std::string, mamba::template_source, std::less<>> scalar_templates;
        std::map<std::string, binding_name, std::less<>> concept_names;
        void index_templates(std::size_t index);
        void index_selections(std::size_t index);
        std::span<const mamba::symbol_id> label_parameters(mamba::symbol_id callee) const;
        json::object selected_location(const name_target& target) const;
        void index_type_names(std::size_t index, mamba::source_span span);
        void index_enum_member(std::size_t index, std::string_view qualifier, mamba::source_span type_name, mamba::source_span member);
        std::optional<mamba::template_source> template_origin(const name_target& target) const;
        const mamba::syntax_node& definition(mamba::template_source source) const;
        bool abbreviated_template(mamba::template_source source) const;
        std::string template_header(mamba::template_source source) const;
        mamba::compilation_unit_result::member_template bind_method_template(mamba::symbol_id id, mamba::type_symbol receiver) const;
        std::string method_template_header(const mamba::compilation_unit_result::member_template& method, std::optional<mamba::source_span> part = {}) const;
        std::vector<mamba::compilation_unit_result::member_template> method_templates_at(std::size_t index, mamba::source_span receiver, mamba::source_span member) const;
        std::string constant_text(mamba::type_symbol type, const mamba::constant_value& constant) const;
        std::string evaluation_trace(std::size_t index, std::size_t node, std::string_view prefix) const;
        std::string instance_title(const name_target& target) const;
        std::string expanded_source(const name_target& target, bool for_edit = false) const;
        std::vector<name_target> instances(const occurrence& name) const;
        std::optional<mamba::template_source> primary_of(const name_target& target) const;
        json::value proof_request(std::size_t index, std::size_t byte, const json::value* previous) const;
        json::value template_request(std::size_t index, std::size_t byte, const json::value& params) const;
        json::array inlay_hints(std::size_t index, const json::value& requested) const;
        std::optional<expression_hint> hint_at(std::size_t index, const hint_site& site) const;
        json::value hover_at(std::size_t index, std::size_t byte) const;
        json::array code_lenses(std::size_t index) const;
        json::array code_actions(std::size_t index, const json::value& params) const;
        import_insertion import_point(std::size_t index) const;
        void suggest_import_fixes(json::array& result, std::size_t index, std::size_t first, std::size_t last) const;
        json::value rename(std::size_t index, const occurrence& name, const json::value* replacement) const;
        std::span<const mamba::template_argument> call_template_arguments(mamba::symbol_id id) const;
        std::string instance_name(std::string_view name, std::span<const mamba::template_argument> arguments) const;
        std::optional<mamba::template_source> lookup_template(std::size_t index, std::string_view name) const;
        bool same_field(const name_target& first, const name_target& second) const;
        bool references(const occurrence& hit, const occurrence& query) const;
        struct argument_list {
            std::optional<mamba::template_source> source;
            std::size_t position;
            bool template_arguments;
            std::size_t name_offset;
            const mamba::assembly_opcode* instruction = nullptr;
            mamba::type_symbol callback = mamba::type_symbol::error;
            const layout_builtin* layout = nullptr;
            std::optional<mamba::node_id> callee{};
            std::optional<std::size_t> register_position{};
            std::string_view argument_label{};
            std::vector<std::string_view> supplied_labels{};
            std::vector<mamba::compilation_unit_result::member_template> open_templates{};
            bool needs_import = false;

            bool accepts_register() const {
                return instruction && !instruction->restriction &&
                    position < mamba::register_operand_count(instruction->target, instruction->mnemonic);
            }
        };
        json::value native_signature_help(std::size_t index, const argument_list& list) const;
        std::optional<argument_list> arguments_at(std::size_t index, std::size_t byte, bool inside_initializer = false) const;
        std::optional<mamba::symbol_id> unique_importable_function(std::size_t index, std::string_view name) const;
        struct call_signature {
            struct parameter {
                std::string label;
                std::string_view name;
            };
            mamba::template_source source;
            std::string label;
            std::vector<parameter> parameters;
            std::size_t active;

            bool accepts_labels(const argument_list& list) const;
        };
        std::optional<call_signature> field_signature(mamba::template_source source, mamba::type_symbol type, const mamba::member_access_scope& access) const;
        std::vector<call_signature> call_signatures(std::size_t index, std::size_t byte, const argument_list& list) const;
        void suggest_argument_labels(json::array& result, std::size_t index, std::size_t byte, std::string_view word, const argument_list& list) const;
        struct template_argument_choices {
            bool accepts_type = false;
            std::set<mamba::type_symbol> value_types;
        };
        template_argument_choices template_arguments_at(const argument_list& list) const;
        json::value signature_help(std::size_t index, std::size_t byte) const;
        json::value signature_help(std::size_t index, std::size_t byte, const argument_list& list) const;
        void suggest_parameters(json::array& result, std::size_t index, std::size_t byte, std::optional<bool> type_argument) const;
        std::optional<json::array> suggest_fields(std::size_t index, std::string_view before_word, const mamba::bound_expression& literal, bool safe_context, const completion_scope* peers, bool& resolved) const;
        struct architecture_entry {
            std::size_t file_index;
            const mamba::machine::architecture* syntax;
        };
        std::vector<architecture_entry> lineage(std::string_view architecture) const;
        const mamba::machine::register_file* register_layout(std::span<const architecture_entry> bases) const;
        std::map<std::string_view, unsigned> register_banks(std::span<const architecture_entry> bases) const;
        void suggest_hooks(json::array& result, std::span<const architecture_entry> bases, const mamba::function_declaration* caller) const;
        void suggest_records(json::array& result, std::string_view target) const;
        void suggest_instruction_calls(json::array& result, mamba::machine::instruction_form form, const json::object& item) const;
        std::string instruction_call_signature(std::size_t index, std::size_t node) const;
        void index_instruction_commands(std::size_t index, const mamba::machine::instruction& ins);
        void index_assembly(std::size_t index, mamba::node_id node, const mamba::assembly_expression& sequence);
        static bool imports_native_instructions(const mamba::namespace_scope& scope);
        static const instruction_reference register_of;
        static const mamba::assembly_opcode* visible_instruction(const mamba::namespace_scope& scope, std::string_view name);
        json::value instruction_help(const mamba::assembly_opcode& op, std::size_t position) const;
        static std::string assembly_signature(const mamba::assembly_opcode& op);
        static const mamba::assembly_opcode* callable_instruction(const mamba::namespace_scope& scope, const instruction_reference& entry);
        json::value instruction_completions(std::size_t index, std::size_t byte, std::string_view prefix, bool statement, json::array items = {}) const;
        std::optional<mamba::instruction_slot> suggest_operands(json::array& items, std::size_t index, std::size_t byte, std::string_view statement, std::string_view word) const;
        enum class instruction_position { outside, body, argument };
        instruction_position suggest_instruction_syntax(json::array& result, std::size_t index, std::string_view before_word) const;
        static bool uses_operand_stack(std::span<const architecture_entry> bases);
        enum class storage_context { declaration, parameter_type, register_request };
        void suggest_storage(json::array& result, std::span<const architecture_entry> bases, storage_context use) const;
        struct machine_definition {
            std::size_t file_index;
            mamba::source_span id;
            std::string_view signature;
            mamba::source_span declaration;
        };
        std::optional<machine_definition> resolve(const machine_name& name, bool follow_override = false) const;

        std::size_t byte_offset(std::size_t index, const json::value& position) const;
        json::object range(std::size_t index, mamba::source_span span) const;
        json::object location(std::size_t index, mamba::source_span span) const;
        const library_signature* indexed_signature(mamba::symbol_id id) const;
        enum class signature_format { compact, hover, declaration, dot_call, outline };
        std::string result_sources_clause(mamba::symbol_id id) const;
        std::string signature(mamba::symbol_id id, signature_format format = signature_format::compact,
                              const mamba::proof::report* facts = nullptr) const;
        std::string documentation(std::size_t index, mamba::source_span declaration) const;
        enum class documentation_view { completion, hover };
        // A parameter name requests its description alone. A signature supplies
        // the actual LSP parameter list, which can omit a dot-call receiver.
        using documentation_request = std::variant<documentation_view, std::string_view, std::reference_wrapper<json::array>, std::reference_wrapper<json::object>>;
        std::string system_documentation(std::variant<mamba::template_source, field_name> target, documentation_request request) const;
        void attach_signature_documentation(json::object& item, mamba::template_source source, bool needs_import) const;
        void attach_completion_documentation(json::object& item, std::size_t index, mamba::source_span declaration) const;
        void attach_function_documentation(json::object& item, mamba::symbol_id id) const;
        std::string hover_type_names(std::string text) const;
        json::value hover(std::size_t index, const occurrence& name) const;
        std::string receiver_key(mamba::type_symbol type, std::optional<std::size_t> scalar) const;
        std::optional<mamba::symbol_id> caller_at(std::size_t index, std::size_t byte) const;
        mamba::member_access_scope access_scope(std::size_t index, std::optional<mamba::symbol_id> caller) const;
        member_key member_cache_key(const receiver_argument& argument) const;
        static receiver_storage storage_for(std::optional<unsigned> qualifiers);
        static receiver_argument symbol_receiver(const mamba::compilation_unit_result& file, const mamba::symbol& binding);
        static bool permits_borrow(receiver_storage storage, mamba::borrow_kind borrow);
        bool requires_unsafe_call(mamba::symbol_id id) const;
        enum class receiver_match { none, constant_fit, convertible, generic, exact };
        enum class member_group { field, method, interface_default, extension, ufcs, unsafe_ufcs };
        static void rank_member(json::object& item, member_group group, bool needs_import = false, receiver_match match = receiver_match::exact);
        receiver_match match_parameter(const receiver_argument& argument, mamba::type_symbol expected, std::optional<std::size_t> target = {}, mamba::borrow_kind borrow = mamba::borrow_kind::none) const;
        receiver_match match_dot_receiver(mamba::symbol_id id, const receiver_argument& argument) const;
        json::array member_completions(std::size_t index, const receiver_argument& argument, const completion_scope* peers = nullptr) const;
        json::array declared_members(std::size_t index, const receiver_argument& argument) const;
        std::optional<receiver_argument> dereferenced_receiver(const receiver_argument& argument, const mamba::member_access_scope& access) const;
        void suggest_methods(json::array& result, std::string_view owner, const mamba::member_access_scope& access, bool safe_context, mamba::type_symbol receiver = mamba::type_symbol::error, receiver_storage storage = receiver_storage::unknown) const;
        enum class cpp_lookup { names, members, types };
        void suggest_cpp(json::array& result, std::string_view owner, std::string_view prefix, cpp_lookup lookup = cpp_lookup::names) const;
        struct completion_capture {
            name_completion& choices;
            std::vector<std::size_t> initializers;
            const completion_scope* peers = nullptr;
            const documents* startup = nullptr;
        };
        json::value completions(std::size_t index, std::size_t byte, std::string_view trigger, completion_capture* capture = nullptr, std::optional<header_language>* search = nullptr, bool loading_headers = false, std::string_view exact_import = {}) const;
        json::array symbols(std::size_t index) const;
        json::array editing(std::size_t index, std::string_view method, const json::value& params) const;
        json::value navigate(std::size_t index, const occurrence& name, std::string_view method) const;
        json::object semantic_tokens(std::size_t index) const;
    };
} // namespace jvav
