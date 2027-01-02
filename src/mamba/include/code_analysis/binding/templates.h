#pragma once

#include <code_analysis/binding/file_binding.h>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <tuple>

namespace mamba::detail {
    // An omitted type has no user-visible name. Its source position is
    // unique in the declaration and survives copies of the template body.
    inline std::string implicit_parameter_key(source_span parameter) {
        return "$arg" + std::to_string(parameter.offset);
    }

    inline std::string parameter_type_name(const parameter& p, std::string_view source) {
        if (!p.receiver_type.empty()) return p.receiver_type;
        if (p.implicit_pattern()) return implicit_parameter_key(p.name);
        return path_name(p.type.text(source));
    }

    // Read-only deduction from a single argument. This also works while the
    // other arguments are being edited, without selecting an instance.
    struct type_deduction {
        const compilation_context& context;
        const syntax_tree& tree;
        std::string_view source;
        const file_semantics* owner = nullptr;
        unsigned alias_depth = 0;

        const function_type_syntax* function_pattern(std::string_view spelling) const;
        // No match contributes no information. An error means that the
        // occurrences of the parameter cannot agree on a type.
        std::optional<type_symbol> component(std::string_view name, type_symbol actual, std::string_view parameter) const;
        std::optional<template_argument> argument(std::string_view name, const template_argument& actual, std::string_view parameter) const;
    };

    // A template argument retains its declaration's fully qualified name.
    // Its applications are resolved in the callee without redoing lookup.
    struct record_template_binding {
        std::string name;
        std::size_t arity = 0;
        bool operator==(const record_template_binding&) const = default;
    };

    // Type arguments have no value. Value arguments carry the declared
    // or inferred type and a normalized compile-time constant.
    struct substitutions {
        std::map<std::string, type_symbol, std::less<>> types;
        std::map<std::string, record_template_binding, std::less<>> record_templates;
        const record_template_binding* record_template(std::string_view name) const {
            const auto found = record_templates.find(name);
            return found == record_templates.end() ? nullptr : &found->second;
        }
        std::set<std::string, std::less<>> view_types;
        std::set<std::size_t> view_elements;
        std::vector<argument_origin> origins;
        std::map<std::string, bound_expression, std::less<>> values;
        std::map<std::string, std::size_t, std::less<>> scalars;

        std::string pack_name;
        std::string parameter_pack;
        std::vector<bound_expression> pack;
        // Expanded references use node IDs. Two copies of the same source
        // expression may denote different parameters or constants.
        std::map<std::size_t, std::size_t> elements;
        std::vector<symbol_id> parameters;
        std::vector<pack_argument> pack_sources;
        // Fixed parameters are keyed by the symbol of this instance, not by spelling.
        std::map<std::size_t, pack_argument> parameter_sources;
        const pack_argument* argument_source(const compilation_unit_result& file, node_id node) const;
        // The loop iteration or fold step responsible for a generated node.
        std::unordered_map<std::size_t, std::size_t> expansion_steps;

        std::optional<std::size_t> scalar(const file_semantics& owner, std::string_view name) const;

        type_symbol resolve(const file_semantics& owner, std::string_view name, bool& ambiguous) const;
    };

    std::optional<binding_diagnostic> invalid_numeric_width(source_span span, const language_pack& language, std::string_view name, const substitutions* bindings = nullptr);

    member_range copy_default_body(compilation_unit_result& file, const parameter& parameter,
                                   function_declaration declaration);

    struct type_argument {
        type_symbol type;
        std::optional<std::size_t> scalar;
        bool read_only = false;
        bool operator==(const type_argument&) const = default;
    };

    type_argument template_type(const file_semantics& caller, node_id argument, const substitutions* bindings);

