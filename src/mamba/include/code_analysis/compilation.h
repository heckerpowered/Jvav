#pragma once

#include <code_analysis/binding/c_calls.h>
#include <code_analysis/binding/expressions.h>
#include <code_analysis/binding/machine.h>
#include <code_analysis/binding/namespaces.h>
#include <code_analysis/binding/symbols.h>
#include <code_analysis/control_flow.h>
#include <code_analysis/parser/parser.h>

#include <deque>
#include <functional>
#include <map>
#include <ranges>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace mamba {
    // Source identity survives instantiation. The primary and a selected
    // specialization can belong to different compilation units.
    struct template_source {
        std::size_t file_index;
        std::size_t node_index;

        // Keep the same ClangCL find workaround as symbol_id (microsoft/STL#6294).
        constexpr bool operator==(const template_source& other) const noexcept {
            return file_index == other.file_index && node_index == other.node_index;
        }
    };

    // The argument as written by the caller, before forwarding or expansion.
    struct pack_argument {
        std::size_t file_index;
        source_span call;
        source_span span;
        std::size_t position;
        bool template_argument;
        type_symbol type;
        std::optional<std::size_t> scalar;
    };

    struct instantiation_site {
        std::size_t file_index;
        source_span call;
        std::optional<symbol_id> parent;
        std::optional<template_source> selection{};
    };

    struct assertion_message {
        constant_string text;
        std::optional<pack_argument> input;
    };

    // Same-file locations in explanation order, attached to one diagnostic.
    struct binding_note {
        source_span span;
        std::string message;
    };

    struct diagnostic_note {
        std::size_t file_index;
        source_span span;
        std::string message;
    };

    struct binding_diagnostic {
        source_span span;
        std::string message;
        diagnostic_severity severity = diagnostic_severity::error;
        std::optional<symbol_id> instance{};
        std::vector<template_source> candidates{};
        std::vector<binding_note> notes{};
        std::optional<pack_argument> argument{};
        std::optional<template_source> selected{};

        std::vector<diagnostic_note> requirements{};
        bool custom_assertion = false;
        // Set only when an explicit numeric cast at span is a valid fix.
        type_symbol numeric_cast = type_symbol::error;
        // Retain the source operation so editor fixes never parse translated messages.
        struct unreachable_code { node_id statement; };
        struct ignored_result { node_id expression; };
        struct readonly_assignment { node_id declaration; };
        struct qualified_name {};
        enum class unknown_name { value, function, type, member, method, namespace_ };
        enum class ambiguous_name { value, function, type };
        struct argument_names { std::vector<std::string> available; };
        struct argument_list { node_id call; symbol_id function; std::vector<std::size_t> supplied; };
        struct expected_value { node_id expression; type_symbol type; };
        struct missing_return { node_id site; type_symbol type; };
        struct missing_case { node_id selection; std::string label; };
        struct static_call { node_id call; symbol_id method; };
        struct restricted_member { source_span declaration; member_visibility visibility; };
        struct inferred_result { symbol_id function; };
        struct invalid_operator { type_symbol left; std::optional<type_symbol> right; };
        struct index_range { node_id index; std::size_t length; };
        struct array_size { node_id literal; type_symbol type; };
        struct overload_set { std::vector<symbol_id> functions; bool ambiguous; };
        struct unimplemented_method { symbol_id method; };
        struct missing_requirement { std::string header; };
        struct lambda_parameter { source_span name; type_symbol required; };
        struct lambda_arity { node_id declaration; std::size_t required; };
        struct constant_condition { node_id expression; bool result; };
        struct unreleased_access { symbol_id function; symbol_id resource; node_id exit; bool normal; };
        struct unavailable_resource { node_id operation; node_id previous; std::string_view code, guard; };
        struct field_initialization { source_span constructor; type_symbol owner; std::size_t field; };
        struct function_effect {
            enum kind { purity, constant, allocation, isolation, exceptions, lambda_exceptions, top_level_exceptions, no_return, naked, inlining } rule;
            node_id declaration;
        };
        struct source_problem {
            enum kind {
                void_variable, void_return, discard_void, no_override, duplicate_local,
                optional_call, ordinary_call, not_template, positional_only, not_callable, redundant_unwrap,
                integer_negation, boolean_complement, boolean_cast, duplicate_case, reference_return,
                outside_loop, outside_function, exception_type, integer_range, invalid_optional, non_integer_index
            } reason;
            node_id node;
        };
        struct integer_to_boolean { node_id expression; };
        struct logical_operands { node_id left, right; };
        struct borrow_argument { node_id expression; type_symbol type; bool writable, reference; };
        struct reference_argument { bool required; std::optional<borrow_argument> alternatives{}; };
        struct missing_override { node_id declaration; };
        struct template_deduction {
            enum kind {
                excess, missing_type, missing_constant, expected_type, expected_constant, type_conflict, width_conflict,
                record, receiver, null_argument, constraint_failure
            } reason;
            source_span callee;
            std::size_t position; // Index in the written list, excluding receiver arguments.
            type_symbol constant_type = type_symbol::error;
            // Earlier deduced arguments needed to reach this slot in source.
            std::vector<template_argument> prefix{};
            std::vector<node_id> inputs{};
            std::size_t record_arity = 0;
        };
        struct atomic_order {
            instruction_kind operation;
            node_id success;
            std::optional<node_id> failure{};
        };
        struct suspended_lock { node_id guard, suspension, block; };
        struct async_result { source_span name; };
        struct await_operand { node_id expression; };
        struct yield_operand { node_id expression; type_symbol handle; };
        struct value_parameter { source_span name; };
        struct local_reference { node_id declaration; };
        struct transfer_error {
            enum kind { invalid_move, cannot_move, cannot_copy, use_after_move, expired_reference, misplaced_ref, slice, local_return, wrong_source } reason;
            node_id expression;
            type_symbol base = type_symbol::error;
            bool movable = false;
        };
        struct input_requirement {
            node_id operation;
            // Caller-side spelling, before localization. A local can only be
            // checked at its use, never added to the function signature.
            std::string condition;
            std::optional<symbol_id> local{};
            // When the function promises a result range, only offer fallback
            // literals that satisfy its postconditions.
            std::vector<decimal_bound> fallbacks{};
            bool runtime_checkable = false;
        };
        struct integer_operand { node_id operand; std::vector<decimal_bound> values; std::string parameter{}; };
        using integer_choices = std::vector<integer_operand>;
        struct register_request { node_id operand; std::string bank{}; };
        struct native_operands { node_id instruction; };
        struct feature_argument { node_id operand; type_symbol type; };
        struct register_write {
            enum kind { invalid_mode, low_slice_mode, invalid_operand, input_register, invalid_slice, overlaps } reason;
            node_id mode;
        };
        std::variant<std::monostate, unreachable_code, ignored_result, readonly_assignment, qualified_name,
                     unknown_name, ambiguous_name, argument_names, argument_list, expected_value, missing_return,
                     missing_case, static_call, source_problem, integer_to_boolean, logical_operands, reference_argument, missing_override,
                     template_deduction, atomic_order, suspended_lock, async_result, await_operand, yield_operand, transfer_error, input_requirement,
                     integer_choices, register_request, register_write, native_operands, feature_argument, value_parameter,
                     borrow_argument, local_reference, invalid_operator, index_range, array_size, overload_set,
                     unimplemented_method, missing_requirement, field_initialization, function_effect, lambda_parameter, lambda_arity, constant_condition,
                     restricted_member, inferred_result, unreleased_access, unavailable_resource> detail{};
        diagnostic_reason reason{};
        template<std::size_t N, class... Args>
        static binding_diagnostic at(source_span span, const language_pack& language, message_id<N> id, const Args&... args) {
            binding_diagnostic result{span, language(id, args...)};
            result.reason = {id.first};
            return result;
        }
        bool has_context() const { return instance || !candidates.empty() || selected || argument || !requirements.empty(); }
    };

    // An instance shares the original syntax and bindings. Only graphs
    // whose branches become constant need a separate copy.
    struct evaluation_result {
        std::unordered_map<std::size_t, exception_set> caught_exceptions;
        std::unordered_map<std::size_t, bound_expression> values;
        std::unordered_map<std::size_t, std::size_t> callees;
        std::unordered_map<std::size_t, control_flow_graph> flows;

        // Extra checks for as? when flow analysis knows an extent. A failed
        // check still evaluates the source address and all its side effects.
        struct insufficient_storage {};
        struct pointer_origin {
            enum class kind { parameter, expression, array };
            kind source;
            std::size_t index;
            bool operator==(const pointer_origin&) const = default;
        };
        struct offset_limit {
            pointer_origin base;
            std::size_t last;
        };
        struct count_limit {
            symbol_id count;
            std::size_t minimum;
            std::optional<pointer_origin> base;
            std::size_t stride;
        };
        struct array_limit {
            std::size_t index;
            std::size_t stride;
            std::size_t required_bytes;
        };
        using pointer_limit = std::variant<insufficient_storage, offset_limit, count_limit, array_limit>;
        std::unordered_map<std::size_t, pointer_limit> pointer_limits;
        std::set<std::size_t> pointer_origins;

        // Settled proofs belong to a single evaluated body, including a
        // particular specialization of a function with constant inputs.
        std::set<std::size_t> proven_span_indices;

        void clear_pointer_checks() {
            proven_span_indices.clear();
            pointer_limits.clear();
            pointer_origins.clear();
        }
    };

    struct function_instance {
        std::vector<constant_value> arguments;
        evaluation_result evaluated;
    };

    struct template_definition {
        template_source primary;
        // Only the first occurrence of each parameter introduces a name.
        std::vector<source_span> parameters;
        bool constrained = false;
    };

    struct fold_step {
        std::size_t file_index;
        node_id expression;
        constant_value left, right;
    };

    struct evaluation_step {
        std::variant<symbol_id, fold_step> operation;
        constant_value result;
    };

    // Possible values at one occurrence of a local or parameter.
    struct integer_flow {
        // Bounds are inclusive. A missing endpoint adds no restriction.
        struct bounds {
            std::optional<decimal_bound> lower, upper, excluded;
            // Original type when every path preserves a widened integer.
            // The endpoints above still include limits inherited from it.
            type_symbol widened_from = type_symbol::error;
        };
        symbol_id symbol;
        std::variant<decimal_bound, std::vector<decimal_bound>, bounds> values;
        // Unreachable occurrences describe the input to the enclosing test.
        bool unreachable = false;
    };

    struct indirect_call {
        type_symbol type;
        std::optional<symbol_id> binding;
        std::optional<std::size_t> field;
    };

    struct closure_capture {
        symbol_id source;
        symbol_id parameter;
    };

    struct closure_info {
        symbol_id function;
        std::vector<closure_capture> captures;
        // Unqualified references left after lexical and namespace lookup.
        std::vector<node_id> receiver_uses{};
        std::optional<symbol_id> receiver{};
    };

    enum class reflection_kind { type, field, method, constructor, parameter, sequence, annotations, function, lifetime };

    constexpr type_symbol descriptor_type(reflection_kind kind) {
        using enum reflection_kind;
        switch (kind) {
            case type: return type_symbol::reflected_type;
            case field: return type_symbol::reflected_field;
            case method: return type_symbol::reflected_method;
            case constructor: return type_symbol::reflected_constructor;
            case parameter: return type_symbol::reflected_parameter;
            case function: return type_symbol::reflected_function;
            case lifetime: return type_symbol::reflected_lifetime;
            default: return type_symbol::error;
        }
    }

    constexpr std::optional<reflection_kind> descriptor_kind(type_symbol element) {
        using enum reflection_kind;
        for (auto kind : {reflection_kind::type, field, method, constructor, parameter, function, lifetime})
            if (descriptor_type(kind) == element) return kind;
        return {};
    }

    type_symbol reflection_element(std::string_view property);

    struct bound_annotation {
        type_symbol type;
        constant_array arguments;
    };

    struct native_symbol_attributes {
        source_span site{};
        std::string section;
        std::string export_name;
        bool keep = false;
    };

    // A range uses result_operand for the unconverted value. Call checks
    // refer to parameter slots after named/default arguments are evaluated.
    struct runtime_check {
        contract_operand left;
        token_kind operation;
        contract_operand right;
        std::optional<contract_guard> guard;
        exception_value failure;

        bool range() const { return std::holds_alternative<result_operand>(left); }
        bool operator==(const runtime_check&) const = default;
    };

    // Source operations, never the compiler's own stack, cleanup or runtime accesses.
    struct fault_access_plan {
        static constexpr unsigned memory = 1, bounds = 2, division = 4, native = 8;
        exception_value page, unavailable, violation, unmapped, protection, alignment, out_of_range, divide_by_zero;
        exception_domain native_faults;
        // The public ABI sees only the lexical sites. A private entry can
        // additionally protect sites reached under a caller's handler.
        std::unordered_map<std::size_t, unsigned> sites, functions;
        std::unordered_set<std::size_t> inherited_operations, calls, inherited_calls;
        std::unordered_map<std::size_t, node_id> guard_retries;

        void include(unsigned kinds, exception_set& result) const {
            if (kinds & memory)
                for (auto failure : {page, unavailable, violation, unmapped, protection, alignment}) result.insert(failure);
            if (kinds & bounds) result.insert(out_of_range);
            if (kinds & division) result.insert(divide_by_zero);
            if (kinds & native) result.fixed.unite(native_faults);
        }
    };

    struct compilation_unit_result {
        std::optional<fault_access_plan> fault_accesses;
        unsigned fault_kinds(node_id node) const {
            if (!fault_accesses) return 0;
            const auto it = fault_accesses->sites.find(node.index);
            return it == fault_accesses->sites.end() ? 0 : it->second;
        }
        bool protects_access(node_id node, bool inherited = false) const {
            return ((fault_kinds(node) & fault_access_plan::memory) && !fault_accesses->calls.contains(node.index)) ||
                   (inherited && fault_accesses && fault_accesses->inherited_operations.contains(node.index));
        }
        bool protects_call(node_id node, bool inherited = false) const {
            return fault_accesses && (fault_accesses->calls.contains(node.index) || (inherited && fault_accesses->inherited_calls.contains(node.index)));
        }
        bool fault_pattern(std::optional<node_id> pattern) const {
            const auto* bound = fault_accesses && pattern ? expression_for(*pattern) : nullptr;
            return bound && bound->type == fault_accesses->page.type;
        }

        std::unordered_map<std::size_t, exception_value> contract_failures;
        std::unordered_map<std::size_t, std::vector<runtime_check>> runtime_checks;
        std::span<const runtime_check> checks_for(node_id node) const {
            if (runtime_checks.empty()) return {};
            const auto it = runtime_checks.find(node.index);
            if (it == runtime_checks.end()) return {};
            return it->second;
        }

        // Indexed by the source name offset, like reflected annotations.
        std::unordered_map<std::size_t, native_symbol_attributes> native_symbols;
        std::unordered_map<std::size_t, std::vector<bound_annotation>> annotations;
        // Editors need the category after binding, not the descriptor's fields
        // or the values of compile-time sequences.
        std::unordered_map<std::size_t, reflection_kind> reflection_kinds;
        struct reflection_binding {
            source_span name;
            source_span scope;
            reflection_kind kind;
        };
        std::vector<reflection_binding> reflection_bindings;
        // Each lookup is bound with the access rights of the expression
        // that reads the property, even when a library cursor calls it.
        struct reflection_query {
            using identity = std::tuple<reflection_kind, type_symbol, std::size_t, std::size_t, std::size_t, bool, lifetime_operation>;
            using table = std::map<identity, constant_value>;
            std::shared_ptr<const table> projections;
            type_symbol annotation = type_symbol::error;
        };
        std::unordered_map<std::size_t, reflection_query> reflection_queries;
        // Taking an address has no call effects. Keep indirect targets out
        // of the direct call graph, including when a local stores the address.
        std::unordered_map<std::size_t, symbol_id> constant_references;
        std::unordered_map<std::size_t, symbol_id> function_addresses;
        std::unordered_map<std::size_t, indirect_call> indirect_calls;
        std::map<std::size_t, closure_info> closures;
        std::map<std::size_t, callback_paths> native_callbacks;
        struct receiver_call {
            symbol_id callee;
            std::optional<symbol_id> enclosing_receiver;
            source_span site;
            bool read_only;
        };
        std::vector<receiver_call> receiver_calls;
        // A write requirement flows from the selected parameter to the
        // enclosing receiver or forwarding parameter supplying its storage.
        struct forwarded_call {
            symbol_id parameter;
            std::optional<symbol_id> source;
            std::optional<source_span> output;
        };
        std::vector<forwarded_call> forwarded_calls;
        std::vector<symbol_id> access_writes;
        // Both overloads project the same storage type. A receiver or a
        // forwarding parameter can require write access only after inference.
        struct access_overload {
            symbol_id read;
            symbol_id write;
            bool written = false;
            std::vector<symbol_id> depends_on{};
        };
        std::unordered_map<std::size_t, access_overload> access_overloads;
        // Retain successful calls in return order, separately for each source expression.
        std::unordered_map<std::size_t, std::vector<evaluation_step>> evaluation_steps;
        // Keyed by the byte offset of a local declaration or read in this revision.
        std::unordered_map<std::size_t, integer_flow> integer_values;
        std::set<std::size_t> address_arguments;
        // Key definitions by syntax node and concrete functions by symbol.
        std::unordered_map<std::size_t, template_definition> template_definitions;
        std::unordered_map<std::size_t, std::vector<template_argument>> function_arguments;
        // The first request for each instance forms an acyclic provenance chain.
        std::unordered_map<std::size_t, instantiation_site> instantiation_sites;
        std::unordered_map<std::size_t, assertion_message> assertion_messages;
        using query_scope = std::map<std::string, symbol_id, std::less<>>;
        std::unordered_map<std::size_t, query_scope> query_scopes;
        // Generated bodies occupy separate postorder ranges. Their owner
        // retains the source declaration ID even when another instance binds.
        std::unordered_map<std::size_t, std::vector<std::pair<std::size_t, node_id>>> expanded_iterations;
        std::unordered_map<std::size_t, bool> selected_branches; // copied if constexpr node
        std::unordered_map<std::size_t, type_symbol> substituted_types; // type argument node
        std::map<type_symbol, std::vector<template_argument>> record_arguments;
        // Keep the receiver's substitutions even before all arguments of a
        // generic call are known. Editor queries must not instantiate a body.
        struct member_template {
            symbol_id id;
            std::map<std::string, type_symbol, std::less<>> types;
        };
        std::map<type_symbol, std::vector<member_template>> interface_methods;
        std::map<std::string, type_symbol, std::less<>> record_annotations;
        // A constructor may already select a specialization before all
        // initializer expressions have been supplied in an editor buffer.
        std::unordered_map<std::size_t, type_symbol> record_constructors;
        parse_result syntax;
        std::vector<symbol> symbols;
        // Publish generated default arguments after source name lookup.
        std::vector<symbol_id> default_evaluators;
        std::vector<binding_diagnostic> binding_diagnostics;
        // Explanations are rebuilt after inference, outside speculative binding
        // and the diagnostic counts used to invalidate incremental analyses.
        std::vector<binding_diagnostic> explanations;

        // Declaration, name and call nodes map to the same symbol identity.
        // A missing entry denotes an unresolved name or a node without a symbol.
        std::unordered_map<std::size_t, symbol_id> bindings;
        // Local symbol index to the binding visible immediately before its declaration.
        std::unordered_map<std::size_t, symbol_id> shadowed;
        // A sequence is one syntax node. Each instruction can name a slot.
        std::map<std::pair<std::size_t, std::size_t>, symbol_id> instruction_slots;
        // Local scalar operands of a single native instruction, by node and operand index.
        std::map<std::pair<std::size_t, std::size_t>, symbol_id> instruction_values;
        // The component widths of symbolic operands become known during selection.
        std::unordered_map<std::size_t, std::vector<symbol_id>> machine_overloads;
        std::unordered_map<std::size_t, machine::instruction_call> instruction_calls;

        namespace_scope scope;

        void warn_qualified_name(source_span span, std::string_view name);

        // Indexed by syntax node. Statements have no expression entry.
        // Expressions with no known result type use type_symbol::error.
        std::vector<std::optional<bound_expression>> expressions;

        // Call results depend on bodies in other files. Refresh them without
        // changing the local bindings retained by the incremental compiler.
        evaluation_result evaluated;
        std::unordered_map<std::size_t, std::deque<function_instance>> instances;

        // A valid break or continue maps to the innermost enclosing loop.
        std::unordered_map<std::size_t, node_id> loop_targets;

        // Indexed by the lowered condition. Only proved counter tests may
        // branch. A choice evaluates both return values in the source block.
        struct return_choice { node_id when_true, when_false; };
        std::unordered_map<std::size_t, return_choice> constant_time_choices;
        std::set<std::size_t> constant_time_loops;
        // Indexed by the source declaration, shared by its specializations.
        // Only authenticated declarations can assert facts used for code generation.
        struct operation_contract {
            std::string_view kind;
            std::string_view argument;
        };
        std::unordered_multimap<std::size_t, operation_contract> operations;
        std::string_view operation(source_span name, std::string_view kind) const {
            const auto [first, last] = operations.equal_range(name.offset);
            for (auto it = first; it != last; ++it)
                if (it->second.kind == kind) return it->second.argument;
            return {};
        }

        // Native entry hooks are supplied only by the bundled library.
        std::optional<symbol_id> main_arguments;
        std::optional<symbol_id> main_cleanup;

        // Functions, constexpr blocks and the file initializer own graphs.
        // A mixed function can also be executed entirely at compile time.
        std::unordered_map<std::size_t, control_flow_graph> compile_time_flows;
        std::unordered_map<std::size_t, control_flow_graph> control_flow;

        [[nodiscard]] const control_flow_graph* flow_for(node_id owner) const {
            const auto found = control_flow.find(owner.index);
            return found == control_flow.end() ? nullptr : &found->second;
        }

        [[nodiscard]] const bound_expression* expression_for(node_id node) const {
            if (!evaluated.values.empty()) {
                const auto found = evaluated.values.find(node.index);
                if (found != evaluated.values.end()) return &found->second;
            }
            if (node.index >= expressions.size() || !expressions[node.index]) {
                return nullptr;
            }
            return &*expressions[node.index];
        }

        [[nodiscard]] std::optional<symbol_id> binding_for(node_id node) const {
            const auto found = bindings.find(node.index);
            if (found == bindings.end()) return std::nullopt;
            return found->second;
        }

        // Keep the source binding for navigation, but use one storage identity
        // for reads, writes, access checks and generated code.
        [[nodiscard]] std::optional<symbol_id> symbol_for(node_id node) const {
            const auto binding = binding_for(node);
            if (!binding) return {};
            const auto id = *binding;
            if (id.index < symbols.size()) {
                const auto* variable = std::get_if<variable_symbol>(&symbols[id.index].value);
                if (variable && variable->borrowed_from && variable->borrowed_from->file_index == id.file_index &&
                    variable->declaration.index != node.index) return variable->borrowed_from;
            }
            return id;
        }
    };

    struct function_body {
        const compilation_unit_result& source;
        const parse_result& syntax;
        const evaluation_result& evaluated;
        std::span<const constant_value> constant_arguments;

        function_body(const compilation_unit_result& file) : function_body(file, file.evaluated) {}
        function_body(const compilation_unit_result& file, const evaluation_result& result, std::span<const constant_value> arguments = {}) :
            source(file), syntax(file.syntax), evaluated(result), constant_arguments(arguments) {}

        // A call written as f(x) can bind f directly, without a separate
        // name expression. Only constexpr parameters occupy instance slots.
        [[nodiscard]] const constant_value* constant_argument(symbol_id id) const {
            if (constant_arguments.empty() || id.file_index != source.scope.file_index) return nullptr;
            const auto* param = std::get_if<parameter_symbol>(&source.symbols[id.index].value);
            if (!param || !param->requires_constant) return nullptr;
            const auto& function = std::get<function_symbol>(source.symbols[param->function.index].value);
            std::size_t index = 0;
            for (const auto parameter : function.parameters) {
                if (parameter == id) return &constant_arguments[index];
                if (std::get<parameter_symbol>(source.symbols[parameter.index].value).requires_constant) ++index;
            }
            return nullptr;
        }

        [[nodiscard]] const bound_expression* expression_for(node_id node) const {
            if (&evaluated != &source.evaluated) {
                const auto found = evaluated.values.find(node.index);
                if (found != evaluated.values.end()) return &found->second;
            }
            return source.expression_for(node);
        }

        [[nodiscard]] std::optional<symbol_id> symbol_for(node_id node) const { return source.symbol_for(node); }

        // The proof pass and both native backends must agree on which
        // arguments share storage. Folded values may have no slot at all.
        [[nodiscard]] bool borrow_in_place(node_id node) const {
            while (const auto* group = std::get_if<parenthesized_expression>(&syntax.tree[node].value))
                node = group->expression;
            const auto* value = expression_for(node);
            if (!value || !std::holds_alternative<std::monostate>(value->constant) || !symbol_for(node)) return false;
            const auto& expression = syntax.tree[node].value;
            if (std::holds_alternative<name_expression>(expression)) return true;
            return std::holds_alternative<qualified_name_expression>(expression) && value->operation &&
                value->operation->operation == token_kind::dot && is_struct_type(value->operation->operand_type);
        }

        [[nodiscard]] const control_flow_graph* flow_for(node_id owner) const {
            const auto found = evaluated.flows.find(owner.index);
            if (found != evaluated.flows.end()) return &found->second;
            if (&evaluated != &source.evaluated) return function_body(source).flow_for(owner);
            return source.flow_for(owner);
        }

        [[nodiscard]] const control_flow_graph* initializer() const {
            const auto* graph = flow_for(syntax.tree.root);
            if (!graph || evaluated.values.empty()) return graph;
            const auto& entry = graph->blocks[graph->entry.index];
            const auto* exit = std::get_if<jump>(&entry.terminator);
            if (!exit || exit->target != graph->fallthrough) return graph;
            for (const auto operation : entry.operations) {
                const auto* value = expression_for(operation);
                if (!value || (!value->evaluated_void && std::holds_alternative<std::monostate>(value->constant))) return graph;
            }
            return nullptr;
        }

        [[nodiscard]] std::size_t callee_index(node_id node) const {
            const auto found = evaluated.callees.find(node.index);
            return found == evaluated.callees.end() ? 0 : found->second;
        }
    };

    struct diagnostic_view {
        source_span span;
        std::string_view description;
        diagnostic_severity severity = diagnostic_severity::error;
    };

    struct detailed_diagnostic_view {
        diagnostic_view diagnostic;
        const binding_diagnostic* binding = nullptr;
    };

    // Ordered by byte offset, then phase. Descriptions refer to the unmodified result.
    [[nodiscard]] std::vector<diagnostic_view> diagnostics_for(const compilation_unit_result& result);

    [[nodiscard]] std::vector<detailed_diagnostic_view> detailed_diagnostics_for(const compilation_unit_result& result);

    namespace detail { struct closure_plan; struct allocation_summaries; }

    struct compilation_context {
        std::map<std::string, exception_domain, std::less<>> error_sets;
        c_header_calls c_calls;
        std::vector<std::string> modules;
        std::string_view module(std::size_t index) const {
            return index < modules.size() ? std::string_view(modules[index]) : std::string_view{};
        }
        std::shared_ptr<const detail::closure_plan> closure_layouts;
        // Callees precede callers. A recursive edge to a later entry keeps its call.
        std::vector<symbol_id> inline_order;
        struct loop_specialization {
            symbol_id operation;
            symbol_id factory;
            symbol_id batch;
        };
        std::vector<loop_specialization> loop_specializations;
        // Present only when native allocations participate in exception inference.
        std::optional<type_symbol> allocation_error;
        declaration_index declarations;
        std::map<std::string, machine::target, std::less<>> machines;
        std::map<std::string, machine::overload_set, std::less<>> machine_functions;
        std::map<std::string, std::vector<machine::instruction_form>, std::less<>> instructions;
        std::vector<machine::record_definition> machine_records;
        std::vector<compilation_unit_result> files;
        // Each function occurs once. The source name indexes a representative
        // for namespace lookup, with the other entries keyed by linkage name.
        std::map<std::string, symbol_id, std::less<>> functions;
        // Exact receiver keys for structural requirements implemented outside the type's namespace.
        std::map<std::string, symbol_id, std::less<>> interface_extensions;
        std::map<std::string, std::vector<symbol_id>, std::less<>> overloads;
        std::vector<std::string> native_libraries; // First declaration order across input files.
        bool has_dynamic_imports = false;
        std::map<std::string, symbol_id, std::less<>> constants;
        struct heap_provider {
            symbol_id allocate;
            symbol_id deallocate;
        };
        std::optional<heap_provider> heap;
        std::shared_ptr<const detail::allocation_summaries> allocations;
        std::map<type_symbol, symbol_id> class_destructors;
        std::map<type_symbol, symbol_id> copy_constructors;
        std::map<type_symbol, symbol_id> move_constructors;
        using member_groups = std::map<std::string, std::vector<symbol_id>, std::less<>>;
        std::map<type_symbol, member_groups> methods;
        // Method templates are inherited but never occupy a virtual slot.
        std::map<type_symbol, member_groups> method_templates;
        [[nodiscard]] type_symbol declaring_receiver(type_symbol receiver, symbol_id method) const;
        std::map<type_symbol, std::vector<symbol_id>> virtual_tables;
        std::set<type_symbol> erased_types;
        std::set<type_symbol> erased_borrows;
        bool trace_evaluation = false;

        [[nodiscard]] decltype(functions)::const_iterator lookup_call(const namespace_scope& scope,
            std::string_view path, bool& ambiguous) const;

        [[nodiscard]] std::vector<symbol_id> lookup_operators(const namespace_scope& scope, token_kind op, std::size_t arity, std::span<const type_symbol> operands, std::set<std::string>* associated_lookups = nullptr) const;

        [[nodiscard]] const namespace_scope* declaring_scope(type_symbol type) const;
        void collect_associated_types(type_symbol type, std::vector<type_symbol>& types) const;

        [[nodiscard]] std::optional<symbol_id> lookup_extension(const namespace_scope& scope, type_symbol type,
            std::optional<std::size_t> scalar, std::string_view member, bool& ambiguous) const;

        [[nodiscard]] const symbol& operator[](symbol_id id) const {
            return files.at(id.file_index).symbols.at(id.index);
        }

        [[nodiscard]] const machine::instruction& instruction_syntax(machine::instruction_form form) const {
            return files.at(form.function.file_index).syntax.machines.instructions.at(form.declaration);
        }

        void require_portable_calls() const;
        void require_portable_storage(bool utf8_storage = false) const;

        [[nodiscard]] const machine::record_definition& record(type_symbol type) const {
            return machine_records.at(static_cast<std::size_t>(type) - first_machine_record);
        }

        // Recognize a transparent one-argument forwarder by its resolved body.
        // No library function name implies permission to bypass user code.
        [[nodiscard]] bool is_fence_call(symbol_id id) const;

        // The declaration lives in the defining file, even for a cross-file call.
        [[nodiscard]] template_source function_source(symbol_id id) const {
            const auto node = std::get<function_symbol>((*this)[id].value).declaration;
            return { id.file_index, function_syntax(id).template_origin.value_or(node).index };
        }

        [[nodiscard]] const function_declaration& function_syntax(symbol_id id) const {
            const auto& function = std::get<function_symbol>((*this)[id].value);
            return std::get<function_declaration>(files[id.file_index].syntax.tree[function.declaration].value);
        }

        [[nodiscard]] std::string template_key(symbol_id id) const {
            const auto& item = (*this)[id];
            return item.name + std::get<function_symbol>(item.value).member_signature;
        }

        [[nodiscard]] std::string_view external_name(symbol_id id) const {
            const auto& imported = function_syntax(id).external()->imported;
            if (imported && !imported->symbol.empty()) return imported->symbol;
            return short_name((*this)[id].name);
        }

        [[nodiscard]] auto runtime_instances(symbol_id id) const {
            const auto& declaration = function_syntax(id);
            std::size_t count = 1;
            if (!declaration.patterns.empty() || declaration.evaluation == evaluation_policy::immediate) {
                count = 0;
            } else if (declaration.has_constant_parameters()) {
                const auto& instances = files[id.file_index].instances;
                const auto key = std::get<function_symbol>((*this)[id].value).declaration.index;
                count = instances.contains(key) ? instances.at(key).size() : 0;
            }
            return std::views::iota(std::size_t{}, count);
        }

        [[nodiscard]] function_body runtime_body(symbol_id id, std::size_t index) const {
            const auto& file = files[id.file_index];
            if (!function_syntax(id).has_constant_parameters()) return file;
            const auto key = std::get<function_symbol>((*this)[id].value).declaration.index;
            const auto& instance = file.instances.at(key).at(index);
            return { file, instance.evaluated, instance.arguments };
        }

        [[nodiscard]] std::span<const symbol_id> function_overloads(symbol_id id) const {
            const auto group = overloads.find((*this)[id].name);
            if (group == overloads.end()) return {};
            return group->second;
        }

        [[nodiscard]] const std::string& linkage_name(symbol_id id) const {
            const auto& item = (*this)[id];
            const auto& linkage = std::get<function_symbol>(item.value).overload_linkage;
            return linkage.empty() ? item.name : linkage;
        }

        [[nodiscard]] std::string runtime_name(symbol_id id, std::size_t index) const {
            const auto& name = linkage_name(id);
            if (!function_syntax(id).has_constant_parameters()) return name;
            return name + "$" + std::to_string(index);
        }

        [[nodiscard]] std::vector<symbol_id> runtime_parameters(symbol_id id) const {
            std::vector<symbol_id> result;
            for (const auto param : std::get<function_symbol>((*this)[id].value).parameters) {
                if (!std::get<parameter_symbol>((*this)[param].value).requires_constant) result.push_back(param);
            }
            return result;
        }

        [[nodiscard]] std::optional<symbol_id> find_function(std::string_view name) const {
            if (overloads.contains(name)) return std::nullopt;
            const auto found = functions.find(name);
            if (found == functions.end()) {
                return std::nullopt;
            }
            return found->second;
        }

        [[nodiscard]] std::optional<symbol_id> corresponding_function(const compilation_context& original, symbol_id id) const;
    };

    struct template_diagnostic {
        std::string message;
        std::vector<diagnostic_note> related;
        // Cross-file clients can show the diagnostic at the outermost call.
        std::optional<instantiation_site> caller;
        struct location {
            std::size_t file_index;
            source_span span;
        };
        std::optional<location> primary{};
    };

    [[nodiscard]] template_diagnostic explain_template(const compilation_context& context, std::size_t owner,
        const binding_diagnostic& diagnostic, const std::function<std::string_view(std::size_t)>& source);

    // Format a concrete template argument list using the defining file's source.
    [[nodiscard]] std::string describe_instance(const compilation_context& context, symbol_id id, std::string_view source);
    [[nodiscard]] std::string describe_condition(const compilation_context& context, symbol_id id, const comparison_contract& condition);
    [[nodiscard]] std::string describe_contract(const compilation_context& context, symbol_id id, const comparison_contract& condition);

    // Use immutable files until return. The context owns symbols, syntax and
    // diagnostics in input order. Source spans still refer to the original bytes.
    // Functions participate in compilation-wide lookup. Variables are file-local.
    [[nodiscard]] compilation_context analyze_sources(
        std::span<const std::string_view> sources, lexer_options options = {});
    [[nodiscard]] compilation_context analyze_sources(std::span<const std::string_view> sources, lexer_options options,
        const language_pack& language, const c_header_calls& c_calls = {}, std::span<const std::string> modules = {}, bool propagate_allocation_failure = false);
} // namespace mamba
