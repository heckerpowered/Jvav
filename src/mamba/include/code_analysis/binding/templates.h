#pragma once

#include <code_analysis/binding/file_binding.h>
#include <deque>
#include <set>

namespace mamba::detail {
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
        // The loop iteration or fold step responsible for a generated node.
        std::unordered_map<std::size_t, std::size_t> expansion_steps;

        std::optional<std::size_t> scalar(const file_semantics& owner, std::string_view name) const;

        type_symbol resolve(const file_semantics& owner, std::string_view name, bool& ambiguous) const;
    };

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
        void collect_records(std::size_t index, file_binding& binding);
        void publish_records();
        bool has_record(const namespace_scope& scope, std::string_view name) const;
        type_symbol record_type(const file_semantics& caller, std::string_view name, const substitutions* bindings, bool& ambiguous);
        type_symbol construct(file_semantics& caller, const call_expression& call, const substitutions* bindings);
        void collect(std::size_t index, file_binding& binding);
        void publish();
        type_symbol mapped_vector(file_semantics& caller, source_span site, type_symbol element);
        bool prepare_vector(file_semantics& caller, source_span site, type_symbol type);
        std::optional<symbol_id> instantiate(file_semantics& caller, const call_expression& call,
                                             symbol_id primary, const substitutions* bindings);
        constant_value evaluate_constant(const compilation_unit_result& file, node_id expression);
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
        };
        struct family {
            std::optional<candidate> primary;
            std::vector<candidate> specializations;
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
        static const candidate* select(const family& group, const arguments& actual);
        bool complete_record_arguments(const candidate& primary, arguments& actual);
        std::optional<symbol_id> instantiate_selected(file_semantics& caller, const call_expression& call,
                                                      symbol_id primary, const substitutions* bindings, arguments actual);
        type_symbol instantiate_record(family& group, const std::string& name, arguments actual);
        bool constant_argument(pattern& result, const pattern& parameter, const bound_expression& value);
        bool explicit_argument(pattern& result, const pattern& parameter, file_semantics& caller, node_id node, const substitutions* bindings);
        std::optional<symbol_id> active_instance;
        std::deque<request> pending;
        std::vector<std::size_t> evaluating_files;
        void bind_body(request next);
        std::size_t count = 0;

        static bool matches(const arguments& patterns, const arguments& actual, substitutions* result = nullptr);
        std::optional<arguments> deduce(file_semantics& caller, const call_expression& call,
                                        const candidate& primary, const substitutions* bindings);
    };
}
