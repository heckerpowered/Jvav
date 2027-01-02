#pragma once

#include <code_analysis/lexer/lexer.h>

#include <algorithm>
#include <deque>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace mamba {
    // Half-open byte range in the original file. Missing syntax has length zero.
    struct source_span {
        std::size_t offset;
        std::size_t length;

        [[nodiscard]] std::string_view text(std::string_view file) const {
            return file.substr(offset, length);
        }
    };

    // An index into one syntax_tree. Appending nodes never invalidates an ID.
    struct node_id {
        std::size_t index;
    };

    struct compilation_unit {
        std::vector<node_id> members;
        std::vector<std::string> link_libraries;
    };

    struct namespace_directive {
        source_span name;
        bool is_import;
        bool primitive = false;
    };

    struct character_value {
        unsigned width;
        std::uint32_t unit;
    };
    // A bare name is classified after all files have published their types.
    struct constraint_expression;
    using constraint_ptr = std::shared_ptr<const constraint_expression>;

    enum class variance { invariant, out, in };

    struct template_pattern {
        source_span spelling;
        std::optional<source_span> annotation;
        std::optional<source_span> integer_literal;
        bool negative = false;
        bool pack = false;
        std::variant<std::monostate, double, float, std::string, character_value> literal{};
        std::optional<source_span> default_type{};
        // An unannotated parameter introduces a type with no source spelling.
        bool implicit = false;
        variance direction = variance::invariant;
        // Inner class names are local to the signature. Only its arity participates in matching.
        std::size_t record_template_arity = 0;
        bool value_parameter = false;
    };

    enum class field_access { val, var, mut_var, ref, mut_ref };

    constexpr bool reference_field(field_access access) {
        return access == field_access::ref || access == field_access::mut_ref;
    }

    constexpr std::string_view field_specifier(field_access access) {
        if (access == field_access::ref) return "ref";
        if (access == field_access::mut_ref) return "mut ref";
        if (access == field_access::mut_var) return "mut var";
        return access == field_access::var ? "var" : "val";
    }

    enum class member_visibility { public_, protected_internal, internal, protected_, private_protected, private_ };

    struct friend_declaration {
        std::string name;
        std::optional<std::vector<std::string>> parameters{};
        bool operator==(const friend_declaration&) const = default;
    };

    struct method_modifiers {
        bool virtual_ = false;
        bool abstract = false;
        bool override_ = false;
        bool final_ = false;
        bool dispatch() const { return virtual_ || abstract || override_; }
    };

    struct native_field {
        source_span name;
        source_span type;
        field_access access = field_access::val;
        member_visibility visibility = member_visibility::public_;
        std::optional<node_id> initializer{};
        std::vector<friend_declaration> friends{};
    };

    struct mapping_index {
        node_id first;
        std::optional<node_id> last;
        bool inclusive;
    };

    // Mappings have names and access control but never occupy a record slot.
    struct property_declaration {
        native_field member;
        source_span getter{};
        source_span setter{};
        member_visibility setter_visibility;
        bool stored = false;
    };

    struct mapped_field_declaration {
        native_field member;
        source_span at;
        source_span storage;
        source_span path;
        std::vector<std::variant<source_span, mapping_index>> selectors;
    };

    enum class special_member { implicit, defaulted, deleted, custom };
    enum class lifetime_operation { copy, move, destroy };

    struct lifetime_access {
        lifetime_operation operation;
        member_visibility visibility;
        std::vector<friend_declaration> friends;
    };

    struct variant_declaration {
        source_span name;
        std::size_t arity;
        std::vector<std::size_t> type_parameters{};
    };

    // Constructor layout is queried before bodies are bound. Preserve
    // choices between possible first writes without enumerating paths.
    struct initialization_step {
        enum class kind { write, branch, alternative, join };
        kind operation;
        std::size_t field = 0;
        bool operator==(const initialization_step&) const = default;
    };

    struct native_type_declaration {
        source_span name;
        std::optional<std::vector<native_field>> fields;
        bool is_class = false;
        std::vector<template_pattern> patterns{};
        bool is_union = false;
        std::size_t alignment = 0;
        std::size_t packing = 0;
        std::vector<source_span> interfaces{};
        bool implicit_copy = false;
        std::vector<variant_declaration> variants{};
        bool is_interface = false;
        special_member copy = special_member::implicit;
        special_member move = special_member::implicit;
        bool explicit_copy = false;
        bool has_destructor = false;
        // Defaulted operations have access rules even without a function body.
        std::vector<lifetime_access> lifetime_permissions{};
        // First assignments in each non-delegating constructor. Layout only
        // depends on their relative order for fields with observable lifetimes.
        std::vector<std::vector<initialization_step>> field_initializers{};
        bool final_ = false;
        bool abstract = false;
        bool polymorphic = false;
        std::optional<source_span> initialized_base{};

        source_span enum_owner{};
        std::size_t variant_index = 0;
        std::vector<std::size_t> enum_parameters{};

        std::string local_name(std::string_view source) const {
            if (!enum_owner.length) return std::string(name.text(source));
            return std::string(enum_owner.text(source)) + "." + std::string(name.text(source));
        }

        std::vector<mapped_field_declaration> mapped_fields{};
        std::vector<property_declaration> properties{};
        bool fieldwise_constructor = false;
        bool is_annotation = false;
        bool repeatable = false;

        bool forward_declaration() const { return !fields && !is_class && !is_union; }
    };

    struct enum_declaration {
        source_span name;
        std::vector<source_span> members;
    };

    enum class borrow_kind { none, view, mut };

    struct parameter {
        source_span name;
        source_span type;
        bool requires_constant = false;
        std::string machine_type{};
        bool temporary = false;
        borrow_kind borrow = borrow_kind::none;
        bool pack = false;
        // A view pack deduces string views for text and passes other values unchanged.
        bool view_pack = false;
        std::optional<node_id> default_value{};
        std::optional<std::size_t> default_from{};
        std::size_t default_nodes = 0;
        bool inline_block = false;
        bool inferred_type = false;
        bool reference = false;
        std::string receiver_type{};
        std::optional<std::size_t> primary_field{};
        bool move_parameter = false; // May take over an explicitly moved argument's storage.
        bool value_parameter = false; // Preserve ordinary value passing during template deduction.
        bool deferred = false;

        // A defer parameter spells the result type but deduces its producer.
        bool implicit_pattern() const { return inferred_type || deferred; }
    };

    enum class external_abi { c, system, invalid };

    struct function_type_syntax {
        source_span span;
        external_abi abi;
        std::vector<source_span> parameters;
        source_span result;
        // A receiver occupies the first parameter slot at invocation.
        bool receiver = false;
    };

    enum class import_mode { linked, dynamic, optional };

    struct native_import {
        std::string library;
        std::string symbol; // Empty for a block, where each function supplies its own name.
        import_mode mode = import_mode::linked;
    };

    struct external_declaration {
        // Declarations in the same extern block share the quoted ABI span.
        source_span abi_name;
        external_abi abi;
        std::shared_ptr<const native_import> imported{};
        std::optional<node_id> fallback{};
        std::optional<node_id> forwarded_call{};
        bool c_variadic = false;

        bool dynamic() const { return imported && imported->mode != import_mode::linked; }
        bool optional() const { return imported && imported->mode == import_mode::optional; }
    };

    enum class evaluation_policy { ordinary, constant_capable, immediate };
    enum class inline_policy { none, preferred, required };

    struct decimal_bound {
        std::uint64_t magnitude;
        bool negative;
        bool operator==(const decimal_bound&) const = default;
    };

    enum class scalar_kind { alias, range, distinct };

    struct scalar_declaration {
        source_span name;
        source_span base;
        scalar_kind kind;
        std::optional<decimal_bound> lower, upper;
        std::vector<template_pattern> patterns{};
        std::vector<node_id> reflected_operands{};
    };

    // Parameter positions refer to entry values, even after local reassignment.
    struct result_operand {
        bool operator==(const result_operand&) const = default;
    };
    struct contract_guard {
        std::size_t parameter;
        bool when_true;
        bool operator==(const contract_guard&) const = default;
    };
    struct contract_call {
        node_id expression;
        std::string spelling;
        bool operator==(const contract_call& other) const { return expression.index == other.expression.index && spelling == other.spelling; }
    };
    using contract_operand = std::variant<decimal_bound, std::size_t, result_operand, contract_call>;

    enum class instruction_kind { none, fence, assume, assume_bounds, object_address, exclusive, readable, writable, aligned, system_error, fault_transfer, native_syscall, link_address, entry_address, fastfail, exchange_acquire, store_release, constant_assertion, literal_query, emit, use_register, supports, choose,
        text_construct, text_size, text_bytes, text_empty, text_units, text_as_bytes, text_boundary, text_slice,
        array_construct, span_array,
        trailing_block,
        atomic_load, atomic_store, atomic_exchange, atomic_compare_exchange,
        atomic_fetch_add, atomic_fetch_sub, atomic_fetch_and, atomic_fetch_or, atomic_fetch_xor };

    constexpr bool atomic_instruction(instruction_kind kind) {
        return kind >= instruction_kind::atomic_load && kind <= instruction_kind::atomic_fetch_xor;
    }

    constexpr bool iteration_instruction(instruction_kind kind) {
        return kind == instruction_kind::trailing_block;
    }

    constexpr bool memory_predicate(instruction_kind kind) {
        return kind == instruction_kind::readable || kind == instruction_kind::writable || kind == instruction_kind::aligned;
    }

    // Parameter positions denote entry values. Range lengths count elements,
    // while alignment is expressed in bytes.
    using memory_extent = std::variant<std::size_t, decimal_bound>;

    struct memory_requirement {
        std::size_t pointer;
        instruction_kind access;
        memory_extent extent;
        // disjoint(p, q, n) constrains two ranges without granting access.
        std::optional<std::size_t> other{};
        bool operator==(const memory_requirement&) const = default;
    };

    enum class ownership_effect { require, unsafe_require, acquire, release };

    struct ownership_contract {
        std::size_t parameter;
        ownership_effect effect;
        source_span span;
    };

    struct comparison_contract {
        bool postcondition;
        contract_operand left;
        token_kind operation;
        contract_operand right;
        source_span span{};
        std::optional<contract_guard> guard{};
        bool when_result_true = false;
        bool safety = false;
        source_span failure{};

        bool operator==(const comparison_contract& other) const {
            return safety == other.safety && postcondition == other.postcondition && left == other.left && operation == other.operation &&
                   right == other.right && guard == other.guard && when_result_true == other.when_result_true;
        }
    };

    struct batch_specialization {
        source_span operation;
        source_span factory;
    };

    struct reference_sources {
        std::vector<std::size_t> parameters;
        std::optional<std::size_t> condition{};
        bool operator==(const reference_sources&) const = default;
    };

    struct function_contracts {
        bool noalloc = false;
        bool isolated = false;
        bool noreturn = false;
        bool nodiscard = false;
        bool file_private = false;
        bool accepts_all = false;
        std::vector<comparison_contract> conditions;
        std::vector<memory_requirement> memory;
        std::vector<ownership_contract> ownership;
        bool constant_time = false;
        reference_sources result_sources{};
        std::shared_ptr<const batch_specialization> batch{};

        bool declares_safety() const {
            return !memory.empty() || std::ranges::any_of(conditions, [](const auto& c) { return c.safety; }) ||
                std::ranges::any_of(ownership, [](const auto& c) { return c.effect == ownership_effect::unsafe_require; });
        }

        bool constrains_inputs() const {
            return std::ranges::any_of(conditions, [](const auto& c) { return !c.postcondition && !c.safety; }) ||
                   std::ranges::any_of(ownership, [](const auto& c) { return c.effect == ownership_effect::require; });
        }
    };

    // A standalone constructor can assemble fields directly. With a primary
    // constructor, secondary constructors delegate through the overload set.
    enum class constructor_kind { none, custom, primary, secondary, field_defaults, inherited_fields, copy, move };

    struct function_declaration {
        source_span name;
        std::vector<parameter> parameters;
        std::optional<source_span> return_type;
        // Function declarations determine the size of every syntax node.
        // External metadata is immutable once the parser finishes the body.
        std::variant<node_id, std::shared_ptr<const external_declaration>> implementation;
        // A source-level promise. Inferred purity of helpers does not change their declarations.
        bool declared_pure = false;
        inline_policy inlining = inline_policy::none;
        evaluation_policy evaluation = evaluation_policy::ordinary;
        // Machine bodies use ordinary statements, but belong to the target's
        // overload set and never enter the source-level function namespace.
        std::string machine_target{};
        bool is_instruction = false;
        bool unsafe_call = false;
        bool declared_noexcept = false;
        // Only source definitions have patterns. Concrete copies point
        // back to the selected definition for source navigation.
        std::vector<template_pattern> patterns{};
        std::optional<node_id> template_origin{};
        function_contracts contracts{};
        // An instance method has a synthetic first parameter named this. Keep its
        // declared access separate from the inferred calling convention.
        source_span owner{};
        borrow_kind receiver_access = borrow_kind::none;
        bool extension = false;
        bool is_static = false;
        constraint_ptr constraint{};
        bool is_lambda = false;
        bool interface_default = false;
        bool naked = false;
        bool deduce_result = false;
        bool expression_body = false;
        token_kind overloaded_operator = token_kind::bad_token;
        bool explicit_conversion = false;
        bool dynamic_dispatch = false;
        bool destructor = false;
        member_visibility visibility = member_visibility::public_;
        constructor_kind constructor = constructor_kind::none;
        borrow_kind result_reference = borrow_kind::none;
        method_modifiers modifiers{};
        std::vector<friend_declaration> friends{};

        source_span enum_owner{};

        std::string accessor_name{};
        bool asynchronous = false;
        bool yielding = false;
        bool primitive = false;

        // The body determines the concrete capture layout. The annotation
        // constrains the result obtained when that value is demanded.
        std::optional<source_span> deferred_result{};

        bool resumable() const { return asynchronous || yielding; }

        std::string owner_name(std::string_view source) const {
            if (!enum_owner.length) return std::string(owner.text(source));
            return std::string(enum_owner.text(source)) + "." + std::string(owner.text(source));
        }

        [[nodiscard]] bool has_receiver() const { return owner.length && !is_static; }

        // Enclosing type parameters precede the method name in the source.
        // Only the remaining parameters can be supplied at the call site.
        [[nodiscard]] bool method_template() const {
            return owner.length && !extension && constructor == constructor_kind::none &&
                !patterns.empty() && patterns.back().spelling.offset >= name.offset;
        }

        [[nodiscard]] std::size_t argument_count() const {
            if (!is_instruction) return parameters.size();
            return parameters.size() - std::ranges::count(parameters, true, &parameter::temporary);
        }

        [[nodiscard]] std::size_t parameter_index(std::size_t argument) const {
            if (!is_instruction) return argument;
            for (std::size_t i = 0; i < parameters.size(); ++i) {
                if (parameters[i].temporary) continue;
                if (!argument) return i;
                --argument;
            }
            return parameters.size();
        }

        [[nodiscard]] bool selects_instructions() const {
            return !machine_target.empty() && !is_instruction && std::ranges::any_of(parameters, [](const parameter& p) { return p.machine_type == "operand"; });
        }

        [[nodiscard]] bool has_constant_parameters() const {
            return std::ranges::any_of(parameters, &parameter::requires_constant);
        }

        [[nodiscard]] const node_id* body() const {
            if (const auto* ext = external()) return ext->fallback ? &*ext->fallback : nullptr;
            return std::get_if<node_id>(&implementation);
        }
        [[nodiscard]] const external_declaration* external() const {
            const auto* entry = std::get_if<std::shared_ptr<const external_declaration>>(&implementation);
            return entry ? entry->get() : nullptr;
        }
    };

    struct variable_declaration {
        token_kind keyword;
        source_span name;
        std::optional<source_span> type;
        node_id initializer;
        bool requires_constant = false;
        bool iteration_parameter = false;
        source_span block_method{};
        bool explicit_alias = false;
        bool constructing = false;
        bool match_subject = false;
        bool match_receiver = false;
        bool binding_source = false;
        bool ignored_binding = false;
        bool ends_binding = false;
        // Initialized storage for a declaration in a call argument. The following
        // name expression supplies the parameter context for type inference.
        bool argument_storage = false;
        bool deferred = false;
        std::size_t deferred_input = 0;
    };

    struct block_statement {
        std::vector<node_id> statements;
        bool requires_constant = false;
        bool architecture_scope = false;
        // Each child is a separate instantiation with its own continue target.
        bool expanded_loop = false;
    };

    struct if_statement {
        node_id condition;
        node_id then_branch;
        std::optional<node_id> else_branch;
        // First condition node for an if constexpr, absent for ordinary if.
        std::optional<node_id> constant_begin{};
    };

    enum class match_form { statement, value, result, iteration };

    struct match_arm {
        // Tests run before introducing bindings and evaluating the guard.
        // Plain record destructuring has bindings but no tests.
        std::vector<node_id> tests;
        std::vector<node_id> bindings;
        std::optional<node_id> guard;
        node_id body;
        source_span pattern{};
    };

    struct match_statement {
        match_form form;
        std::optional<node_id> subject;
        std::vector<match_arm> arms;
        std::optional<node_id> fallback;

        [[nodiscard]] bool has_total_arm() const {
            return fallback || (!arms.empty() && arms.back().tests.empty() && !arms.back().bindings.empty() && !arms.back().guard);
        }

        template<class Visit>
        void for_each_child(Visit visit) const {
            if (subject) visit(*subject);
            for (const auto& arm : arms) {
                for (auto test : arm.tests) visit(test);
                for (auto binding : arm.bindings) visit(binding);
                if (arm.guard) visit(*arm.guard);
                visit(arm.body);
            }
            if (fallback) visit(*fallback);
        }
    };

    struct while_statement {
        node_id condition;
        node_id body;
    };

    struct do_while_statement {
        node_id body;
        node_id condition;
    };

    // These two declarations share a type, but evaluate in source order.
    // Their names are the 'for' keyword and the range delimiter.
    struct range_initializer {
        node_id counter;
        node_id limit;
    };

    struct for_statement {
        node_id initializer;
        node_id condition;
        node_id update;
        node_id body;
        bool discard_update = false;
        // A closed range exits before incrementing its last value.
        std::optional<node_id> last_iteration{};
    };

    struct break_statement { std::optional<node_id> expression{}; };
    enum class control_kind { block, loop, transfer, callback };
    struct control_expression {
        node_id statement;
        control_kind kind;
    };
    struct continue_statement {};

    struct return_statement {
        std::optional<node_id> expression;
        bool completes_construction = false;
    };

    struct throw_statement { node_id expression; };
    struct unevaluated_expression {
        node_id operand;
        enum kind { nonthrowing, explain, prove } query = nonthrowing;
        source_span property{};
        std::optional<node_id> message{};
    };
    using noexcept_expression = unevaluated_expression;
    struct caught_value { source_span type; };

    struct exception_handler {
        // An absent pattern catches everything. A binding has a caught_value
        // initializer, while a member pattern names one enumerator.
        std::optional<node_id> pattern;
        std::optional<node_id> binding;
        node_id body;
        std::vector<node_id> alternatives;
        std::optional<node_id> guard;
        // Statement guards preserve the original exception across calls.
        std::optional<node_id> saved;
        std::optional<node_id> resume;
        source_span catch_site{}; // Empty for handlers synthesized by lowering.

        template<class Visit>
        void for_each_pattern(Visit visit) const {
            visit(pattern);
            for (auto member : alternatives) visit(std::optional{ member });
        }
    };

    enum class try_kind { statement, value, optional, forced };

    struct try_expression {
        try_kind kind;
        node_id body;
        std::vector<exception_handler> handlers;
    };

    struct expression_statement {
        node_id expression;
        bool requires_constant = false;
        bool discarded = false;
        bool declares_arguments = false;
    };

    enum class instruction_set { aarch64, x86_64, jvm, msil };

    struct assembly_instruction {
        source_span span;
        std::string mnemonic;
        std::vector<std::string> operands;
    };

    // Consecutive instruction statements share a label scope and an operand stack.
    struct assembly_expression {
        instruction_set target;
        std::vector<assembly_instruction> instructions;
        bool terminates = false;
        bool bound_operands = false;
    };

    // The enclosing node's span contains the name or the complete literal.
    struct name_expression {
        bool template_argument = false;
        bool expand = false;
        bool contract_result = false;
        bool global = false;
        bool declared_argument = false;
        std::size_t deferred_input = 0;
    };
    struct fold_marker {};
    struct invalid_pack {
        enum class reason { expansion, fold, empty_fold };
        reason cause;
        source_span operation{};
        source_span pack{};
        bool left = true;
    };
    struct pack_iteration {
        source_span element;
        source_span pack;
        node_id body;
        std::optional<node_id> input{};
        std::optional<node_id> limit{};
        bool inclusive = false;
    };

    struct qualified_name_expression {
        source_span qualifier;
        std::size_t dot_offset;
        source_span member;
        bool path_prefix = false;
        std::optional<std::size_t> pattern_arity{};
        bool backing = false;

        // Implicit receiver fields have no qualifier either, but no source dot.
        bool contextual_enum() const noexcept { return !qualifier.length && !backing && dot_offset < member.offset; }
    };

    // The digits of a wide literal remain in the source until binding.
    struct wide_integer_literal {};
    struct register_literal {
        std::size_t index;
        std::optional<unsigned> encoding;
        bool operator==(const register_literal&) const = default;
    };

    struct literal_expression {
        // Plain UTF-8 strings reference source bytes by offset. Escaped
        // and wide strings own the encoded bytes in native code-unit order.
        std::variant<std::uint64_t, wide_integer_literal, character_value, double, float, bool, source_span, std::string, register_literal> value;
        unsigned string_width = 8;
        bool c_string = false;
        // Folded queries, pack lengths and other synthesized constants use
        // the same node representation but have no source literal.
        bool written = false;
    };

    // The closure has its own function scope. body_nodes counts its
    // postorder range through the block, excluding the synthetic declaration.
    struct lambda_expression {
        node_id declaration;
        node_id body;
        std::size_t body_nodes;
        bool implicit_parameters = false;
        bool deferred = false;
    };

    struct array_expression { std::vector<node_id> elements; };
    struct subscript_expression {
        node_id array, index;
        // A write-only target need not be readable (e.g. inserting a key).
        bool assignment_target = false;
        source_span site{};
        std::vector<node_id> additional{};
    };

    struct parenthesized_expression {
        node_id expression;
    };

    constexpr bool text_instruction(instruction_kind kind) {
        return kind >= instruction_kind::text_construct && kind <= instruction_kind::text_slice;
    }

    struct call_expression {
        source_span name;
        std::vector<node_id> arguments;
        instruction_kind instruction = instruction_kind::none;
        unsigned word_bits = 0;
        std::vector<node_id> template_arguments{};
        bool method = false;
        // A bare call in an extension may resolve to a free function. Retain
        // its receiver so a later edit to imports can change that decision.
        std::optional<node_id> implicit_receiver{};
        // An unqualified call to a static member of the enclosing type.
        source_span static_owner{};
        // In an expression such as factory()(x), the first operand supplies
        // the function address. It is evaluated before the arguments.
        bool invoke_value = false;
        bool checked_conversion = false;
        // A synthesized getter, operator and setter share the evaluated indices.
        std::optional<node_id> read_modify_write{};
        bool postfix = false;
        bool increment_result = false;
        bool conditional_write = false;
        // Labels belong to the trailing explicit arguments, excluding any receiver.
        std::vector<source_span> labels{};
        // After binding, arguments are in parameter order. The permutation
        // visits explicit arguments in source order, then omitted defaults.
        std::vector<std::size_t> evaluation_order{};
        std::size_t defaults_used = 0;
        // Protocol calls use the source position of 'for', '..' or '..<'.
        std::string_view protocol_member{};
        bool iteration_call = false;
        bool contract = false;
        bool optional_import = false;
        bool forward_import = false;
        bool trailing_lambda = false;
        // Final assembly of an object inside its generated field initializer.
        bool assemble_fields = false;
        bool uninitialized = false;
        bool delegation = false;
        bool copy_construction = false;
        bool base_init = false;
        bool super_call = false;
        bool base_copy = false;
        source_span super_interface{};
        bool global = false;

        std::size_t positional_count() const { return arguments.size() - labels.size() - trailing_lambda; }
        bool is_trailing_lambda(std::size_t i) const { return trailing_lambda && i + 1 == arguments.size(); }
        bool is_range_argument() const { return protocol_member == "range_to" || protocol_member == "range_until"; }
        bool uses_ordinary_lookup() const { return protocol_member.empty() || iteration_call || is_range_argument(); }

        [[nodiscard]] std::size_t supplied_count() const { return arguments.size() - defaults_used; }

        [[nodiscard]] std::size_t parameter_at(std::size_t step) const {
            return evaluation_order.empty() ? step : evaluation_order[step];
        }

        [[nodiscard]] bool uses_default(std::size_t parameter) const {
            return defaults_used && std::ranges::binary_search(
                std::span(evaluation_order).last(defaults_used), parameter);
        }

        void for_each_bound_label(auto visit) const {
            if (evaluation_order.empty()) return;
            const auto first = supplied_count() - labels.size() - trailing_lambda;
            for (std::size_t i = 0; i < labels.size(); ++i)
                visit(labels[i], evaluation_order[first + i]);
        }

        // Missing parameters occupy the last steps. Their values are filled
        // in only after overload resolution has selected a declaration.
        void order_arguments(std::vector<std::size_t> order) {
            if (order.empty()) return;
            std::vector<node_id> ordered(order.size());
            for (std::size_t i = 0; i < arguments.size(); ++i) ordered[order[i]] = arguments[i];
            defaults_used = ordered.size() - arguments.size();
            arguments = std::move(ordered);
            evaluation_order = std::move(order);
        }

        void restore_arguments() {
            if (evaluation_order.empty()) return;
            std::vector<node_id> original;
            for (std::size_t i = 0; i < supplied_count(); ++i)
                original.push_back(arguments[evaluation_order[i]]);
            arguments = std::move(original);
            evaluation_order.clear();
            defaults_used = 0;
        }
    };

    struct bit_interval {
        node_id begin;
        node_id end;
        bool inclusive = false;
    };

    enum class cast_kind { convert, checked, test, negated_test };

    struct unary_expression {
        token_kind operation;
        node_id operand;
        source_span operator_span{}; // The type name for a cast.
        std::optional<bit_interval> interval{};
        bool path_prefix = false;
        std::optional<std::size_t> payload_index{};
        cast_kind cast = cast_kind::convert;
        bool case_projection = false;
        // A pattern projects either a named field or a position with exact arity.
        bool named_binding = false;
        std::size_t binding_arity = 0;
        std::size_t binding_index = 0;
    };

    struct binary_expression {
        node_id left;
        token_kind operation;
        node_id right;
        source_span operator_span{};
        bool field_placement = false;
        bool expanded_fold = false;
        bool match_label = false;
        bool default_equality = false;

        [[nodiscard]] std::string_view operator_text(std::string_view source) const {
            // Generated comparisons point to a label or range delimiter.
            switch (operation) {
                case token_kind::double_equals: return "==";
                case token_kind::greater_equals: return ">=";
                case token_kind::less_equals: return "<=";
                case token_kind::less: return "<";
                case token_kind::double_ampersand: return "&&";
                default: break;
            }
            return operator_span.text(source);
        }
    };

    struct assignment_expression {
        node_id target;
        token_kind operation;
        node_id value;
        source_span operator_span{};
        // Reserved in postorder for the binary call in an overloaded compound assignment.
        std::optional<node_id> compound_call{};
        bool postfix = false;
        bool increment = false;
        bool conditional_write = false;

        bool overloaded_compound() const { return compound_call && value.index == compound_call->index; }
    };

    // Retain a child position after a lexical or syntax error.
    struct error_expression {};
    struct null_expression {};
    // A folded default or a read of an already evaluated argument.
    struct default_argument {
        std::optional<std::size_t> from;
        // Constant specialization can request this input outside the call frame.
        std::optional<node_id> source{};
    };
    struct layout_expression {
        source_span type;
        bool alignment;
        source_span field{};
        std::optional<node_id> operand{};
        bool reflect = false;
    };

    using syntax_value = std::variant<
        compilation_unit, namespace_directive, scalar_declaration, native_type_declaration, enum_declaration, function_declaration, variable_declaration,
        block_statement, if_statement, match_statement, while_statement, do_while_statement, for_statement, range_initializer, pack_iteration, fold_marker, invalid_pack,
        break_statement, continue_statement, return_statement, expression_statement,
        name_expression, qualified_name_expression, literal_expression, array_expression, subscript_expression, parenthesized_expression, call_expression,
        throw_statement, unevaluated_expression, caught_value, try_expression,
        unary_expression, binary_expression, assignment_expression, control_expression, error_expression, null_expression, layout_expression,
        assembly_expression, default_argument, lambda_expression>;

    struct syntax_node {
        source_span span;
        syntax_value value;
        bool unsafe_context = false;
        // Preserve a written prefix without replacing a call or an lvalue
        // with a wrapper node. Its span still identifies the operand.
        bool unsafe_prefix = false;
        constraint_ptr query{};
        bool move_prefix = false;
        bool ref_prefix = false;
        bool simple_assignment_target = false;
        // Plain try preserves the category and identity of its operand.
        bool checked_prefix = false;
    };

    // Unevaluated expressions have their own postorder numbering. They must
    // never enter lowering, effect collection or the caller's evaluation tree.
    struct constraint_expression {
        source_span span{};
        source_span application{};
        source_span subject{};
        std::vector<syntax_node> nodes;
        struct requirement {
            node_id expression;
            std::optional<source_span> type;
        };
        std::vector<requirement> requirements;
    };

    struct interface_declaration {
        source_span name;
        bool structural;
        std::vector<template_pattern> patterns{};
        std::vector<parameter> associated{};
        std::vector<function_declaration> requirements{};
        std::vector<source_span> requirement_headers{};
        std::vector<node_id> defaults{};
        std::vector<source_span> bases{};
    };

    struct extension_block {
        source_span receiver;
        std::vector<template_pattern> patterns{};
        std::vector<source_span> interfaces{};
        constraint_ptr constraint{};
        struct member {
            node_id method;
            bool override_;
        };
        std::vector<member> methods{};
        source_span closing_brace{};
    };

    struct concept_declaration {
        source_span name;
        std::vector<template_pattern> patterns;
        std::vector<parameter> parameters;
        constraint_ptr condition;
    };

    // Ownership is a compile-time fact. Never lower it to a test of the lock word.
    struct ownership_test {
        node_id predicate;
        node_id resource;
        bool held;
    };

    inline std::optional<ownership_test> ownership_assumption(std::span<const syntax_node> nodes, node_id condition) {
        auto strip = [&](node_id id) {
            while (const auto* group = std::get_if<parenthesized_expression>(&nodes[id.index].value)) id = group->expression;
            return id;
        };
        auto term = strip(condition);
        bool held = true;
        if (const auto* op = std::get_if<unary_expression>(&nodes[term.index].value); op && op->operation == token_kind::bang) {
            held = false;
            term = strip(op->operand);
        }
        const auto* call = std::get_if<call_expression>(&nodes[term.index].value);
        if (!call || call->instruction != instruction_kind::exclusive || call->arguments.size() != 1) return {};
        return ownership_test{ term, strip(call->arguments.front()), held };
    }

    // Argument expressions are stored after ordinary members, outside their
    // executable ranges. Declaration offsets survive template instantiation.
    struct annotation_use {
        source_span subject;
        node_id first;
        node_id invocation;
    };

    struct error_set_declaration {
        source_span name;
        std::string spelling;
        std::vector<std::pair<source_span, std::string>> members;
    };

    struct syntax_tree {
        std::vector<error_set_declaration> error_sets{};
        std::vector<annotation_use> annotations{};
        std::vector<source_span> primitive_annotations{};
        std::vector<concept_declaration> concepts{};
        std::vector<interface_declaration> interfaces{};
        std::vector<extension_block> extensions{};
        std::vector<syntax_node> nodes;
        // The root ends the parsed source. Instantiation appends copies
        // after this boundary and adds them to the unit's member list.
        node_id root{};

        // Nested function types precede the types that mention them.
        std::vector<function_type_syntax> function_types{};

        // Binding holds spans into nodes. A synthesized argument is immediately
        // addressable by ID, but joins the contiguous tree between traversals.
        // A synthesized call may append its own argument nodes during
        // binding. Keep the call and its argument list stable until publication.
        std::deque<syntax_node> pending_defaults{};

        // Binding can replace an operator, a compile-time branch or a loop.
        // Only parsed nodes need restoring, generated instances are discarded.
        std::vector<std::pair<node_id, syntax_node>> original_nodes{};

        void remember(node_id id) {
            if (id.index <= root.index) original_nodes.emplace_back(id, nodes[id.index]);
        }

        void restore() {
            while (!original_nodes.empty()) {
                auto& [id, node] = original_nodes.back();
                nodes[id.index] = std::move(node);
                original_nodes.pop_back();
            }
        }

        node_id append_default(source_span site, syntax_value value) {
            const node_id id{ nodes.size() + pending_defaults.size() };
            pending_defaults.push_back({ site, std::move(value) });
            return id;
        }

        void publish_defaults() {
            if (pending_defaults.empty()) return;
            nodes.insert(nodes.end(), std::make_move_iterator(pending_defaults.begin()), std::make_move_iterator(pending_defaults.end()));
            pending_defaults.clear();
        }

        syntax_node& mutable_node(node_id id) {
            return id.index < nodes.size() ? nodes[id.index] : pending_defaults.at(id.index - nodes.size());
        }

        [[nodiscard]] const syntax_node& operator[](node_id id) const {
            return id.index < nodes.size() ? nodes[id.index] : pending_defaults.at(id.index - nodes.size());
        }

        [[nodiscard]] const call_expression* default_call(const call_expression& call, std::size_t i) const {
            return call.uses_default(i) ? std::get_if<call_expression>(&(*this)[call.arguments[i]].value) : nullptr;
        }

        [[nodiscard]] node_id argument_source(node_id id) const {
            while (const auto* argument = std::get_if<default_argument>(&(*this)[id].value)) {
                if (!argument->source) break;
                id = *argument->source;
            }
            return id;
        }

        [[nodiscard]] std::optional<std::size_t> copied_argument(node_id id) const {
            const auto* argument = std::get_if<default_argument>(&(*this)[id].value);
            return argument ? argument->from : std::nullopt;
        }
    };
} // namespace mamba