    // Signatures are published immediately. Bodies are queued until no
    // active semantic binder refers to the defining file's syntax vector.
    class template_registry {
        friend struct type_deduction;
    public:
        // Constraint evaluation precedes creation of the selected instance,
        // so its calls have no active parent in the normal diagnostic trace.
        // Only the editor tracks the exclusive edges needed for retirement.
        struct selection_calls {
            std::vector<symbol_id> created;
            std::map<std::pair<std::size_t, std::size_t>, symbol_id> owners;
        };
        explicit template_registry(compilation_context& context, selection_calls* selections = nullptr) : context(context), selections(selections) {}
        std::size_t instance_count() const { return count; }
        // A single consumer may append plain records without publishing new
        // callable symbols. The caller must discard its references before
        // releasing this suffix of the native type table.
        bool can_release_records(std::size_t first) const;
        // If the suffix no longer matches, discard the binding session.
        bool release_records(std::size_t first);
        // Remove complete function families owned and called by a single
        // independent file before rebinding it. Discard the session on failure.
        bool release_local_functions(const compilation_unit_result& file);
        void collect_concepts(file_binding& binding);
        void index_defaults(file_semantics& caller);
        void index_defaults(std::span<file_binding*> files);
        struct inline_callback {
            type_symbol input;
            bool returns_void;
        };
        std::optional<inline_callback> block_input(file_semantics& caller, type_symbol receiver, source_span method);
        struct specialized_method {
            symbol_id id;
            std::vector<type_argument> parameters;
        };
        struct default_lookup {
            std::optional<symbol_id> reflected{};
            std::function<std::optional<symbol_id>(std::span<const specialized_method>)> select{};
            std::function<void(symbol_id, const substitutions&)> bind_callables{};
            bool ambiguous = false;
            std::vector<symbol_id> candidates{};
            bound_expression probe{};
        };
        bool has_interface_default(std::string_view name) const { return default_names.contains(name); }
        std::optional<symbol_id> default_method(file_semantics& caller, type_symbol receiver, const call_expression& call, const substitutions* bindings, default_lookup& lookup);
        bool check_query(file_semantics& owner, node_id node, const substitutions* bindings);
        bool rejects_extension(std::string_view function, std::string_view receiver);
        struct call_signature {
            std::vector<type_argument> parameters;
            type_argument result{ type_symbol::void_type, {} };
        };
        std::optional<call_signature> probe_signature(file_semantics& caller, const call_expression& call, symbol_id primary, const substitutions* bindings, type_symbol desired = type_symbol::error);
        bound_expression probe_call(file_semantics& caller, const call_expression& call, symbol_id primary, const substitutions* bindings, type_symbol desired = type_symbol::error);
        std::string_view library_type(std::string_view role) const;
        std::optional<symbol_id> protocol_template(std::string_view space, std::string_view member) const;
        void collect_records(std::size_t index, file_binding& binding);
        void publish_records(pending_types& pending);
        bool prepare_alias_call(const namespace_scope& scope, std::string_view name);
        bool pending_initializers() const { return !deferred_initializers.empty(); }
        void resolve_initializers();
        std::optional<std::vector<std::string>> variant_fields(const namespace_scope& scope, std::string_view path) const;
        type_symbol common_enum(std::span<const type_symbol> members);
        bool awaitable_parameter(symbol_id function, std::size_t index) const;
        bool has_record(const namespace_scope& scope, std::string_view name, bool* ambiguous = nullptr) const;
        type_symbol record_type(const file_semantics& caller, std::string_view name, const substitutions* bindings, bool& ambiguous, type_argument* applied = nullptr);
        std::optional<std::size_t> scalar_type(const file_semantics& caller, std::string_view name, const substitutions* bindings);
        type_symbol construct(file_semantics& caller, const call_expression& call, const substitutions* bindings, type_argument& applied, type_symbol desired = type_symbol::error);
        void collect(std::size_t index, file_binding& binding);
        void publish();

