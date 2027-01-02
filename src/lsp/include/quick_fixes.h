#pragma once

#include <analysis.h>

#include <tuple>

namespace jvav {
    class analysis::quick_fixes {
    public:
        quick_fixes(const analysis& project, std::size_t index, json::array& result, const json::object& request, std::size_t first, std::size_t last)
            : project(project), index(index), result(result), diagnostics(request.if_contains("diagnostics")),
              first(first), last(last), source(project.files[index]), text(*source.text), unit(project.context.files[index]),
              tree(unit.syntax.tree), chinese(project.instructions.chinese), automatic(request.if_contains("triggerKind") && request.at("triggerKind") == 2) {}

        void collect(bool quick, bool fix_all);

    private:
        struct replacement {
            mamba::source_span span;
            std::string text;
            std::string_view title;
        };

        const analysis& project;
        std::size_t index;
        json::array& result;
        const json::value* diagnostics;
        std::size_t first, last;
        const file& source;
        std::string_view text;
        const mamba::compilation_unit_result& unit;
        const mamba::syntax_tree& tree;
        bool chinese;
        bool automatic;
        std::set<std::size_t> fallback_sites;
        std::set<std::tuple<std::size_t, std::size_t, std::string_view>> offered_sites;
        std::unique_ptr<mamba::incremental_compilation> preview;
        unsigned remaining_previews = 8;
        unsigned remaining_parses = 16;
        bool checked_option(const diagnostic_site& site, const replacement& change);
        void syntax_recovery(const mamba::syntax_diagnostic& issue);
        void semantic_recovery(const mamba::binding_diagnostic& issue);
        struct source_token {
            mamba::token_kind kind;
            mamba::source_span span;
        };
        mutable std::optional<std::vector<source_token>> file_tokens;
        std::span<const source_token> tokens_in(mamba::source_span span) const;
        std::string fresh_name(std::string base) const;

        static std::size_t end_of(mamba::source_span span) {
            return span.offset + span.length;
        }

        static bool one_edit(std::string_view a, std::string_view b);
        std::string visible_type(std::string_view path) const;
        bool intersects(mamba::source_span span) const;
        bool has_comment(mamba::source_span span) const;
        std::optional<mamba::source_span> prefix_before(mamba::source_span span, std::string_view keyword) const;
        std::optional<mamba::source_span> parameter_list(const mamba::function_declaration& fn) const;
        std::optional<mamba::node_id> enclosing_statement(mamba::node_id expression) const;
        // Captures and instruction operands can outlive a proposed scope or
        // use a moved value without a separate name expression at that site.
        template<class Visit>
        void visit_uses(Visit visit) const {
            for (const auto& [i, symbol] : unit.bindings) {
                if (symbol.file_index != index) continue;
                visit(i, symbol);
                if (const auto storage = unit.symbol_for({i}); storage && *storage != symbol) visit(i, *storage);
            }
            for (const auto& [i, closure] : unit.closures)
                for (const auto& capture : closure.captures) visit(i, capture.source);
            for (const auto& [i, call] : unit.indirect_calls)
                if (call.binding) visit(i, *call.binding);
            for (const auto& [operand, symbol] : unit.instruction_slots) visit(operand.first, symbol);
            for (const auto& [operand, symbol] : unit.instruction_values) visit(operand.first, symbol);
        }

