#include <library_roles.h>
#include "resource_states.h"
#include "../proof/queries.h"
#include <code_analysis/binding/allocation.h>
#include <code_analysis/binding/operations.h>
#include <code_analysis/binding/construction.h>
#include <code_analysis/binding/evaluation.h>
#include <code_analysis/binding/closures.h>
#include <code_analysis/flow/closures.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/extension_probe.h>
#include <code_analysis/binding/inlining.h>
#include <code_analysis/binding/operators.h>
#include <code_analysis/assembly.h>
#include <code_analysis/compilation.h>
#include <messages.h>

#include <code_analysis/parser/parse_members.h>
#include <code_analysis/parser/syntax_children.h>
#include <code_analysis/standard_library.h>
#include <code_analysis/binding/templates.h>

#include "analysis_functions.h"
#include "file_jobs.h"

#include <algorithm>
#include <initializer_list>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>
#include <unordered_map>
#include <unordered_set>

namespace mamba::detail {
    // Read contracts before template instantiation. Never retain views into
    // an editor buffer or grant a replacement module trusted storage effects.
    void register_operations(compilation_unit_result& file, std::string_view source) {
        const auto& tree = file.syntax.tree;
        file.operations.clear();
        if (tree.annotations.empty() || !std::ranges::contains(file.scope.imports, library_roles::operations)) return;
        const auto library = all_library_sources();
        const auto original = std::ranges::find_if(library, [&](const auto& entry) { return source == entry.text; });
        if (original != library.end()) read_embedded_operations(file, original->text);
    }

    void read_embedded_operations(compilation_unit_result& file, std::string_view source) {
        const auto& tree = file.syntax.tree;
        for (const auto& use : tree.annotations) {
            const auto& call = std::get<call_expression>(tree[use.invocation].value);
            if (call.arguments.size() != 1 || !call.labels.empty()) continue;
            const auto* literal = std::get_if<literal_expression>(&tree[call.arguments.front()].value);
            if (!literal || literal->c_string || literal->string_width != 8) continue;
            const auto* value = std::get_if<source_span>(&literal->value);
            if (!value) continue;
            file.operations.emplace(use.subject.offset, compilation_unit_result::operation_contract{call.name.text(source), value->text(source)});
        }
    }

    namespace {
        auto lookup_type_member(const compilation_context& context, type_symbol type, std::string_view name) {
            // Keep an instance-only match for the missing-object diagnostic.
            auto instance = context.functions.end();
            while (is_native_type(type)) {
                const auto& record = context.declarations.native_definition(type);
                const auto found = context.functions.find(method_key(record.name, name));
                if (found != context.functions.end()) {
                    if (context.function_syntax(found->second).is_static) return found;
                    if (instance == context.functions.end()) instance = found;
                }
                type = record.base;
            }
            return instance;
        }

        resource_effect bind_resource_effect(const compilation_unit_result& file, source_span name) {
            if (file.operations.empty()) return {};
            const auto [first, last] = file.operations.equal_range(name.offset);
            for (auto it = first; it != last; ++it) {
                const auto& contract = it->second;
                resource_action action;
                if (contract.kind == "resource_probe") action = resource_action::probe;
                else if (contract.kind == "resource_use") action = resource_action::use;
                else if (contract.kind == "resource_close_on_zero") action = resource_action::close_on_zero;
                else continue;
                const auto index = resource_index(contract.argument);
                if (index != std::size(resource_states)) return {action, index};
            }
            return {};
        }

        void report_duplicate(compilation_unit_result& file, const symbol& declaration) {
            file.binding_diagnostics.push_back(binding_diagnostic::at(declaration.name_span, file.syntax.language, msg::duplicate_declaration, declaration.name));
            if (const auto* local = std::get_if<variable_symbol>(&declaration.value))
                file.binding_diagnostics.back().detail = binding_diagnostic::source_problem{binding_diagnostic::source_problem::duplicate_local, local->declaration};
        }

        void use_free_call(compilation_unit_result& file, node_id node) {
            auto& call = std::get<call_expression>(file.syntax.tree.nodes[node.index].value);
            if (!call.implicit_receiver || !call.method) return;
            call.arguments.erase(call.arguments.begin());
            call.method = false;
            call.instruction = instruction_kind::none;
        }

        void bind_call(compilation_unit_result& file, node_id node, const call_expression& call,
                       symbol_id target, const symbol& declaration) {
            if (call.implicit_receiver) use_free_call(file, node);
            const auto* function = std::get_if<function_symbol>(&declaration.value);
            if (!function) {
                // Inferred locals acquire their type when the initializer is
                // bound. Keep this reference separate from direct callees.
                file.indirect_calls.emplace(node.index, indirect_call{ type_symbol::error, target, {} });
                return;
            }
            file.bindings.emplace(node.index, target);
        }

        bool defer_for_operators(const declaration_index& declarations) {
            const auto& operators = declarations.overloaded_operators;
            return operators.contains(token_kind::conversion_operator) || operators.contains(token_kind::star);
        }

        bool bind_signature_only(const file_binding& file, const function_declaration& function) {
            return file.signatures_only && !function.deduce_result &&
                function.evaluation == evaluation_policy::ordinary && function.machine_target.empty();
        }

        // Entries refer to exact spellings from one source file. A directive
        // starts a new lookup scope, and template applications are never cached.
        using annotation_cache = std::unordered_map<std::string_view, type_argument>;

        class member_binder {
        public:
            member_binder(std::size_t file_index, std::span<const syntax_node> nodes, file_binding& file, const substitutions* bindings = nullptr, annotation_cache* annotations = nullptr) :
                file_index(file_index), source(file.semantics.source), nodes(nodes), output(file.semantics.file), file(file), bindings(bindings), annotations(annotations) {}

            void bind_annotation_arguments(const annotation_use& use) {
                const auto& call = std::get<call_expression>(nodes[use.invocation.index].value);
                for (const auto argument : call.arguments) bind_expression(argument, file.globals);
            }

            void declare_for_alias(member_range member) {
                const auto& fn = std::get<function_declaration>(nodes[member.root.index].value);
                bind_function(member.root, fn, true);
                if (!fn.body() || bind_signature_only(file, fn)) return;
                // Reuse the deferred body path. Only result deduction can
                // request this body before the rest of the declarations.
                file.constant_bodies.insert(member.root.index);
                file.deferred_members.push_back(member);
                if (fn.deduce_result) file.pending_results.emplace(output.symbol_for(member.root)->index, member);
            }

            void bind(node_id member, const std::function<bool(member_range)>& reuse_body = {}) {
                const auto* function = std::get_if<function_declaration>(&nodes[member.index].value);
                if (function && !function->patterns.empty()) {
                    if (function->name.length) file.template_members.push_back({ file.next_member_start, member });
                    file.next_member_start = member.index + 1;
                    return;
                }
                const bool signature_only = function && bind_signature_only(file, *function);
                const bool expand = !signature_only && std::ranges::any_of(nodes.subspan(file.next_member_start, member.index + 1 - file.next_member_start), [](const syntax_node& n) {
                    if (const auto* branch = std::get_if<if_statement>(&n.value)) return branch->constant_begin.has_value();
                    return std::holds_alternative<pack_iteration>(n.value);
                });
                if (function) {
                    if (function->deduce_result) {
                        // All signatures must be visible before a forward
                        // caller can request the result of this body.
                        depends_on_pending_call = true;
                    }
                    bind_function(member, *function, signature_only || expand);
                    if (signature_only) {
                        file.next_member_start = member.index + 1;
                        return;
                    }
                } else if (!expand) {
                    const auto* variable = std::get_if<variable_declaration>(&nodes[member.index].value);
                    const bool publish = variable && variable->requires_constant && variable->keyword == token_kind::val_keyword;
                    bind_statement(member, file.globals);
                    if (publish) {
                        if (const auto id = output.symbol_for(member)) file.constants.push_back(*id);
                    }
                }
                if (expand) {
                    file.constant_bodies.insert(member.index);
                    depends_on_pending_call = true;
                }

                const member_range range{ file.next_member_start, member };
                file.next_member_start = member.index + 1;
                // Names and signatures are current. A cached body must still
                // agree with these bindings before skipping type resolution.
                if (function && !expand && reuse_body && reuse_body(range)) return;
                if (machine_body) {
                    file.machine_members.push_back(range);
                    return;
                }
                if (depends_on_pending_call || (file.semantics.templates && file.semantics.templates->pending_initializers())) {
                    // A fitting integer literal needs neither overloads nor pending
                    // initializers. Finish it on this file's worker before publication.
                    if (!function && !expand && !bindings && file.semantics.try_bind_integer_constant(nodes, range)) return;
                    file.deferred_members.push_back(range);
                    if (const auto id = output.symbol_for(member)) {
                        const auto* fn = std::get_if<function_symbol>(&output.symbols[id->index].value);
                        if (!fn || fn->result == result_state::deferred) file.pending_results.emplace(id->index, range);
                    }
                    return;
                }
                file.analyze_member(nodes, range);
            }

            symbol_id declare_instance(node_id origin, std::string name) {
                const auto& function = std::get<function_declaration>(nodes[origin.index].value);
                const auto result = bind_return_type(function);
                if (is_fixed_array(result)) output.binding_diagnostics.push_back({ *function.return_type, output.syntax.language(msg::fixed_value) });
                const auto id = add_symbol(function.name, function_symbol{ origin, result, {} });
                output.symbols[id.index].name = std::move(name);
                scope parameters;
                auto signature = bind_parameters(id, function, parameters);
                if (function.overloaded_operator != token_kind::bad_token) bind_operator(function, signature, result);
                auto& instance = std::get<function_symbol>(output.symbols[id.index].value);
                instance.parameters = std::move(signature);
                bind_coroutine_operation(function, instance);
                // A replacement namespace cannot grant access to arbitrary
                // pointers by copying the names of the standard methods.
                const auto operation = output.operation(function.name, "storage_operation");
                if (operation == "construct_at") instance.allocation = allocation_effect::construct_at;
                if (operation == "destroy_at") instance.allocation = allocation_effect::destroy_at;
                if (instance.allocation == allocation_effect::construct_at && instance.parameters.size() == 3) {
                    const auto element = std::get<parameter_symbol>(output.symbols[instance.parameters.back().index].value).type;
                    if (file.semantics.context.declarations.contains_reference(element))
                        output.binding_diagnostics.push_back({ function.name, output.syntax.language(msg::ref_lifetime) });
                }
                declare_defaults(id, function);
                return id;
            }

            void expand_body(member_range member) {
                if (std::holds_alternative<function_declaration>(nodes[member.root.index].value)) {
                    if (auto id = output.symbol_for(member.root)) bind_instance(*id, member);
                    return;
                }
                remaining = member;
                bind_statement(member.root, file.globals);
                file.resolve_calls();
                file.semantics.bind(nodes, remaining, bindings);
            }

            void bind_instance(symbol_id id, member_range member) {
                remaining = member;
                auto& signature = std::get<function_symbol>(output.symbols[id.index].value);
                signature.declaration = member.root;
                if (signature.default_inputs) default_offset = output.symbols[id.index].name_span.offset;
                output.bindings.emplace(member.root.index, id);
                scope parameters(&file.globals);
                for (const auto param : signature.parameters) {
                    if (output.symbols[param.index].name.contains('$')) continue;
                    const auto& symbol = output.symbols[param.index];
                    // Scope keys are views. Adding locals may relocate the
                    // symbol table, including short synthesized names.
                    if (symbol.name == "this") {
                        (void)parameters.declare("this", param);
                        (void)parameters.declare("super", param);
                    } else if (symbol.name_span.length) {
                        (void)parameters.declare(symbol.name_span.text(source), param);
                    } else if (symbol.name == "it") {
                        (void)parameters.declare("it", param);
                    }
                }
                const auto& function = std::get<function_declaration>(nodes[member.root.index].value);
                bind_contract_calls(function, parameters);
                bind_statement(*function.body(), parameters);
                file.resolve_calls();
                file.semantics.bind(nodes, remaining, bindings);
                file.lower_member(output.syntax.tree.nodes, member);
            }

        private:
            std::size_t file_index;
            std::string_view source;
            std::span<const syntax_node> nodes;
            compilation_unit_result& output;
            file_binding& file;
            const substitutions* bindings;
            annotation_cache* annotations;
            member_range remaining{};
            std::optional<std::size_t> default_offset;
            std::optional<node_id> expression_loop;
            std::map<std::size_t, std::vector<std::string>> case_fields;
            std::optional<node_id> current_lambda;
            // Hidden operands have no user-visible spelling or shadowing effects.
            std::map<std::size_t, symbol_id> deferred_inputs;
            bool depends_on_pending_call = false;
            bool machine_body = false;

            void bind_coroutine_operation(const function_declaration& function, function_symbol& instance) {
                const auto entry = output.operation(function.name, "frame_entry");
                if (entry.empty()) return;
                instance.frame = { output.operation(function.name, "frame_operation"), entry };
                if (!instance.frame.takes_pack() || instance.parameters.empty()) return;

                const auto type_of = [&](symbol_id param) { return std::get<parameter_symbol>(output.symbols[param.index].value).type; };
                const auto first = type_of(instance.parameters.front());
                const auto valid = [&](symbol_id param) {
                    const auto type = type_of(param);
                    return file.semantics.context.declarations.awaited_type(type) != type_symbol::error && (instance.frame.races() || type == first);
                };
                if (!std::ranges::all_of(instance.parameters, valid))
                    output.binding_diagnostics.push_back({ function.name, output.syntax.language(instance.frame.races() ? msg::async_any : msg::async_join) });
            }

            type_symbol resolve_type(source_span name, std::string_view spelling, bool& ambiguous, type_argument* applied) const {
                const auto& declarations = file.semantics.context.declarations;
                if (!annotations || spelling != name.text(source) || spelling.contains('<'))
                    return declarations.resolve(output.scope, spelling, ambiguous);
                auto it = annotations->find(spelling);
                if (it == annotations->end()) {
                    const auto type = declarations.resolve(output.scope, spelling, ambiguous);
                    if (type == type_symbol::error) return type;
                    const auto scalar = declarations.scalar(output.scope, spelling);
                    const bool read_only = declarations.read_only_alias(output.scope, spelling);
                    it = annotations->emplace(name.text(source), type_argument{ type, scalar, read_only }).first;
                }
                if (applied) *applied = it->second;
                return it->second.type;
            }

            bool read_only_type(std::string_view spelling, const type_argument& applied) const {
                if (applied.read_only || read_only_pointer(spelling)) return true;
                // An exact annotation hit supplied both the range and the alias
                // permission. Template applications still require their own lookup.
                if (applied.type != type_symbol::error && !spelling.contains('<')) return false;
                return file.semantics.context.declarations.read_only_alias(output.scope, spelling) ||
                    (bindings && bindings->view_types.contains(spelling));
            }

            std::optional<type_symbol> bind_type(source_span name, bool allow_record, std::string_view spelling, type_argument* applied = nullptr) {
                if (name.length == 0) {
                    return type_symbol::error; // The parser already diagnosed the missing type.
                }
                if (machine_body && spelling == "operand") return type_symbol::machine_operand;
                bool ambiguous = false;
                const auto type = file.semantics.templates && spelling.contains('<') && !function_type_spelling(spelling)
                    ? file.semantics.templates->record_type(file.semantics, spelling, bindings, ambiguous, applied)
                    : bindings ? bindings->resolve(file.semantics, spelling, ambiguous)
                               : resolve_type(name, spelling, ambiguous, applied);
                if (is_enum_type(type) || is_native_type(type)) {
                    const auto base = std::string_view(spelling).substr(0, spelling.find('<'));
                    bool conflict = false;
                    if (file.semantics.templates && base.contains('.'))
                        file.semantics.templates->has_record(output.scope, short_name(base), &conflict);
                    if (!conflict && !file.semantics.context.declarations.is_variant(type)) output.warn_qualified_name(name, spelling);
                }
                if (file.semantics.context.declarations.incomplete(type)) {
                    const auto element = inline_element(type);
                    output.binding_diagnostics.push_back({ name, output.syntax.language(msg::incomplete_structure, file.semantics.context.declarations.native_definition(element).name) });
                    return type_symbol::error;
                }
                if (type == type_symbol::error && function_type_spelling(spelling)) {
                    output.binding_diagnostics.push_back({ name, output.syntax.language(msg::function_type_invalid, spelling) });
                } else if (type == type_symbol::error) {
                    if (auto issue = invalid_numeric_width(name, output.syntax.language, spelling, bindings)) {
                        output.binding_diagnostics.push_back(std::move(*issue));
                        return type;
                    }
                    // Inherited record names become available after all files
                    // have published their architectures and register arrays.
                    if (allow_record && !ambiguous && !spelling.contains('.')) return {};
                    output.binding_diagnostics.push_back({ name, output.syntax.language(ambiguous ? msg::ambiguous_name : msg::unknown_type, spelling) });
                    if (!ambiguous) output.binding_diagnostics.back().detail = binding_diagnostic::unknown_name::type;
                    else output.binding_diagnostics.back().detail = binding_diagnostic::ambiguous_name::type;
                }
                return type;
            }

            symbol_id add_symbol(source_span name, auto value) {
                const symbol_id id{ file_index, output.symbols.size() };
                output.symbols.emplace_back(std::string(name.text(source)), name, std::move(value));
                return id;
            }

            void record_native_callback(symbol_id id, type_symbol type, std::optional<source_span> annotation) {
                if (!annotation || !is_function_pointer(optional_base(type))) return;
                const auto& declarations = file.semantics.context.declarations;
                auto paths = declarations.callback_requirements(output.scope, path_name(annotation->text(source)));
                if (!paths.empty()) output.native_callbacks.emplace(id.index, std::move(paths));
            }

            type_symbol bind_return_type(const function_declaration& function) {
                if (function.resumable()) {
                    if (function.yielding && !function.return_type) return type_symbol::error;
                    auto type = type_symbol::error;
                    if (function.return_type) type = bind_signature_type(*function.return_type, function, true);
                    else if (const auto* templates = file.semantics.templates) {
                        // Use the short name so ordinary import and ambiguity rules still apply.
                        const auto family = templates->library_type("awaitable");
                        if (!family.empty()) type = bind_type(function.name, false, std::string(short_name(family)) + "<void>").value_or(type_symbol::error);
                    }
                    const auto& types = file.semantics.context.declarations;
                    const auto element = types.generator_element(type);
                    const bool async_generator = types.async_generator_element(type) != type_symbol::error;
                    const auto value = function.asynchronous && function.yielding ? types.async_generator_element(type) :
                        function.asynchronous ? types.awaited_type(type) :
                        async_generator ? type_symbol::error : element != type_symbol::error ? element : types.coroutine_result(type);
                    auto diagnose = [&](message_id<0> issue) {
                        output.binding_diagnostics.push_back(binding_diagnostic::at(function.return_type.value_or(function.name), output.syntax.language, issue));
                    };
                    if (value == type_symbol::error || element == type_symbol::void_type) {
                        diagnose(function.yielding ? msg::yield_signature : msg::async_result);
                        if (function.return_type && type != type_symbol::error)
                            output.binding_diagnostics.back().detail = binding_diagnostic::async_result{function.name};
                    } else if (is_struct_type(value)) {
                        const bool shared = element == type_symbol::error;
                        if (types.contains_reference(value)) diagnose(msg::async_borrow);
                        else if (shared ? !types.can_copy(value) : !types.can_move(value))
                            output.binding_diagnostics.push_back({ *function.return_type, output.syntax.language(shared ? msg::copy_unavailable : msg::move_unavailable, types.spelling(value)) });
                    } else if (value != type_symbol::void_type && value != type_symbol::boolean && !is_enum_type(value) &&
                        !is_floating(value) && !(is_reference_type(value) && !is_optional(value)) && !(is_integer(value) && integer_width(value) <= 64))
                        diagnose(function.yielding ? msg::yield_signature : msg::async_signature);
                    if (function.name.text(source) == "main" && output.scope.name.empty()) {
                        if (function.yielding) diagnose(msg::yield_signature);
                        else if (!function.parameters.empty() || (value != type_symbol::void_type && value != type_symbol::integer))
                            diagnose(msg::async_main);
                    }
                    for (const auto& param : function.parameters) {
                        if (param.reference || param.borrow != borrow_kind::none || param.view_pack || param.requires_constant || param.move_parameter) {
                            output.binding_diagnostics.push_back({ param.name, output.syntax.language(msg::async_borrow) });
                            output.binding_diagnostics.back().detail = binding_diagnostic::value_parameter{param.name};
                        }
                    }
                    return type;
                }
                if (function.deduce_result) return type_symbol::error;
                if (!function.return_type) return type_symbol::void_type;
                return bind_signature_type(*function.return_type, function, true, function.result_reference != borrow_kind::none);
            }