        std::optional<symbol_id> concrete_method(file_semantics& caller, source_span site, type_symbol receiver, symbol_id method);
        std::optional<std::vector<type_argument>> method_parameters(type_symbol receiver, symbol_id method);
        std::string inherited_signature(type_symbol receiver, symbol_id method) const;
        bool prepare_destructor(file_semantics& caller, source_span site, type_symbol type);
        struct argument_context {
            type_symbol type = type_symbol::error;
            std::optional<function_signature> callback{};
            bool concrete = false;
        };
        argument_context parameter_context(file_semantics& caller, const call_expression& call, symbol_id primary, std::size_t argument, const substitutions* bindings, type_symbol desired, const substitutions* enclosing = nullptr);
        std::optional<symbol_id> instantiate(file_semantics& caller, const call_expression& call, symbol_id primary, const substitutions* bindings, type_symbol desired = type_symbol::error, type_symbol reflected_owner = type_symbol::error);
        constant_value evaluate_constant(const compilation_unit_result& file, node_id expression, const struct constant_iteration* iteration = nullptr);
        bound_expression reflect(file_semantics& caller, node_id site, const reflection_value& descriptor, std::string_view property, const std::function<bool(const reflection_value&)>& visible, bool projecting = false);
        bound_expression reflection_sequence(file_semantics& caller, node_id site, reflection_value value);
        bound_expression project_descriptor(file_semantics& caller, node_id site, type_symbol receiver, std::string_view name, std::optional<symbol_id> function, source_span access_owner);
        // Called only between expressions. A needed specialization may
        // append its body to any syntax vector, including the caller's.
        bound_expression infer_result(symbol_id id);
        bool resolve_result(symbol_id id, bool for_evaluation = false);
        void bind_bodies();

    private:
        struct definition {
            symbol_id id;
            file_binding* owner;
            member_range range;
            source_span name;
            bool record = false;
            bool is_class = false;
            std::size_t receiver_arguments = 0;
            std::optional<scalar_kind> scalar{};
            std::map<std::size_t, template_argument> fixed_receiver_types{};
            std::size_t receiver_defaults = 0;
            const extension_block* extension{};
        };

        struct pattern {
            std::string parameter;
            unsigned pointers = 0;
            type_symbol type = type_symbol::error;
            constant_value value{};
            std::optional<std::size_t> scalar{};

            bool pack = false;
            bool inferred = false;
            std::string default_type{};
            bool read_only = false;
            record_template_binding record_template{};
            std::optional<std::size_t> deferred_parameter{};
            bool operator==(const pattern&) const;
        };
        using arguments = std::vector<pattern>;
        struct candidate {
            definition declaration;
            arguments patterns;
            std::vector<source_span> bounds{};
            std::vector<std::pair<std::string, source_span>> interfaces{};
            std::map<std::string, std::string, std::less<>> callable_bounds{};
            constraint_ptr constraint{};
            bool constrained() const { return (declaration.extension && declaration.extension->constraint) || constraint || !bounds.empty() || !interfaces.empty(); }
        };
        struct function_instance {
            arguments types;
            symbol_id id;
            symbol_id source;
            std::vector<argument_origin> origins;
        };
        using instance_list = std::vector<function_instance>;
        struct family {
            std::optional<candidate> primary;
            std::vector<candidate> specializations;
            std::vector<candidate> overloads;
            instance_list instances;
            std::vector<std::pair<arguments, type_symbol>> records;
            std::vector<std::pair<arguments, type_argument>> aliases;
        };
        struct request {
            definition declaration;
            symbol_id instance;
            substitutions bindings;
        };

