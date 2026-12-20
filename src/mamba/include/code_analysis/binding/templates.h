#pragma once

#include <code_analysis/binding/file_binding.h>
#include <deque>
#include <set>

namespace mamba::detail {
    // An omitted type has no user-visible name. Its source position is
    // unique in the declaration and survives copies of the template body.
    inline std::string implicit_parameter_key(source_span parameter) {
        return "$arg" + std::to_string(parameter.offset);
    }

    inline std::string parameter_type_name(const parameter& p, std::string_view source) {
        return p.inferred_type ? implicit_parameter_key(p.name) : path_name(p.type.text(source));
    }

    // Type arguments have no value. Value arguments carry the declared
    // or inferred type and a normalized compile-time constant.
    struct substitutions {
        std::map<std::string, type_symbol, std::less<>> types;
        std::set<std::string, std::less<>> view_types;
        std::set<std::size_t> view_elements;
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

    std::optional<std::string> invalid_integer_width(const language_pack& language, std::string_view name, const substitutions* bindings = nullptr);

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
    // active semantic binder borrows the defining file's syntax vector.
    class template_registry {
    public:
        explicit template_registry(compilation_context& context) : context(context) {}
        void collect_concepts(file_binding& binding);
        void index_defaults(file_semantics& caller);
        type_symbol block_input(file_semantics& caller, type_symbol receiver, source_span method);
        std::optional<symbol_id> default_method(file_semantics& caller, type_symbol receiver,
            const call_expression& call, const substitutions* bindings, bool& ambiguous, bound_expression* probe = nullptr);
        bool check_query(file_semantics& owner, node_id node, const substitutions* bindings);
        bound_expression probe_call(file_semantics& caller, const call_expression& call, symbol_id primary,
                                    const substitutions* bindings);
        void collect_records(std::size_t index, file_binding& binding);
        void publish_records(pending_types& pending);
        bool has_record(const namespace_scope& scope, std::string_view name, bool* ambiguous = nullptr) const;
        type_symbol record_type(const file_semantics& caller, std::string_view name, const substitutions* bindings, bool& ambiguous);
        type_symbol construct(file_semantics& caller, const call_expression& call, const substitutions* bindings);
        void collect(std::size_t index, file_binding& binding);
        void publish();
        type_symbol indexed_iterator(type_symbol receiver);
        bool prepare_vector(file_semantics& caller, source_span site, type_symbol type);
        std::optional<function_signature> closure_signature(file_semantics& caller, const call_expression& call, symbol_id primary, std::size_t argument, const substitutions* bindings);
        std::optional<symbol_id> instantiate(file_semantics& caller, const call_expression& call,
                                             symbol_id primary, const substitutions* bindings);
        constant_value evaluate_constant(const compilation_unit_result& file, node_id expression);
        // Called only between expressions. A needed specialization may
        // append its body to any syntax vector, including the caller's.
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
            bool operator==(const pattern&) const;
        };
        using arguments = std::vector<pattern>;
        struct candidate {
            definition declaration;
            arguments patterns;
            std::vector<source_span> bounds{};
            std::vector<std::pair<std::string, source_span>> interfaces{};
            constraint_ptr constraint{};
            bool constrained() const { return constraint || !bounds.empty() || !interfaces.empty(); }
        };
        struct family {
            std::optional<candidate> primary;
            std::vector<candidate> specializations;
            std::vector<candidate> overloads;
            std::vector<std::pair<arguments, symbol_id>> instances;
            std::vector<std::pair<arguments, type_symbol>> records;
        };
        struct request {
            definition declaration;
            symbol_id instance;
            substitutions bindings;
        };

        compilation_context& context;
        using families_by_name = std::map<std::string, family, std::less<>>;
        families_by_name families, records;
        std::vector<definition> records_with_deferred_fields;
        std::size_t record_depth = 0;
        std::string extension_name(definition& origin, const function_declaration& fn);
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
            definition method;
            substitutions types;
        };
        std::map<std::string, interface_entry, std::less<>> interfaces;
        std::map<std::string, definition, std::less<>> defaults;
        std::map<std::string, symbol_id, std::less<>> default_instances;
        std::vector<std::pair<const interface_declaration*, type_symbol>> matching;
        std::map<std::size_t, file_binding*> owners;
        bool published = false;
        void validate_implementations(type_symbol type);
        bool implements(const interface_entry& entry, type_symbol type, substitutions& types, bool& explicit_match);
        bool check_interface(file_semantics& owner, const substitutions& values, type_symbol type, source_span bound);
        std::optional<default_match> find_default(file_semantics& caller, type_symbol receiver, std::string_view name, bool& ambiguous);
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
                      constraint_check& check, const compilation_unit_result::query_scope* locals = nullptr);
        bool satisfies(const candidate& candidate, const arguments& actual, constraint_check& check);
        const candidate* select(const family& group, const arguments& actual, constraint_check* failure = nullptr,
                                std::vector<template_source>* candidates = nullptr);
        bool complete_record_arguments(const candidate& primary, arguments& actual);
        std::optional<symbol_id> instantiate_selected(file_semantics& caller, const call_expression& call,
                                                      symbol_id primary, const substitutions* bindings, arguments actual);
        type_symbol instantiate_record(family& group, const std::string& name, arguments actual);
        bool constant_argument(pattern& result, const pattern& parameter, const bound_expression& value);
        bool explicit_argument(pattern& result, const pattern& parameter, file_semantics& caller, node_id node, const substitutions* bindings);
        std::optional<symbol_id> active_instance;
        std::deque<request> pending;
        unsigned result_depth = 0;
        std::vector<std::size_t> evaluating_files;
        member_range bind_body(request next);
        std::size_t count = 0;

        static bool matches(const arguments& patterns, const arguments& actual, substitutions* result = nullptr);
        std::optional<arguments> deduce(file_semantics& caller, const call_expression& call,
                                        const candidate& primary, const substitutions* bindings);
    };
}