            type_symbol bind_signature_type(source_span name, const function_declaration& function, bool result = false, bool reference = false) {
                return bind_signature_type(name, function, result, reference, path_name(name.text(source)));
            }

            type_symbol bind_signature_type(source_span name, const function_declaration& function, bool result, bool reference, std::string_view spelling, type_argument* applied = nullptr) {
                if (bindings && function.constructor != constructor_kind::none && name.offset == function.owner.offset)
                    return bind_type(name, false, applied_type_name(function.owner, function.patterns, source)).value();
                const auto type = bind_type(name, false, spelling, applied).value();
                if (function.external() && is_integer(type) && integer_width(type) != 8 &&
                    integer_width(type) != 16 && integer_width(type) != 32 && integer_width(type) != 64) {
                    output.binding_diagnostics.push_back({ name, output.syntax.language(msg::external_integer) });
                    return type_symbol::error;
                }
                // An unsafe native factory transfers one owned reference.
                // Ordinary classes and class parameters still have no C ABI.
                if (result && function.external() && function.unsafe_call && is_class_type(type) &&
                    file.semantics.context.declarations.native_definition(type).opaque_class) return type;
                if (function.external() && (is_class_type(type) || (is_struct_type(type) && !reference && function.external()->dynamic()))) {
                    output.binding_diagnostics.push_back({ name, output.syntax.language(msg::native_fields) });
                    return type_symbol::error;
                }
                if (function.external() && is_function_pointer(type) && !file.semantics.context.declarations.native_callback_type(type)) {
                    output.binding_diagnostics.push_back({ name, output.syntax.language(msg::function_type_invalid, name.text(source)) });
                    return type_symbol::error;
                }
                if (function.external() && is_enum_type(type)) {
                    output.binding_diagnostics.push_back({ name, output.syntax.language(msg::external_enum) });
                    return type_symbol::error;
                }
                if (function.external() && (is_text(type) || is_optional(type) || contains_string_view(type))) {
                    output.binding_diagnostics.push_back({ name, output.syntax.language(msg::external_string) });
                    return type_symbol::error;
                }
                return type;
            }

            std::string bind_operator(const function_declaration& function, std::span<const symbol_id> parameters, type_symbol result) {
                using enum token_kind;
                const auto op = function.overloaded_operator;
                auto key = operator_key(op, parameters.size());
                bool record = false;
                for (const auto param : parameters) {
                    const auto& symbol = output.symbols[param.index];
                    const auto type = std::get<parameter_symbol>(symbol.value).type;
                    record |= is_native_type(type);
                    if (op == conversion_operator && is_native_type(result)) record = true;
                }
                if (!record) output.binding_diagnostics.push_back({ function.name, output.syntax.language(msg::invalid_operator_operand) });
                const bool predicate = op == bang || op == double_equals || op == bang_equals ||
                    op == less || op == less_equals || op == greater || op == greater_equals;
                if (op == await_expression && result != type_symbol::error && file.semantics.context.declarations.awaited_type(result) == type_symbol::error)
                    output.binding_diagnostics.push_back({ function.name, output.syntax.language(msg::await_operator_result) });
                const bool update = op == increment_operator || op == decrement_operator;
                const bool may_discard = update || op == index_set || (op >= plus_equals && op <= pipe_equals);
                if (update) {
                    const auto* input = parameters.size() == 1 ? &std::get<parameter_symbol>(output.symbols[parameters.front().index].value) : nullptr;
                    if (!input || input->borrow != borrow_kind::mut || !input->reference)
                        output.binding_diagnostics.push_back({ function.name, output.syntax.language(msg::invalid_update_operand) });
                }
                if ((update || op == index_set) && result != type_symbol::void_type && result != type_symbol::error)
                    output.binding_diagnostics.push_back({ function.name, output.syntax.language(msg::invalid_update_result) });
                const bool invalid_order = op == three_way && (!is_enum_type(result) ||
                    !file.semantics.templates || file.semantics.context.declarations.definition(result).name != file.semantics.templates->library_type("ordering"));
                if ((result == type_symbol::void_type && !may_discard) || (predicate && result != type_symbol::boolean) || invalid_order)
                    output.binding_diagnostics.push_back({ function.name, output.syntax.language(msg::invalid_operator_result) });
                return qualify(output.scope.name, key);
            }

            void bind_function(node_id node, const function_declaration& function, bool signature_only) {
                if (function.name.length == 0) {
                    return;
                }
                machine_body = !function.machine_target.empty();
                const auto return_type = bind_return_type(function);
                if (is_fixed_array(return_type)) {
                    output.binding_diagnostics.push_back({ *function.return_type, output.syntax.language(msg::fixed_value) });
                }
                const auto id = add_symbol(function.name, function_symbol{ node, return_type, {} });
                record_native_callback(id, return_type, function.return_type);
                output.bindings.emplace(node.index, id);
                const auto name = function.name.text(source);
                std::get<function_symbol>(output.symbols[id.index].value).resource = bind_resource_effect(output, function.name);
                auto& qualified = output.symbols[id.index].name;
                qualified = qualify(output.scope.name, name);
                if (function.owner.length && !function.extension)
                    qualified = method_key(qualify(output.scope.name, function.owner_name(source)), method_name(function, source));
                if (function.contracts.file_private) qualified = private_name(qualified, file_index);
                if (machine_body) {
                    output.symbols[id.index].name = std::string(name);
                    scope parameters(&file.globals);
                    auto signature = bind_parameters(id, function, parameters);
                    std::get<function_symbol>(output.symbols[id.index].value).parameters = std::move(signature);
                    bind_statement(*function.body(), parameters);
                    return;
                }
                const auto previous = file.globals.lookup(name);
                if (function.owner.length || function.overloaded_operator != token_kind::bad_token || (!previous && file.globals.declare(name, id)) ||
                    (previous && std::holds_alternative<function_symbol>(output.symbols[previous->index].value) &&
                     output.symbols[previous->index].name == qualified)) {
                    file.functions.push_back(id);
                } else {
                    report_duplicate(output, output.symbols[id.index]);
                }

                scope parameters(&file.globals);
                auto signature = bind_parameters(id, function, parameters);
                if (function.overloaded_operator != token_kind::bad_token) {
                    auto key = bind_operator(function, signature, return_type);
                    output.symbols[id.index].name = function.contracts.file_private ? private_name(key, file_index) : std::move(key);
                } else if (function.extension) {
                    const auto& receiver = output.symbols[signature.front().index];
                    const auto type = std::get<parameter_symbol>(receiver.value).type;
                    auto key = qualify(output.scope.name, extension_key(method_name(function, source), type, receiver.scalar));
                    output.symbols[id.index].name = function.contracts.file_private ? private_name(key, file_index) : std::move(key);
                }
                // Parameter declarations can reallocate the symbol vector.
                auto& symbol = std::get<function_symbol>(output.symbols[id.index].value);
                symbol.parameters = std::move(signature);
                bind_coroutine_operation(function, symbol);
                if (std::ranges::any_of(function.parameters, [](const auto& p) { return p.default_value.has_value(); })) {
                    file.semantics.bind_defaults(id);
                    if (declare_defaults(id, function)) file.functions_with_defaults.push_back(id);
                }
                if (!signature_only) {
                    bind_contract_calls(function, parameters);
                    if (const auto* body = function.body()) bind_statement(*body, parameters);
                }
            }

            void bind_contract_calls(const function_declaration& function, const scope& parameters) {
                for (const auto& condition : function.contracts.conditions) {
                    for (const auto* term : { &condition.left, &condition.right })
                        if (const auto* call = std::get_if<contract_call>(term)) {
                            // Checking constexpr needs the defining syntax, which
                            // the streaming binder may not have published yet.
                            depends_on_pending_call = true;
                            bind_expression(call->expression, parameters);
                        }
                }
            }

            // Publish signatures before resolving forward calls. Only referenced
            // parameters become inputs, so an unrelated reference is never kept live.
            bool declare_defaults(symbol_id id, const function_declaration& fn) {
                bool pending = false;
                for (std::size_t i = 0; i < fn.parameters.size(); ++i) {
                    const auto& param = fn.parameters[i];
                    if (!param.default_value || output.expression_for(*param.default_value)) continue;
                    const auto& signature = std::get<function_symbol>(output.symbols[id.index].value);
                    const auto destination = signature.parameters[i];
                    const auto& symbol = output.symbols[destination.index];
                    function_symbol evaluator{ signature.declaration, std::get<parameter_symbol>(symbol.value).type, {} };
                    auto& inputs = evaluator.default_inputs.emplace();
                    const auto end = param.default_value->index + 1;
                    std::unordered_set<std::string_view> names;
                    for (auto j = end - param.default_nodes; j < end; ++j) {
                        const auto& syntax = nodes[j];
                        if (std::holds_alternative<name_expression>(syntax.value)) names.insert(syntax.span.text(source));
                        if (const auto* call = std::get_if<call_expression>(&syntax.value); call && !call->method)
                            names.insert(call->name.text(source));
                        if (const auto* path = std::get_if<qualified_name_expression>(&syntax.value))
                            names.insert(path->qualifier.text(source));
                    }
                    if (fn.has_receiver()) {
                        const auto receiver = std::get<parameter_symbol>(output.symbols[signature.parameters.front().index].value).type;
                        if (is_struct_type(receiver) || is_class_type(receiver)) {
                            const auto& record = file.semantics.context.declarations.native_definition(receiver);
                            for (const auto& field : record.fields)
                                if (names.contains(field.first)) names.insert("this");
                            for (const auto& [name, _] : record.properties)
                                if (names.contains(name)) names.insert("this");
                            for (const auto& field : record.mapped_fields)
                                if (names.contains(field.name)) names.insert("this");
                        }
                    }
                    for (std::size_t j = 0; j < i; ++j) {
                        if (names.contains(fn.parameters[j].name.text(source)) ||
                            (!j && fn.has_receiver() && names.contains("this"))) inputs.push_back(j);
                    }
                    const auto helper = add_symbol(param.name, std::move(evaluator));
                    output.default_evaluators.push_back(helper);
                    output.symbols[helper.index].name = output.symbols[id.index].name + "$default$" + std::to_string(i);
                    output.symbols[helper.index].scalar = output.symbols[destination.index].scalar;
                    std::get<parameter_symbol>(output.symbols[destination.index].value).default_function = helper;
                    pending = true;
                }
                return pending;
            }

            std::optional<std::size_t> scalar_type(std::string_view name) const {
                if (annotations) {
                    const auto it = annotations->find(name);
                    if (it != annotations->end()) return it->second.scalar;
                }
                if (file.semantics.templates) return file.semantics.templates->scalar_type(file.semantics, name, bindings);
                return file.semantics.context.declarations.scalar(output.scope, name);
            }

            void check_contracts(symbol_id id, const function_declaration& declaration, std::span<const symbol_id> parameters) {
                auto& symbol = output.symbols[id.index];
                if (declaration.return_type) symbol.scalar = scalar_type(path_name(declaration.return_type->text(source)));
                auto& signature = std::get<function_symbol>(symbol.value);
                if (declaration.deduce_result) signature.result = result_state::deferred;
                signature.noreturn = declaration.contracts.noreturn;
                signature.c_variadic = declaration.external() && declaration.external()->c_variadic;
                const auto result = signature.return_type;
                if (symbol.scalar && declaration.external())
                    output.binding_diagnostics.push_back({ declaration.name, output.syntax.language(msg::scalar_usage) });
                if (declaration.contracts.nodiscard && result == type_symbol::void_type) {
                    output.binding_diagnostics.push_back({ declaration.name, output.syntax.language(msg::discard_void) });
                    output.binding_diagnostics.back().detail = binding_diagnostic::source_problem{binding_diagnostic::source_problem::discard_void, signature.declaration};
                }
                auto valid = [&](const contract_operand& operand) {
                    if (declaration.deduce_result && std::holds_alternative<result_operand>(operand)) return true;
                    if (std::holds_alternative<contract_call>(operand)) return true; // Checked after resolving calls.
                    if (std::holds_alternative<decimal_bound>(operand)) return true;
                    auto type = result;
                    if (const auto* position = std::get_if<std::size_t>(&operand)) {
                        if (*position >= parameters.size()) return false;
                        const auto& param = output.symbols[parameters[*position].index];
                        const auto& value = std::get<parameter_symbol>(param.value);
                        if (value.borrow != borrow_kind::none) return false;
                        type = value.type;
                    }
                    return is_integer(type) && integer_width(type) <= 64;
                };
                auto parameter = [&](std::size_t i) {
                    if (i >= parameters.size() || i >= declaration.parameters.size() || declaration.parameters[i].pack) return type_symbol::error;
                    const auto& p = std::get<parameter_symbol>(output.symbols[parameters[i].index].value);
                    return p.borrow == borrow_kind::none ? p.type : type_symbol::error;
                };
                for (const auto& requirement : declaration.contracts.memory) {
                    const auto type = parameter(requirement.pointer);
                    bool ok = is_pointer(type) && has_layout(pointee(type)) && !is_pointer(pointee(type)) &&
                        (requirement.access != instruction_kind::writable || !points_to_const(type));
                    if (requirement.other) {
                        const auto second = parameter(*requirement.other);
                        ok &= is_pointer(second) && has_layout(pointee(second)) && !is_pointer(pointee(second)) &&
                              *requirement.other != requirement.pointer;
                    } else if (requirement.access != instruction_kind::aligned) {
                        // A single pointer fact cannot combine permissions for different prefixes.
                        for (const auto& other : declaration.contracts.memory)
                            if (other.pointer == requirement.pointer && !other.other && other.access != instruction_kind::aligned &&
                                other.extent != requirement.extent) ok = false;
                    }
                    if (const auto* index = std::get_if<std::size_t>(&requirement.extent)) {
                        const auto count = parameter(*index);
                        ok &= requirement.access != instruction_kind::aligned && is_unsigned_integer(count) && integer_width(count) <= 64;
                    } else {
                        const auto n = std::get<decimal_bound>(requirement.extent);
                        ok &= !n.negative && (requirement.access != instruction_kind::aligned ||
                            (n.magnitude && !(n.magnitude & (n.magnitude - 1))));
                    }
                    if (!ok) output.binding_diagnostics.push_back({ declaration.name, output.syntax.language(msg::invalid_resource_contract) });
                }
                std::set<std::pair<std::size_t, bool>> ownership;
                for (const auto& clause : declaration.contracts.ownership) {
                    const auto type = parameter(clause.parameter);
                    const bool post = clause.effect == ownership_effect::acquire || clause.effect == ownership_effect::release;
                    if ((!is_pointer(type) && !is_enum_type(type)) ||
                        !ownership.emplace(clause.parameter, post).second)
                        output.binding_diagnostics.push_back({ clause.span, output.syntax.language(msg::invalid_resource_contract) });
                }
                for (const auto& condition : declaration.contracts.conditions) {
                    if (condition.failure.length && !output.contract_failures.contains(condition.failure.offset)) {
                        const auto name = path_name(condition.failure.text(source));
                        const auto dot = name.rfind('.');
                        bool ambiguous = false;
                        const auto& types = file.semantics.context.declarations;
                        const auto type = dot == name.npos ? type_symbol::error : types.resolve(output.scope, name.substr(0, dot), ambiguous);
                        if (!ambiguous && is_enum_type(type)) {
                            const auto& members = types.definition(type).members;
                            const auto member = std::ranges::find(members, name.substr(dot + 1));
                            if (member != members.end()) output.contract_failures.emplace(condition.failure.offset,
                                exception_value{ type, static_cast<std::int32_t>(member - members.begin()) });
                        }
                        if (!output.contract_failures.contains(condition.failure.offset))
                            output.binding_diagnostics.push_back({condition.failure, output.syntax.language(msg::contract_failure)});
                    }
                    if (condition.guard) {
                        if (condition.guard->parameter >= parameters.size()) {
                            output.binding_diagnostics.push_back({ condition.span, output.syntax.language(msg::contract_guard) });
                            continue;
                        }
                        const auto& flag = std::get<parameter_symbol>(output.symbols[parameters[condition.guard->parameter].index].value);
                        if (flag.type != type_symbol::boolean || flag.borrow != borrow_kind::none)
                            output.binding_diagnostics.push_back({ condition.span, output.syntax.language(msg::contract_guard) });
                    }
                    if (!valid(condition.left) || !valid(condition.right))
                        output.binding_diagnostics.push_back({ condition.span, output.syntax.language(msg::contract_operand) });
                }
            }