        compilation_context& context;
        using families_by_name = std::map<std::string, family, std::less<>>;
        families_by_name families, records;
        std::map<std::string_view, std::string> library_types;
        std::vector<candidate> pending_specializations;
        std::string deduction_signature(const candidate& form, const candidate* specialization = nullptr) const;
        void associate_specializations();
        std::vector<definition> records_with_deferred_fields;
        std::size_t record_depth = 0;
        std::string extension_name(definition& origin, const function_declaration& fn);
        bool bind_parameter_constraint(file_semantics& owner, const template_pattern& parameter, candidate* target);
        void add_definition(definition origin, std::span<const template_pattern> patterns, std::span<const parameter> parameters);
        void publish(families_by_name& definitions);
        struct concept_entry {
            file_binding* owner;
            const concept_declaration* declaration;
        };
        std::map<std::string, concept_entry, std::less<>> concepts;
        std::vector<const concept_declaration*> checking;
        std::set<const concept_declaration*> invalid_concepts;
        void validate_concepts();
        struct interface_entry {
            file_binding* owner;
            const interface_declaration* declaration;
        };
        struct default_match {
            const candidate* method;
            substitutions types;
        };
        std::map<std::string, interface_entry, std::less<>> interfaces;
        struct extension_provider {
            file_semantics* owner;
            const extension_block* block;
            std::vector<template_pattern> parameters{};
            std::vector<std::pair<source_span, const interface_entry*>> contracts{};
            std::vector<symbol_id> methods{};
        };
        struct applied_extension {
            const extension_provider* provider;
            substitutions bindings;
        };
        std::vector<extension_provider> extension_providers;
        std::map<std::string, std::vector<const extension_provider*>, std::less<>> generic_extensions;
        std::map<type_symbol, std::vector<applied_extension>> applied_extensions;
        using interface_arguments = std::map<std::string, type_symbol, std::less<>>;
        std::map<const interface_declaration*, std::map<type_symbol, interface_arguments>> explicit_extensions;
        std::set<type_symbol> prepared_extensions;
        bool extensions_ready = false;
        void publish_extensions();
        void apply_extensions(type_symbol type);
        void register_extension(type_symbol type, const extension_provider& provider, substitutions values);
        void validate_extensions(type_symbol type);