        json::object edit(const replacement& change) const;
        json::object workspace(json::array edits) const;
        void action(const diagnostic_site& site, std::string_view title, json::value changes, bool preferred);
        void offer(const diagnostic_site& site, const replacement& change, bool preferred = true);
        void punctuation_fix(mamba::source_span diagnostic, mamba::source_span span, mamba::token_kind kind);
        void syntax_correction(mamba::source_span span, mamba::syntax_diagnostic::correction fix);
        void syntax_fixes();
        void syntax_options(const mamba::syntax_diagnostic& issue);
        void syntax_names(const diagnostic_site& site, mamba::diagnostic_reason reason);
        void syntax_structure(const diagnostic_site& site, mamba::diagnostic_reason reason);
        void escape_options(const diagnostic_site& site);
        void character_fixes(const diagnostic_site& site);
        void number_fixes(const diagnostic_site& site, mamba::lexical_error error);
        void batch(std::string_view kind, std::string_view title, std::vector<replacement>& changes, std::size_t minimum);
        std::optional<replacement> cleanup(const diagnostic_site& site) const;
        std::span<const mamba::node_id> siblings(mamba::node_id id, bool include_top_level = true) const;
        void suggest_name(const diagnostic_site& site, std::string_view name);
        void spelling(mamba::source_span span, mamba::binding_diagnostic::unknown_name target);
        void reference_argument(mamba::source_span span, bool required);
        void boolean_conversion(mamba::source_span span, mamba::node_id expression);
        void qualify_name(const diagnostic_site& site, mamba::binding_diagnostic::ambiguous_name kind);
        std::vector<std::string> values_for(const visible_bindings& visible, mamba::type_symbol type, std::string_view preferred = {}, bool literals = true) const;
        void missing_arguments(const diagnostic_site& site, const mamba::binding_diagnostic::argument_list& args);
        std::string indent_at(std::size_t offset) const;
        std::string append_statement(mamba::source_span block, std::string statement) const;
        void missing_return(const diagnostic_site& site, const mamba::binding_diagnostic::missing_return& missing);
        void expected_value(const diagnostic_site& site, const mamba::binding_diagnostic::expected_value& expected);
        void declaration_type_fixes(const diagnostic_site& site, mamba::node_id id, mamba::type_symbol from);
        void numeric_conversion(const diagnostic_site& site, const mamba::binding_diagnostic& issue);
        void missing_case(const diagnostic_site& site, const mamba::binding_diagnostic::missing_case& missing);
        void void_statement(const diagnostic_site& site, mamba::node_id id, bool returning);
        void remove_modifier(const diagnostic_site& site, const mamba::syntax_node& node, bool override_);
        void call_syntax(const diagnostic_site& site, const mamba::syntax_node& node, mamba::binding_diagnostic::source_problem::kind problem);
        void positional_arguments(const diagnostic_site& site, std::span<const mamba::source_span> labels, std::size_t limit);
        void remove_duplicate_case(const diagnostic_site& site, const mamba::syntax_node& node);
        void source_fix(const diagnostic_site& site, const mamba::binding_diagnostic::source_problem& problem);
        void static_access(const diagnostic_site& site, const mamba::binding_diagnostic::static_call& method);
        void logical_operands(const diagnostic_site& site, const mamba::binding_diagnostic::logical_operands& operands);
        void declare_assignment(const diagnostic_site& site, bool shadow);
        void capture_result(const diagnostic_site& site, mamba::node_id expression);
        void compiler_fix(const mamba::binding_diagnostic& issue);
        void operator_options(const diagnostic_site& site, const mamba::binding_diagnostic::invalid_operator& problem);
        void index_options(const diagnostic_site& site, const mamba::binding_diagnostic::index_range& problem);
        void array_options(const diagnostic_site& site, const mamba::binding_diagnostic::array_size& problem);
        void control_options(const diagnostic_site& site, const mamba::binding_diagnostic::source_problem& problem);
        void overload_options(const diagnostic_site& site, const mamba::binding_diagnostic::overload_set& overloads);
        void argument_labels(const diagnostic_site& site);
        void declaration_options(const diagnostic_site& site, mamba::binding_diagnostic::unknown_name target);
        void add_member(const diagnostic_site& site, mamba::type_symbol receiver, std::string member, std::string_view title);
        void access_options(const diagnostic_site& site, const mamba::binding_diagnostic::restricted_member& member);
        void receiver_options(const diagnostic_site& site, mamba::diagnostic_reason reason);
        void output_argument(const diagnostic_site& site);
        void result_annotation(const diagnostic_site& site, mamba::symbol_id function);
        void annotation_options(const diagnostic_site& site, mamba::diagnostic_reason reason);
        void release_options(const diagnostic_site& site, const mamba::binding_diagnostic::unreleased_access& problem);
        void resource_options(const diagnostic_site& site, const mamba::binding_diagnostic::unavailable_resource& problem);
        mamba::type_symbol required_type(mamba::node_id expression) const;
        void base_options(const diagnostic_site& site, mamba::diagnostic_reason reason);
        void implement_method(const diagnostic_site& site, mamba::symbol_id method);
        void implement_requirement(const diagnostic_site& site, const std::string& header);
        void field_options(const diagnostic_site& site, const mamba::binding_diagnostic::field_initialization& field, mamba::diagnostic_reason reason);
        void effect_options(const diagnostic_site& site, const mamba::binding_diagnostic::function_effect& effect);
        void deprecated_options(const diagnostic_site& site);
        void lambda_type(const diagnostic_site& site, const mamba::binding_diagnostic::lambda_parameter& parameter);
        void lambda_parameters(const diagnostic_site& site, const mamba::binding_diagnostic::lambda_arity& arity);
        void constant_branch(const diagnostic_site& site, const mamba::binding_diagnostic::constant_condition& condition);
        void simplify_branch(const diagnostic_site& site, mamba::node_id statement, bool condition);
        void unreachable_branch(const diagnostic_site& site, mamba::node_id statement);
        void shorten_name(mamba::source_span span);
        void rename_binding(const diagnostic_site& site, const occurrence& name, bool shadow);
        void parameter(const diagnostic_site& site, const occurrence& name, const mamba::parameter_symbol& param);
        void remove_function(const diagnostic_site& site);
        std::optional<replacement> unused_store(mamba::node_id statement, mamba::node_id input) const;
        void remove_write_only(const diagnostic_site& site, mamba::symbol_id variable);
        void assignment(const diagnostic_site& site);
        void individual(const diagnostic_site& site);