            std::vector<symbol_id> bind_parameters(symbol_id function, const function_declaration& declaration, scope& local) {
                std::vector<symbol_id> signature;
                signature.reserve(declaration.parameters.size());
                for (const auto& parameter : declaration.parameters) {
                    auto implicit_borrow = [&](type_symbol type) {
                        if (machine_body || declaration.external() || declaration.resumable() ||
                            parameter.requires_constant || parameter.reference || parameter.move_parameter || parameter.borrow == borrow_kind::view)
                            return false;
                        // Struct receiver permissions are inferred after all method bodies are bound.
                        if (signature.empty() && declaration.has_receiver() && is_struct_type(type)) return false;
                        return is_class_type(type);
                    };
                    auto origin = [&] {
                        if (!bindings || signature.size() >= bindings->origins.size()) return argument_origin::ordinary;
                        return bindings->origins[signature.size()];
                    };
                    auto passing = [&] {
                        if (declaration.evaluation != evaluation_policy::ordinary) return parameter.borrow;
                        switch (origin()) {
                            case argument_origin::writable:
                            case argument_origin::adapter: return borrow_kind::mut;
                            case argument_origin::read_only: return borrow_kind::view;
                            default: return parameter.borrow;
                        }
                    };
                    auto check_storage = [&](type_symbol type, bool read_only) {
                        if (declaration.resumable() && (is_pointer(type) || is_string_view(type) || is_struct_type(type) || is_fixed_array(type))) {
                            output.binding_diagnostics.push_back({ parameter.type, output.syntax.language(msg::async_borrow) });
                            if (is_string_view(type)) output.binding_diagnostics.back().detail = binding_diagnostic::value_parameter{parameter.name};
                        }
                        if (passing() == borrow_kind::none) {
                            if (is_fixed_array(type))
                                output.binding_diagnostics.push_back({ parameter.type, output.syntax.language(msg::fixed_value) });
                            return;
                        }
                        const bool handle = is_class_type(type) && !parameter.reference;
                        if ((declaration.external() && !parameter.reference) || parameter.requires_constant || (declaration.evaluation != evaluation_policy::ordinary && !handle) ||
                            (passing() == borrow_kind::mut && read_only) ||
                            (!native_field_type(type) && !is_fixed_array(type) && !is_string_view(type))) {
                            output.binding_diagnostics.push_back({ parameter.type, output.syntax.language(msg::invalid_borrow) });
                            if (!declaration.external()) output.binding_diagnostics.back().detail = binding_diagnostic::value_parameter{parameter.name};
                        }
                    };
                    if (parameter.pack && bindings) {
                        if (local.lookup(parameter.name.text(source))) {
                            output.binding_diagnostics.push_back(binding_diagnostic::at(parameter.name, output.syntax.language, msg::duplicate_declaration, parameter.name.text(source)));
                        }
                        const auto pattern = parameter_type_name(parameter, source);
                        std::optional<substitutions> expansion;
                        if (pattern != bindings->pack_name) expansion = *bindings;
                        for (std::size_t i = 0; i < bindings->pack.size(); ++i) {
                            auto item = bindings->pack[i];
                            if (expansion) {
                                expansion->types[bindings->pack_name] = item.type;
                                bool ambiguous = false;
                                item.type = expansion->resolve(file.semantics, pattern, ambiguous);
                                item.scalar.reset();
                                if (ambiguous || item.type == type_symbol::error)
                                    output.binding_diagnostics.push_back({ parameter.type, output.syntax.language(msg::template_pack_type) });
                            }
                            if (item.type == type_symbol::void_type)
                                output.binding_diagnostics.push_back(binding_diagnostic::at(parameter.type, output.syntax.language, msg::void_parameter));
                            const bool read_only = bindings->view_elements.contains(i);
                            check_storage(item.type, read_only);
                            if (item.scalar && parameter.borrow != borrow_kind::none)
                                output.binding_diagnostics.push_back({ parameter.type, output.syntax.language(msg::scalar_usage) });
                            const auto param = add_symbol(parameter.name, parameter_symbol{
                                function, item.type, false, passing(), read_only, {}, false, implicit_borrow(item.type), parameter.reference, origin() });
                            auto& symbol = output.symbols[param.index];
                            symbol.scalar = item.scalar;
                            symbol.name += "$" + std::to_string(signature.size());
                            signature.push_back(param);
                        }
                        continue;
                    }
                    const auto spelling = parameter_type_name(parameter, source);
                    type_argument applied{ type_symbol::error, {} };
                    auto parameter_type = [&] {
                        if (machine_body) return machine::value_type(parameter.machine_type);
                        if (!parameter.type.length && declaration.accessor_name.starts_with("$set$") && !signature.empty()) {
                            const auto receiver = std::get<parameter_symbol>(output.symbols[signature.front().index].value).type;
                            if (!is_native_type(receiver)) return type_symbol::error;
                            const auto& record = file.semantics.context.declarations.native_definition(receiver);
                            for (const auto& [name, type] : record.fields)
                                if (name == declaration.name.text(source)) return type;
                            return type_symbol::error;
                        }
                        if (!parameter.type.length && (declaration.constructor == constructor_kind::field_defaults || declaration.constructor == constructor_kind::inherited_fields)) {
                            const auto type = bind_signature_type(*declaration.return_type, declaration);
                            if (!is_native_type(type)) return type_symbol::error;
                            return file.semantics.context.declarations.native_definition(type).fields.at(signature.size()).second;
                        }
                        if (!parameter.receiver_type.empty() || parameter.implicit_pattern()) {
                            bool ambiguous = false;
                            if (bindings) return bindings->resolve(file.semantics, spelling, ambiguous);
                            if (parameter.implicit_pattern()) return type_symbol::error;
                            return file.semantics.context.declarations.resolve(output.scope, spelling, ambiguous);
                        }
                        return bind_signature_type(parameter.type, declaration, false, parameter.reference, spelling, &applied);
                    };
                    auto type = parameter_type();
                    // An instruction's register or slot carries a 32-bit encoding.
                    // Named member parameters need the complete architecture
                    // index to distinguish inherited register arrays from enums.
                    if (declaration.is_instruction && type == type_symbol::error) type = integer_type(32, true);
                    if (type == type_symbol::void_type) {
                        output.binding_diagnostics.push_back(binding_diagnostic::at(parameter.type, output.syntax.language, msg::void_parameter));
                        type = type_symbol::error;
                    }
                    const bool view_type = read_only_type(spelling, applied);
                    // An extension over an inline array reads the same storage as
                    // an interface default. Its receiver never copies the array.
                    const bool fixed_receiver = signature.empty() && is_fixed_array(type) && (declaration.interface_default ||
                        (declaration.extension && declaration.receiver_access != borrow_kind::mut && !declaration.resumable() &&
                            !declaration.external() && declaration.evaluation == evaluation_policy::ordinary));
                    // A stored parameter initializes the inline array in its
                    // final field. Ordinary functions still require direct binding.
                    const bool field_initializer = is_fixed_array(type) && parameter.primary_field && parameter.borrow == borrow_kind::none;
                    if (!fixed_receiver && !field_initializer) check_storage(type, view_type);
                    auto borrow = fixed_receiver ? borrow_kind::view : passing();
                    // Only substitution reveals whether an interface default directly accesses
                    // a struct. As for extensions, infer unmarked access after binding.
                    if (signature.empty() && (declaration.extension || declaration.interface_default) && is_struct_type(type)) {
                        borrow = declaration.receiver_access == borrow_kind::view ? borrow_kind::view : borrow_kind::mut;
                    } else if (signature.empty() && declaration.extension && declaration.receiver_access == borrow_kind::mut && !is_class_type(type) && type != type_symbol::error) {
                        output.binding_diagnostics.push_back({ parameter.type, output.syntax.language(msg::invalid_function_modifier) });
                    }
                    const auto parameter_id = add_symbol(parameter.name, parameter_symbol{
                        function, type, parameter.requires_constant, borrow,
                        view_type, {}, parameter.inline_block, implicit_borrow(type), parameter.reference, origin() });
                    if (declaration.has_receiver() && signature.empty()) {
                        if (!output.operations.empty() && !declaration.extension && declaration.constructor == constructor_kind::none && is_struct_type(type)) {
                            const auto& context = file.semantics.context;
                            const auto& owner = context.declarations.native_definition(type);
                            std::get<function_symbol>(output.symbols[function.index].value).atomic_receiver =
                                owner.file_index == function.file_index && model(context, owner) == "atomic_cell";
                        }
                        output.symbols[parameter_id.index].name = "this";
                        (void)local.declare("this", parameter_id);
                        (void)local.declare("super", parameter_id);
                    } else if (!parameter.name.length && declaration.accessor_name.starts_with("$set$")) {
                        output.symbols[parameter_id.index].name = "it";
                        (void)local.declare("it", parameter_id);
                    }
                    if (!machine_body) {
                        auto& symbol = output.symbols[parameter_id.index];
                        if (applied.type != type_symbol::error) symbol.scalar = applied.scalar;
                        else if (bindings) symbol.scalar = bindings->scalar(file.semantics, spelling);
                        else if (parameter.receiver_type.empty() && !parameter.implicit_pattern()) symbol.scalar = scalar_type(spelling);
                        else symbol.scalar = scalar_type(path_name(parameter.type.text(source)));
                        if (symbol.scalar && (parameter.borrow != borrow_kind::none || declaration.external()))
                            output.binding_diagnostics.push_back({ parameter.type, output.syntax.language(msg::scalar_usage) });
                    }
                    record_native_callback(parameter_id, std::get<parameter_symbol>(output.symbols[parameter_id.index].value).type, parameter.type);
                    signature.push_back(parameter_id);
                    if (parameter.name.length != 0 && !local.declare(parameter.name.text(source), parameter_id)) {
                        report_duplicate(output, output.symbols[parameter_id.index]);
                    }
                }
                if (!machine_body) check_contracts(function, declaration, signature);
                return signature;
            }

            void bind_variable(node_id node, variable_declaration variable, scope& enclosing) {
                // The initializer sees the enclosing scope, not the new variable.
                bind_expression(variable.initializer, enclosing);
                if (variable.name.length == 0) {
                    return;
                }

                const auto spelling = variable.type ? path_name(variable.type->text(source)) : std::string{};
                std::optional<type_symbol> type;
                type_argument applied{ type_symbol::error, {} };
                if (variable.constructing && bindings && output.symbol_for(remaining.root)) {
                    const auto constructor = *output.symbol_for(remaining.root);
                    type = std::get<function_symbol>(output.symbols[constructor.index].value).return_type;
                } else if (variable.type) {
                    type = bind_type(*variable.type, machine_body, spelling, &applied);
                }

                const bool read_only = variable.keyword == token_kind::val_keyword || read_only_type(spelling, applied);
                const auto id = add_symbol(variable.name, variable_symbol{ node, read_only, type });
                record_native_callback(id, type.value_or(type_symbol::error), variable.type);
                if (variable.type) output.symbols[id.index].scalar = applied.type != type_symbol::error ? applied.scalar : scalar_type(spelling);
                output.bindings.emplace(node.index, id);

                if (variable.ignored_binding) return;
                if (variable.deferred_input) {
                    deferred_inputs.insert_or_assign(variable.deferred_input, id);
                    output.symbols[id.index].name = "$defer$" + std::to_string(variable.deferred_input);
                    return;
                }
                if (variable.constructing || variable.match_receiver) {
                    output.symbols[id.index].name = "this";
                    enclosing.bind_local("this", id);
                    return;
                }
                const auto name = variable.name.text(source);
                if (bindings && (bindings->types.contains(name) || bindings->values.contains(name) ||
                                 bindings->pack_name == name || bindings->parameter_pack == name)) {
                    report_duplicate(output, output.symbols[id.index]);
                }
                if (&enclosing != &file.globals && (variable.binding_source || !output.symbols[id.index].is_implicit_local())) {
                    // The old binding remains alive. Only subsequent name lookups
                    // in this scope see the declaration just initialized.
                    if (const auto previous = enclosing.lookup(name))
                        output.shadowed.emplace(id.index, *previous);
                    enclosing.bind_local(name, id);
                } else if (!enclosing.declare(name, id)) {
                    report_duplicate(output, output.symbols[id.index]);
                }
            }

            void bind_match(node_id node, match_statement selection, const scope& enclosing, std::optional<node_id> loop) {
                scope local(&enclosing);
                if (selection.subject) bind_statement(*selection.subject, local, loop);
                auto bind_arm = [&](node_id body, scope& names) {
                    if (selection.form == match_form::value) bind_expression(body, names);
                    else bind_body(body, names, loop);
                };
                for (const auto& arm : selection.arms) {
                    scope names(&local);
                    for (auto test : arm.tests) bind_expression(test, local);
                    for (auto field : arm.bindings) {
                        const auto& decl = std::get<variable_declaration>(nodes[field.index].value);
                        if (!decl.match_receiver) {
                            bind_statement(field, names, loop);
                            continue;
                        }
                        // A qualified label can also name an ordinary enum or
                        // constant. Only a case introduces a receiver.
                        const auto& test = std::get<binary_expression>(nodes[arm.tests.front().index].value);
                        const auto& label = std::get<qualified_name_expression>(nodes[test.right.index].value);
                        const auto path = qualify(path_name(label.qualifier.text(source)), label.member.text(source));
                        auto fields = file.semantics.templates ? file.semantics.templates->variant_fields(output.scope, path) : std::nullopt;
                        if (!fields) {
                            auto& original = std::get<match_statement>(output.syntax.tree.nodes[node.index].value);
                            auto& bindings = original.arms[&arm - selection.arms.data()].bindings;
                            std::erase_if(bindings, [&](node_id item) { return item.index == field.index; });
                            continue;
                        }
                        if (selection.form == match_form::iteration && arm.pattern.length)
                            std::erase(*fields, "it");
                        bind_variable(field, decl, names);
                        if (const auto id = output.symbol_for(field)) case_fields.emplace(id->index, std::move(*fields));
                    }
                    if (selection.form == match_form::iteration && !arm.pattern.length) {
                        // Labels see the outer scope. Only the guard and body
                        // see the implicit element or the selected case's field.
                        const auto receiver = arm.bindings.empty() ? std::nullopt : output.symbol_for(arm.bindings.front());
                        if (receiver && case_fields.contains(receiver->index) && std::ranges::contains(case_fields.at(receiver->index), "it")) {
                            names.bind_local("it", *receiver);
                        } else if (const auto element = output.symbol_for(*selection.subject)) {
                            output.symbols[element->index].name = "it";
                            names.bind_local("it", *element);
                        }
                    }
                    if (arm.guard) bind_expression(*arm.guard, names);
                    bind_arm(arm.body, names);
                }
                if (selection.fallback) bind_arm(*selection.fallback, local);
            }

            std::size_t expansion_depth = 0;
            std::size_t expanded_nodes = 0;

            enum class jump { none, next, finish };

            jump constant_jump(node_id statement) const {
                const auto& value = nodes[statement.index].value;
                if (std::holds_alternative<continue_statement>(value)) return jump::next;
                if (std::holds_alternative<break_statement>(value) || std::holds_alternative<return_statement>(value)) return jump::finish;
                // A selected if constexpr is now a block. A run-time branch
                // is still an if_statement and cannot prune later instances.
                if (const auto* block = std::get_if<block_statement>(&value); block && !block->expanded_loop && !block->statements.empty())
                    return constant_jump(block->statements.back());
                return jump::none;
            }

            void discard_nodes(std::size_t first, std::size_t end) {
                auto& tree = output.syntax.tree;
                for (auto i = first; i < end; ++i) {
                    tree.remember({i});
                    tree.nodes[i].value = block_statement{};
                    tree.nodes[i].query.reset();
                }
            }

            void bind_block(node_id node, scope& enclosing, std::optional<node_id> loop) {
                scope local(&enclosing);
                auto block = [&]() -> block_statement& { return std::get<block_statement>(output.syntax.tree.nodes[node.index].value); };
                const auto& initial = std::get<block_statement>(nodes[node.index].value);
                const bool expanded = initial.expanded_loop;
                const auto count = initial.statements.size();
                if (initial.requires_constant) loop.reset();
                if (expanded) ++expansion_depth;
                for (std::size_t i = 0; i < count; ++i) {
                    const auto statement = std::get<block_statement>(nodes[node.index].value).statements[i];
                    bind_statement(statement, local, expanded ? statement : loop);
                    if (!expansion_depth) continue;
                    const auto transfer = constant_jump(statement);
                    if (transfer == jump::none || (expanded && transfer == jump::next)) continue;
                    discard_nodes(statement.index + 1, node.index);
                    output.syntax.tree.remember(node);
                    block().statements.resize(i + 1);
                    break;
                }
                if (expanded) --expansion_depth;
            }

            bound_expression constant_bound(node_id id) {
                const auto* result = output.expression_for(id);
                if (!result) return {};
                auto value = *result;
                if (is_integer(value.type) && std::holds_alternative<std::monostate>(value.constant)) {
                    value.constant = file.semantics.templates ? file.semantics.templates->evaluate_constant(output, id)
                        : template_constant(file.semantics.context, output, id);
                    nodes = output.syntax.tree.nodes;
                }
                return value;
            }

            std::optional<reflection_value> constant_sequence(node_id input) {
                if (const auto it = file.semantics.reflections.find(input.index); it != file.semantics.reflections.end() && it->second.sequence())
                    return it->second;
                auto& context = file.semantics.context;
                auto* templates = file.semantics.templates;
                const auto* expression = output.expression_for(input);
                if (!templates || !expression) return {};
                const auto type = expression->type;
                reflection_value result{reflection_kind::sequence};
                std::optional<constant_iteration> iteration;
                if (is_array_type(type)) {
                    result.element = element_type(type);
                } else {
                    if (!is_struct_type(type) && !is_class_type(type)) return {};
                    auto& tree = output.syntax.tree;
                    tree.publish_defaults();
                    const auto span = tree[input].span;
                    auto member = [&](node_id receiver, std::string_view method) {
                        call_expression call{span, {receiver}};
                        call.method = true;
                        call.protocol_member = method;
                        const node_id id{tree.nodes.size()};
                        tree.nodes.push_back({span, std::move(call)});
                        file.semantics.bind(tree.nodes, {id.index, remaining.root}, bindings, id);
                        nodes = tree.nodes;
                        return id;
                    };
                    input = member(input, "iterator");
                    const auto* cursor = output.expression_for(input);
                    if (!cursor || cursor->type == type_symbol::error) return {};
                    const auto condition = member(input, "has_next");
                    const auto* test = output.expression_for(condition);
                    if (!test || test->type != type_symbol::boolean) return {};
                    const auto next = member(input, "next");
                    const auto* item = output.expression_for(next);
                    if (!item || item->type == type_symbol::error || item->type == type_symbol::void_type) return {};
                    result.element = item->type;
                    iteration.emplace(condition, next);
                }
                auto value = templates->evaluate_constant(output, input, iteration ? &*iteration : nullptr);
                nodes = output.syntax.tree.nodes;
                const auto* storage = std::get_if<constant_array>(&value);
                if (!storage || (!iteration && !(*storage)->reflection_sequence)) return {};
                const auto& elements = (*storage)->elements;
                result.items.reserve(elements.size());
                for (const auto& element : elements) {
                    if (is_descriptor(result.element)) {
                        const auto* handle = std::get_if<constant_array>(&element);
                        if (!handle || !(*handle)->descriptor) return {};
                        result.items.push_back(*(*handle)->descriptor);
                    } else {
                        auto& item = result.items.emplace_back(reflection_kind::type, result.element);
                        item.constant = element;
                    }
                }
                return result;
            }

            void bind_iteration(node_id node, pack_iteration loop, scope& enclosing) {
                if (!loop.input) {
                    output.binding_diagnostics.push_back({ loop.pack, output.syntax.language(msg::pack_invalid) });
                    return;
                }
                bind_expression(*loop.input, enclosing);
                if (loop.limit) bind_expression(*loop.limit, enclosing);
                file.resolve_calls();
                const auto end = loop.limit.value_or(*loop.input);
                file.semantics.bind(nodes, remaining, bindings, end);
                auto& tree = output.syntax.tree;
                nodes = tree.nodes;
                const auto first = end.index + 1;
                const auto count = loop.body.index + 1 - first;
                const auto span = nodes[node.index].span;
                block_statement expanded;
                expanded.expanded_loop = true;
                const auto outer = remaining;
                auto instantiate = [&](bound_expression element, const reflection_value* metadata = nullptr) {
                    if (expanded_nodes + count + 3 > 65536) {
                        output.binding_diagnostics.push_back({ span, output.syntax.language(msg::template_limit, "for constexpr") });
                        return false;
                    }
                    expanded_nodes += count + 3;
                    tree.publish_defaults();
                    nodes = tree.nodes;
                    scope local(&enclosing);
                    // A compile-time binding has an initializer for the constant
                    // evaluator and no storage or declaration in the emitted CFG.
                    const node_id initializer{ tree.nodes.size() };
                    const node_id variable{ initializer.index + 1 };
                    tree.nodes.push_back({ loop.element, literal_expression{ std::uint64_t{} } });
                    tree.nodes.push_back({ loop.element, variable_declaration{ token_kind::val_keyword, loop.element, {}, initializer, true } });
                    const auto id = add_symbol(loop.element, variable_symbol{ variable, true, element.type });
                    output.bindings.emplace(variable.index, id);
                    local.bind_local(loop.element.text(source), id);
                    if (metadata) file.semantics.record_reflection(initializer, *metadata);
                    const auto begin = tree.nodes.size();
                    for (auto i = first; i <= loop.body.index; ++i) {
                        auto copy = tree.nodes[i];
                        auto move = [&](node_id& child) { child.index += begin - first; };
                        visit_children(copy.value, move);
                        if (auto* branch = std::get_if<if_statement>(&copy.value); branch && branch->constant_begin) move(*branch->constant_begin);
                        tree.nodes.push_back(std::move(copy));
                    }
                    const node_id instance{ tree.nodes.size() };
                    const node_id body{ instance.index - 1 };
                    if (metadata) {
                        // A descriptor has no runtime address for the implicit subject.
                        const auto* match = std::get_if<match_statement>(&tree[body].value);
                        if (match && match->form == match_form::iteration) {
                            auto& saved = std::get<variable_declaration>(tree.nodes[match->subject->index].value);
                            saved.explicit_alias = false;
                            saved.requires_constant = true;
                        }
                    }
                    tree.nodes.push_back({ span, block_statement{ { body } } });
                    expanded.statements.push_back(instance);
                    output.expanded_iterations[outer.root.index].emplace_back(begin, instance);
                    output.expressions.resize(tree.nodes.size());
                    output.expressions[initializer.index] = std::move(element);
                    remaining.first = begin;
                    nodes = tree.nodes;
                    // A cloned loop body must retain the selected argument
                    // of each expanded pack, just like a copied default body.
                    const auto* original = bindings;
                    std::optional<substitutions> remapped;
                    if (bindings && !bindings->elements.empty()) {
                        for (auto it = bindings->elements.lower_bound(first); it != bindings->elements.end() && it->first <= loop.body.index; ++it) {
                            if (!remapped) remapped = *bindings;
                            remapped->elements.emplace(begin + it->first - first, it->second);
                        }
                        if (remapped) bindings = &*remapped;
                    }
                    ++expansion_depth;
                    bind_statement(instance, local, instance);
                    --expansion_depth;
                    file.resolve_calls();
                    file.semantics.bind(nodes, remaining, bindings, instance);
                    bindings = original;
                    nodes = tree.nodes;
                    remaining = outer;
                    return constant_jump(instance) != jump::finish;
                };
                bool valid = false;
                if (loop.limit) {
                    const auto from = constant_bound(*loop.input);
                    const auto to = constant_bound(*loop.limit);
                    valid = expand_integer_range(from, to, loop.inclusive, instantiate);
                } else if (const auto sequence = constant_sequence(*loop.input)) {
                    valid = true;
                    if (const auto kind = descriptor_kind(sequence->element)) output.reflection_bindings.push_back({loop.element, tree[loop.body].span, *kind});
                    for (const auto& item : sequence->items) {
                        if (std::holds_alternative<std::monostate>(item.constant)) {
                            if (!instantiate({ type_symbol::reflection }, &item)) break;
                        } else if (!instantiate({ item.owner, value_category::prvalue, item.constant })) break;
                    }
                }
                if (!valid) output.binding_diagnostics.push_back({ span, output.syntax.language(msg::constant_sequence) });
                discard_nodes(first, node.index);
                tree.remember(node);
                tree.nodes[node.index].value = std::move(expanded);
                remaining.first = node.index + 1;
            }