        std::multimap<std::string, const candidate*, std::less<>> defaults;
        std::set<std::string_view> default_names;
        std::map<std::string, instance_list, std::less<>> default_instances;
        std::vector<std::pair<const interface_declaration*, type_symbol>> matching;
        std::map<std::size_t, file_binding*> owners;
        // The interpreter cannot instantiate methods. Resolve property reads
        // with the lexical binder and publish only immutable lookup results.
        struct projection_site {
            std::size_t file;
            node_id node;
            type_symbol receiver;
            std::string property;
            std::optional<symbol_id> function;
            source_span access_owner;
            std::weak_ptr<compilation_unit_result::reflection_query::table> results;
            std::size_t processed = 0;
        };
        bool binding_projections = false;
        std::deque<projection_site> projection_sites;
        std::map<compilation_unit_result::reflection_query::identity, constant_array> descriptors;
        std::map<type_symbol, std::vector<constant_array>> descriptor_inputs;
        constant_array descriptor_handle(const reflection_value& item);
        bound_expression sequence_constant(const reflection_value& value);
        void bind_projections();
        // Index source declarations lazily, retaining entire overload sets.
        struct result_inference;
        struct indexed_declaration {
            file_binding* file;
            member_range member;
        };
        struct alias_lookup {
            std::map<std::string, std::vector<indexed_declaration>, std::less<>> functions;
            std::map<std::string, std::vector<indexed_declaration>, std::less<>> variables;
            std::set<std::string> resolving;
            std::set<std::string> declared;
        };
        alias_lookup& index_declarations();
        std::optional<alias_lookup> alias_calls;
        void collect_functions(std::size_t index, file_binding& binding, std::span<const member_range> members);
        bool published = false;
        bool can_bind_initializers = false;
        std::map<type_symbol, substitutions> deferred_initializers;
        bool infer_fields(type_symbol type, substitutions values, bool diagnose_failure);
        void validate_implementations(type_symbol type);
        void resolve_bases(file_semantics& owner, const substitutions& arguments, const native_type_declaration& declaration, type_symbol type);
        void bind_hierarchy(type_symbol type);
        std::set<type_symbol> complete_hierarchies;
        std::set<type_symbol> resolving_hierarchies;
        struct copy_request {
            file_semantics* caller;
            source_span site;
            symbol_id method;
        };
        std::map<type_symbol, copy_request> deferred_copies;
        void bind_witnesses(type_symbol type, type_symbol contract);
        bool overrides(symbol_id method, symbol_id inherited, bool check_result) const;
        void register_override(symbol_id method, symbol_id inherited, type_symbol type);
        bool implements(const interface_entry& entry, type_symbol type, substitutions& types, bool& explicit_match, std::size_t* missing = nullptr, std::vector<symbol_id>* witnesses = nullptr);
        bool check_interface(file_semantics& owner, const substitutions& values, type_symbol type, source_span bound, bool diagnose = false, std::vector<symbol_id>* witnesses = nullptr);
        void index_defaults(file_semantics& caller, const std::set<type_symbol>& types);
        std::vector<default_match> find_defaults(file_semantics& caller, type_symbol receiver, std::optional<std::string_view> name);
        std::vector<symbol_id> probing_calls;
        using atoms = std::set<std::string>;
        struct constraint_check {
            atoms terms;
            std::string failed;
            bool invalid = false;
            std::optional<diagnostic_note> note{};
        };
        bool application(file_semantics& owner, const substitutions& values, source_span span, constraint_check& check);
        bool evaluate(file_semantics& owner, const substitutions& values, const constraint_expression& condition,
                      constraint_check& check, const compilation_unit_result::query_scope* locals = nullptr, std::optional<member_range> part = {});
        using extension_test = std::tuple<std::size_t, std::string, std::string, std::string>;
        struct extension_checks {
            std::map<extension_test, bool> receiver_tests;
            std::map<extension_test, bool> operations;
            std::map<std::string, type_symbol, std::less<>> callbacks;
            std::set<std::pair<std::size_t, std::size_t>> failed;
            std::vector<std::size_t> diagnostics;
            bool incomplete = false;
            bool rejected(symbol_id id) const { return failed.contains({id.file_index, id.index}); }
            void reject(const compilation_context& context, symbol_id id);
        };
        std::unique_ptr<extension_checks> checks;
        bool check_extension(const family& group, std::string_view spelling, std::optional<symbol_id>& instance);
        void finish_extension_check();
        bool rejects_operation(const candidate& form, type_argument receiver, std::string_view spelling);
        bool rejects_receiver(const candidate& form, std::size_t slot, type_argument receiver, std::string_view spelling);
        bool satisfies(const candidate& candidate, const arguments& actual, constraint_check& check, const substitutions* enclosing);
        static bool same_signature(const candidate& a, const candidate& b);
        std::optional<call_signature> specialized_signature(const definition& origin, const substitutions& values);
        bool accepts_probe_arguments(const file_semantics& caller, const call_expression& call, symbol_id primary, const call_signature& signature, std::size_t first) const;
        symbol_id create_instance(file_semantics& caller, const call_expression& call, const substitutions* bindings, const definition& origin, arguments actual, substitutions captured, const std::string& key, instance_list& instances, bool record_selection);
        const candidate* select(const family& group, const arguments& actual, constraint_check* failure = nullptr,
                                std::vector<template_source>* candidates = nullptr, const substitutions* enclosing = nullptr);
        bool complete_record_arguments(const candidate& primary, arguments& actual);
        std::optional<symbol_id> instantiate_selected(file_semantics& caller, const call_expression& call, symbol_id primary, const substitutions* bindings, arguments actual, bool* rejected = nullptr, const substitutions* enclosing = nullptr);
        arguments receiver_arguments(type_symbol receiver) const;
        static bool bind_receiver(arguments& result, const definition& origin, std::span<const template_argument> inputs);
        std::string applied_name(const std::string& name, const arguments& actual, std::size_t slot) const;
        type_argument apply_type(family& group, const std::string& name, arguments actual);
        type_symbol instantiate_record(family& group, const std::string& name, arguments actual);
        bool constant_argument(pattern& result, const pattern& parameter, const bound_expression& value);
        bool explicit_argument(pattern& result, const pattern& parameter, file_semantics& caller, node_id node, const substitutions* bindings);
        std::optional<symbol_id> active_instance;
        std::deque<request> pending;
        unsigned result_depth = 0;
        std::vector<std::size_t> evaluating_files;
        member_range bind_body(request next);
        void bind_pending();
        std::size_t count = 0;
        selection_calls* selections;

        static bool matches(const arguments& patterns, const arguments& actual, substitutions* result = nullptr);
        std::optional<arguments> deduce(file_semantics& caller, const call_expression& call, const candidate& primary, const substitutions* bindings, type_symbol desired = type_symbol::error, type_symbol reflected_owner = type_symbol::error, const substitutions* enclosing = nullptr);
    };
}
