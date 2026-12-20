#pragma once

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
#include <unordered_map>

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
        bool has_context() const { return instance || !candidates.empty() || selected || argument || !requirements.empty(); }
    };

    // An instance shares the original syntax and bindings. Only graphs
    // whose branches become constant need a separate copy.
    struct evaluation_result {
        std::unordered_map<std::size_t, bound_expression> values;
        std::unordered_map<std::size_t, std::size_t> callees;
        std::unordered_map<std::size_t, control_flow_graph> flows;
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

    struct template_argument {
        type_symbol type;
        std::optional<std::size_t> scalar;
        constant_value value; // monostate denotes a type argument
        bool read_only = false;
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
    };

    struct compilation_unit_result {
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
        std::vector<symbol_id> receiver_writes;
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
        using query_scope = std::map<std::string, symbol_id, std::less<>>;
        std::unordered_map<std::size_t, query_scope> query_scopes;
        std::unordered_map<std::size_t, bool> selected_branches; // copied if constexpr node
        std::unordered_map<std::size_t, type_symbol> substituted_types; // type argument node
        std::map<type_symbol, std::vector<template_argument>> record_arguments;
        // Visible, unambiguous defaults for completion in this file's namespace.
        std::map<type_symbol, std::vector<symbol_id>> interface_methods;
        std::map<std::string, type_symbol, std::less<>> record_annotations;
        // A constructor may already select a specialization before all
        // initializer expressions have been supplied in an editor buffer.
        std::unordered_map<std::size_t, type_symbol> record_constructors;
        parse_result syntax;
        std::vector<symbol> symbols;
        std::vector<binding_diagnostic> binding_diagnostics;

        // Declaration, name and call nodes map to the same symbol identity.
        // A missing entry denotes an unresolved name or a node without a symbol.
        std::unordered_map<std::size_t, symbol_id> bindings;
        // A sequence is one syntax node. Each instruction can name a slot.
        std::map<std::pair<std::size_t, std::size_t>, symbol_id> instruction_slots;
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
        bool crypto_primitives = false;

        // Only the bundled stream implementations supply compiler hooks.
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

        [[nodiscard]] std::optional<symbol_id> symbol_for(node_id node) const {
            const auto found = bindings.find(node.index);
            if (found == bindings.end()) {
                return std::nullopt;
            }
            return found->second;
        }
    };

    struct function_body {
        const compilation_unit_result& source;
        const parse_result& syntax;
        const evaluation_result& evaluated;

        function_body(const compilation_unit_result& file) : function_body(file, file.evaluated) {}
        function_body(const compilation_unit_result& file, const evaluation_result& result) :
            source(file), syntax(file.syntax), evaluated(result) {}

        [[nodiscard]] const bound_expression* expression_for(node_id node) const {
            if (&evaluated != &source.evaluated) {
                const auto found = evaluated.values.find(node.index);
                if (found != evaluated.values.end()) return &found->second;
            }
            return source.expression_for(node);
        }

        [[nodiscard]] std::optional<symbol_id> symbol_for(node_id node) const { return source.symbol_for(node); }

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

    // Ordered by byte offset, then phase. Descriptions borrow the unmodified result.
    [[nodiscard]] std::vector<diagnostic_view> diagnostics_for(const compilation_unit_result& result);

    [[nodiscard]] std::vector<detailed_diagnostic_view> detailed_diagnostics_for(const compilation_unit_result& result);

    namespace detail { struct closure_plan; }

    struct compilation_context {
        std::shared_ptr<const detail::closure_plan> closure_layouts;
        // Callees precede callers. A recursive edge to a later entry keeps its call.
        std::vector<symbol_id> inline_order;
        struct loop_specialization {
            symbol_id operation;
            symbol_id factory;
            symbol_id batch;
        };
        std::vector<loop_specialization> loop_specializations;
        declaration_index declarations;
        std::map<std::string, machine::target, std::less<>> machines;
        std::map<std::string, machine::overload_set, std::less<>> machine_functions;
        std::map<std::string, std::vector<machine::instruction_form>, std::less<>> instructions;
        std::vector<machine::record_definition> machine_records;
        std::vector<compilation_unit_result> files;
        std::map<std::string, symbol_id, std::less<>> functions;
        std::map<std::string, symbol_id, std::less<>> constants;
        struct heap_provider {
            symbol_id allocate;
            symbol_id deallocate;
        };
        std::optional<heap_provider> heap;
        struct vector_provider {
            symbol_id allocate;
            symbol_id deallocate;
        };
        std::map<type_symbol, vector_provider> vector_providers;
        bool trace_evaluation = false;

        [[nodiscard]] decltype(functions)::const_iterator lookup_call(const namespace_scope& scope,
            std::string_view path, bool& ambiguous) const;

        [[nodiscard]] std::optional<symbol_id> lookup_extension(const namespace_scope& scope, type_symbol type,
            std::optional<std::size_t> scalar, std::string_view member, bool& ambiguous) const;

        [[nodiscard]] const symbol& operator[](symbol_id id) const {
            return files.at(id.file_index).symbols.at(id.index);
        }

        [[nodiscard]] const machine::instruction& instruction_syntax(machine::instruction_form form) const {
            return files.at(form.function.file_index).syntax.machines.instructions.at(form.declaration);
        }

        void require_portable_calls() const;
        void require_portable_storage() const;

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
            return { file, file.instances.at(key).at(index).evaluated };
        }

        [[nodiscard]] std::string runtime_name(symbol_id id, std::size_t index) const {
            const auto& name = (*this)[id].name;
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
            const auto found = functions.find(name);
            if (found == functions.end()) {
                return std::nullopt;
            }
            return found->second;
        }
    };

    struct template_diagnostic {
        std::string message;
        std::vector<diagnostic_note> related;
        // Cross-file clients can show the diagnostic at the outermost call.
        std::optional<instantiation_site> caller;
    };

    [[nodiscard]] template_diagnostic explain_template(const compilation_context& context, std::size_t owner,
        const binding_diagnostic& diagnostic, const std::function<std::string_view(std::size_t)>& source);

    [[nodiscard]] std::string describe_condition(const compilation_context& context, symbol_id id, const comparison_contract& condition);
    [[nodiscard]] std::string describe_contract(const compilation_context& context, symbol_id id, const comparison_contract& condition);

    // Borrow immutable files until return. The context owns symbols, syntax and
    // diagnostics in input order. Source spans still refer to the original bytes.
    // Functions participate in compilation-wide lookup. Variables are file-local.
    [[nodiscard]] compilation_context analyze_sources(
        std::span<const std::string_view> sources, lexer_options options = {});
    [[nodiscard]] compilation_context analyze_sources(std::span<const std::string_view> sources, lexer_options options, const language_pack& language);
} // namespace mamba