            void bind_statement(node_id node, scope& enclosing, std::optional<node_id> enclosing_loop = std::nullopt) {
                struct restore_loop {
                    std::optional<node_id>& current;
                    std::optional<node_id> previous;
                    ~restore_loop() { current = previous; }
                } restore{ expression_loop, expression_loop };
                expression_loop = enclosing_loop;
                const auto& statement = nodes[node.index].value;
                if (std::holds_alternative<invalid_pack>(statement)) {
                    output.binding_diagnostics.push_back({ nodes[node.index].span, output.syntax.language(msg::pack_invalid) });
                    return;
                }
                if (std::holds_alternative<block_statement>(statement)) {
                    bind_block(node, enclosing, enclosing_loop);
                } else if (const auto* loop = std::get_if<pack_iteration>(&statement)) {
                    bind_iteration(node, *loop, enclosing);
                } else if (const auto* variable = std::get_if<variable_declaration>(&statement)) {
                    bind_variable(node, *variable, enclosing);
                } else if (const auto* selection = std::get_if<match_statement>(&statement)) {
                    bind_match(node, *selection, enclosing, enclosing_loop);
                } else if (const auto* branch = std::get_if<if_statement>(&statement)) {
                    if (branch->constant_begin) {
                        bind_constant_branch(node, *branch, enclosing, enclosing_loop);
                        return;
                    }
                    const auto otherwise = branch->else_branch;
                    const auto then = branch->then_branch;
                    bind_expression(branch->condition, enclosing);
                    bind_body(then, enclosing, enclosing_loop);
                    if (otherwise) bind_body(*otherwise, enclosing, enclosing_loop);
                } else if (const auto* loop = std::get_if<while_statement>(&statement)) {
                    const auto body = loop->body;
                    bind_expression(loop->condition, enclosing);
                    bind_body(body, enclosing, node);
                } else if (const auto* loop = std::get_if<do_while_statement>(&statement)) {
                    const auto condition = loop->condition;
                    bind_body(loop->body, enclosing, node);
                    bind_expression(condition, enclosing);
                } else if (const auto* range = std::get_if<range_initializer>(&statement)) {
                    const auto limit = range->limit;
                    bind_statement(range->counter, enclosing, enclosing_loop);
                    bind_statement(limit, enclosing, enclosing_loop);
                } else if (const auto* loop = std::get_if<for_statement>(&statement)) {
                    scope local(&enclosing);
                    const auto current = *loop;
                    bind_statement(current.initializer, local, enclosing_loop);
                    bind_expression(current.condition, local);
                    if (current.last_iteration) bind_expression(*current.last_iteration, local);
                    bind_expression(current.update, local);
                    bind_body(current.body, local, node);
                } else if (std::holds_alternative<break_statement>(statement) || std::holds_alternative<continue_statement>(statement)) {
                    if (const auto* exit = std::get_if<break_statement>(&statement); exit && exit->expression)
                        bind_expression(*exit->expression, enclosing);
                    if (enclosing_loop) {
                        output.loop_targets.emplace(node.index, *enclosing_loop);
                    } else {
                        const auto span = nodes[node.index].span;
                        output.binding_diagnostics.push_back({ span, output.syntax.language(msg::outside_loop, span.text(source)) });
                        output.binding_diagnostics.back().detail = binding_diagnostic::source_problem{binding_diagnostic::source_problem::outside_loop, node};
                    }
                } else if (const auto* raised = std::get_if<throw_statement>(&statement)) {
                    bind_expression(raised->expression, enclosing);
                } else if (const auto* attempt = std::get_if<try_expression>(&statement)) {
                    const auto handlers = attempt->handlers;
                    bind_statement(attempt->body, enclosing, enclosing_loop);
                    for (const auto& handler : handlers) {
                        scope local(&enclosing);
                        if (handler.binding) bind_statement(*handler.binding, local);
                        if (handler.saved) bind_statement(*handler.saved, local);
                        if (handler.resume) bind_expression(*handler.resume, local);
                        if (handler.guard) bind_expression(*handler.guard, local);
                        bind_statement(handler.body, local, enclosing_loop);
                    }
                } else if (const auto* jump = std::get_if<return_statement>(&statement)) {
                    if (jump->expression) {
                        bind_expression(*jump->expression, enclosing);
                    }
                } else if (const auto* expression = std::get_if<expression_statement>(&statement)) {
                    bind_expression(expression->expression, enclosing);
                }
            }

            void bind_constant_branch(node_id node, if_statement branch, scope& enclosing, std::optional<node_id> loop) {
                const auto first = branch.constant_begin->index;
                bind_expression(branch.condition, enclosing);
                file.resolve_calls();
                // Earlier local constants may feed this condition. Bind the
                // prefix once, retaining the function's return type throughout.
                file.semantics.bind(nodes, remaining, bindings, branch.condition);
                nodes = output.syntax.tree.nodes;
                remaining.first = branch.condition.index + 1;
                const auto* value = output.expression_for(branch.condition);
                constant_value evaluated;
                const auto* condition = value ? std::get_if<bool>(&value->constant) : nullptr;
                if (!condition && value && value->type == type_symbol::boolean) {
                    evaluated = file.semantics.templates
                        ? file.semantics.templates->evaluate_constant(output, branch.condition)
                        : template_constant(file.semantics.context, output, branch.condition);
                    nodes = output.syntax.tree.nodes;
                    condition = std::get_if<bool>(&evaluated);
                }
                std::optional<node_id> selected;
                if (condition) {
                    output.selected_branches.emplace(node.index, *condition);
                    selected = *condition ? branch.then_branch : branch.else_branch;
                }
                else output.binding_diagnostics.push_back({ nodes[branch.condition.index].span, output.syntax.language(msg::template_condition) });

                // Replace only the instance's copy. Later postorder passes must
                // never visit the discarded arm, even to resolve a nested call.
                auto& tree = output.syntax.tree;
                const auto split = branch.then_branch.index + 1;
                for (auto i = first; i < node.index; ++i) {
                    if (selected && i > branch.condition.index && (i < split) == (selected->index < split)) continue;
                    tree.remember({i});
                    tree.nodes[i].value = block_statement{};
                    // A requires query belongs to its Boolean literal. Do not
                    // evaluate it after discarding that literal with the arm.
                    tree.nodes[i].query.reset();
                    output.bindings.erase(i);
                    if (i <= branch.condition.index) output.expressions[i].reset();
                }
                block_statement block;
                if (selected) {
                    block.statements.push_back(*selected);
                    bind_body(*selected, enclosing, loop);
                }
                tree.remember(node);
                tree.nodes[node.index].value = std::move(block);
            }

            void bind_body(node_id body, scope& enclosing, std::optional<node_id> enclosing_loop) {
                // A braced body establishes its own scope in bind_statement.
                if (std::holds_alternative<block_statement>(nodes[body.index].value)) {
                    bind_statement(body, enclosing, enclosing_loop);
                } else {
                    scope local(&enclosing);
                    bind_statement(body, local, enclosing_loop);
                }
            }

            void bind_name(node_id node, source_span span, const scope& enclosing) {
                const auto name = span.text(source);
                const auto id = enclosing.lookup(name);
                if (!id || std::holds_alternative<function_symbol>(output.symbols[id->index].value)) {
                    if (machine_body) return;
                    if (current_lambda) file.lambda_lookups.emplace(node.index, *current_lambda);
                    file.pending_calls[std::string(name)].push_back(node);
                    // An address can refer to a later declaration in another
                    // file. Its structural type comes from the completed index.
                    depends_on_pending_call = true;
                    return;
                }
                const auto& declaration = output.symbols[id->index];
                if (const auto* variable = std::get_if<variable_symbol>(&declaration.value)) {
                    const auto declared_at = variable->declaration.index;
                    if (declared_at < file.next_member_start) {
                        // Default bodies bind after all signatures are known.
                        // A later file-local variable was not in scope yet.
                        if (default_offset && declaration.name_span.offset > *default_offset) {
                            output.binding_diagnostics.push_back({ span, output.syntax.language(msg::undeclared_name, name) });
                            return;
                        }
                        const auto& global = std::get<variable_declaration>(nodes[declared_at].value);
                        if (!output.expression_for(global.initializer)) {
                            depends_on_pending_call = true;
                        }
                    }
                }
                output.bindings.emplace(node.index, *id);
            }

            std::optional<symbol_id> implicit_field(std::string_view name, const scope& enclosing) const {
                if (const auto local = enclosing.lookup(name)) {
                    // A nested pattern can narrow a different "this" while
                    // the outer loop's payload remains in scope as "it".
                    if (name == "it" && local->file_index == output.scope.file_index && case_fields.contains(local->index))
                        return local;
                    return {};
                }
                const auto receiver = enclosing.lookup("this");
                if (!receiver) return {};
                if (auto fields = case_fields.find(receiver->index); fields != case_fields.end() && std::ranges::contains(fields->second, name))
                    return receiver;
                const auto* param = std::get_if<parameter_symbol>(&output.symbols[receiver->index].value);
                const auto* local = std::get_if<variable_symbol>(&output.symbols[receiver->index].value);
                const auto type = param ? param->type : local ? local->type.value_or(type_symbol::error) : type_symbol::error;
                if (!is_struct_type(type) && !is_class_type(type)) return {};
                if (param && !file.semantics.context.function_syntax(param->function).has_receiver()) return {};
                if (file.semantics.context.declarations.field_owner(type, name) != type_symbol::error) return receiver;
                return {};
            }

            void defer_qualified_address(node_id node, source_span qualifier) {
                if (machine_body || !qualifier.length) return;
                bool ambiguous = false;
                const auto& declarations = file.semantics.context.declarations;
                const auto type = declarations.resolve(output.scope, path_name(qualifier.text(source)), ambiguous);
                if (is_enum_type(type) || declarations.is_data_enum(type)) return;
                if (file.semantics.templates && file.semantics.templates->variant_fields(output.scope, path_name(nodes[node.index].span.text(source)))) return;
                const auto* path = std::get_if<qualified_name_expression>(&nodes[node.index].value);
                if (path && integer_limit(type, path->member.text(source))) return;
                file.pending_calls[path_name(nodes[node.index].span.text(source))].push_back(node);
                depends_on_pending_call = true;
            }

            void bind_lambda(node_id node, lambda_expression lambda, const scope& enclosing) {
                // The destination type and even the type of an earlier local
                // can depend on declarations from another source file.
                depends_on_pending_call = true;
                const auto& fn = std::get<function_declaration>(nodes[lambda.declaration.index].value);
                const auto arrow = fn.name;
                const auto id = add_symbol(arrow, function_symbol{ lambda.declaration, type_symbol::error, {} });
                output.symbols[id.index].name = "$lambda$" + std::to_string(file_index) + "$" + std::to_string(node.index);
                output.bindings.emplace(lambda.declaration.index, id);
                auto& closure = output.closures.emplace(node.index, closure_info{ id, {} }).first->second;
                scope local(&enclosing);
                std::vector<symbol_id> parameters;
                for (const auto& p : fn.parameters) {
                    const auto type = p.type.length ? bind_type(p.type, false, path_name(p.type.text(source))).value_or(type_symbol::error) : type_symbol::error;
                    const auto param = add_symbol(p.name, parameter_symbol{ id, type });
                    if (!local.declare(p.name.text(source), param)) report_duplicate(output, output.symbols[param.index]);
                    parameters.push_back(param);
                }
                // Incremental binding may reuse a body previously lowered for a void result.
                if (fn.expression_body) {
                    const auto last = std::get<block_statement>(nodes[lambda.body.index].value).statements.back();
                    if (const auto* expr = std::get_if<expression_statement>(&nodes[last.index].value))
                        output.syntax.tree.nodes[last.index].value = return_statement{ expr->expression };
                }
                const auto outer = std::exchange(current_lambda, node);
                bind_statement(lambda.body, local);
                current_lambda = outer;

                // A nested closure reads its enclosing copy, even if this
                // function only forwards that value to the nested one.
                auto capture = [&](symbol_id& use) {
                    if (use.file_index != file_index || use.index >= id.index) return;
                    const auto& original = output.symbols[use.index];
                    if (std::holds_alternative<function_symbol>(original.value) || file.globals.lookup(original.name) == use) return;
                    const auto found = std::ranges::find(closure.captures, use, &closure_capture::source);
                    if (found != closure.captures.end()) {
                        use = found->parameter;
                        return;
                    }
                    auto copy = original;
                    copy.value = parameter_symbol{ id, type_symbol::error, false, borrow_kind::none, true };
                    const symbol_id parameter{ file_index, output.symbols.size() };
                    output.symbols.push_back(std::move(copy));
                    closure.captures.push_back({ use, parameter });
                    parameters.push_back(parameter);
                    use = parameter;
                };
                visit_closure_bindings(output, nodes, lambda, capture);
                std::get<function_symbol>(output.symbols[id.index].value).parameters = std::move(parameters);
            }