        void deduction_fixes(const diagnostic_site& site, const mamba::binding_diagnostic::template_deduction& problem, std::span<const mamba::template_source> candidates);
        std::vector<std::string> template_choices(const mamba::call_expression& call, const mamba::binding_diagnostic::template_deduction& problem, std::span<const mamba::template_source> candidates) const;
        std::vector<std::string> reconcile_types(const diagnostic_site& site, const mamba::call_expression& call, const mamba::binding_diagnostic::template_deduction& problem);
        void constrained_instances(const diagnostic_site& site, const mamba::call_expression& call, std::span<const mamba::template_source> candidates);
        void atomic_orders(const diagnostic_site& site, const mamba::binding_diagnostic::atomic_order& orders);
        void guard_scope(const diagnostic_site& site, const mamba::binding_diagnostic::suspended_lock& lock);
        void async_return(const diagnostic_site& site, mamba::source_span name, std::optional<mamba::type_symbol> awaited_result = {});
        void async_signature(const diagnostic_site& site);
        void await_expression(const diagnostic_site& site, mamba::node_id expression);
        void yield_expression(const diagnostic_site& site, const mamba::binding_diagnostic::yield_operand& problem);
        void transfer_fixes(const diagnostic_site& site, const mamba::binding_diagnostic::transfer_error& problem);
        void value_parameter(const diagnostic_site& site, mamba::source_span name);
        std::optional<mamba::source_span> local_val(mamba::symbol_id id) const;
        void borrow_argument(const diagnostic_site& site, const mamba::binding_diagnostic::borrow_argument& problem);
        void local_reference(const diagnostic_site& site, mamba::node_id declaration);
        void reference_result(const diagnostic_site& site, mamba::node_id expression);
        void borrow_local(const diagnostic_site& site, mamba::node_id expression, std::optional<mamba::source_span> prefix);
        void earlier_move(const diagnostic_site& site, mamba::node_id expression, mamba::symbol_id owner);
        void contract_fixes(const diagnostic_site& site, const mamba::binding_diagnostic::input_requirement& requirement);
        void integer_literals(const diagnostic_site& site, const mamba::binding_diagnostic::integer_operand& choices);
        bool register_fixes(const diagnostic_site& site, const mamba::binding_diagnostic::register_request* request = nullptr);
        void native_operands(const diagnostic_site& site, mamba::node_id instruction);
        void feature_argument(const diagnostic_site& site, const mamba::binding_diagnostic::feature_argument& problem);
        void write_modes(const diagnostic_site& site, const mamba::binding_diagnostic::register_write& problem);
    };
} // namespace jvav
