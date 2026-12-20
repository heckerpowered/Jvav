#pragma once

#include <mamba.h>
#include <code_analysis/assembly.h>
#include <instructions.h>

#include <boost/json.hpp>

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

    struct document {
        source_text saved;
        std::optional<buffer> editor;
        std::string declared_namespace;
        bool entry_point = false;
        std::string project;

        const source_text& text() const { return editor ? editor->text : saved; }
    };

    using documents = std::map<std::string, document, std::less<>>;

    // Returns no endpoints for nonintegers and widths above 64 bits.
    mamba::integer_flow::bounds integer_type_bounds(mamba::type_symbol type);

    class analysis {
    public:
        explicit analysis(const mamba::language_pack& language);
        void update(const documents& inputs);

        static json::object capabilities();
        std::span<const mamba::machine::architecture> architectures(std::size_t index) const;
        json::array diagnostics(std::size_t index) const;
        json::value request(std::string_view method, const json::value& params) const;

    private:
        static constexpr std::string_view identifier_characters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";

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
            bool operator==(const field_name&) const = default;
        };

        struct layout_builtin {
            std::string_view name;
            std::string_view signature;
            std::string_view description;
        };

        static constexpr layout_builtin layout_operations[] = {
            { "sizeof", "sizeof(type): usize", "The size of a value in bytes, including any padding." },
            { "alignof", "alignof(type): usize", "The required alignment of a value in bytes." },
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

        enum class binding_kind { type, value, pack_item, local, concept_name, closure_parameter };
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

        enum class target_access { receiver, supports, incomplete };
        static constexpr std::string_view supports_signature = "target.supports(feature: cpu_feature): bool";
        static constexpr std::string_view supports_description = "True at compile time if the selected target has the requested CPU feature enabled.";

        static std::span<const builtin_member> builtin_members(mamba::type_symbol receiver);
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

        struct file {
            std::string uri;
            source_text text;
            std::vector<std::size_t> extra_bytes;
            std::vector<occurrence> names;
            std::vector<mamba::source_span> numbers;
            std::map<std::size_t, template_binding> locals{};
            std::unordered_map<std::size_t, mamba::symbol_id> capture_sources{};
            // Declaration offset to the distinct concrete types seen so far.
            std::map<std::size_t, std::set<mamba::type_symbol>> parameter_types{};

            std::size_t utf16_offset(std::size_t byte) const;
            const occurrence* name_at(std::size_t byte) const;
            call_context call_at(std::size_t open) const;
        };

        std::vector<file> files;
        mamba::incremental_compilation compilation;
        const mamba::compilation_context& context;

        void index_names(std::size_t i);
        mamba::symbol_id source_binding(mamba::symbol_id id) const;
        std::optional<mamba::source_span> closure_rename_scope(mamba::symbol_id id) const;
        void suggest_closure_parameters(std::size_t index, std::size_t byte, std::map<std::string, mamba::symbol_id, std::less<>>& visible) const;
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
        std::map<std::string, binding_name, std::less<>> concept_names;
        void index_templates(std::size_t index);
        void index_selections(std::size_t index);
        std::span<const mamba::symbol_id> label_parameters(mamba::symbol_id callee) const;
        json::object selected_location(const name_target& target) const;
        void index_type_names(std::size_t index, mamba::source_span span);
        std::optional<mamba::template_source> template_origin(const name_target& target) const;
        const mamba::syntax_node& definition(mamba::template_source source) const;
        std::string template_header(mamba::template_source source) const;
        std::string constant_text(mamba::type_symbol type, const mamba::constant_value& constant) const;
        std::string evaluation_trace(std::size_t index, std::size_t node, std::string_view prefix) const;
        std::string instance_title(const name_target& target) const;
        std::string expanded_source(const name_target& target, bool for_edit = false) const;
        std::vector<name_target> instances(const occurrence& name) const;
        std::optional<mamba::template_source> primary_of(const name_target& target) const;
        json::value proof_request(std::size_t index, std::size_t byte, const json::value* previous) const;
        json::value template_request(std::size_t index, std::size_t byte, const json::value& params) const;
        json::array inlay_hints(std::size_t index, const json::value& requested) const;
        json::array code_lenses(std::size_t index) const;
        json::array code_actions(std::size_t index, const json::value& params) const;
        struct import_insertion {
            json::object range;
            std::string before, after;
            void attach(json::object& item, std::string_view space) const;
        };
        import_insertion import_point(std::size_t index) const;
        void suggest_import_fixes(json::array& result, std::size_t index, std::size_t first, std::size_t last) const;
        json::value rename(std::size_t index, const occurrence& name, const json::value* replacement) const;
        std::string instance_name(std::string_view name, std::span<const mamba::template_argument> arguments) const;
        std::optional<mamba::template_source> lookup_template(std::size_t index, std::string_view name) const;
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
        };
        json::value native_signature_help(std::size_t index, const argument_list& list) const;
        std::optional<argument_list> arguments_at(std::size_t index, std::size_t byte) const;
        std::optional<mamba::type_symbol> template_value_type(const argument_list& list) const;
        json::value signature_help(std::size_t index, std::size_t byte) const;
        void suggest_parameters(json::array& result, std::size_t index, std::size_t byte, std::optional<bool> type_argument) const;
        std::optional<json::array> suggest_fields(std::size_t index, std::string_view before_word) const;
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
        const mamba::assembly_opcode* visible_instruction(std::size_t index, std::string_view name) const;
        static json::value instruction_help(const mamba::assembly_opcode& op, std::size_t position);
        static std::string assembly_documentation(const mamba::assembly_opcode& op);
        static std::string assembly_signature(const mamba::assembly_opcode& op);
        json::object assembly_completion(std::size_t index, const mamba::assembly_opcode& op, const import_insertion& insertion) const;
        const mamba::assembly_opcode* callable_instruction(std::size_t index, const instruction_reference& entry) const;
        bool suggest_assembly(json::array& items, std::size_t index, std::string_view word, const import_insertion& insertion) const;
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
        enum class signature_format { compact, hover };
        std::string signature(mamba::symbol_id id, signature_format format = signature_format::compact,
                              const mamba::proof::report* facts = nullptr) const;
        std::string documentation(std::size_t index, mamba::source_span declaration) const;
        json::value hover(std::size_t index, const occurrence& name) const;
        json::array member_completions(std::size_t index, mamba::type_symbol receiver,
                                       std::optional<std::size_t> scalar = {}) const;
        json::array declared_members(mamba::type_symbol receiver) const;
        void suggest_methods(json::array& result, std::string_view owner, bool is_static) const;
        json::value completions(std::size_t index, std::size_t byte, std::string_view trigger) const;
        json::array symbols(std::size_t index) const;
        json::object semantic_tokens(std::size_t index) const;
    };
} // namespace jvav