            void bind_expression(node_id root, const scope& enclosing) {
                if (defer_for_operators(file.semantics.context.declarations)) depends_on_pending_call = true;
                if (!nodes[root.index].query) {
                    if (std::holds_alternative<literal_expression>(nodes[root.index].value)) return;
                    // Negating a literal has no names to resolve. Preserve the
                    // pending operator lookup for later semantic binding.
                    const auto* unary = std::get_if<unary_expression>(&nodes[root.index].value);
                    if (unary && unary->operation == token_kind::minus && !unary->interval && !nodes[unary->operand.index].query &&
                        std::holds_alternative<literal_expression>(nodes[unary->operand.index].value)) {
                        if (file.semantics.context.declarations.overloaded_operators.contains(unary->operation)) depends_on_pending_call = true;
                        return;
                    }
                }
                // Each handler introduces its own scope. Use a work list so a long
                // left-associative chain cannot exhaust the native call stack.
                std::vector<node_id> pending{ root };
                while (!pending.empty()) {
                    const auto node = pending.back();
                    pending.pop_back();
                    const auto& expression = nodes[node.index].value;
                    // A dependency edit may change a receiver's type. Rebind the
                    // original operator before deciding whether it is a C++ call.
                    if (const auto* call = std::get_if<call_expression>(&expression); call && call->arguments.size() == 2) {
                        if (call->protocol_member == "at")
                            output.syntax.tree.nodes[node.index].value = subscript_expression{ call->arguments[0], call->arguments[1] };
                        else if (call->protocol_member == "insert")
                            output.syntax.tree.nodes[node.index].value = binary_expression{
                                call->arguments[0], token_kind::shift_left, call->arguments[1], call->name };
                    }
                    if (const auto& query = nodes[node.index].query) {
                        // Preserve lexical identity until inferred local types become available.
                        auto& locals = output.query_scopes[node.index];
                        for (const auto& operand : query->nodes) {
                            auto name = operand.span;
                            if (const auto* qualified = std::get_if<qualified_name_expression>(&operand.value))
                                name = qualified->qualifier;
                            else if (!std::holds_alternative<name_expression>(operand.value)) continue;
                            if (const auto id = enclosing.lookup(name.text(source)))
                                locals.emplace(name.text(source), *id);
                        }
                        depends_on_pending_call = true;
                    } else if (const auto* control = std::get_if<control_expression>(&expression)) {
                        scope local(&enclosing);
                        bind_statement(control->statement, local, expression_loop);
                    } else if (const auto* lambda = std::get_if<lambda_expression>(&expression)) {
                        bind_lambda(node, *lambda, enclosing);
                    } else if (const auto* layout = std::get_if<layout_expression>(&expression)) {
                        if (layout->reflect) depends_on_pending_call = true;
                        if (!layout->operand) continue;
                        // Keep the operand for a later incremental bind, where
                        // a declaration can change the meaning of the same path.
                        const auto operand = *layout->operand;
                        if (layout->reflect && bindings && bindings->elements.contains(operand.index) && !output.symbol_for(operand) &&
                            nodes[operand.index].span.text(source) == bindings->pack_name) {
                            file.semantics.layout_type_ranges.emplace(operand.index, operand.index);
                            continue;
                        }
                        auto& resolved = std::get<layout_expression>(output.syntax.tree.nodes[node.index].value);
                        resolved.type = {};
                        const auto span = nodes[operand.index].span;
                        auto base = operand;
                        if (const auto* subscript = std::get_if<subscript_expression>(&nodes[base.index].value)) base = subscript->array;
                        if (std::holds_alternative<name_expression>(nodes[base.index].value) ||
                            std::holds_alternative<qualified_name_expression>(nodes[base.index].value)) {
                            const auto path = path_name(span.text(source));
                            const auto name = std::string_view(path).substr(0, path.find_first_of(".["));
                            bool ambiguous = false;
                            if (!enclosing.lookup(name) && !implicit_field(name, enclosing) && !(bindings && bindings->values.contains(name)) &&
                                (bindings ? bindings->resolve(file.semantics, path, ambiguous) :
                                 file.semantics.context.declarations.resolve(output.scope, path, ambiguous)) != type_symbol::error) {
                                resolved.type = span;
                                file.semantics.layout_type_ranges.emplace(base.index, operand.index);
                                continue;
                            }
                        }
                        pending.push_back(operand);
                    } else if (const auto* query = std::get_if<unevaluated_expression>(&expression)) {
                        if (query->message) pending.push_back(*query->message);
                        pending.push_back(query->operand);
                    } else if (const auto* selection = std::get_if<match_statement>(&expression)) {
                        bind_match(node, *selection, enclosing, {});
                    } else if (const auto* attempt = std::get_if<try_expression>(&expression)) {
                        pending.push_back(attempt->body);
                        for (const auto& handler : attempt->handlers) {
                            scope local(&enclosing);
                            if (handler.binding) bind_statement(*handler.binding, local);
                            if (handler.guard) bind_expression(*handler.guard, local);
                            bind_expression(handler.body, local);
                        }
                    } else if (const auto* code = std::get_if<assembly_expression>(&expression)) {
                        for (const auto& op : code->instructions) {
                            if (code->bound_operands) {
                                for (std::size_t i = 0; i < op.operands.size(); ++i) {
                                    std::string_view name = op.operands[i];
                                    const auto open = name.find('(');
                                    if (open != name.npos && name.substr(0, open) == register_operand_name && name.ends_with(')')) {
                                        name = name.substr(open + 1, name.size() - open - 2);
                                    } else if (find_register(code->target, name)) continue;
                                    const auto id = enclosing.lookup(name);
                                    if (id && id != file.globals.lookup(name))
                                        output.instruction_values.emplace(std::pair{node.index, i}, *id);
                                }
                                continue;
                            }
                            const auto slot = referenced_slot(code->target, op);
                            if (!slot || slot->name.empty()) continue;
                            const auto& scope = slot->storage == instruction_storage::global ? file.globals : enclosing;
                            if (const auto id = scope.lookup(slot->name))
                                output.instruction_slots.emplace(std::pair{ node.index, op.span.offset }, *id);
                        }
                    } else if (const auto* ref = std::get_if<name_expression>(&expression)) {
                        if (ref->deferred_input) {
                            output.bindings.emplace(node.index, deferred_inputs.at(ref->deferred_input));
                            continue;
                        }
                        if (ref->contract_result) continue;
                        const auto span = nodes[node.index].span;
                        if (ref->global) {
                            file.pending_calls[path_name(span.text(source))].push_back(node);
                            depends_on_pending_call = true;
                            continue;
                        }
                        if (!span.length && enclosing.lookup("this")) {
                            output.bindings.emplace(node.index, *enclosing.lookup("this"));
                            continue;
                        }
                        const auto name = span.text(source);
                        if (bindings && bindings->elements.contains(node.index)) {
                            const auto index = bindings->elements.at(node.index);
                            if (name == bindings->parameter_pack && index < bindings->parameters.size())
                                output.bindings.emplace(node.index, bindings->parameters[index]);
                            continue;
                        }
                        if (bindings && bindings->values.contains(name)) continue;
                        if (ref->template_argument && !enclosing.lookup(name)) {
                            // A dotted type argument can start with a local descriptor.
                            // Keep qualified namespace names on the ordinary type path.
                            if (const auto dot = name.find('.'); dot != name.npos) {
                                if (const auto id = enclosing.lookup(path_name(name.substr(0, dot)))) {
                                    const auto* variable = std::get_if<variable_symbol>(&file.semantics.context[*id].value);
                                    if (variable && id->file_index == output.scope.file_index && (!variable->type || variable->type == type_symbol::reflection))
                                        output.bindings.emplace(node.index, *id);
                                }
                            }
                            continue;
                        }
                        if (const auto receiver = implicit_field(name, enclosing)) {
                            output.syntax.tree.nodes[node.index].value = qualified_name_expression{ {}, span.offset, span };
                            output.bindings.emplace(node.index, *receiver);
                            continue;
                        }
                        bind_name(node, span, enclosing);
                    } else if (const auto* path = std::get_if<qualified_name_expression>(&expression)) {
                        if (path->pattern_arity || path->contextual_enum()) continue;
                        // A read can call an extension getter declared later or in another file.
                        if (!path->path_prefix) depends_on_pending_call = true;
                        const auto name = path->qualifier.length ? path->qualifier.text(source) : std::string_view("this");
                        if (const auto receiver = implicit_field(name, enclosing)) {
                            output.bindings.emplace(node.index, *receiver);
                            continue;
                        }
                        if (current_lambda && name == "this" && !enclosing.lookup(name)) {
                            output.closures.at(current_lambda->index).receiver_uses.push_back(node);
                            continue;
                        }
                        const auto id = enclosing.lookup(name);
                        if (!id || std::holds_alternative<function_symbol>(output.symbols[id->index].value)) {
                            if (!path->path_prefix && !(bindings && bindings->values.contains(name)))
                                defer_qualified_address(node, path->qualifier);
                            continue;
                        }
                        // A variable can have the same spelling as an enumeration.
                        // Keep existing enumerators visible in that case.
                        const auto& declarations = file.semantics.context.declarations;
                        bool ambiguous = false;
                        const auto type = declarations.resolve(output.scope, name, ambiguous);
                        if (declarations.has_enumerator(type, path->member.text(source))) continue;
                        if (!path->qualifier.length) output.bindings.emplace(node.index, *id);
                        else bind_name(node, path->qualifier, enclosing);
                    } else if (const auto* array = std::get_if<array_expression>(&expression)) {
                        pending.insert(pending.end(), array->elements.rbegin(), array->elements.rend());
                    } else if (const auto* item = std::get_if<subscript_expression>(&expression)) {
                        // An imported subscript can bind to a method declared
                        // later, even when its receiver is just a parameter.
                        const auto& operators = file.semantics.context.declarations.overloaded_operators;
                        if (std::ranges::contains(output.scope.imports, "cpp") || operators.contains(token_kind::index_get) ||
                            operators.contains(token_kind::index_set)) depends_on_pending_call = true;
                        pending.insert(pending.end(), item->additional.rbegin(), item->additional.rend());
                        pending.push_back(item->index);
                        pending.push_back(item->array);
                    } else if (const auto* call = std::get_if<call_expression>(&expression)) {
                        if (call->protocol_member == "$base_hash" || call->protocol_member == "$hash_fields") {
                            depends_on_pending_call = true;
                            pending.insert(pending.end(), call->arguments.rbegin(), call->arguments.rend());
                            continue;
                        }
                        if (iteration_instruction(call->instruction) && !call->trailing_lambda) {
                            depends_on_pending_call = true;
                            const auto item = call->arguments.front();
                            const auto& parameter = std::get<variable_declaration>(nodes[item.index].value);
                            const auto name = parameter.name.length ? parameter.name.text(source) : std::string_view("it");
                            const auto id = add_symbol(parameter.name, variable_symbol{ item, true, {} });
                            output.symbols[id.index].name = name;
                            output.bindings.emplace(item.index, id);
                            scope local(&enclosing);
                            (void)local.declare(name, id);
                            bind_expression(call->arguments.back(), local);
                            pending.push_back(parameter.initializer);
                            continue;
                        }
                        if (!call->evaluation_order.empty())
                            std::get<call_expression>(output.syntax.tree.nodes[node.index].value).restore_arguments();
                        // Recompute receiver-dependent instructions when reusing a bound tree.
                        if (call->instruction == instruction_kind::span_array || (call->method && text_instruction(call->instruction)))
                            std::get<call_expression>(output.syntax.tree.nodes[node.index].value).instruction = instruction_kind::none;
                        if (current_lambda && call->implicit_receiver && !enclosing.lookup("this")) use_free_call(output, node);
                        if (call->implicit_receiver && enclosing.lookup("this")) {
                            auto& candidate = std::get<call_expression>(output.syntax.tree.nodes[node.index].value);
                            if (!candidate.method) candidate.arguments.insert(candidate.arguments.begin(), *call->implicit_receiver);
                            candidate.method = true;
                            candidate.instruction = instruction_kind::none;
                        }
                        // The prefix of a.b.f() can be a value path, a type or a namespace.
                        if (call->method && !call->implicit_receiver && call->protocol_member.empty()) {
                            const auto& receiver = nodes[call->arguments.front().index];
                            if (!receiver.span.length && !enclosing.lookup("this")) {
                                output.binding_diagnostics.push_back(binding_diagnostic::at(call->name, output.syntax.language, msg::instance_required, call->name.text(source)));
                                pending.insert(pending.end(), call->arguments.rbegin(), call->arguments.rend() - 1);
                                pending.insert(pending.end(), call->template_arguments.rbegin(), call->template_arguments.rend());
                                continue;
                            }
                            auto root = call->arguments.front();
                            while (const auto* part = std::get_if<unary_expression>(&nodes[root.index].value)) {
                                if (!part->path_prefix) break;
                                root = part->operand;
                            }
                            const auto& first = nodes[root.index];
                            const auto* path = std::get_if<qualified_name_expression>(&first.value);
                            const auto* ref = std::get_if<name_expression>(&first.value);
                            const auto prefix = path && path->path_prefix ? path->qualifier :
                                ref && !ref->deferred_input ? first.span : source_span{};
                            const auto name = prefix.text(source);
                            bool ambiguous = false;
                            const auto type = path ? file.semantics.context.declarations.resolve(output.scope, path_name(path->qualifier.text(source)), ambiguous) : type_symbol::error;
                            const bool type_member = path && (is_enum_type(type) || file.semantics.context.declarations.is_data_enum(type) ||
                                integer_limit(type, path->member.text(source)));
                            if (type_member) std::get<qualified_name_expression>(output.syntax.tree.nodes[root.index].value).path_prefix = false;
                            if (prefix.length && !type_member && !(current_lambda && name == "this") && !enclosing.lookup(name) && !implicit_field(name, enclosing) &&
                                !(bindings && (bindings->elements.contains(root.index) || bindings->values.contains(name)))) {
                                auto& qualified = std::get<call_expression>(output.syntax.tree.nodes[node.index].value);
                                file.qualified_receivers.emplace(node.index, file_binding::qualified_receiver{ root, call->arguments.front(), prefix, call->name, call->instruction });
                                qualified.name = { receiver.span.offset, call->name.offset + call->name.length - receiver.span.offset };
                                qualified.arguments.erase(qualified.arguments.begin());
                                qualified.instruction = instruction_kind::none;
                                qualified.method = false;
                            }
                        }
                        pending.insert(pending.end(), call->arguments.rbegin(), call->arguments.rend());
                        pending.insert(pending.end(), call->template_arguments.rbegin(), call->template_arguments.rend());
                        if (call->delegation || call->uninitialized) depends_on_pending_call = true;
                        if (call->invoke_value || call->assemble_fields || call->delegation) continue;
                        if (call->method) {
                            depends_on_pending_call = true;
                            if (!call->implicit_receiver) {
                                // A receiver function bound in lexical scope accepts
                                // the expression before the dot as its first argument.
                                if (const auto id = enclosing.lookup(call->name.text(source))) {
                                    const auto& value = output.symbols[id->index].value;
                                    const auto* param = std::get_if<parameter_symbol>(&value);
                                    const auto* local = std::get_if<variable_symbol>(&value);
                                    if (local && !local->type && (!current_lambda || id->index > output.closures.at(current_lambda->index).function.index))
                                        file.semantics.receiver_candidates.emplace(node.index, *id);
                                    const auto type = param ? param->type : local ? local->type.value_or(type_symbol::error) : type_symbol::error;
                                    const auto& declarations = file.semantics.context.declarations;
                                    if (is_function_pointer(type) && declarations.signature(type).receiver)
                                        output.indirect_calls.emplace(node.index, indirect_call{ type, id, {} });
                                }
                                continue;
                            }
                        } else if (machine_body || call->instruction != instruction_kind::none) continue;
                        const auto name = call->name.text(source);
                        if (call->static_owner.length) {
                            const auto owner = qualify(output.scope.name, call->static_owner.text(source));
                            file.pending_calls[method_key(owner, name)].push_back(node);
                            depends_on_pending_call = true;
                            continue;
                        }
                        if (call->global) {
                            file.pending_calls[path_name(name)].push_back(node);
                            depends_on_pending_call = true;
                            continue;
                        }
                        // A type parameter denotes the substituted type even
                        // when the caller's namespace isn't visible here.
                        if (bindings && name.contains('.')) {
                            const auto path = path_name(name);
                            const auto dot = path.find('.');
                            const auto owner = bindings->types.find(std::string_view(path).substr(0, dot));
                            if (owner != bindings->types.end()) {
                                const auto& context = file.semantics.context;
                                const auto member = std::string_view(path).substr(dot + 1);
                                const auto method = lookup_type_member(context, owner->second, member);
                                if (method == context.functions.end())
                                    output.binding_diagnostics.push_back({ call->name, output.syntax.language(msg::undeclared_function, name) });
                                else if (!context.function_syntax(method->second).is_static)
                                    output.binding_diagnostics.push_back(binding_diagnostic::at(call->name, output.syntax.language, msg::instance_required, member));
                                else bind_call(output, node, *call, method->second, context[method->second]);
                                depends_on_pending_call = true;
                                continue;
                            }
                        }
                        const auto target = enclosing.lookup(name);
                        if (target && !std::holds_alternative<function_symbol>(output.symbols[target->index].value)) {
                            bind_call(output, node, *call, *target, output.symbols[target->index]);
                        } else if (bindings && bindings->record_template(name)) {
                            if (call->implicit_receiver) use_free_call(output, node);
                        } else if (bindings && bindings->types.contains(name) && is_native_type(bindings->types.at(std::string(name)))) {
                            // A constructor named by a type parameter is resolved
                            // in this specialization, outside namespace lookup.
                            if (call->implicit_receiver) use_free_call(output, node);
                            output.record_constructors[node.index] = bindings->types.at(std::string(name));
                        } else {
                            // A later declaration in any file can add an overload.
                            if (current_lambda && call->implicit_receiver) file.lambda_lookups.emplace(node.index, *current_lambda);
                            file.pending_calls[path_name(name)].push_back(node);
                        }
                        depends_on_pending_call = true;
                    } else if (const auto* group = std::get_if<parenthesized_expression>(&expression)) {
                        pending.push_back(group->expression);
                    } else if (const auto* unary = std::get_if<unary_expression>(&expression)) {
                        if (file.semantics.context.declarations.overloaded_operators.contains(unary->operation)) depends_on_pending_call = true;
                        if (unary->operation == token_kind::dot && !unary->path_prefix) {
                            depends_on_pending_call = true;
                            auto first = unary->operand;
                            while (const auto* part = std::get_if<unary_expression>(&nodes[first.index].value)) {
                                if (!part->path_prefix) break;
                                first = part->operand;
                            }
                            const auto* prefix = std::get_if<qualified_name_expression>(&nodes[first.index].value);
                            if (prefix && prefix->path_prefix && !enclosing.lookup(prefix->qualifier.text(source))) {
                                defer_qualified_address(node, nodes[unary->operand.index].span);
                                // Resolve the first getter of a.b.c when a is an imported constant.
                                defer_qualified_address(first, prefix->qualifier);
                            }
                        }
                        if (unary->interval) {
                            pending.push_back(unary->interval->end);
                            pending.push_back(unary->interval->begin);
                        }
                        pending.push_back(unary->operand);
                    } else if (const auto* binary = std::get_if<binary_expression>(&expression)) {
                        const auto& operators = file.semantics.context.declarations.overloaded_operators;
                        if (operators.contains(binary->operation) || operators.contains(token_kind::double_equals) ||
                            operators.contains(token_kind::three_way)) depends_on_pending_call = true;
                        if (binary->operation == token_kind::shift_left && std::ranges::contains(output.scope.imports, "cpp"))
                            depends_on_pending_call = true;
                        pending.push_back(binary->right);
                        pending.push_back(binary->left);
                    } else if (const auto* assignment = std::get_if<assignment_expression>(&expression)) {
                        if (!file.semantics.context.declarations.overloaded_operators.empty()) depends_on_pending_call = true;
                        pending.push_back(assignment->value);
                        pending.push_back(assignment->target);
                    }
                }
            }
        };
    } // namespace

    // Continue streaming until the first member that needs the cross-file
    // type index. Later members may depend on the globals it introduces.
    void file_binding::bind_parsed_member(std::size_t index, node_id member, std::span<const syntax_node> nodes) {
        semantics.file.scope.file_index = index;
        if (waiting_for_types) return;
        auto needs_lookup = [&](source_span name) { return lookup_type(name.text(semantics.source)) == type_symbol::error; };
        for (const auto& node : nodes.subspan(next_member_start, member.index + 1 - next_member_start)) {
            if (node.query || std::holds_alternative<lambda_expression>(node.value) || std::holds_alternative<pack_iteration>(node.value) ||
                (std::holds_alternative<if_statement>(node.value) && std::get<if_statement>(node.value).constant_begin)) { waiting_for_types = true; return; }
            const auto& value = node.value;
            if (const auto* function = std::get_if<function_declaration>(&value)) {
                waiting_for_types = function->deduce_result || function->owner.length || !function->patterns.empty() || !function->machine_target.empty() || (function->return_type && needs_lookup(*function->return_type)) ||
                    std::ranges::any_of(function->parameters, [&](const auto& p) { return p.default_value || needs_lookup(p.type); });
            } else if (const auto* call = std::get_if<call_expression>(&value)) {
                waiting_for_types = call->method || call->optional_import || call->implicit_receiver || !call->labels.empty() || !call->template_arguments.empty() ||
                    call->instruction == instruction_kind::literal_query || text_instruction(call->instruction);
            } else if (std::holds_alternative<subscript_expression>(value)) {
                // Integer indexing rewrites a subscript to a bit extraction,
                // which requires the published, mutable syntax tree.
                waiting_for_types = true;
            } else if (const auto* choice = std::get_if<match_statement>(&value)) {
                // A value selection can be rewritten after all branches have
                // been checked. Streaming only exposes a read-only node span.
                waiting_for_types = choice->form == match_form::value;
            } else if (const auto* cast = std::get_if<unary_expression>(&value); cast && cast->operation == token_kind::open_parenthesis) {
                waiting_for_types = needs_lookup(cast->operator_span);
            } else if (const auto* layout = std::get_if<layout_expression>(&value)) {
                waiting_for_types = layout->reflect || layout->operand || needs_lookup(layout->type);
            } else if (const auto* variable = std::get_if<variable_declaration>(&value)) {
                waiting_for_types = variable->type && needs_lookup(*variable->type);
            } else if (const auto* block = std::get_if<block_statement>(&value)) {
                waiting_for_types = block->architecture_scope;
            } else if (const auto* expression = std::get_if<expression_statement>(&value)) {
                waiting_for_types = expression->requires_constant;
            } else {
                waiting_for_types = std::holds_alternative<namespace_directive>(value) ||
                    std::holds_alternative<scalar_declaration>(value) || std::holds_alternative<native_type_declaration>(value) || std::holds_alternative<enum_declaration>(value) ||
                    std::holds_alternative<qualified_name_expression>(value);
            }
            if (waiting_for_types) return;
        }
        member_binder(index, nodes, *this).bind(member);
    }

    namespace {
        // The registry may append types or syntax to another file. Only run
        // declarations that read the published type index and write one file.
        bool independent_declarations(const file_binding& binding, std::size_t& weight) {
            const auto& semantics = binding.semantics;
            const auto& syntax = semantics.file.syntax;
            const auto& tree = syntax.tree;
            if (syntax.has_errors() || !tree.annotations.empty() || !tree.pending_defaults.empty()) return false;
            const bool deferred = semantics.templates->pending_initializers() || defer_for_operators(semantics.context.declarations);
            const auto applied = [&](source_span span) {
                const auto text = span.text(semantics.source);
                return text.contains('<') || text.contains("bitfloat");
            };
            for (auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                if (node.index < binding.next_member_start) continue;
                ++weight;
                const auto& value = tree[node].value;
                if (const auto* fn = std::get_if<function_declaration>(&value)) {
                    if (!fn->patterns.empty()) continue;
                    weight += fn->parameters.size();
                    if (fn->resumable() || !fn->machine_target.empty() || fn->owner.length ||
                        (fn->body() && !bind_signature_only(binding, *fn)) || !fn->contracts.conditions.empty() ||
                        (fn->return_type && applied(*fn->return_type))) return false;
                    for (const auto& param : fn->parameters)
                        if (param.default_value || !param.receiver_type.empty() || applied(param.type)) return false;
                } else if (const auto* var = std::get_if<variable_declaration>(&value)) {
                    // Name binding only walks the operands. Casts and operators
                    // must wait for publication before resolving their targets.
                    if (!deferred || !var->requires_constant || (var->type && applied(*var->type))) return false;
                    auto input = var->initializer;
                    while (!tree[input].query) {
                        if (const auto* group = std::get_if<parenthesized_expression>(&tree[input].value)) {
                            input = group->expression;
                            continue;
                        }
                        const auto* unary = std::get_if<unary_expression>(&tree[input].value);
                        if (!unary) break;
                        if (unary->interval || (unary->operation != token_kind::minus && unary->operation != token_kind::tilde &&
                            unary->operation != token_kind::open_parenthesis)) return false;
                        input = unary->operand;
                    }
                    if (tree[input].query || !std::holds_alternative<literal_expression>(tree[input].value)) return false;
                } else if (!std::holds_alternative<namespace_directive>(value) && !std::holds_alternative<scalar_declaration>(value) &&
                           !std::holds_alternative<native_type_declaration>(value) && !std::holds_alternative<enum_declaration>(value)) {
                    return false;
                }
            }
            return true;
        }
    }

    void bind_files(std::span<file_binding*> files, std::size_t worker_count, const std::function<void(std::span<file_binding*>)>& publish) {
        auto bind_serial = [&](std::size_t i) {
            files[i]->bind_remaining(i);
            if (publish) publish(files.subspan(i, 1));
        };
        if (worker_count == 1 || std::ranges::count_if(files, [](auto* file) { return file != nullptr; }) < 2) {
            for (std::size_t i = 0; i < files.size(); ++i)
                if (files[i]) bind_serial(i);
            return;
        }

        const auto limit = worker_count ? worker_count : std::max(1u, std::thread::hardware_concurrency());
        std::vector<std::size_t> jobs;
        // Parameters are stored on the signature, not as separate syntax
        // nodes. Count their symbol slots when scheduling large interfaces.
        std::vector<std::size_t> weights(files.size());
        std::size_t slots = 0;
        auto flush = [&] {
            if (jobs.empty()) return;
            // Amortize thread startup over at least 128 symbol slots per worker.
            const auto workers = std::min({ limit, jobs.size(), slots / 128 });
            if (workers > 1) {
                const auto first = jobs.front(), last = jobs.back();
                auto weight = [&](std::size_t i) { return weights[i]; };
                run_file_jobs(jobs, workers, weight, [&](std::size_t i) { files[i]->bind_remaining(i); });
                if (publish) publish(files.subspan(first, last - first + 1));
            } else {
                for (const auto i : jobs) bind_serial(i);
            }
            jobs.clear();
            slots = 0;
        };

        // A file that can instantiate a template is a barrier. It may change
        // both the registry and the syntax inspected by the next batch.
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto* file = files[i];
            if (!file) continue;
            if (!independent_declarations(*file, weights[i])) {
                flush();
                bind_serial(i);
                continue;
            }
            slots += weights[i];
            jobs.push_back(i);
        }
        flush();
    }

    void file_binding::declare_for_alias(member_range member) {
        const auto& tree = semantics.file.syntax.tree;
        const auto index = semantics.file.scope.file_index;
        if (std::get<function_declaration>(tree[member.root].value).deduce_result) {
            // A forward constant can supply the result just as a forward
            // function can. Bind only referenced declarations in this file.
            std::unordered_set<std::string_view> names;
            for (auto i = member.first; i < member.root.index; ++i) {
                const auto& node = tree.nodes[i];
                if (std::holds_alternative<name_expression>(node.value)) names.insert(node.span.text(semantics.source));
            }
            if (!names.empty()) {
                const auto resume = next_member_start;
                std::size_t first = 0;
                for (const auto root : std::get<compilation_unit>(tree[tree.root].value).members) {
                    const auto* value = std::get_if<variable_declaration>(&tree[root].value);
                    if (value && value->requires_constant && names.contains(value->name.text(semantics.source)) && !semantics.file.symbol_for(root)) {
                        next_member_start = first;
                        member_binder(index, tree.nodes, *this).bind(root);
                    }
                    first = root.index + 1;
                }
                next_member_start = resume;
            }
        }
        member_binder(index, tree.nodes, *this).declare_for_alias(member);
    }

    void file_binding::bind_remaining(std::size_t index, const std::function<bool(member_range)>& reuse_body) {
        semantics.file.scope.file_index = index;
        auto& file = semantics.file;
        const auto& tree = file.syntax.tree;
        const auto& declarations = semantics.context.declarations;
        auto report = [&](source_span span, message_id<1> message) {
            file.binding_diagnostics.push_back(binding_diagnostic::at(span, file.syntax.language, message, span.text(semantics.source)));
        };
        // Large external interfaces can have many parameters per declaration.
        // Reserve their slots together before appending the first signature.
        std::size_t signatures = 0, variables = 0, parameters = 0;
        bool local_predicates = false;
        auto members = [&]() -> const auto& { return std::get<compilation_unit>(tree[tree.root].value).members; };
        for (const auto node : members()) {
            const auto& value = tree[node].value;
            const auto* fn = std::get_if<function_declaration>(&value);
            if (fn && !fn->patterns.empty()) {
                local_predicates |= fn->evaluation != evaluation_policy::ordinary;
                continue;
            }
            if (node.index < next_member_start) continue;
            if (fn) {
                ++signatures;
                parameters += fn->parameters.size();
            } else if (std::holds_alternative<variable_declaration>(value)) ++variables;
        }
        // A local predicate may append a specialization, invalidating both
        // the member list and references into the function being declared.
        // Resolve applied types before binding retains either reference.
        if (local_predicates && semantics.templates) {
            std::vector<source_span> applications;
            auto remember = [&](source_span span) {
                if (span.text(semantics.source).contains('<')) applications.push_back(span);
            };
            for (const auto node : members()) {
                if (node.index < next_member_start) continue;
                const auto& value = tree[node].value;
                if (const auto* fn = std::get_if<function_declaration>(&value); fn && fn->patterns.empty()) {
                    if (fn->return_type) remember(*fn->return_type);
                    for (const auto& param : fn->parameters) remember(param.type);
                } else if (const auto* var = std::get_if<variable_declaration>(&value); var && var->type) remember(*var->type);
            }
            for (auto span : applications) {
                bool ambiguous = false;
                const auto name = path_name(span.text(semantics.source));
                if (!function_type_spelling(name)) semantics.templates->record_type(semantics, name, nullptr, ambiguous);
            }
        }
        file.symbols.reserve(file.symbols.size() + signatures + parameters + variables);
        functions.reserve(functions.size() + signatures);
        constants.reserve(constants.size() + variables);
        if (variables && (defer_for_operators(declarations) || (semantics.templates && semantics.templates->pending_initializers()))) {
            deferred_members.reserve(deferred_members.size() + variables);
            pending_results.reserve(pending_results.size() + variables);
        }
        if (signatures || variables) {
            file.bindings.reserve(file.bindings.size() + signatures + variables);
            globals.reserve(signatures + variables);
        }
        annotation_cache annotations;

        for (const auto node : members()) {
            if (node.index < next_member_start) continue;
            const auto& value = tree[node].value;
            if (const auto* directive = std::get_if<namespace_directive>(&value)) {
                annotations.clear();
                auto path = path_name(directive->name.text(semantics.source));
                if (!directive->is_import) {
                    file.scope.name = std::move(path);
                } else if (!declarations.namespaces.contains(path)) {
                    if (!path.empty()) {
                        report(directive->name, msg::unknown_namespace);
                        file.binding_diagnostics.back().detail = binding_diagnostic::unknown_name::namespace_;
                    }
                } else if (!std::ranges::contains(file.scope.imports, path)) {
                    file.scope.imports.push_back(std::move(path));
                }
            } else if (const auto* decl = std::get_if<scalar_declaration>(&value)) {
                if (!decl->patterns.empty()) {
                    next_member_start = node.index + 1;
                    continue;
                }
                if (!decl->name.length) continue;
                const auto name = decl->name.text(semantics.source);
                const auto id = declarations.named_type(file.scope, name);
                if (!id || declarations.scalars[*id].file_index != index || declarations.scalars[*id].node_index != node.index ||
                    lookup_type(name) != type_symbol::error) {
                    report(decl->name, msg::duplicate_declaration);
                } else if (decl->kind == scalar_kind::alias && declarations.scalars[*id].base == type_symbol::error) {
                    const auto target = path_name(decl->base.text(semantics.source));
                    if (!decl->reflected_operands.empty()) {
                        // publish_records reports the final expression diagnostic.
                        next_member_start = node.index + 1;
                        continue;
                    }
                    if (function_type_spelling(target)) {
                        report(decl->base, msg::function_type_invalid);
                        next_member_start = node.index + 1;
                        continue;
                    }
                    bool ambiguous = false;
                    const auto found = file.scope.lookup(declarations.types, target, ambiguous);
                    if (auto issue = invalid_numeric_width(decl->base, file.syntax.language, target)) {
                        file.binding_diagnostics.push_back(std::move(*issue));
                    } else if (ambiguous) report(decl->base, msg::ambiguous_name);
                    else if (found == declarations.types.end()) report(decl->base, msg::unknown_type);
                    else report(decl->base, msg::unresolved_alias);
                }
            } else if (const auto* decl = std::get_if<native_type_declaration>(&value)) {
                if (!decl->patterns.empty()) {
                    next_member_start = node.index + 1;
                    continue;
                }
                if (decl->name.length) {
                    const auto name = decl->local_name(semantics.source);
                    const auto type = declarations.types.at(qualify(file.scope.name, name));
                    if (!is_native_type(type) || lookup_type(name) != type_symbol::error) {
                        report(decl->name, msg::duplicate_declaration);
                    } else {
                        const auto& record = declarations.native_definition(type);
                        if (record.file_index != index || record.node_index != node.index) {
                            if (!decl->forward_declaration() || !is_struct_type(type) || record.is_union || record.name != qualify(file.scope.name, name))
                                report(decl->name, msg::duplicate_declaration);
                        } else if (record.recursive) report(decl->name, msg::native_cycle);
                        else if (record.invalid_layout) report(decl->name, msg::native_layout);
                    }
                }
                if (!decl->variants.empty()) {
                    std::unordered_set<std::string_view> names;
                    for (const auto& variant : decl->variants) {
                        if (!names.insert(variant.name.text(semantics.source)).second) report(variant.name, msg::duplicate_declaration);
                    }
                } else if (decl->fields) {
                    std::unordered_set<std::string_view> names;
                    for (const auto& field : *decl->fields) {
                        if (!names.insert(field.name.length ? field.name.text(semantics.source) : "it").second) report(field.name, msg::duplicate_declaration);
                        if (decl->is_class || !field.type.length) continue;
                        const auto spelling = path_name(field.type.text(semantics.source));
                        if (spelling.contains('<')) continue; // Resolved in publish_records.
                        bool ambiguous = false;
                        const auto type = declarations.resolve(file.scope, spelling, ambiguous);
                        if (declarations.incomplete(type))
                            file.binding_diagnostics.push_back({ field.type, file.syntax.language(msg::incomplete_structure, spelling) });
                        else if (declarations.scalar(file.scope, spelling) || !native_field_type(type))
                            file.binding_diagnostics.push_back({ field.type, file.syntax.language(msg::native_fields) });
                    }
                }
            } else if (const auto* decl = std::get_if<enum_declaration>(&value)) {
                if (decl->name.length) {
                    const auto name = decl->name.text(semantics.source);
                    const auto type = declarations.types.at(qualify(file.scope.name, name));
                    if (!is_enum_type(type) || declarations.definition(type).file_index != index ||
                        declarations.definition(type).node_index != node.index || lookup_type(name) != type_symbol::error) {
                        report(decl->name, msg::duplicate_declaration);
                    }
                }
                std::unordered_set<std::string_view> members;
                for (const auto span : decl->members) {
                    if (!members.insert(span.text(semantics.source)).second) report(span, msg::duplicate_declaration);
                }
            } else {
                if ((std::holds_alternative<function_declaration>(value) || std::holds_alternative<variable_declaration>(value)) && file.symbol_for(node)) {
                    next_member_start = node.index + 1;
                    continue;
                }
                if (const auto* fn = std::get_if<function_declaration>(&value); fn && fn->extension && !fn->patterns.empty()) {
                    // Only parameters introduced by a block precede the method name.
                    // Concrete arguments must not turn a method into a specialization.
                    auto fixed = [&](const template_pattern& p) {
                        return p.spelling.offset < fn->name.offset && semantics.fixed_extension_argument(p.spelling);
                    };
                    if (std::ranges::any_of(fn->patterns, fixed)) {
                        file.syntax.tree.remember(node);
                        std::erase_if(std::get<function_declaration>(file.syntax.tree.nodes[node.index].value).patterns, fixed);
                    }
                }
                member_binder(index, tree.nodes, *this, nullptr, &annotations).bind(node, reuse_body);
                continue;
            }
            next_member_start = node.index + 1;
        }
        for (const auto& use : tree.annotations)
            member_binder(index, tree.nodes, *this).bind_annotation_arguments(use);
        file.syntax.tree.publish_defaults();
    }

    // Propagate requirements backwards, including across mutually recursive
    // methods and forwarding templates. A cycle without a write only needs read access.
    void infer_receivers(compilation_context& context) {
        using key = std::pair<std::size_t, std::size_t>;
        std::map<key, std::vector<symbol_id>> callers;
        std::vector<symbol_id> pending;
        auto function = [&](symbol_id id) -> function_symbol& {
            return std::get<function_symbol>(context.files[id.file_index].symbols[id.index].value);
        };
        std::vector<symbol_id> methods;
        for (auto& file : context.files) {
            for (std::size_t i = 0; i < file.symbols.size(); ++i) {
                if (auto* param = std::get_if<parameter_symbol>(&file.symbols[i].value); param && param->infers_access()) {
                    param->borrow = borrow_kind::view;
                    continue;
                }
                auto* fn = std::get_if<function_symbol>(&file.symbols[i].value);
                if (!fn || fn->parameters.empty()) continue;
                const auto& decl = std::get<function_declaration>(file.syntax.tree[fn->declaration].value);
                if (!decl.has_receiver() || !decl.patterns.empty()) continue;
                const symbol_id id{ file.scope.file_index, i };
                methods.push_back(id);
                fn->mutable_receiver = false;
                for (const auto& [type, witness] : fn->dispatch_targets)
                    callers[{ witness.file_index, witness.index }].push_back(id);
                if (decl.receiver_access == borrow_kind::mut) pending.push_back(id);
            }
            for (const auto& call : file.forwarded_calls) {
                if (call.source) callers[{ call.parameter.file_index, call.parameter.index }].push_back(*call.source);
            }
            for (const auto id : file.access_writes) {
                if (std::holds_alternative<parameter_symbol>(context[id].value)) pending.push_back(id);
                else if (context.function_syntax(id).receiver_access == borrow_kind::view) {
                    const auto& param = std::get<parameter_symbol>(context[function(id).parameters.front()].value);
                    if (is_class_type(param.type))
                        file.binding_diagnostics.push_back(binding_diagnostic::at(context[id].name_span, file.syntax.language, msg::mutable_receiver));
                } else pending.push_back(id);
            }
            for (const auto& call : file.receiver_calls) {
                if (call.enclosing_receiver && !call.read_only)
                    callers[{ call.callee.file_index, call.callee.index }].push_back(*call.enclosing_receiver);
            }
        }
        while (!pending.empty()) {
            const auto id = pending.back();
            pending.pop_back();
            if (auto* param = std::get_if<parameter_symbol>(&context.files[id.file_index].symbols[id.index].value)) {
                if (param->borrow == borrow_kind::mut) continue;
                param->borrow = borrow_kind::mut;
            } else {
                auto& fn = function(id);
                if (fn.mutable_receiver) continue;
                fn.mutable_receiver = true;
            }
            if (auto it = callers.find({ id.file_index, id.index }); it != callers.end())
                pending.insert(pending.end(), it->second.begin(), it->second.end());
        }
        for (const auto id : methods) {
            const auto& fn = function(id);
            if (!fn.dispatch_targets.empty() && fn.mutable_receiver && context.function_syntax(id).receiver_access == borrow_kind::view) {
                auto& file = context.files[id.file_index];
                file.binding_diagnostics.push_back(binding_diagnostic::at(context[id].name_span, file.syntax.language, msg::mutable_receiver));
            }
            const auto receiver = fn.parameters.front();
            auto& param = std::get<parameter_symbol>(context.files[receiver.file_index].symbols[receiver.index].value);
            if (is_struct_type(param.type))
                param.borrow = fn.mutable_receiver ? borrow_kind::mut : borrow_kind::view;
        }
        // Commit before lifetime, effect and lowering passes inspect the
        // bound calls. The receiver and index expressions occur only once.
        for (auto& file : context.files) {
            for (const auto& [node, choice] : file.access_overloads) {
                const bool write = choice.written || std::ranges::any_of(choice.depends_on, [&](symbol_id id) {
                    if (const auto* param = std::get_if<parameter_symbol>(&context[id].value))
                        return param->borrow == borrow_kind::mut;
                    return function(id).mutable_receiver;
                });
                file.bindings.insert_or_assign(node, write ? choice.write : choice.read);
            }
            for (const auto& call : file.forwarded_calls) {
                if (call.output && std::get<parameter_symbol>(context[call.parameter].value).borrow != borrow_kind::mut)
                    file.binding_diagnostics.push_back(binding_diagnostic::at(*call.output, file.syntax.language, msg::argument_writable));
            }
            for (const auto& call : file.receiver_calls) {
                if (call.read_only && function(call.callee).mutable_receiver)
                    file.binding_diagnostics.push_back(binding_diagnostic::at(call.site, file.syntax.language, msg::mutable_receiver));
            }
        }
    }

    void bind_heap_provider(compilation_context& context) {
        context.heap.reset();
        if (!context.declarations.namespaces.contains(library_roles::heap_module)) return;

        // These two entries are also called by native object code. A hidden
        // receiver, exception slot or by-reference argument would change its ABI.
        const auto allocate = context.find_function(method_key(library_roles::heap, library_roles::allocate));
        const auto deallocate = context.find_function(method_key(library_roles::heap, library_roles::deallocate));
        auto matches = [&](symbol_id id, type_symbol result, std::initializer_list<type_symbol> parameters) {
            const auto& decl = context.function_syntax(id);
            const auto& fn = std::get<function_symbol>(context[id].value);
            if (!decl.is_static || !decl.unsafe_call || !decl.declared_noexcept || !decl.body() ||
                decl.contracts.file_private || decl.contracts.noreturn || !decl.patterns.empty() ||
                decl.has_constant_parameters() || decl.evaluation != evaluation_policy::ordinary ||
                !fn.is_noexcept() || fn.variadic || fn.return_type != result || context[id].scalar) return false;
            return std::ranges::equal(fn.parameters, parameters, [&](symbol_id param, type_symbol expected) {
                const auto& info = std::get<parameter_symbol>(context[param].value);
                return !context[param].scalar && info.borrow == borrow_kind::none && info.type == expected;
            });
        };
        constexpr auto address = pointer_to(type_symbol::void_type);
        if (allocate && deallocate && matches(*allocate, address, { usize_type, usize_type }) &&
            matches(*deallocate, type_symbol::void_type, { address, usize_type, usize_type })) {
            context.heap = compilation_context::heap_provider{ *allocate, *deallocate };
            return;
        }
        for (auto& file : context.files) {
            if (file.scope.name != library_roles::heap_module) continue;
            const auto& tree = file.syntax.tree;
            for (auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto* directive = std::get_if<namespace_directive>(&tree[node].value);
                if (!directive || directive->is_import) continue;
                file.binding_diagnostics.push_back({ directive->name, file.syntax.language(msg::heap_provider) });
                return;
            }
        }
    }

    // Input order determines the first declaration, regardless of worker order.
    static void insert_constants(compilation_context& context, std::span<const symbol_id> constants, std::vector<symbol_id>* duplicates) {
        if (constants.empty()) return;
        const auto& space = context.files[constants.front().file_index].scope.name;
        // Generated declarations often arrive in name order within a file.
        auto hint = context.constants.end();
        for (const auto id : constants) {
            const auto count = context.constants.size();
            hint = std::next(context.constants.emplace_hint(hint, qualify(space, context[id].name), id));
            if (duplicates && context.constants.size() == count) duplicates->push_back(id);
        }
    }

    static void report_duplicates(compilation_context& context, std::span<const symbol_id> duplicates) {
        for (const auto id : duplicates) report_duplicate(context.files[id.file_index], context[id]);
    }

    void publish_constants(compilation_context& context, std::span<const symbol_id> constants, bool diagnose_duplicates) {
        std::vector<symbol_id> duplicates;
        insert_constants(context, constants, diagnose_duplicates ? &duplicates : nullptr);
        report_duplicates(context, duplicates);
    }

    void publish_symbols(compilation_context& context, std::span<file_binding*> files, std::size_t worker_count) {
        std::size_t functions = 0, constants = 0;
        for (const auto* binding : files) {
            if (!binding) continue;
            functions += binding->functions.size();
            constants += binding->constants.size();
        }

        // Each table has a single writer visiting declarations in input order.
        // Only the function pass changes linkage. Defer constant diagnostics
        // until it finishes to keep the same order within each file.
        std::vector<symbol_id> duplicates;
        const auto weight = [&](std::size_t table) { return table == 0 ? functions : constants; };
        for_each_file_group(2, worker_count, std::min(functions, constants) / 256, weight, [&](std::size_t table) {
            for (const auto* binding : files) {
                if (!binding) continue;
                if (table == 0) publish_functions(context, binding->functions, binding->semantics.source);
                else insert_constants(context, binding->constants, &duplicates);
            }
        });
        report_duplicates(context, duplicates);
    }

    void bind_native_imports(compilation_context& context, const std::set<std::size_t>& index_only) {
        context.native_libraries.clear();
        context.has_dynamic_imports = false;
        std::unordered_map<std::string_view, symbol_id> imports;
        std::map<std::string_view, symbol_id> fallbacks;
        auto request_library = [&](const std::string& name) {
            if (!std::ranges::contains(context.native_libraries, name)) context.native_libraries.push_back(name);
        };
        std::vector<bool> linked(context.files.size(), true);
        for (const auto& file : context.files) {
            if (index_only.contains(file.scope.file_index)) {
                linked[file.scope.file_index] = false;
                continue;
            }
            const auto& tree = file.syntax.tree;
            const auto& unit = std::get<compilation_unit>(tree[tree.root].value);
            for (const auto& library : unit.link_libraries) request_library(library);
            for (auto node : unit.members) {
                const auto* fn = std::get_if<function_declaration>(&tree[node].value);
                if (!fn || !fn->external() || !fn->external()->imported) continue;
                const auto id = file.symbol_for(node);
                if (!id) continue;
                if (fn->external()->dynamic()) {
                    context.has_dynamic_imports = true;
                    if (const auto call = fn->external()->forwarded_call) {
                        const auto target = file.symbol_for(*call);
                        if (target && target != id && std::holds_alternative<function_symbol>(context[*target].value))
                            fallbacks.emplace(context[*id].name, *target);
                    }
                    const auto result = std::get<function_symbol>(context[*id].value).return_type;
                    if (fn->external()->optional() && result != type_symbol::error && result != type_symbol::void_type &&
                        optional_of(result) == type_symbol::error) {
                        context.files[id->file_index].binding_diagnostics.push_back({ fn->name, file.syntax.language(msg::dynamic_import_result) });
                    }
                    continue;
                }
                request_library(fn->external()->imported->library);
                imports.try_emplace(context.external_name(*id), *id);
            }
        }
        // Each named fallback has one successor. Consume each chain once,
        // including chains that cross translation units.
        while (!fallbacks.empty()) {
            std::set<std::string_view> path;
            auto edge = fallbacks.begin();
            while (edge != fallbacks.end()) {
                path.insert(edge->first);
                const auto next = edge->second;
                fallbacks.erase(edge);
                const auto& fn = context[next];
                if (path.contains(fn.name)) {
                    auto& file = context.files[next.file_index];
                    file.binding_diagnostics.push_back({ fn.name_span, file.syntax.language(msg::dynamic_import_cycle, fn.name) });
                    break;
                }
                edge = fallbacks.find(fn.name);
            }
        }
        if (imports.empty() && !context.has_dynamic_imports) return;

        // All aliases of a native symbol share one declaration in the object,
        // even when they are introduced in different Jvav namespaces.
        auto compatible = [&](symbol_id imported, symbol_id other) {
            const auto* first = context.function_syntax(imported).external();
            const auto* second = context.function_syntax(other).external();
            if (!second || first->abi != second->abi || first->c_variadic != second->c_variadic ||
                context.function_syntax(imported).result_reference != context.function_syntax(other).result_reference) return false;
            if (second->imported && first->imported->library != second->imported->library) return false;
            const auto& a = std::get<function_symbol>(context[imported].value);
            const auto& b = std::get<function_symbol>(context[other].value);
            return a.return_type == b.return_type && std::ranges::equal(a.parameters, b.parameters, [&](symbol_id x, symbol_id y) {
                const auto& left = std::get<parameter_symbol>(context[x].value);
                const auto& right = std::get<parameter_symbol>(context[y].value);
                return left.type == right.type && left.borrow == right.borrow && left.reference == right.reference;
            });
        };
        std::map<std::pair<std::string_view, std::string_view>, symbol_id> lookups;
        for (const auto& [name, id] : context.functions) {
            if (!linked[id.file_index]) continue;
            const auto& fn = context.function_syntax(id);
            if (context.runtime_instances(id).empty()) continue;
            const auto link_name = fn.external() ? context.external_name(id) : std::string_view(name);
            if (fn.external() && fn.external()->dynamic()) {
                const auto [it, added] = lookups.try_emplace(std::pair{ std::string_view(fn.external()->imported->library), link_name }, id);
                if (added || compatible(it->second, id)) continue;
            } else {
                const auto it = imports.find(link_name);
                if (it == imports.end() || it->second == id || compatible(it->second, id)) continue;
            }
            auto& file = context.files[id.file_index];
            file.binding_diagnostics.push_back({ context[id].name_span, file.syntax.language(msg::conflicting_import, link_name) });
        }
    }

    symbol_id file_binding::declare_instance(symbol_id origin, std::string name, const substitutions& bindings) {
        const auto node = std::get<function_symbol>(semantics.context[origin].value).declaration;
        return member_binder(origin.file_index, semantics.file.syntax.tree.nodes, *this, &bindings).declare_instance(node, std::move(name));
    }

    void file_binding::bind_default_bodies(symbol_id id, const substitutions* bindings) {
        auto& file = semantics.file;
        const auto params = std::get<function_symbol>(file.symbols[id.index].value).parameters;
        for (std::size_t i = 0; i < params.size(); ++i) {
            const auto helper = std::get<parameter_symbol>(file.symbols[params[i].index].value).default_function;
            if (!helper) continue;
            const auto& fn = semantics.context.function_syntax(id);
            const auto param = fn.parameters[i];
            const auto inputs = *std::get<function_symbol>(file.symbols[helper->index].value).default_inputs;
            function_declaration body{ param.name, {}, param.type, node_id{} };
            if (fn.owner.length && !fn.extension) {
                body.owner = fn.owner;
                body.is_static = true;
            }
            if (fn.has_receiver() && !inputs.empty() && inputs.front() == 0) {
                body.is_static = false;
                body.owner = fn.owner;
                body.receiver_access = fn.receiver_access;
                body.extension = fn.extension;
            }
            std::vector<symbol_id> arguments;
            for (const auto input : inputs) {
                auto p = fn.parameters[input];
                p.default_value.reset();
                p.default_from.reset();
                p.default_nodes = 0;
                body.parameters.push_back(p);
                auto capture = file.symbols[params[input].index];
                auto& value = std::get<parameter_symbol>(capture.value);
                // Earlier arguments already belong to the pending call. The
                // default expression reads their final slots and must not
                // transfer or destroy those arguments a second time.
                if (!fn.external() && !value.by_address() && semantics.context.declarations.indirect_result(value.type))
                    value.implicit_borrow = true;
                value.function = *helper;
                value.default_function.reset();
                arguments.push_back({ id.file_index, file.symbols.size() });
                file.symbols.push_back(std::move(capture));
            }
            std::get<function_symbol>(file.symbols[helper->index].value).parameters = std::move(arguments);
            const auto member = copy_default_body(file, param, std::move(body));
            // Pack expansion associates each occurrence with a specific
            // element. Preserve those associations in the generated copy.
            std::optional<substitutions> remapped;
            if (bindings && !bindings->elements.empty()) {
                const auto start = param.default_value->index + 1 - param.default_nodes;
                for (auto it = bindings->elements.lower_bound(start);
                     it != bindings->elements.end() && it->first <= param.default_value->index; ++it) {
                    if (!remapped) remapped = *bindings;
                    remapped->elements.emplace(member.first + it->first - start, it->second);
                }
            }
            member_binder(id.file_index, file.syntax.tree.nodes, *this, remapped ? &*remapped : bindings).bind_instance(*helper, member);
            file.syntax.tree.publish_defaults();
        }
    }

    void file_binding::expand_body(member_range member) {
        member_binder(semantics.file.scope.file_index, semantics.file.syntax.tree.nodes, *this).expand_body(member);
    }

    void file_binding::bind_instance(symbol_id instance, member_range member, const substitutions& bindings) {
        member_binder(instance.file_index, semantics.file.syntax.tree.nodes, *this, &bindings).bind_instance(instance, member);
        semantics.file.syntax.tree.publish_defaults();
        bind_default_bodies(instance, &bindings);
    }

    void file_binding::resolve_calls() {
        const auto& context = semantics.context;
        auto& file = semantics.file;
        for (const auto& [name, calls] : pending_calls) {
            bool ambiguous = false;
            const auto target = context.lookup_call(file.scope, name, ambiguous);
            const auto instructions = target == context.functions.end() && !ambiguous
                ? file.scope.lookup(context.instructions, name, ambiguous)
                : context.instructions.end();
            // Calls and value references share a name group. Look up a constant
            // only at the first value use, retaining misses as well as hits.
            std::optional<decltype(context.constants.end())> constant;
            for (const auto node : calls) {
                const auto& syntax = file.syntax.tree[node];
                const auto* ref = std::get_if<name_expression>(&syntax.value);
                const auto* invocation = std::get_if<call_expression>(&syntax.value);
                const bool global = (ref && ref->global) || (invocation && invocation->global);
                // Static members have a separate lookup key. Only a free function
                // reached through an imported namespace suffix is out of scope.
                if (global && name.contains('.') && target != context.functions.end() && target->first != name &&
                    !context.function_syntax(target->second).contracts.file_private && !context.function_syntax(target->second).is_static) {
                    file.binding_diagnostics.push_back({ invocation ? invocation->name : syntax.span,
                        file.syntax.language(invocation ? msg::undeclared_function : msg::undeclared_name, name) });
                    continue;
                }
                auto defer_receiver = [&] {
                    const auto found = lambda_lookups.find(node.index);
                    if (found == lambda_lookups.end() || ambiguous) return false;
                    file.closures.at(found->second.index).receiver_uses.push_back(node);
                    return true;
                };
                if (!std::holds_alternative<call_expression>(syntax.value)) {
                    if (!constant) constant = file.scope.lookup(context.constants, name, ambiguous);
                    if (*constant != context.constants.end() && !ambiguous) {
                        file.constant_references.emplace(node.index, (*constant)->second);
                        continue;
                    }
                    // An imported constant can itself be the receiver of a
                    // member read. Prefer a complete qualified constant first.
                    if (const auto* path = std::get_if<qualified_name_expression>(&syntax.value); path && !ambiguous && target == context.functions.end()) {
                        const auto receiver = file.scope.lookup(context.constants, path->qualifier.text(semantics.source), ambiguous);
                        if (receiver != context.constants.end() && !ambiguous) {
                            file.constant_references.emplace(node.index, receiver->second);
                            continue;
                        }
                    }
                    // A qualified value may still be an enumerator. Leave
                    // unresolved paths for the ordinary member diagnostics.
                    if (target != context.functions.end()) {
                        const auto& fn = context.function_syntax(target->second);
                        file.function_addresses.emplace(node.index, target->second);
                        if (!global && !fn.is_static && (target->first == name || fn.contracts.file_private))
                            file.warn_qualified_name(syntax.span, name);
                    } else if (std::holds_alternative<name_expression>(syntax.value) && !defer_receiver()) {
                        file.binding_diagnostics.push_back({ syntax.span, file.syntax.language(ambiguous ? msg::ambiguous_name : msg::undeclared_name, name) });
                        if (!ambiguous) file.binding_diagnostics.back().detail = binding_diagnostic::unknown_name::value;
                        else file.binding_diagnostics.back().detail = binding_diagnostic::ambiguous_name::value;
                    }
                    continue;
                }
                const auto& call = std::get<call_expression>(file.syntax.tree[node].value);
                if (const auto it = qualified_receivers.find(node.index); it != qualified_receivers.end() && target == context.functions.end() && !ambiguous) {
                    const auto& candidate = it->second;
                    bool conflict = false;
                    const auto receiver = file.scope.lookup(context.constants, candidate.prefix.text(semantics.source), conflict);
                    if (receiver != context.constants.end() && !conflict) {
                        file.constant_references.emplace(candidate.root.index, receiver->second);
                        auto& method = std::get<call_expression>(file.syntax.tree.nodes[node.index].value);
                        method.arguments.insert(method.arguments.begin(), candidate.receiver);
                        method.name = candidate.member;
                        method.instruction = candidate.instruction;
                        method.method = true;
                        continue;
                    }
                }
                if (target != context.functions.end()) {
                    const auto& fn = context.function_syntax(target->second);
                    if (fn.has_receiver()) {
                        file.binding_diagnostics.push_back(binding_diagnostic::at(call.name, file.syntax.language, msg::instance_required, short_name(name)));
                        continue;
                    }
                    if (!global && !fn.is_static && (target->first == name || fn.contracts.file_private))
                        file.warn_qualified_name(call.name, name);
                    bind_call(file, node, call, target->second, context[target->second]);
                    // Keep the free function as a fallback until the lambda's receiver is known.
                    if (call.implicit_receiver) defer_receiver();
                } else if (context.declarations.variant_owner(file.scope, name) != type_symbol::error ||
                           (semantics.templates && name.contains('.') && semantics.templates->variant_fields(file.scope, name))) {
                    use_free_call(file, node);
                } else if (const auto type = context.declarations.resolve(file.scope, name, ambiguous);
                           (semantics.templates && semantics.templates->has_record(file.scope, name)) ||
                           context.declarations.scalar(file.scope, name) || is_distinct_type(type) || is_native_type(type)) {
                    // The built-in object conversion takes a value. A trailing
                    // receiver block can instead name a member of the builder.
                    if (type == object_type && call.trailing_lambda && call.implicit_receiver && defer_receiver()) continue;
                    use_free_call(file, node);
                    bool conflict = false;
                    if (semantics.templates && name.contains('.'))
                        semantics.templates->has_record(file.scope, short_name(name), &conflict);
                    if (!global && !conflict) file.warn_qualified_name(call.name, name);
                } else if (instructions != context.instructions.end()) {
                    if (!global) file.warn_qualified_name(call.name, name);
                    use_free_call(file, node);
                    semantics.instruction_candidates.emplace(node.index, instructions->second);
                } else if ((!call.implicit_receiver || !call.method || ambiguous) && !defer_receiver()) {
                    if (!ambiguous && !global && !call.method && !call.static_owner.length && !name.contains('.') && !call.arguments.empty()) {
                        semantics.pending_adl.insert(node.index);
                        continue;
                    }
                    file.binding_diagnostics.push_back({ call.name, file.syntax.language(ambiguous ? msg::ambiguous_name : msg::undeclared_function, name) });
                    if (!ambiguous) file.binding_diagnostics.back().detail = binding_diagnostic::unknown_name::function;
                    else file.binding_diagnostics.back().detail = binding_diagnostic::ambiguous_name::function;
                }
            }
        }
        pending_calls.clear();
        qualified_receivers.clear();
        lambda_lookups.clear();
    }

    static void bind_native_attribute(file_semantics& target, const annotation_use& use, std::string_view name) {
        auto& file = target.file;
        const auto& tree = file.syntax.tree;
        const auto& call = std::get<call_expression>(tree[use.invocation].value);
        auto diagnose = [&](message_id<0> message) {
            file.binding_diagnostics.push_back(binding_diagnostic::at(call.name, file.syntax.language, message));
        };
        const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
        const bool valid = std::ranges::any_of(members, [&](node_id node) {
            const auto& decl = tree[node].value;
            if (const auto* fn = std::get_if<function_declaration>(&decl))
                return fn->name.offset == use.subject.offset && !fn->owner.length && !fn->external() &&
                    !fn->is_instruction && fn->patterns.empty() && !fn->has_constant_parameters() &&
                    fn->evaluation != evaluation_policy::immediate && !fn->resumable();
            const auto* var = std::get_if<variable_declaration>(&decl);
            return var && var->name.offset == use.subject.offset && !var->requires_constant && !var->explicit_alias;
        });
        if (!valid) return diagnose(msg::native_attr_subject);

        std::string_view value;
        if (call.arguments.size() == 1 && call.labels.empty() && name != "keep") {
            const auto& arg = tree[call.arguments.front()].value;
            if (const auto* literal = std::get_if<literal_expression>(&arg); literal && !literal->c_string && literal->string_width == 8) {
                if (const auto* text = std::get_if<source_span>(&literal->value)) value = text->text(target.source);
                if (const auto* text = std::get_if<std::string>(&literal->value)) value = *text;
            }
        } else if (call.arguments.empty() && name == "export") value = use.subject.text(target.source);
        if (name == "keep" ? !call.arguments.empty() :
            value.empty() || std::ranges::any_of(value, [](unsigned char c) { return c < 32 || c == 127; }))
            return diagnose(msg::native_attr_argument);

        auto& attrs = file.native_symbols[use.subject.offset];
        attrs.site = call.name;
        if (name == "keep") {
            if (attrs.keep) return diagnose(msg::native_attr_duplicate);
            attrs.keep = true;
        } else {
            auto& slot = name == "export" ? attrs.export_name : attrs.section;
            if (!slot.empty()) return diagnose(msg::native_attr_duplicate);
            slot = value;
        }
    }

    static void check_exports(std::span<file_binding*> files) {
        std::map<std::string, symbol_id, std::less<>> names;
        for (auto* binding : files) {
            if (!binding || binding->semantics.file.native_symbols.empty()) continue;
            const auto& context = binding->semantics.context;
            for (const auto& [_, id] : context.functions) {
                const auto& fn = context.function_syntax(id);
                if (fn.external() && fn.external()->dynamic()) continue;
                for (auto index : context.runtime_instances(id))
                    names.emplace(fn.external() ? std::string(context.external_name(id)) : context.runtime_name(id, index), id);
            }
            break;
        }
        for (auto* binding : files) {
            if (!binding || binding->semantics.file.native_symbols.empty()) continue;
            auto& file = binding->semantics.file;
            const auto& tree = file.syntax.tree;
            for (auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto& declaration = tree[node].value;
                if (!std::holds_alternative<function_declaration>(declaration) && !std::holds_alternative<variable_declaration>(declaration)) continue;
                const auto id = file.binding_for(node);
                if (!id) continue;
                const auto attr = file.native_symbols.find(binding->semantics.context[*id].name_span.offset);
                if (attr == file.native_symbols.end() || attr->second.export_name.empty()) continue;
                const auto& name = attr->second.export_name;
                const auto [it, added] = names.emplace(name, *id);
                if ((!added && it->second != *id) || name.starts_with("llvm.") || name.starts_with(".jvav."))
                    file.binding_diagnostics.push_back(binding_diagnostic::at(attr->second.site, file.syntax.language, msg::native_attr_conflict, name));
            }
        }
    }

    // Resolve metadata in its declaring file. The normal constructor binder
    // orders named arguments, converts values and supplies defaults. Only
    // constants are retained, with no statement in the executable unit.
    static void bind_annotations(file_semantics& target) {
        auto& file = target.file;
        const auto& tree = file.syntax.tree;
        const auto& context = target.context;
        auto diagnose = [&](source_span span, message_id<0> id) {
            file.binding_diagnostics.push_back(binding_diagnostic::at(span, file.syntax.language, id));
        };
        for (const auto& use : tree.annotations) {
            const auto site = std::get<call_expression>(tree[use.invocation].value).name;
            bool ambiguous = false;
            const auto type = context.declarations.resolve(file.scope, path_name(site.text(target.source)), ambiguous);
            const auto name = site.text(target.source);
            if (!ambiguous && type == type_symbol::error && (name == "section" || name == "keep" || name == "export")) {
                bind_native_attribute(target, use, name);
                continue;
            }
            const auto* declaration = annotation_definition(context, type);
            if (ambiguous || !declaration) {
                diagnose(site, msg::annotation_type);
                continue;
            }
            auto& group = file.annotations[use.subject.offset];
            if (!declaration->repeatable && std::ranges::contains(group, type, &bound_annotation::type)) {
                diagnose(site, msg::annotation_duplicate);
                continue;
            }
            if (!declaration->fields) continue;
            const auto field_count = declaration->fields->size();
            file.syntax.tree.remember(use.invocation);
            file.record_constructors.emplace(use.invocation.index, type);
            target.bind(tree.nodes, {use.first.index, use.invocation});
            const auto* result = file.expression_for(use.invocation);
            if (!result || result->type != type) continue;
            const auto& call = std::get<call_expression>(tree[use.invocation].value);
            if (call.copy_construction || call.arguments.size() != field_count) {
                diagnose(site, msg::annotation_schema);
                continue;
            }
            auto arguments = std::make_shared<array_value>();
            const auto inputs = call.arguments;
            for (const auto id : inputs) {
                const auto* value = file.expression_for(id);
                if (!value || value->type == type_symbol::error) break;
                auto argument = *value;
                if (std::holds_alternative<std::monostate>(argument.constant))
                    argument.constant = target.templates ? target.templates->evaluate_constant(file, id) : template_constant(context, file, id);
                auto constant = argument.converted_constant();
                if (std::holds_alternative<std::monostate>(constant)) {
                    diagnose(tree[id].span, msg::annotation_constant);
                    break;
                }
                arguments->elements.push_back(std::move(constant));
            }
            if (arguments->elements.size() == inputs.size()) group.push_back({ type, std::move(arguments) });
        }
    }

    void finish_bindings(std::span<file_binding*> files, template_registry& templates, std::size_t worker_count) {
        // The published overloads and type declarations stay fixed until
        // initializer resolution. Each job rewrites only its own call sites.
        auto weight = [&](std::size_t i) { return files[i] ? files[i]->pending_calls.size() : 0; };
        std::size_t groups = 0;
        for (auto* binding : files)
            if (binding) groups += binding->pending_calls.size();
        for_each_file_group(files.size(), worker_count, groups / 64, weight, [&](std::size_t i) {
            if (files[i]) files[i]->resolve_calls();
        });
        templates.resolve_initializers();
        for (auto* binding : files)
            if (binding) bind_annotations(binding->semantics);
        check_exports(files);

        // Bind initializers before their users, regardless of input order.
        // Advance through each file in source order. A back edge leaves the
        // initializer unavailable and the reference diagnoses the cycle.
        std::vector<std::size_t> next(files.size());
        auto bind_through = [&](this auto&& visit, std::size_t index, std::size_t last) -> void {
            auto* binding = files[index];
            if (!binding) return;
            const auto& file = binding->semantics.file;
            const auto& members = binding->deferred_members;
            auto& cursor = next[index];
            while (cursor < members.size() && members[cursor].root.index <= last) {
                const auto member = members[cursor++];
                // A caller may already have needed this body's result, or
                // the value and type of an initializer on which it depends.
                if (file.flow_for(member.root)) continue;
                if (const auto* var = std::get_if<variable_declaration>(&file.syntax.tree[member.root].value);
                    var && file.expression_for(var->initializer)) continue;
                if (!file.constant_references.empty()) {
                    for (auto i = member.first; i < member.root.index; ++i) {
                        const auto it = file.constant_references.find(i);
                        if (it == file.constant_references.end()) continue;
                        const auto id = it->second;
                        const auto& variable = std::get<variable_symbol>(binding->semantics.context[id].value);
                        visit(id.file_index, variable.declaration.index);
                    }
                }
                binding->analyze_member(file.syntax.tree.nodes, member);
            }
        };
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (!files[i]) continue;
            bind_through(i, std::size_t(-1));
            files[i]->deferred_members.clear();
            files[i]->finish();
        }
    }

    void file_binding::finish() {
        semantics.file.syntax.tree.publish_defaults();
        for (const auto function : functions_with_defaults) bind_default_bodies(function, nullptr);
        lower_top_level(semantics.file);
        const auto main = semantics.context.find_function("main");
        // A completion probe can see the entry point without binding its
        // body. Only a bound body has a fallthrough edge to rewrite.
        if (main && main->file_index == semantics.file.scope.file_index && !bind_signature_only(*this, semantics.context.function_syntax(*main)))
            lower_main_return(semantics.context, *main);

        // Only the original embedded sources may register compiler hooks.
        auto& file = semantics.file;
        for (const auto& [offset, contract] : file.operations) {
            if (contract.kind != "entry_hook") continue;
            for (const auto member : std::get<compilation_unit>(file.syntax.tree[file.syntax.tree.root].value).members) {
                const auto* fn = std::get_if<function_declaration>(&file.syntax.tree[member].value);
                if (!fn || fn->name.offset != offset || !fn->contracts.file_private) continue;
                if (contract.argument == "arguments") file.main_arguments = file.symbol_for(member);
                if (contract.argument == "cleanup") file.main_cleanup = file.symbol_for(member);
            }
        }
    }
} // namespace mamba::detail

namespace mamba {
    auto compilation_context::lookup_call(const namespace_scope& scope, std::string_view path, bool& ambiguous) const
        -> decltype(functions)::const_iterator {
        const auto found = scope.lookup_function(functions, path, ambiguous);
        const auto dot = path.rfind('.');
        if (dot == path.npos) return found;
        if (found != functions.end() && (found->first == path || function_syntax(found->second).contracts.file_private))
            return found;

        // A type member takes priority over a shorthand namespace qualifier.
        // Keep the namespace candidate if the type has no such static member.
        const auto owner = path.substr(0, dot);
        bool ambiguous_type = false;
        const auto type = declarations.resolve(scope, owner, ambiguous_type);
        const auto member = path.substr(dot + 1);
        const auto method = is_struct_type(type) || is_class_type(type)
            ? detail::lookup_type_member(*this, type, member)
            : scope.lookup(functions, method_key(owner, member), ambiguous_type);
        if (!ambiguous_type && method != functions.end() && function_syntax(method->second).is_static) {
            ambiguous = false;
            return method;
        }
        if (found != functions.end()) return found;
        ambiguous |= ambiguous_type;
        // Let the caller diagnose an instance method selected through a type.
        return ambiguous ? functions.end() : method;
    }

    // Include visible free and member declarations together. An
    // operand may be available through a qualified type name even
    // when its namespace was not imported into the current scope.
    std::vector<symbol_id> compilation_context::lookup_operators(const namespace_scope& scope, token_kind op, std::size_t arity, std::span<const type_symbol> operands, std::set<std::string>* associated_lookups) const {
        std::vector<symbol_id> result;
        if (!declarations.overloaded_operators.contains(op) || detail::operator_name(op, arity).empty()) return result;
        const auto key = detail::operator_key(op, arity);
        auto add = [&](const std::string& name, bool members_only) {
            const auto it = functions.find(name);
            if (it == functions.end()) return;
            auto append = [&](symbol_id id) {
                const auto& fn = function_syntax(id);
                if (fn.overloaded_operator != op || (members_only && !fn.owner.length) ||
                    files[id.file_index].function_arguments.contains(id.index) || std::ranges::contains(result, id)) return;
                result.push_back(id);
            };
            const auto group = function_overloads(it->second);
            if (group.empty()) append(it->second);
            else for (auto id : group) append(id);
        };
        add(private_name(qualify(scope.name, key), scope.file_index), false);
        add(qualify(scope.name, key), false);
        for (const auto& ns : scope.imports) add(qualify(ns, key), false);
        std::vector<type_symbol> associated;
        for (auto type : operands) collect_associated_types(type, associated);
        for (auto type : associated) {
            const auto name = qualify(declaring_scope(type)->name, key);
            if (associated_lookups) associated_lookups->insert(name);
            add(name, false);
            if (!is_native_type(type)) continue;
            const auto& record = declarations.native_definition(type);
            const auto owner = short_name(std::string_view(record.name).substr(0, record.name.find('<')));
            add(name + "$member$" + std::string(owner), true);
        }
        return result;
    }

    const namespace_scope* compilation_context::declaring_scope(type_symbol type) const {
        std::size_t index;
        if (is_native_type(type)) {
            const auto& record = declarations.native_definition(type);
            if (record.object || record.closure_environment) return nullptr;
            index = record.file_index;
        } else if (is_enum_type(type)) index = declarations.definition(type).file_index;
        else if (is_distinct_type(type)) index = declarations.distinct_definition(type).file_index;
        else return nullptr;
        return index < files.size() ? &files[index].scope : nullptr;
    }

    void compilation_context::collect_associated_types(type_symbol type, std::vector<type_symbol>& types) const {
        if (type == type_symbol::error) return;
        if (is_pointer(type)) return collect_associated_types(pointee(type), types);
        if (is_fixed_array(type)) return collect_associated_types(fixed_element(type), types);
        if (has_array_storage(type)) return collect_associated_types(element_type(type), types);
        if (!declaring_scope(type) || std::ranges::contains(types, type)) return;
        types.push_back(type);
        if (!is_native_type(type) && !is_distinct_type(type)) return;
        if (is_native_type(type)) collect_associated_types(declarations.native_definition(type).base, types);
        const auto& arguments = is_native_type(type) ? declarations.native_definition(type).type_arguments :
            declarations.distinct_definition(type).type_arguments;
        for (const auto& arg : arguments)
            if (std::holds_alternative<std::monostate>(arg.value)) collect_associated_types(arg.type, types);
    }

    std::optional<symbol_id> compilation_context::lookup_extension(const namespace_scope& scope, type_symbol type,
            std::optional<std::size_t> scalar, std::string_view member, bool& ambiguous) const {
        if (type == type_symbol::error || type == type_symbol::void_type || type == type_symbol::null_pointer) return {};
        auto find = [&](const std::string& key) -> std::optional<symbol_id> {
            if (const auto it = interface_extensions.find(key); it != interface_extensions.end()) return it->second;
            const auto found = scope.lookup_function(functions, key, ambiguous);
            if (found != functions.end()) return found->second;
            if (!ambiguous) {
                if (const auto* owner = declaring_scope(type); owner && owner->name != scope.name) {
                    const auto associated = functions.find(qualify(owner->name, key));
                    if (associated != functions.end() && !function_syntax(associated->second).contracts.file_private)
                        return associated->second;
                }
            }
            return {};
        };
        if (auto id = find(extension_key(member, type, scalar)); id || ambiguous) return id;
        if (is_native_type(type) || is_distinct_type(type)) {
            const auto& name = is_distinct_type(type) ? declarations.distinct_definition(type).name : declarations.native_definition(type).name;
            if (const auto end = name.find('<'); end != name.npos) {
                if (auto id = find(extension_key(member, name.substr(0, end))); id || ambiguous) return id;
            }
        }
        return find(extension_key(member));
    }

    void compilation_unit_result::warn_qualified_name(source_span span, std::string_view name) {
        const auto dot = name.rfind('.');
        if (dot == name.npos || (dot > 3 && name.starts_with("cpp."))) return;
        const auto space = name.substr(0, dot);
        auto message = syntax.language(msg::qualified_name, name, name.substr(dot + 1), space);
        binding_diagnostics.push_back({ span, std::move(message), diagnostic_severity::warning });
        binding_diagnostics.back().detail = binding_diagnostic::qualified_name{};
    }

    bool compilation_context::is_fence_call(symbol_id id) const {
        // A cycle of forwarders has no instruction at its end.
        for (std::size_t depth = 0; depth < functions.size(); ++depth) {
            const auto& signature = std::get<function_symbol>((*this)[id].value);
            if (function_syntax(id).external() || function_syntax(id).inlining == inline_policy::none) return false;
            const auto* body = function_syntax(id).body();
            if (!body || signature.parameters.size() != 1 || signature.return_type != type_symbol::void_type) return false;

            const auto& file = files[id.file_index];
            const auto& tree = file.syntax.tree;
            const auto& statements = std::get<block_statement>(tree[*body].value).statements;
            if (statements.size() != 1) return false;
            const auto* statement = std::get_if<expression_statement>(&tree[statements.front()].value);
            if (!statement) return false;
            const auto* call = std::get_if<call_expression>(&tree[statement->expression].value);
            if (!call || call->arguments.size() != 1) return false;
            if (file.symbol_for(call->arguments.front()) != signature.parameters.front()) return false;
            if (call->instruction == instruction_kind::fence) return true;
            id = file.symbol_for(statement->expression).value();
        }
        return false;
    }

    compilation_context analyze_sources(std::span<const std::string_view> sources, lexer_options options) {
        return analyze_sources(sources, options, {});
    }

    static std::vector<parse_result> probe_declarations(std::span<const extension_probe::source> inputs, const detail::member_consumer& bind_member) {
        std::vector<std::string_view> texts;
        std::vector<std::size_t> fresh;
        std::size_t nodes = 0;
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            if (const auto* syntax = inputs[i].declarations) nodes += syntax->tree.root.index + 1;
            else {
                texts.push_back(inputs[i].text);
                fresh.push_back(i);
            }
        }
        auto publish = [&](std::size_t slot, node_id member, std::span<const syntax_node> tree) {
            bind_member(fresh[slot], member, tree);
        };
        auto bodies = [](std::size_t) { return detail::member_bodies{true}; };
        auto parsed = detail::parse_members(texts, {}, publish, {}, {}, bodies);
        if (fresh.size() == inputs.size()) return parsed;

        // Only syntax is reusable. Restore the parser's tree in a private
        // copy before any binding, just as for an unchanged incremental file.
        std::vector<parse_result> result(inputs.size());
        for (std::size_t i = 0; i < fresh.size(); ++i) result[fresh[i]] = std::move(parsed[i]);
        auto weight = [&](std::size_t i) { return inputs[i].declarations ? inputs[i].declarations->tree.root.index + 1 : 0; };
        detail::for_each_file_group(inputs.size(), 0, nodes / 2048, weight, [&](std::size_t i) {
            if (!inputs[i].declarations) return;
            result[i] = *inputs[i].declarations;
            auto& tree = result[i].tree;
            tree.restore();
            tree.pending_defaults.clear();
            tree.nodes.resize(tree.root.index + 1);
            auto& members = std::get<compilation_unit>(tree.nodes[tree.root.index].value).members;
            while (!members.empty() && members.back().index > tree.root.index) members.pop_back();
        });
        return result;
    }

    static void bind_sources(compilation_context& context, std::vector<detail::file_effects>& effects, std::vector<detail::file_binding>& bindings, detail::template_registry& templates, std::span<const std::string_view> sources, lexer_options options, const language_pack& language, bool signatures_only, std::span<const extension_probe::source> probe = {}) {
        context.files.resize(sources.size());
        effects.resize(sources.size());
        bindings.reserve(sources.size());
        for (std::size_t index = 0; index < sources.size(); ++index) {
            // Binding can report an error before the parser publishes the completed file.
            context.files[index].syntax.language = language;
            context.files[index].scope.file_index = index;
            bindings.emplace_back(detail::file_semantics{ context, context.files[index], sources[index] }, effects[index]);
            bindings.back().signatures_only = signatures_only;
        }

        auto* progress = options.progress;
        std::vector<std::size_t> deferred(progress ? sources.size() : 0);
        auto bind_member = [&](std::size_t index, node_id member, std::span<const syntax_node> nodes) {
            auto& binding = bindings[index];
            const bool streaming = progress && !binding.waiting_for_types;
            if (streaming) progress->transition(pipeline_stage::parsing, pipeline_stage::binding);
            binding.bind_parsed_member(index, member, nodes);
            if (streaming) progress->transition(pipeline_stage::binding, pipeline_stage::parsing, !binding.waiting_for_types);
            if (progress && binding.waiting_for_types) ++deferred[index];
        };
        auto bodies = [signatures_only](std::size_t) { return detail::member_bodies{signatures_only}; };
        auto syntax = probe.empty() ? detail::parse_members(sources, options, bind_member, language, {}, bodies) : probe_declarations(probe, bind_member);
        if (progress) progress->transition(pipeline_stage::idle, pipeline_stage::binding);
        pending_types pending;
        pending.worker_count = options.worker_count;

        if (options.progress) options.progress->analyzing(analysis_step::declarations);
        std::vector<std::optional<file_declarations>> files(sources.size());
        for (std::size_t i = 0; i < sources.size(); ++i) context.files[i].syntax = std::move(syntax[i]);
        detail::for_each_file(context, options.worker_count, [&](std::size_t i) {
            files[i].emplace(i, sources[i], context.files[i].syntax.tree);
        });
        for (std::size_t i = 0; i < sources.size(); ++i)
            context.declarations.publish(std::move(*files[i]), sources[i], context.files[i].syntax.tree, pending, context.c_calls.cpp_binding_file == i);
        if (options.progress) options.progress->analyzing(analysis_step::types);
        context.declarations.resolve_types(pending);
        for (auto& binding : bindings) templates.collect_concepts(binding);
        for (std::size_t i = 0; i < bindings.size(); ++i) templates.collect_records(i, bindings[i]);
        templates.publish_records(pending);
        std::vector<detail::file_binding*> active;
        active.reserve(bindings.size());
        for (auto& binding : bindings) active.push_back(&binding);
        if (options.progress) options.progress->analyzing(analysis_step::symbols);
        detail::bind_files(active, options.worker_count, [&](std::span<detail::file_binding*> batch) {
            if (progress) {
                for (const auto* binding : batch) {
                    const auto count = deferred[binding->semantics.file.scope.file_index];
                    if (count) progress->transition(pipeline_stage::binding, pipeline_stage::binding, count);
                }
            }
            detail::publish_symbols(context, batch, options.worker_count);
        });
        for (std::size_t i = 0; i < bindings.size(); ++i) templates.collect(i, bindings[i]);
        templates.publish();
        // A template condition may consume a constant vector before runtime
        // heap selection. Identify the shipped storage definitions now. The
        // allocation pass rebuilds the roots once the heap provider is known.
        if (!signatures_only && std::ranges::any_of(context.files, [](const auto& file) { return detail::provides_model(file, "default_storage"); }))
            detail::bind_allocation_roots(context, [&](std::size_t i) { return sources[i]; });
        machine::index_functions(context);
        if (options.progress) options.progress->analyzing(analysis_step::templates);
        detail::finish_bindings(active, templates, options.worker_count);
        templates.bind_bodies();
        // Machine bodies may depend on a register initializer in another file.
        for (auto& binding : bindings) binding.bind_machine_members();
        if (progress) progress->transition(pipeline_stage::binding, pipeline_stage::idle);
    }

    struct extension_probe::session {
        compilation_context context;
        std::vector<detail::file_effects> effects;
        std::vector<detail::file_binding> bindings;
        detail::template_registry templates{context};
    };

    extension_probe::extension_probe(std::span<const std::string_view> sources) : state(std::make_unique<session>()) {
        bind_sources(state->context, state->effects, state->bindings, state->templates, sources, {}, {}, true);
    }

    extension_probe::extension_probe(std::span<const source> sources) : state(std::make_unique<session>()) {
        std::vector<std::string_view> texts;
        texts.reserve(sources.size());
        for (const auto& input : sources) texts.push_back(input.text);
        bind_sources(state->context, state->effects, state->bindings, state->templates, texts, {}, {}, true, sources);
    }

    extension_probe::~extension_probe() = default;

    bool extension_probe::rejects(std::string_view function, std::string_view receiver) {
        return state->templates.rejects_extension(function, receiver);
    }

    compilation_context analyze_sources(std::span<const std::string_view> sources, lexer_options options, const language_pack& language, const c_header_calls& c_calls, std::span<const std::string> modules, bool propagate_allocation_failure) {
        compilation_context context;
        context.c_calls = c_calls;
        context.modules.assign(modules.begin(), modules.end());
        std::vector<detail::file_effects> effects;
        std::vector<detail::file_binding> bindings;
        detail::template_registry templates(context);
        bind_sources(context, effects, bindings, templates, sources, options, language, false);

        if (options.progress) options.progress->analyzing(analysis_step::closures);
        detail::bind_native_imports(context);
        detail::publish_closures(context, effects);
        detail::infer_receivers(context);
        if (propagate_allocation_failure) {
            const auto it = context.declarations.types.find(library_roles::allocation_error);
            if (it == context.declarations.types.end() || !is_enum_type(it->second))
                throw std::invalid_argument(language(msg::native_setting, library_roles::allocation_error));
            const auto& members = context.declarations.definition(it->second).members;
            const auto& statuses = library_roles::allocation_statuses;
            if (members.size() < std::size(statuses) || !std::equal(std::begin(statuses), std::end(statuses), members.begin()))
                throw std::invalid_argument(language(msg::native_setting, library_roles::allocation_error));
            context.allocation_error = it->second;
        }
        detail::check_construction(context);
        if (options.progress) options.progress->analyzing(analysis_step::lifetimes);
        detail::bind_lifetimes(context, [&](std::size_t i) { return sources[i]; }, options.worker_count);
        const detail::analysis_functions functions(context);
        if (options.progress) options.progress->analyzing(analysis_step::inlining);
        detail::plan_inlining(context, functions.definitions);
        detail::analyze_closures(context);
        if (options.progress) options.progress->analyzing(analysis_step::exceptions);
        detail::infer_exceptions(context, options.worker_count);
        detail::check_lifetime_paths(context);
        detail::bind_heap_provider(context);
        if (options.progress) options.progress->analyzing(analysis_step::allocations);
        detail::bind_allocation_roots(context, [&](std::size_t i) { return sources[i]; });
        if (options.progress) options.progress->analyzing(analysis_step::loops);
        detail::bind_loop_specializations(context, [&](std::size_t i) { return sources[i]; }, functions.batches);
        if (options.progress) options.progress->analyzing(analysis_step::purity);
        detail::check_purity(context, effects, functions.flows, options.worker_count);
        detail::check_constant_time(context, effects);
        if (options.progress) options.progress->analyzing(analysis_step::constants);
        detail::evaluate_constants(context, functions, options.worker_count);
        if (options.progress) options.progress->analyzing(analysis_step::diagnostics);
        machine::bind_declarations(context);
        proof::explain_queries(context);
        for (auto& file : context.files) {
            std::ranges::stable_sort(file.binding_diagnostics, {}, [](const auto& diagnostic) {
                return diagnostic.span.offset;
            });
        }
        return context;
    }
} // namespace mamba
