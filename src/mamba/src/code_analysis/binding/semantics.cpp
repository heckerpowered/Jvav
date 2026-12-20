#include <code_analysis/binding/templates.h>
#include <code_analysis/binding/closures.h>
#include <code_analysis/assembly.h>
#include <messages.h>

#include <code_analysis/binding/operators.h>
#include <code_analysis/flow/lowering.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <utility>
#include <variant>

namespace mamba::detail {
    // Follow immutable bindings and constant indices to the selected row.
    // Its length can be known even when an element is a run-time value.
    std::optional<std::size_t> known_length(const compilation_context& context, const function_body& file, std::span<const syntax_node> nodes, node_id array) {
        std::vector<std::size_t> indices;
        for (;;) {
            const auto& syntax = nodes[array.index].value;
            const auto& value = *file.expression_for(array);
            if (const auto* text = std::get_if<constant_string>(&value.constant); text && indices.empty())
                return (*text)->size() / stride(text_unit(value.type));
            if (const auto* known = std::get_if<constant_array>(&value.constant)) {
                for (const auto index : std::views::reverse(indices)) {
                    if (index >= (*known)->elements.size()) return std::nullopt;
                    known = std::get_if<constant_array>(&(*known)->elements[index]);
                    if (!known) return std::nullopt;
                }
                return (*known)->elements.size();
            }
            if (const auto* literal = std::get_if<array_expression>(&syntax)) {
                if (indices.empty()) return literal->elements.size();
                if (indices.back() >= literal->elements.size()) return std::nullopt;
                array = literal->elements[indices.back()];
                indices.pop_back();
            } else if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                array = group->expression;
            } else if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                const auto index = file.expression_for(item->index)->converted_constant();
                const auto* position = std::get_if<std::int32_t>(&index);
                if (!position || *position < 0) return std::nullopt;
                indices.push_back(*position);
                array = item->array;
            } else {
                if (!std::holds_alternative<name_expression>(syntax)) return std::nullopt;
                const auto id = file.symbol_for(array);
                if (!id || &context.files[id->file_index] != &file.source) return std::nullopt;
                const auto* variable = std::get_if<variable_symbol>(&context[*id].value);
                if (!variable || !variable->read_only) return std::nullopt;
                array = std::get<variable_declaration>(nodes[variable->declaration.index].value).initializer;
            }
        }
    }

    std::optional<binding_diagnostic> array_bounds_error(const compilation_context& context, const function_body& file, std::span<const syntax_node> nodes, const subscript_expression& item) {
        const auto index = file.expression_for(item.index)->converted_constant();
        const auto* position = std::get_if<std::int32_t>(&index);
        if (!position) return std::nullopt;
        const auto length = known_length(context, file, nodes, item.array);
        if (!length || (*position >= 0 && static_cast<std::size_t>(*position) < *length)) return std::nullopt;
        return binding_diagnostic{ nodes[item.index.index].span, file.syntax.language(msg::array_bounds, std::to_string(*position), std::to_string(*length)) };
    }

    namespace {
        using enum type_symbol;
        using enum value_category;

        // The positive magnitude in -2147483648 cannot itself fit in int.
        constexpr auto minimum_magnitude = std::uint64_t{ 1 } << 31;

        struct return_site {
            node_id node;
            type_symbol type;
            std::optional<std::size_t> scalar;
        };

        // Use the type join, not the operand promotion of a particular
        // arithmetic operator. Jvav can represent e.g. uint32 and int in
        // bitint(33). A signed result needs one extra bit for an unsigned input.
        type_symbol join_results(type_symbol a, type_symbol b) {
            if (a == b) return a;
            if (is_integer(a) && is_integer(b)) {
                const bool unsigned_result = is_unsigned_integer(a) && is_unsigned_integer(b);
                const auto bits = [&](type_symbol type) { return integer_width(type) + (!unsigned_result && is_unsigned_integer(type)); };
                return integer_type(std::max(bits(a), bits(b)), unsigned_result);
            }
            if (is_pointer(a) && is_pointer(b)) {
                const auto element = pointee(a) == pointee(b) ? pointee(a) : void_type;
                return pointer_to(element, qualifiers(a) | qualifiers(b));
            }
            if (conversion_to(a, b)) return b;
            if (conversion_to(b, a)) return a;
            return error;
        }

        class semantic_binder {
        public:
            semantic_binder(file_semantics& target, std::span<const syntax_node> nodes, const substitutions* bindings) :
                target(target), bindings(bindings),
                context(target.context), file(target.file), language(file.syntax.language), source(target.source), nodes(nodes),
                remaining_concat_bytes(target.remaining_concat_bytes), instruction_candidates(target.instruction_candidates) {}

            void bind(member_range member, node_id through) {
                const auto& root = nodes[member.root.index];
                if (std::holds_alternative<function_declaration>(root.value)) {
                    const auto id = file.symbol_for(member.root);
                    if (!id) return; // Missing function name during syntax recovery.
                    return_scalar = context[*id].scalar;
                    return_type = std::get<function_symbol>(context[*id].value).return_type;
                    const auto& function = std::get<function_declaration>(root.value);
                    expression_body = function.expression_body;
                    binding_condition = through.index != member.root.index;
                    if (function.deduce_result) {
                        deducing = *id;
                        auto& signature = std::get<function_symbol>(file.symbols[id->index].value);
                        if (signature.result == result_state::deferred) signature.result = result_state::deducing;
                    }
                    if (function.external() && function.external()->fallback) import_owner = *id;
                    // Defaults belong to the call. Their expressions are
                    // checked separately from the callee's body.
                    for (const auto& p : function.parameters)
                        if (p.default_value) member.first = std::max(member.first, p.default_value->index + 1);
                    if (function.has_receiver()) method = *id;
                    if (!function.machine_target.empty()) machine_body = &function;
                }

                bind_range(member.first, through);
                if (deducing && member.root.index == through.index) finish_result(*deducing);
            }

            void bind_range(std::size_t begin, node_id through) {
                auto callables = callable_ranges(target, nodes, begin, through);
                std::map<std::size_t, std::vector<callable_range>> deferred;
                // The parser appends a parent after all of its children. This
                // order also puts each initializer before the variable it defines.
                for (std::size_t index = begin; index <= through.index; ++index) {
                    if (!target.layout_type_ranges.empty()) {
                        const auto range = target.layout_type_ranges.find(index);
                        if (range != target.layout_type_ranges.end()) {
                            index = range->second;
                            continue;
                        }
                    }
                    if (!callables.empty() && callables.back().first == index) {
                        const auto range = callables.back();
                        callables.pop_back();
                        index = range.expression.index;
                        if (range.destination && target.templates) {
                            const auto parent = *range.destination;
                            const auto* call = std::get_if<call_expression>(&nodes[parent.index].value);
                            const auto callee = file.symbol_for(parent);
                            if (call && needs_callable_context(*call, callee, range.argument)) {
                                // Sibling arguments on either side can determine
                                // the closure's input types. Keep evaluation order.
                                deferred[parent.index].push_back(range);
                                index = call->arguments[range.argument].index;
                                continue;
                            }
                        }
                        const auto bound = bind_callable(range);
                        file.expressions[index] = bound;
                        continue;
                    }
                    const node_id node{ index };
                    if (target.templates && !target.probing() &&
                        (std::holds_alternative<name_expression>(nodes[index].value) || std::holds_alternative<qualified_name_expression>(nodes[index].value)))
                        resolve_initializer(node);
                    if (const auto address = file.function_addresses.find(index); address != file.function_addresses.end())
                        resolve_result(node, address->second);
                    std::span<const callable_range> pending;
                    if (!deferred.empty() && deferred.begin()->first == index) pending = deferred.begin()->second;
                    const auto first = file.binding_diagnostics.size();
                    const auto& value = nodes[index].value;
                    if (auto expression = bind_expression(node, value, pending)) {
                        if (std::holds_alternative<call_expression>(nodes[index].value)) {
                            const auto id = file.symbol_for(node);
                            if (id && resolve_result(node, *id)) {
                                const auto& callee = context[*id];
                                expression->type = std::get<function_symbol>(callee.value).return_type;
                                expression->scalar = callee.scalar;
                            }
                        }
                        file.expressions[index] = std::move(expression);
                    } else {
                        check_statement(node, value);
                    }
                    if (!pending.empty()) deferred.erase(deferred.begin());
                    if (file.binding_diagnostics.size() > first)
                        explain_errors(node, std::span(file.binding_diagnostics).subspan(first));
                }
                for (auto index : pending_predicates) report({ index }, language(msg::predicate_context));
                for (auto index : pending_inline_arrays) report({ index }, language(msg::fixed_value));
            }

            void bind_defaults(symbol_id id) {
                const auto& fn = context.function_syntax(id);
                const auto& signature = std::get<function_symbol>(context[id].value);
                for (std::size_t i = 0; i < fn.parameters.size(); ++i) {
                    const auto& p = fn.parameters[i];
                    if (!p.default_value) continue;
                    const auto root = *p.default_value;
                    const auto& param = context[signature.parameters[i]];
                    const auto type = std::get<parameter_symbol>(param.value).type;
                    if (p.default_from) {
                        const auto previous = signature.parameters[*p.default_from];
                        const auto& input = std::get<parameter_symbol>(context[previous].value);
                        if (input.borrow == borrow_kind::none && input.requires_constant == p.requires_constant &&
                            can_copy_default(previous, signature.parameters[i])) {
                            file.bindings.emplace(root.index, previous);
                            file.expressions[root.index] = bind_name(root);
                        }
                        continue;
                    }
                    // Fold closed expressions directly. Everything else is
                    // bound as a body in the declaration's lexical scope.
                    const auto first = root.index + 1 - p.default_nodes;
                    if (!fn.patterns.empty() && !std::holds_alternative<literal_expression>(nodes[root.index].value) &&
                        !std::holds_alternative<null_expression>(nodes[root.index].value)) continue;
                    const auto closed = std::ranges::all_of(nodes.subspan(first, p.default_nodes), [&](const auto& node) {
                        const auto& value = node.value;
                        if (const auto* path = std::get_if<qualified_name_expression>(&value)) {
                            bool ambiguous = false;
                            const auto qualifier = path_name(path->qualifier.text(source));
                            const auto type = resolve_type(qualifier, ambiguous);
                            if (integer_limit(type, path->member.text(source)) && !context.declarations.scalar(file.scope, qualifier)) return true;
                            return is_enum_type(type) && std::ranges::contains(context.declarations.definition(type).members,
                                path->member.text(source));
                        }
                        return std::holds_alternative<literal_expression>(value) || std::holds_alternative<null_expression>(value) ||
                            std::holds_alternative<parenthesized_expression>(value) || std::holds_alternative<unary_expression>(value) ||
                            std::holds_alternative<binary_expression>(value) || std::holds_alternative<layout_expression>(value);
                    });
                    if (!closed) continue;
                    for (auto j = first; j <= root.index; ++j)
                        file.expressions[j] = bind_expression({ j }, nodes[j].value);
                    if (expression(root).type != error && expression(root).type != null_pointer &&
                        std::holds_alternative<std::monostate>(expression(root).constant)) {
                        file.expressions[root.index].reset();
                    } else if (type != error) require_type(root, type, msg::initializer, param.scalar);
                }
            }

        private:
            file_semantics& target;
            const substitutions* bindings;
            const compilation_context& context;
            compilation_unit_result& file;
            const language_pack& language;
            std::string_view source;
            std::span<const syntax_node> nodes;
            std::size_t& remaining_concat_bytes;
            const decltype(file_semantics::instruction_candidates)& instruction_candidates;
            std::optional<type_symbol> return_type;
            std::optional<std::size_t> return_scalar;
            std::optional<symbol_id> deducing;
            bool expression_body = false;
            std::optional<node_id> implicit_return;
            bool binding_condition = false;
            const function_declaration* machine_body = nullptr;
            std::optional<symbol_id> method;
            std::optional<symbol_id> import_owner;
            // Binding is postorder. Only an enclosing assumption can consume
            // a memory predicate, which has no runtime Boolean query.
            std::set<std::size_t> pending_predicates;
            std::set<std::size_t> pending_inline_arrays;
            std::set<std::size_t> namespace_prefixes;

            type_symbol resolve_type(std::string_view name, bool& ambiguous) const {
                if (bindings) return bindings->resolve(target, name, ambiguous);
                return context.declarations.resolve(file.scope, name, ambiguous);
            }

            type_symbol resolve_storage(std::string_view name) const {
                bool ambiguous = false;
                if (!bindings && context.declarations.scalar(file.scope, name)) return type_symbol::error;
                if (target.templates && name.contains('<')) return target.templates->record_type(target, name, bindings, ambiguous);
                return resolve_type(name, ambiguous);
            }

            std::string spelling(type_symbol type) const {
                if (is_machine_record(type)) return context.record(type).syntax.id.text;
                return context.declarations.spelling(type);
            }

            bound_expression& expression(node_id node) {
                return file.expressions.at(node.index).value();
            }

            void explain_errors(node_id node, std::span<binding_diagnostic> errors) const {
                if (bindings) {
                    const auto it = bindings->expansion_steps.find(node.index);
                    if (it != bindings->expansion_steps.end() && it->second < bindings->pack_sources.size()) {
                        for (auto& diagnostic : errors) {
                            if (!diagnostic.instance && !diagnostic.argument)
                                diagnostic.argument = bindings->pack_sources[it->second];
                        }
                    }
                }
                const auto* call = std::get_if<call_expression>(&nodes[node.index].value);
                const auto id = file.symbol_for(node);
                if (!call || !id || !std::holds_alternative<function_symbol>(context[*id].value)) return;
                // A streaming caller can see the signature before the owning
                // file has published its syntax. Such calls have no overloads.
                if (context.files[id->file_index].syntax.tree.nodes.empty()) return;
                const auto& fn = context.function_syntax(*id);
                if (!fn.owner.length && fn.machine_target.empty() && fn.patterns.empty() && !fn.template_origin &&
                    context.function_overloads(*id).empty()) return;
                for (auto& diagnostic : errors) {
                    if (!diagnostic.instance && !diagnostic.selected && diagnostic.candidates.empty())
                        diagnostic.selected = context.function_source(*id);
                }
            }

            bool require_complete(node_id node, type_symbol type) {
                if (!context.declarations.incomplete(type)) return true;
                report(node, language(msg::incomplete_structure, spelling(type)));
                return false;
            }

            void report(node_id node, std::string message) {
                const auto span = node.index < nodes.size() ? nodes[node.index].span : file.syntax.tree[node].span;
                file.binding_diagnostics.push_back({ span, std::move(message) });
            }

            void report_invalid_operator(source_span span, type_symbol left, std::optional<type_symbol> right = std::nullopt) {
                auto message = right ? language(msg::binary_operator, span.text(source), spelling(left), spelling(*right))
                                     : language(msg::unary_operator, span.text(source), spelling(left));
                file.binding_diagnostics.push_back({ span, std::move(message) });
            }

            struct argument_position {
                std::size_t number;
            };

            // A known integer may take the other operand's type when its
            // value fits. Keep run-time conversions range preserving.
            bool fit_constant(bound_expression& value, type_symbol target) {
                if (!is_integer(value.type) || !is_integer(target) || value.type == target) return false;
                if (std::holds_alternative<std::monostate>(value.constant)) return false;
                auto converted = resize_integer(value.constant, target);
                if (std::holds_alternative<std::monostate>(converted)) return false;
                value.type = target;
                value.constant = std::move(converted);
                return true;
            }

            void fit_integer_operands(bound_expression& left, bound_expression& right) {
                if (left.type == right.type || !is_integer(left.type) || !is_integer(right.type)) return;
                if (right.type == integer || std::holds_alternative<std::monostate>(left.constant)) fit_constant(right, left.type);
                if (left.type != right.type) fit_constant(left, right.type);
            }

            bool distinct(std::optional<std::size_t> scalar) const {
                return scalar && context.declarations.scalars[*scalar].distinct();
            }

            std::string type_name(type_symbol type, std::optional<std::size_t> scalar) const {
                return scalar ? context.declarations.scalars[*scalar].name : spelling(type);
            }

            void result_conflict(const return_site& first, const return_site& other) {
                const auto left = type_name(first.type, first.scalar);
                const auto right = type_name(other.type, other.scalar);
                binding_diagnostic issue{ nodes[other.node.index].span, language(msg::return_type_conflict, left, right) };
                issue.notes.push_back({ nodes[first.node.index].span, language(msg::return_type_source, left) });
                file.binding_diagnostics.push_back(std::move(issue));
            }

            bound_expression common_result(std::span<const return_site> sites) {
                if (sites.empty()) return { void_type };
                // Check a floating result against each original operand.
                // Merging two integral arms first can synthesize a wider
                // integer that no longer has a conversion to double.
                const auto floating = std::ranges::find(sites, real, &return_site::type);
                const auto& first = floating == sites.end() ? sites.front() : *floating;
                bound_expression result{ first.type };
                result.scalar = first.scalar;
                for (const auto& site : sites) {
                    if (result.scalar != site.scalar) {
                        if (distinct(result.scalar) || distinct(site.scalar)) {
                            result_conflict(first, site);
                            return {};
                        }
                        result.scalar.reset();
                    }
                    result.type = join_results(result.type, site.type);
                    if (result.type == error) {
                        const auto conflict = std::ranges::find_if(sites, [&](const auto& prior) {
                            return join_results(prior.type, site.type) == error;
                        });
                        result_conflict(conflict == sites.end() ? first : *conflict, site);
                        return {};
                    }
                }
                if (result.type == null_pointer) result.type = pointer_to(void_type);
                if (is_fixed_array(result.type)) {
                    report(first.node, language(msg::fixed_value));
                    return {};
                }
                return result;
            }

            // A definition can adopt a platform callback convention. A value
            // already stored in a function pointer retains its declared ABI.
            bool callback_conversion(node_id node, type_symbol from, type_symbol to) const {
                if (!is_function_pointer(from) || !is_function_pointer(to)) return false;
                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[node.index].value))
                    node = group->expression;
                const auto address = file.function_addresses.find(node.index);
                if (address == file.function_addresses.end() || context.function_syntax(address->second).external()) return false;
                const auto& required = context.declarations.signature(to);
                const auto& actual = context.declarations.signature(from);
                return required.parameters == actual.parameters && required.result == actual.result;
            }

            bool require_type(node_id node, type_symbol expected, std::variant<message_id<0>, argument_position> role,
                              std::optional<std::size_t> scalar = {}) {
                auto& value = expression(node);
                if (value.type == error || expected == error) return false;

                if ((distinct(value.scalar) || distinct(scalar)) && value.scalar != scalar) {
                    report(node, language(msg::distinct_mismatch, type_name(value.type, value.scalar), type_name(expected, scalar)));
                    return false;
                }
                if (fit_constant(value, expected)) return true;
                if (value.type != expected && callback_conversion(node, value.type, expected)) {
                    value.type = expected;
                    return true;
                }
                const auto conversion = conversion_to(value.type, expected);
                if (!conversion) {
                    if (is_integer(expected) && is_integer(value.type) && !std::holds_alternative<std::monostate>(value.constant)) {
                        report(node, language(msg::integer_value_range, spelling(expected)));
                    } else if (const auto* argument = std::get_if<argument_position>(&role)) {
                        report(node, language(msg::argument_type, std::to_string(argument->number), spelling(expected), spelling(value.type)));
                    } else {
                        const auto description = language(std::get<message_id<0>>(role));
                        report(node, language(msg::type_mismatch, description, spelling(expected), spelling(value.type)));
                    }
                    return false;
                }
                value.conversion = *conversion;
                if (*conversion == implicit_conversion::integer_width_change) value.integer_target = expected;
                return true;
            }

            bool needs_callable_context(const call_expression& call, std::optional<symbol_id> id, std::size_t argument) const {
                if (id && std::holds_alternative<function_symbol>(context[*id].value))
                    return !context.function_syntax(*id).patterns.empty() || !context.function_overloads(*id).empty();
                // Method lookup happens after the receiver is typed. A callable
                // field already has a fixed signature and can be bound directly.
                if (!call.method || !argument || call.invoke_value || call.instruction != instruction_kind::none) return false;
                const auto* value = file.expression_for(call.arguments.front());
                if (!value) return false;
                const auto owner = is_struct_pointer(value->type) ? pointee(value->type) : value->type;
                if (is_struct_type(owner) || is_class_type(owner)) {
                    const auto& fields = context.declarations.native_definition(owner).fields;
                    for (const auto& [name, type] : fields)
                        if (name == call.name.text(source) && is_function_pointer(type)) return false;
                    if (context.declarations.vector_element(owner) != error) return false;
                }
                return true;
            }

            void bind_callable_arguments(node_id node, symbol_id callee, std::span<const callable_range> arguments) {
                // A nested call can instantiate a template and move the syntax tree.
                const auto call = std::get<call_expression>(nodes[node.index].value);
                for (const auto& range : arguments) {
                    std::optional<function_signature> expected;
                    if (!context.function_syntax(callee).patterns.empty())
                        expected = target.templates->closure_signature(target, call, callee, range.argument, bindings);
                    const auto bound = bind_callable(range, std::move(expected));
                    auto argument = call.arguments[range.argument];
                    while (argument.index != range.expression.index) {
                        file.expressions[argument.index] = bound;
                        argument = std::get<parenthesized_expression>(nodes[argument.index].value).expression;
                    }
                    file.expressions[argument.index] = bound;
                }
            }

            bound_expression bind_callable(const callable_range& range, std::optional<function_signature> expected = {}) {
                const auto node = range.expression;
                if (!expected) {
                    const auto type = expected_callable_type(target, nodes, range, return_type.value_or(error));
                    if (is_function_pointer(type)) expected = context.declarations.signature(type);
                }
                if (file.function_addresses.contains(node.index)) return bind_overloaded_address(node, expected);
                const auto syntax = std::get<lambda_expression>(nodes[node.index].value);
                const auto& closure = file.closures.at(node.index);
                auto signature = bind_lambda_parameters(target, node, std::move(expected));
                if (machine_body || target.probing()) report(node, language(msg::lambda_static));
                if (!closure.captures.empty() && signature.abi != external_abi::c)
                    report(node, language(msg::lambda_native));
                semantic_binder nested(target, nodes, bindings);
                nested.return_type = signature.result;
                const auto& declaration = context.function_syntax(closure.function);
                if (declaration.expression_body) {
                    const auto& statements = std::get<block_statement>(nodes[syntax.body.index].value).statements;
                    nested.implicit_return = statements.back();
                }
                if (signature.result == error) nested.deducing = closure.function;
                nested.bind_range(range.first, syntax.body);
                nodes = nested.nodes;
                auto& fn = std::get<function_symbol>(file.symbols[closure.function.index].value);
                if (nested.deducing) {
                    nested.finish_result(closure.function);
                    signature.result = fn.return_type;
                    if (signature.result != error && signature.result != void_type && !function_value_type(signature.result)) {
                        report(syntax.body, language(msg::lambda_result, spelling(signature.result)));
                        signature.result = error;
                    }
                }
                fn.return_type = signature.result;
                if (signature.result == error || std::ranges::contains(signature.parameters, error)) return {};
                return { target.context.declarations.intern_signature(std::move(signature)), prvalue };
            }

            void check_statement(node_id node, const syntax_value& statement) {
                if (const auto* raised = std::get_if<throw_statement>(&statement)) {
                    const auto type = expression(raised->expression).type;
                    if (type != error && !is_enum_type(type)) report(raised->expression, language(msg::exception_type));
                } else if (const auto* variable = std::get_if<variable_declaration>(&statement)) {
                    check_variable(node, *variable);
                } else if (const auto* block = std::get_if<block_statement>(&statement); block && block->requires_constant) {
                    lower_constant_block(file, nodes, node);
                } else if (const auto* branch = std::get_if<if_statement>(&statement)) {
                    require_type(branch->condition, boolean, msg::if_condition);
                } else if (const auto* selection = std::get_if<match_statement>(&statement)) {
                    check_match(node, *selection);
                } else if (const auto* loop = std::get_if<while_statement>(&statement)) {
                    require_type(loop->condition, boolean, msg::while_condition);
                } else if (const auto* loop = std::get_if<do_while_statement>(&statement)) {
                    require_type(loop->condition, boolean, msg::do_condition);
                } else if (const auto* range = std::get_if<range_initializer>(&statement)) {
                    check_range(*range);
                } else if (const auto* loop = std::get_if<for_statement>(&statement)) {
                    require_type(loop->condition, boolean, msg::for_condition);
                } else if (const auto* jump = std::get_if<return_statement>(&statement)) {
                    check_return(node, *jump);
                }
            }

            void check_match(node_id node, const match_statement& selection) {
                const auto input = selection.subject
                    ? std::get<variable_declaration>(nodes[selection.subject->index].value).initializer : node;
                const auto type = selection.subject ? expression(input).type : void_type;
                // Compare constants after the same conversions as ==. A guard
                // can fail, so its labels only exclude repeats in that arm.
                using label_key = std::variant<bool, std::int32_t, std::string, double>;
                std::set<label_key> covered;
                for (const auto& arm : selection.arms) {
                    if (arm.guard) require_type(*arm.guard, boolean, msg::match_guard);
                    if (!arm.bindings.empty() && type != error &&
                        (!is_struct_type(type) || context.declarations.native_definition(type).is_union))
                        report(arm.bindings.front(), language(msg::match_field_subject));
                    std::set<label_key> labels;
                    for (const auto test : arm.tests) {
                        if (!selection.subject) {
                            require_type(test, boolean, msg::match_condition);
                            continue;
                        }
                        const auto* comparison = std::get_if<binary_expression>(&nodes[test.index].value);
                        if (!comparison || comparison->operation != token_kind::double_equals || expression(test).type == error) continue;
                        const auto value = expression(comparison->right).converted_constant();
                        label_key key;
                        if (const auto* flag = std::get_if<bool>(&value)) key = *flag;
                        else if (const auto* number = std::get_if<std::int32_t>(&value)) key = *number;
                        else if (const auto* wide = std::get_if<sized_integer>(&value)) key = wide->decimal;
                        else if (const auto* text = std::get_if<constant_string>(&value)) key = **text;
                        else if (const auto* real_value = std::get_if<double>(&value); real_value && !std::isnan(*real_value)) key = *real_value;
                        else continue;
                        if (covered.contains(key) || !labels.insert(key).second)
                            report(comparison->right, language(msg::match_duplicate));
                    }
                    if (!arm.guard) covered.merge(labels);
                }
                if (selection.has_total_arm() || type == error) return;
                if (type == boolean) {
                    for (const bool flag : { false, true })
                        if (!covered.contains(flag)) report(input, language(msg::match_missing, flag ? "true" : "false"));
                } else if (is_enum_type(type)) {
                    const auto& members = context.declarations.definition(type).members;
                    for (std::size_t i = 0; i < members.size(); ++i)
                        if (!covered.contains(static_cast<std::int32_t>(i)))
                            report(input, language(msg::match_missing, spelling(type) + "." + members[i]));
                } else if (selection.form != match_form::statement) {
                    report(input, language(msg::match_result_else));
                }
            }

            bound_expression bind_match_value(node_id node, const match_statement& selection) {
                check_match(node, selection);
                if (selection.arms.empty() && !selection.fallback) return {};
                const auto first = selection.arms.empty() ? *selection.fallback : selection.arms.front().body;
                const auto type = expression(first).type;
                if (type == void_type) {
                    report(first, language(msg::match_void));
                    return {};
                }
                bound_expression result{ type, prvalue };
                result.scalar = expression(first).scalar;
                auto check = [&](node_id body) {
                    require_type(body, type, msg::match_value, result.scalar);
                };
                for (const auto& arm : selection.arms) check(arm.body);
                if (selection.fallback) check(*selection.fallback);
                return result;
            }

            void check_range(const range_initializer& range) {
                const auto counter = file.symbol_for(range.counter);
                const auto limit = file.symbol_for(range.limit);
                if (!counter || !limit) return;
                const auto first = std::get<variable_declaration>(nodes[range.counter.index].value).initializer;
                const auto last = std::get<variable_declaration>(nodes[range.limit.index].value).initializer;
                auto& left = expression(first);
                auto& right = expression(last);
                auto type = error;
                if (is_integer(left.type) && is_integer(right.type) && !distinct(left.scalar) && !distinct(right.scalar)) {
                    // Use the same conversions as a comparison, including
                    // fitting a literal zero to an unsigned upper bound.
                    fit_integer_operands(left, right);
                    if (const auto op = bind_binary(token_kind::less, left.type, right.type)) {
                        type = op->operand_type;
                        require_type(first, type, msg::left_operand);
                        require_type(last, type, msg::right_operand);
                    }
                }
                if (type == error && left.type != error && right.type != error) {
                    const auto site = file.symbols[limit->index].name_span;
                    file.binding_diagnostics.push_back({ site, language(msg::for_range_type, type_name(left.type, left.scalar), type_name(right.type, right.scalar)) });
                }
                for (const auto id : { *counter, *limit }) {
                    auto& local = file.symbols[id.index];
                    local.scalar.reset();
                    std::get<variable_symbol>(local.value).type = type;
                }
            }

            void check_variable(node_id node, const variable_declaration& declaration) {
                const auto id = file.symbol_for(node);
                if (!id) return;

                auto& variable = std::get<variable_symbol>(file.symbols[id->index].value);
                if (declaration.iteration_parameter) {
                    const auto input = expression(declaration.initializer).type;
                    // Resolving a default can publish symbols in this same file.
                    const auto element = input != error && target.templates ?
                        target.templates->block_input(target, input, declaration.block_method) : error;
                    std::get<variable_symbol>(file.symbols[id->index].value).type = element;

                    file.expressions[node.index] = bound_expression{ element, lvalue };
                    return;
                }
                if (!variable.type && declaration.type && machine_body) {
                    const auto name = declaration.type->text(source);
                    variable.type = machine::lookup_record(context, machine_body->machine_target, name);
                    if (*variable.type == error) file.binding_diagnostics.push_back({ *declaration.type, language(msg::unknown_type, name) });
                } else if (!variable.type) {
                    variable.type = expression(declaration.initializer).type;
                    file.symbols[id->index].scalar = expression(declaration.initializer).scalar;
                }
                if (*variable.type == null_pointer) variable.type = pointer_to(void_type);
                if (is_fixed_array(*variable.type) && (!declaration.type || !std::holds_alternative<array_expression>(nodes[declaration.initializer.index].value))) {
                    report(node, language(msg::fixed_value));
                    return;
                }
                if (*variable.type == void_type) {
                    report(node, language(msg::void_variable));
                    variable.type = error;
                    return;
                }
                if (declaration.explicit_alias && expression(declaration.initializer).type != *variable.type) {
                    report(declaration.initializer, language(msg::invalid_borrow));
                    return;
                }
                if (!require_type(declaration.initializer, *variable.type, msg::initializer, file.symbols[id->index].scalar)) return;
                const auto type = *variable.type;
                if (!declaration.explicit_alias && (declaration.keyword != token_kind::val_keyword ||
                    !context.declarations.borrowed_by_default(type))) return;

                // A local name denotes a slot whose scope encloses this declaration.
                // Temporaries and conversions instead initialize a new owner.
                auto source_node = declaration.initializer;
                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[source_node.index].value))
                    source_node = group->expression;
                const auto origin = file.symbol_for(source_node);
                const auto& input = expression(source_node);
                if (return_type && !machine_body && !declaration.requires_constant && origin &&
                    origin->file_index == id->file_index && input.type == type && !input.scalar && !file.symbols[id->index].scalar &&
                    !std::holds_alternative<function_symbol>(context[*origin].value)) {
                    const auto& syntax = nodes[source_node.index].value;
                    if (std::holds_alternative<name_expression>(syntax) && named_place(source_node)) {
                        variable.borrowed_from = origin;
                        return;
                    }
                    // A field of a named inline record has a fixed offset for its
                    // whole scope. A pointer or resizable buffer has no such guarantee.
                    if (std::holds_alternative<qualified_name_expression>(syntax) && input.operation &&
                        input.operation->operation == token_kind::dot && is_struct_type(input.operation->operand_type)) {
                        if (const auto cv = place(source_node); cv && !(*cv & 2)) {
                            variable.borrowed_field = source_node;
                            variable.read_only = (*cv & 1) != 0;
                            return;
                        }
                    }
                }
                if (declaration.explicit_alias) report(declaration.initializer, language(msg::invalid_borrow));
            }

            void resolve_initializer(node_id node) {
                const auto constant = file.constant_references.find(node.index);
                const auto id = constant == file.constant_references.end() ? file.symbol_for(node) : std::optional{ constant->second };
                if (!id) return;
                const auto* variable = std::get_if<variable_symbol>(&context[*id].value);
                if (!variable) return;
                const auto& owner = context.files[id->file_index];
                const auto* decl = std::get_if<variable_declaration>(&owner.syntax.tree[variable->declaration].value);
                if (!decl || owner.expression_for(decl->initializer)) return;
                // A result requested by an earlier caller can refer to a
                // constant in a file whose ordinary binding pass is pending.
                if (!target.templates->resolve_result(*id)) report(node, language(msg::return_type_depth, context[*id].name));
                nodes = file.syntax.tree.nodes;
            }

            // A call supplies enough information to select an instance.
            // Finish its result before visiting the enclosing expression.
            // This boundary holds IDs only: appending a specialization may
            // relocate both the syntax and the symbol vector.
            bool resolve_result(node_id site, symbol_id id) {
                if (!target.templates || target.probing()) return false;
                const auto* callee = std::get_if<function_symbol>(&context[id].value);
                if (!callee) return false;
                // Compile-time predicates also need callees with explicit result
                // types, including nested calls in a consteval function.
                const bool needs_body = (binding_condition || target.mode == file_semantics::binding_mode::constraint) && callee->result == result_state::complete &&
                    context.files[id.file_index].function_arguments.contains(id.index) &&
                    context.function_syntax(id).evaluation != evaluation_policy::ordinary;
                if (callee->result == result_state::complete && !needs_body) return false;
                auto name = [&] { return context[id].name_span.text(source); };
                if (callee->result == result_state::deferred || needs_body) {
                    if (!target.templates->resolve_result(id, needs_body)) {
                        report(site, language(msg::return_type_depth, context[id].name));
                        return false;
                    }
                    nodes = file.syntax.tree.nodes;
                    return true;
                }
                // A recursive reference can use an already deduced base
                // case, provided no later return changes that signature.
                if (callee->return_type == error)
                    report(site, language(msg::return_type_recursive, id.file_index == file.scope.file_index ? name() : std::string_view(context[id].name)));
                auto& symbol = target.context.files[id.file_index].symbols[id.index];
                std::get<function_symbol>(symbol.value).result = result_state::recursive;
                return true;
            }

            void finish_result(symbol_id id) {
                auto& symbol = file.symbols[id.index];
                auto& signature = std::get<function_symbol>(symbol.value);
                const auto& fn = context.function_syntax(id);
                std::vector<return_site> sites;
                for (const auto node : target.pending_returns[id.index]) {
                    const auto expr = std::get<return_statement>(nodes[node.index].value).expression;
                    if (expr) {
                        const auto& value = expression(*expr);
                        sites.push_back({ *expr, value.type, value.scalar });
                    } else sites.push_back({ node, void_type, {} });
                }
                target.pending_returns.erase(id.index);
                bound_expression result;
                if (!std::ranges::contains(sites, error, &return_site::type)) result = common_result(sites);
                if (result.type != error && signature.result == result_state::recursive &&
                    (signature.return_type != result.type || symbol.scalar != result.scalar)) {
                    file.binding_diagnostics.push_back({ fn.name, language(msg::return_type_recursive, fn.name.text(source)) });
                    result = {};
                }
                signature.result = result_state::complete;
                signature.return_type = result.type;
                symbol.scalar = result.scalar;
                if (result.type == error) return;
                if (fn.contracts.nodiscard && result.type == void_type)
                    file.binding_diagnostics.push_back({ fn.name, language(msg::discard_void) });
                if (!is_integer(result.type) || integer_width(result.type) > 64 || distinct(result.scalar)) {
                    for (const auto& clause : fn.contracts.conditions) {
                        if (std::holds_alternative<result_operand>(clause.left) || std::holds_alternative<result_operand>(clause.right))
                            file.binding_diagnostics.push_back({ clause.span, language(msg::contract_operand) });
                    }
                }
                if (result.type != void_type) {
                    for (const auto& site : sites) require_type(site.node, result.type, msg::return_value, result.scalar);
                }
            }

            void check_return(node_id node, const return_statement& jump) {
                if (!return_type) {
                    report(node, language(msg::outside_function));
                    return;
                }
                const bool implicit = expression_body || (implicit_return && implicit_return->index == node.index);
                if (deducing) {
                    auto& returns = target.pending_returns[deducing->index];
                    if (returns.empty()) {
                        auto& symbol = file.symbols[deducing->index];
                        auto& signature = std::get<function_symbol>(symbol.value);
                        signature.return_type = jump.expression ? expression(*jump.expression).type : void_type;
                        if (jump.expression) symbol.scalar = expression(*jump.expression).scalar;
                    }
                    if (jump.expression && !implicit && expression(*jump.expression).type == void_type)
                        report(node, language(msg::void_return));
                    returns.push_back(node);
                    return;
                }
                if (*return_type == error) return;

                if (*return_type == void_type) {
                    if (jump.expression && (!implicit || expression(*jump.expression).type != void_type))
                        report(node, language(msg::void_return));
                } else if (!jump.expression) {
                    report(node, language(msg::missing_result, spelling(*return_type)));
                } else {
                    require_type(*jump.expression, *return_type, msg::return_value, return_scalar);
                }
            }

            void bind_registers(node_id node, const assembly_expression& code) {
                const auto& op = code.instructions.front();
                const auto& name = op.mnemonic;
                const bool arm = code.target == instruction_set::aarch64;
                const auto count = register_operand_count(code.target, name);
                auto invalid = [&] { report(node, language(msg::native_operand, name)); };
                if (!count || op.operands.size() != count) return invalid();
                unsigned width = 0;
                bool control = false;
                for (std::size_t i = 0; i < op.operands.size(); ++i) {
                    const auto item = file.instruction_values.find({node.index, i});
                    if (item == file.instruction_values.end()) {
                        const auto& reg = op.operands[i];
                        if (arm || control || name != "mov" ||
                            (reg != "cr0" && reg != "cr2" && reg != "cr3" && reg != "cr4" && reg != "cr8")) return invalid();
                        control = true;
                        continue;
                    }
                    const auto& symbol = context[item->second];
                    if (symbol.scalar) return invalid();
                    if (!i) {
                        const auto* var = std::get_if<variable_symbol>(&symbol.value);
                        if (!var || var->read_only) return report(node, language(msg::native_writable));
                    }
                    const auto bits = register_operand_width(symbol);
                    if (!bits || (width && bits != width)) return invalid();
                    width = bits;
                }
                if (!width || (control && width != 64)) return invalid();
                if (control && !nodes[node.index].unsafe_context) report(node, language(msg::native_privilege, name));
            }

            std::optional<bound_expression> bind_expression(node_id node, const syntax_value& value, std::span<const callable_range> pending = {}) {
                if (const auto* selection = std::get_if<match_statement>(&value); selection && selection->form == match_form::value)
                    return bind_match_value(node, *selection);
                if (const auto* code = std::get_if<assembly_expression>(&value)) {
                    if (!return_type) report(node, language(msg::instruction_context));
                    if (code->bound_operands) bind_registers(node, *code);
                    for (const auto& statement : code->instructions) {
                        const auto* op = find_opcode(code->target, statement.mnemonic);
                        if (!op || !op->restriction) continue;
                        const auto reason = language(*op->restriction);
                        file.binding_diagnostics.push_back({ statement.span, language(msg::managed_instruction, op->mnemonic, reason) });
                    }
                    return bound_expression{ void_type, prvalue };
                }
                if (std::holds_alternative<noexcept_expression>(value)) return bound_expression{ boolean };
                if (const auto* caught = std::get_if<caught_value>(&value)) {
                    bool ambiguous = false;
                    const auto type = resolve_type(path_name(caught->type.text(source)), ambiguous);
                    return bound_expression{ type };
                }
                if (const auto* attempt = std::get_if<try_expression>(&value)) {
                    const bool statement = attempt->kind == try_kind::statement;
                    auto type = statement ? void_type : expression(attempt->body).converted_type();
                    if (!statement && distinct(expression(attempt->body).scalar)) report(node, language(msg::scalar_usage));
                    for (const auto& handler : attempt->handlers) {
                        if (handler.pattern) {
                            const auto& pattern = expression(*handler.pattern);
                            if (pattern.type != error && (!is_enum_type(pattern.type) ||
                                (!handler.binding && !std::holds_alternative<std::int32_t>(pattern.constant)))) {
                                report(*handler.pattern, language(msg::exception_type));
                            }
                        }
                        if (!statement) require_type(handler.body, type, msg::try_result);
                    }
                    if (statement) return std::nullopt;
                    if ((attempt->kind == try_kind::optional || attempt->kind == try_kind::fallback) && type != error) {
                        if (optional_of(type) == error) {
                            report(node, language(msg::optional_value));
                            return bound_expression{};
                        }
                        if (attempt->kind == try_kind::optional) type = optional_of(type);
                    }
                    return bound_expression{ type };
                }
                if (const auto found = file.constant_references.find(node.index); found != file.constant_references.end()) {
                    // Copy the value, never a storage binding from a different file.
                    const auto id = found->second;
                    const auto& owner = context.files[id.file_index];
                    const auto& variable = std::get<variable_symbol>(context[id].value);
                    const auto& decl = std::get<variable_declaration>(owner.syntax.tree[variable.declaration].value);
                    const auto* initial = owner.expression_for(decl.initializer);
                    if (!initial) {
                        report(node, language(msg::constant_required));
                        return bound_expression{};
                    }
                    bound_expression result{ initial->converted_type(), prvalue, initial->converted_constant() };
                    result.scalar = context[id].scalar;
                    return result;
                }
                if (const auto found = file.function_addresses.find(node.index); found != file.function_addresses.end())
                    return bind_function_address(node, found->second);
                if (std::holds_alternative<null_expression>(value)) return bound_expression{ null_pointer, prvalue };
                if (const auto* layout = std::get_if<layout_expression>(&value)) {
                    const bool by_value = layout->operand && !layout->type.length;
                    const auto type = by_value ? expression(*layout->operand).type : resolve_storage(path_name(layout->type.text(source)));
                    if (by_value && type == error) return bound_expression{};
                    if (!require_complete(node, type)) return bound_expression{};
                    if (layout->field.length) return bind_offset(node, type, layout->field);
                    if (is_text(type)) {
                        const auto bytes = layout->alignment ? alignof(void*) : sizeof(void*) * (is_string_view(type) ? 2 : 1);
                        return bound_expression{ usize_type, prvalue, sized_integer{ usize_type, std::to_string(bytes) } };
                    }
                    const auto storage = context.declarations.layout_of(type);
                    if (!storage.size) {
                        report(node, language(msg::storage_required));
                        return bound_expression{};
                    }
                    const auto bytes = layout->alignment ? storage.alignment : storage.size;
                    return bound_expression{ usize_type, prvalue, sized_integer{ usize_type, std::to_string(bytes) } };
                }
                if (nodes[node.index].query && target.templates) {
                    const bool result = target.templates->check_query(target, node, bindings);
                    std::get<literal_expression>(file.syntax.tree.nodes[node.index].value).value = result;
                    return bound_expression{ boolean, prvalue, result };
                }
                if (const auto* literal = std::get_if<literal_expression>(&value)) return bind_literal(node, *literal);
                if (const auto* ref = std::get_if<name_expression>(&value)) {
                    if (ref->contract_result) {
                        bound_expression result{ return_type.value_or(error) };
                        result.scalar = return_scalar;
                        return result;
                    }
                    if (machine_body && !file.symbol_for(node)) {
                        const auto span = nodes[node.index].span;
                        if (auto storage = bind_register_storage(node, span)) return *storage;
                        report(node, language(msg::undeclared_name, span.text(source)));
                        return bound_expression{};
                    }
                    return bind_name(node);
                }
                if (const auto* array = std::get_if<array_expression>(&value)) return bind_array(node, *array);
                if (const auto* item = std::get_if<subscript_expression>(&value)) {
                    const auto receiver = expression(item->array).type;
                    if (is_class_type(receiver) && context.declarations.native_definition(receiver).cpp_object()) {
                        // An assignment calls the setter with the key and value
                        // together. Do not read a possibly missing key first.
                        if (item->assignment_target) return bound_expression{ void_type, prvalue };
                        const auto span = nodes[item->array.index].span;
                        call_expression call{ { span.offset + span.length, 1 }, { item->array, item->index } };
                        call.method = true;
                        call.protocol_member = "at";
                        auto& syntax = file.syntax.tree.nodes[node.index].value;
                        syntax = std::move(call);
                        return bind_expression(node, syntax, pending);
                    }
                    return bind_subscript(*item);
                }
                if (const auto* name = std::get_if<qualified_name_expression>(&value)) return bind_qualified_name(node, *name);
                if (const auto* group = std::get_if<parenthesized_expression>(&value)) {
                    const auto& inner = expression(group->expression);
                    bound_expression result{ inner.type, inner.category, inner.constant };
                    result.scalar = inner.scalar;
                    result.noreturn = inner.noreturn;
                    return result;
                }
                if (const auto* call = std::get_if<call_expression>(&value)) {
                    auto result = bind_call(node, *call, pending);
                    call = &std::get<call_expression>(nodes[node.index].value);
                    if (result.type != error) {
                        const auto id = file.symbol_for(node);
                        const auto* external = id && std::holds_alternative<function_symbol>(context[*id].value)
                            ? callee_declaration(*id).external() : nullptr;
                        const bool optional = external && external->optional();
                        if (call->optional_import != optional) {
                            report(node, language(optional ? msg::optional_import_call : msg::unexpected_optional_call));
                            return bound_expression{};
                        }
                        if (optional && result.type != void_type) result.type = optional_of(result.type);
                        if (call->forward_import) check_import_fallback(node, id, result.type);
                    }
                    if (call->contract && result.type != error && !valid_contract_call(node, *call, result))
                        report(node, language(msg::contract_function));
                    return result;
                }
                if (const auto* unary = std::get_if<unary_expression>(&value)) {
                    if (unary->operation == token_kind::dot && namespace_prefixes.erase(unary->operand.index)) {
                        if (!unary->path_prefix)
                            return bind_type_member({ nodes[unary->operand.index].span, 0, unary->operator_span });
                        namespace_prefixes.insert(node.index);
                        return bound_expression{};
                    }
                    return bind_unary_expression(node, *unary);
                }
                if (const auto* binary = std::get_if<binary_expression>(&value)) {
                    if (binary->operation == token_kind::shift_left) {
                        const auto left = expression(binary->left).type;
                        if (is_struct_type(left) && context.declarations.native_definition(left).name == "cpp.ostream" &&
                            context.functions.contains("cpp._cpp_insert")) {
                            // Pass the stream token by value so chained insertions
                            // can consume the preceding call's temporary.
                            call_expression call{ binary->operator_span, { binary->left, binary->right } };
                            file.bindings.insert_or_assign(node.index, context.functions.at("cpp._cpp_insert"));
                            call.protocol_member = "insert";
                            auto& syntax = file.syntax.tree.nodes[node.index].value;
                            syntax = std::move(call);
                            return bind_expression(node, syntax, pending);
                        }
                    }
                    return bind_binary_expression(*binary);
                }
                if (const auto* assignment = std::get_if<assignment_expression>(&value)) {
                    const auto* item = std::get_if<subscript_expression>(&nodes[assignment->target.index].value);
                    if (item && item->assignment_target) {
                        const auto receiver = expression(item->array).type;
                        if (is_class_type(receiver) && context.declarations.native_definition(receiver).cpp_object()) {
                            call_expression call{ assignment->operator_span, { item->array, item->index, assignment->value } };
                            call.method = true;
                            call.protocol_member = "_cpp_assign";
                            auto& syntax = file.syntax.tree.nodes[node.index].value;
                            syntax = std::move(call);
                            return bind_expression(node, syntax, pending);
                        }
                    }
                    return bind_assignment(*assignment);
                }
                if (const auto* invalid = std::get_if<invalid_pack>(&value)) {
                    using enum invalid_pack::reason;
                    if (invalid->cause == empty_fold) {
                        const auto op = invalid->operation.text(source);
                        if (op == "+" || op == "*" || op == "|" || op == "^") {
                            const std::string seed = op == "*" ? "1" : "0";
                            const auto pack = std::string(invalid->pack.text(source));
                            const auto join = " " + std::string(op) + " ... " + std::string(op) + " ";
                            const auto example = "(" + (invalid->left ? seed + join + pack : pack + join + seed) + ")";
                            report(node, language(msg::fold_seed, op, example, seed));
                        } else report(node, language(msg::fold_empty, op));
                    } else report(node, language(invalid->cause == fold ? msg::fold_invalid : msg::pack_invalid));
                    return bound_expression{};
                }
                if (std::holds_alternative<fold_marker>(value) || std::holds_alternative<error_expression>(value)) return bound_expression{};
                return std::nullopt;
            }

            bound_expression bind_literal(node_id node, const literal_expression& literal) {
                if (literal.c_string) {
                    const auto unit = literal.string_width == 8 ? char8 : literal.string_width == 16 ? char16 : char32;
                    return { pointer_to(unit, 1), prvalue, std::make_shared<const std::string>(std::get<std::string>(literal.value)) };
                }
                if (const auto* ch = std::get_if<character_value>(&literal.value)) {
                    const auto type = type_of(literal);
                    return { type, prvalue, sized_integer{ type, std::to_string(ch->unit) } };
                }
                if (const auto* value = std::get_if<double>(&literal.value)) return { real, prvalue, *value };
                if (const auto* reg = std::get_if<register_literal>(&literal.value)) return { register_value, prvalue, *reg };
                if (const auto* magnitude = std::get_if<std::uint64_t>(&literal.value)) {
                    if (*magnitude < minimum_magnitude) {
                        return { integer, prvalue, static_cast<std::int32_t>(*magnitude) };
                    }
                    if (*magnitude == minimum_magnitude && node.index + 1 < nodes.size()) {
                        const auto* parent = std::get_if<unary_expression>(&nodes[node.index + 1].value);
                        if (parent && parent->operation == token_kind::minus && parent->operand.index == node.index) {
                            return { integer, prvalue }; // Fold the signed value at the unary node.
                        }
                    }
                }
                if (std::holds_alternative<std::uint64_t>(literal.value) || std::holds_alternative<wide_integer_literal>(literal.value)) {
                    auto large = bind_large_integer(nodes[node.index].span.text(source));
                    if (large.type == error) report(node, language(msg::integer_range));
                    return large;
                }
                if (const auto* value = std::get_if<bool>(&literal.value)) {
                    return { boolean, prvalue, *value };
                }
                if (const auto* contents = std::get_if<source_span>(&literal.value)) {
                    return { string, lvalue, std::make_shared<const std::string>(contents->text(source)) };
                }
                return { type_of(literal), lvalue, std::make_shared<const std::string>(std::get<std::string>(literal.value)) };
            }

            bound_expression bind_array(node_id node, const array_expression& array) {
                for (const auto item : array.elements) {
                    if (distinct(expression(item).scalar)) {
                        report(item, language(msg::scalar_usage));
                        return {};
                    }
                }
                // A local declaration supplies the array type immediately.
                // Constructor fields are checked later, when binding the call.
                const node_id next{ node.index + 1 };
                if (next.index < nodes.size() && std::holds_alternative<variable_declaration>(nodes[next.index].value)) {
                    if (const auto id = file.symbol_for(next)) {
                        const auto type = std::get<variable_symbol>(context[*id].value).type.value_or(error);
                        if (is_fixed_array(type)) {
                            if (!array.elements.empty() && array.elements.size() != fixed_length(type)) report(node, language(msg::fixed_length));
                            for (const auto item : array.elements) require_type(item, fixed_element(type), msg::initializer);
                            return { type, prvalue };
                        }
                    }
                }
                if (array.elements.empty()) {
                    report(node, language(msg::array_empty));
                    return {};
                }
                // A common type, if present, accepts every earlier candidate.
                // Incomparable types can still have a common type later on.
                auto element = expression(array.elements.front()).type;
                for (const auto item : array.elements) {
                    const auto type = expression(item).type;
                    if (type == error) return {};
                    if (conversion_to(element, type)) element = type;
                }
                if (native_memory(element)) {
                    pending_inline_arrays.insert(node.index);
                    return {};
                }
                if (array_rank(element) == 255) {
                    report(node, language(msg::array_dimensions));
                    return {};
                }
                bound_expression result{ array_of(element), prvalue };
                auto values = std::make_shared<array_value>();
                for (const auto item : array.elements) {
                    auto& value = expression(item);
                    const auto conversion = conversion_to(value.type, element);
                    if (!conversion || element == void_type) {
                        report(item, language(msg::array_elements));
                        return {};
                    }
                    value.conversion = *conversion;
                    if (value.conversion == implicit_conversion::integer_width_change) value.integer_target = element;
                    if (std::holds_alternative<std::monostate>(value.constant)) values.reset();
                    if (values) values->elements.push_back(value.converted_constant());
                }
                if (values) result.constant = std::move(values);
                return result;
            }

            bound_expression bind_subscript(const subscript_expression& item) {
                const auto& array = expression(item.array);
                if (distinct(expression(item.index).scalar)) {
                    report(item.index, language(msg::scalar_usage));
                    return {};
                }
                if (array.type == error) return {};
                if (const auto element = context.declarations.vector_element(array.type); element != error) {
                    if (!require_type(item.index, usize_type, msg::array_index)) return {};
                    // Growth can relocate storage. Expose a value and handle direct
                    // assignments separately so an element address cannot escape.
                    return { element, prvalue };
                }
                if (const auto ptr = context.declarations.span_pointer(array.type); ptr != error) {
                    if (!require_type(item.index, usize_type, msg::array_index)) return {};
                    return { pointee(ptr), lvalue };
                }
                if (is_text(array.type)) {
                    if (!require_type(item.index, usize_type, msg::array_index)) return {};
                    const auto index = expression(item.index).converted_constant();
                    if (const auto* position = std::get_if<sized_integer>(&index)) {
                        const auto length = known_length(context, file, nodes, item.array);
                        if (length && position->low_bits() >= *length) {
                            report(item.index, language(msg::array_bounds, position->decimal, std::to_string(*length)));
                            return {};
                        }
                    }
                    return { text_unit(array.type), prvalue, fold_text_unit(array.type, array.constant, index) };
                }
                if (is_fixed_array(array.type) || (is_pointer(array.type) && pointee(array.type) != void_type)) {
                    if (!is_integer(expression(item.index).type)) {
                        report(item.index, language(msg::memory_index));
                        return {};
                    }
                    const auto element = is_pointer(array.type) ? pointee(array.type) : fixed_element(array.type);
                    if (!require_complete(item.array, element)) return {};
                    return { element, lvalue };
                }
                if (!is_array_type(array.type)) {
                    report(item.array, language(msg::array_required, spelling(array.type)));
                    return {};
                }
                if (!require_type(item.index, integer, msg::array_index)) return {};
                if (auto issue = array_bounds_error(context, file, nodes, item)) {
                    file.binding_diagnostics.push_back(std::move(*issue));
                    return {};
                }
                return { element_type(array.type), prvalue, fold_subscript(array.constant, expression(item.index).converted_constant()) };
            }

            bound_expression bind_operand_property(source_span member) {
                const auto property = member.text(source);
                bound_operator op{ token_kind::dot, machine_operand, machine_operand };
                if (property == "bit_width") {
                    op.property = operand_property::bit_width;
                    op.result_type = integer;
                } else if (property == "is_signed") {
                    op.property = operand_property::is_signed;
                    op.result_type = boolean;
                } else if (property == "is_constant") {
                    op.property = operand_property::is_constant;
                    op.result_type = boolean;
                } else if (property == "constant") {
                    op.property = operand_property::constant;
                    op.result_type = integer_type(64, true);
                } else if (property == "operation") {
                    op.property = operand_property::operation;
                    const auto found = context.declarations.types.find(machine::operation_type);
                    if (found == context.declarations.types.end()) {
                        file.binding_diagnostics.push_back({ member, language(msg::unknown_type, machine::operation_type) });
                        return {};
                    }
                    op.result_type = found->second;
                } else if (property == "left" || property == "right") {
                    op.property = property == "left" ? operand_property::left : operand_property::right;
                } else {
                    if (member.length) file.binding_diagnostics.push_back({ member, language(msg::unknown_member, "operand", property) });
                    return {};
                }
                return { op.result_type, prvalue, {}, op };
            }

            bound_expression bind_offset(node_id node, type_symbol type, source_span field) {
                const auto path = path_name(field.text(source));
                auto remaining = std::string_view(path);
                std::size_t offset = 0;
                for (;;) {
                    if (!is_struct_type(type)) {
                        report(node, language(msg::offset_field));
                        return {};
                    }
                    const auto& record = context.declarations.native_definition(type);
                    const auto dot = remaining.find('.');
                    const auto name = remaining.substr(0, dot);
                    const auto member = std::ranges::find_if(record.fields, [&](const auto& item) { return item.first == name; });
                    if (member == record.fields.end()) {
                        file.binding_diagnostics.push_back({ field, language(msg::unknown_member, record.name, name) });
                        return {};
                    }
                    const auto storage = context.declarations.layout_of(type);
                    if (!storage.size) {
                        report(node, language(msg::storage_required));
                        return {};
                    }
                    offset += storage.offsets[member - record.fields.begin()];
                    if (dot == remaining.npos) break;
                    remaining.remove_prefix(dot + 1);
                    type = member->second;
                }
                return { usize_type, prvalue, sized_integer{ usize_type, std::to_string(offset) } };
            }

            bound_expression bind_member(node_id node, const bound_expression& receiver, source_span member) {
                if (receiver.type == error) return {};
                if (is_fixed_array(receiver.type) && member.text(source) == "length") {
                    return { usize_type, prvalue, sized_integer{ usize_type, std::to_string(fixed_length(receiver.type)) } };
                }
                if (receiver.type == machine_operand) return bind_operand_property(member);
                const auto owner = is_struct_pointer(receiver.type) ? pointee(receiver.type) : receiver.type;
                if (!require_complete(node, owner)) return {};
                if (is_struct_type(owner) || is_class_type(owner)) {
                    const auto& record = context.declarations.native_definition(owner);
                    if (record.cpp_object() && record.file_index != file.scope.file_index) {
                        file.binding_diagnostics.push_back({ member, language(msg::unknown_member, record.name, member.text(source)) });
                        return {};
                    }
                    if (record.is_union && (!nodes[node.index].unsafe_context || (!is_struct_pointer(receiver.type) && receiver.category != lvalue))) {
                        report(node, language(msg::union_place));
                        return {};
                    }
                    for (std::size_t i = 0; i < record.fields.size(); ++i) {
                        if (record.fields[i].first != member.text(source)) continue;
                        bound_operator op{ token_kind::dot, receiver.type, record.fields[i].second };
                        op.field_index = i;
                        if (is_struct_pointer(receiver.type)) return { op.result_type, lvalue, {}, op };
                        return { op.result_type, is_struct_type(owner) ? receiver.category : prvalue, fold_unary(op, receiver.constant), op };
                    }
                    file.binding_diagnostics.push_back({ member, language(msg::unknown_member, record.name, member.text(source)) });
                    const auto& definitions = context.files[record.file_index].template_definitions;
                    if (definitions.contains(record.node_index))
                        file.binding_diagnostics.back().selected = template_source{ record.file_index, record.node_index };
                    return {};
                }
                if (is_machine_record(receiver.type)) {
                    const auto& record = context.record(receiver.type);
                    for (std::size_t i = 0; i < record.syntax.fields.size(); ++i) {
                        if (record.syntax.fields[i].id.text != member.text(source)) continue;
                        bound_operator op{ token_kind::dot, receiver.type, record.field_types[i] };
                        op.field_index = i;
                        return { op.result_type, receiver.category, fold_unary(op, receiver.constant), op };
                    }
                    if (member.length) file.binding_diagnostics.push_back({ member, language(msg::unknown_member, record.syntax.id.text, member.text(source)) });
                    return {};
                }
                type_symbol result;
                if (is_array_type(receiver.type) && member.text(source) == "length") {
                    result = integer;
                } else if (receiver.type == register_value && member.text(source) == "encoding") {
                    result = integer_type(32, true);
                } else {
                    if (member.length) file.binding_diagnostics.push_back({ member, language(msg::unknown_member, spelling(receiver.type), member.text(source)) });
                    return {};
                }
                const bound_operator op{ token_kind::dot, receiver.type, result };
                return { result, prvalue, fold_unary(op, receiver.constant), op };
            }

            bound_expression bind_qualified_name(node_id node, const qualified_name_expression& name) {
                if (bindings) {
                    const auto value = bindings->values.find(name.qualifier.text(source));
                    if (value != bindings->values.end()) return bind_member(node, value->second, name.member);
                }
                const auto id = file.symbol_for(node);
                if (!id) {
                    if (machine_body) {
                        if (auto storage = bind_register_storage(node, name.qualifier)) return bind_member(node, *storage, name.member);
                    }
                    if (name.path_prefix) {
                        namespace_prefixes.insert(node.index);
                        return {};
                    }
                    return bind_type_member(name);
                }

                const auto receiver = bind_name(node);
                if (is_struct_pointer(receiver.type) || is_struct_type(receiver.type) || is_class_type(receiver.type) || is_machine_record(receiver.type)) return bind_member(node, receiver, name.member);
                const auto* variable = std::get_if<variable_symbol>(&context[*id].value);
                if (machine_body && name.member.text(source) == "encoding" && (!variable || variable->type != register_value)) {
                    // A selected operand already carries its encoding at expansion.
                    const auto kind = operand_kind(node);
                    if (receiver.type == machine_operand) {
                        report(node, language(msg::machine_before_allocation, "operand.encoding"));
                        return {};
                    }
                    if (kind.empty() || kind == "stack_slot" || kind == "local_slot") {
                        report(node, language(msg::machine_operand, name.qualifier.text(source)));
                        return {};
                    }
                    return { integer_type(32, true), prvalue };
                }

                auto member = bind_member(node, receiver, name.member);
                if (member.type != integer || !variable || !variable->read_only || !std::holds_alternative<std::monostate>(member.constant)) return member;

                // Reading the length of a val does not replay its initializer.
                const auto& decl = std::get<variable_declaration>(nodes[variable->declaration.index].value);
                if (const auto length = known_length(context, file, nodes, decl.initializer)) member.constant = static_cast<std::int32_t>(*length);
                return member;
            }

            bound_expression bind_type_member(const qualified_name_expression& name) {
                const auto qualifier = path_name(name.qualifier.text(source));
                const auto member = name.member.text(source);
                bool ambiguous = false;
                const auto type = resolve_type(qualifier, ambiguous);
                if (type == error) {
                    file.binding_diagnostics.push_back({ name.qualifier, language(ambiguous ? msg::ambiguous_name : msg::unknown_type, qualifier) });
                    return {};
                }
                if (member.empty()) return {};
                if (const auto limit = integer_limit(type, member); limit && !context.declarations.scalar(file.scope, qualifier)) {
                    if (type == integer) {
                        const auto magnitude = static_cast<std::int64_t>(limit->magnitude);
                        return { type, prvalue, static_cast<std::int32_t>(limit->negative ? -magnitude : magnitude) };
                    }
                    return { type, prvalue, sized_integer{ type, (limit->negative ? "-" : "") + std::to_string(limit->magnitude) } };
                }
                if (is_enum_type(type)) {
                    file.warn_qualified_name(name.qualifier, qualifier);
                    const auto& members = context.declarations.definition(type).members;
                    const auto found = std::ranges::find(members, member);
                    if (found != members.end()) return { type, prvalue, static_cast<std::int32_t>(found - members.begin()) };
                }
                file.binding_diagnostics.push_back({ name.member, language(msg::unknown_member, qualifier, member) });
                return {};
            }

            const bound_expression* register_initializer(symbol_id id) const {
                const auto& owner = context.files[id.file_index];
                const auto& variable = std::get<variable_symbol>(context[id].value);
                const auto& declaration = std::get<variable_declaration>(owner.syntax.tree[variable.declaration].value);
                return owner.expression_for(declaration.initializer);
            }

            std::optional<bound_expression> bind_register_storage(node_id node, source_span name) {
                auto id = machine::lookup_register_array(context, machine_body->machine_target, name.text(source));
                const auto type = id ? array_of(register_value) : register_value;
                if (!id) id = machine::lookup_register(context, machine_body->machine_target, name.text(source));
                if (!id) return std::nullopt;
                file.bindings.emplace(node.index, *id);
                const auto* value = register_initializer(*id);
                bound_expression storage{ type, lvalue };
                if (value && value->type == type) storage.constant = value->constant;
                return storage;
            }

            const function_declaration& callee_declaration(symbol_id id) const {
                // During streaming the parser still owns the local syntax tree.
                if (!file.syntax.tree.nodes.empty()) return context.function_syntax(id);
                const auto declaration = std::get<function_symbol>(context[id].value).declaration;
                return std::get<function_declaration>(nodes[declaration.index].value);
            }

            void check_import_fallback(node_id node, std::optional<symbol_id> id, type_symbol result) {
                if (!id || !import_owner || id == import_owner || result != return_type ||
                    !std::holds_alternative<function_symbol>(context[*id].value)) {
                    report(node, language(msg::import_fallback_signature));
                    return;
                }
                const auto& a = std::get<function_symbol>(context[*import_owner].value);
                const auto& b = std::get<function_symbol>(context[*id].value);
                const auto& target = callee_declaration(*id);
                if (!std::ranges::equal(a.parameters, b.parameters, [&](symbol_id x, symbol_id y) {
                    const auto& left = std::get<parameter_symbol>(context[x].value);
                    const auto& right = std::get<parameter_symbol>(context[y].value);
                    return left.type == right.type && right.borrow == borrow_kind::none && !right.requires_constant;
                }) || (target.unsafe_call && !callee_declaration(*import_owner).unsafe_call)) {
                    report(node, language(msg::import_fallback_signature));
                    return;
                }
            }

            bool matches_address(symbol_id id, const function_signature& expected) const {
                const auto& fn = context.function_syntax(id);
                const auto& signature = std::get<function_symbol>(context[id].value);
                if (!fn.patterns.empty() || fn.has_receiver() || signature.parameters.size() != expected.parameters.size()) return false;
                for (std::size_t i = 0; i < signature.parameters.size(); ++i) {
                    const auto& parameter = context[signature.parameters[i]];
                    if (parameter.scalar || std::get<parameter_symbol>(parameter.value).type != expected.parameters[i]) return false;
                }
                return signature.result != result_state::complete || expected.result == error || signature.return_type == expected.result;
            }

            std::optional<symbol_id> matching_address(node_id node, function_signature expected) {
                // The result of a forward declaration can distinguish callback
                // types. Deducing it may move the signature table and syntax.
                for (auto id : context.function_overloads(file.function_addresses.at(node.index))) {
                    if (!matches_address(id, expected)) continue;
                    if (std::get<function_symbol>(context[id].value).result == result_state::deferred)
                        resolve_result(node, id);
                    if (matches_address(id, expected)) return id;
                }
                return {};
            }

            bool matches_callable(const callable_range& range, type_symbol type) {
                if (!is_function_pointer(type)) return false;
                const auto& expected = context.declarations.signature(type);
                const auto index = range.expression.index;
                if (file.function_addresses.contains(index)) return matching_address(range.expression, expected).has_value();
                const auto& lambda = file.closures.at(index);
                const auto& parameters = std::get<function_symbol>(context[lambda.function].value).parameters;
                if (parameters.size() != expected.parameters.size()) return false;
                for (std::size_t i = 0; i < parameters.size(); ++i) {
                    const auto written = std::get<parameter_symbol>(context[parameters[i]].value).type;
                    if (written != error && written != expected.parameters[i]) return false;
                }
                return true;
            }

            bound_expression bind_overloaded_address(node_id node, const std::optional<function_signature>& expected) {
                const auto group = context.function_overloads(file.function_addresses.at(node.index));
                if (expected) {
                    if (auto id = matching_address(node, *expected)) {
                        resolve_result(node, *id);
                        file.function_addresses.insert_or_assign(node.index, *id);
                        return bind_function_address(node, *id);
                    }
                }
                const auto span = nodes[node.index].span;
                const auto name = span.text(source);
                binding_diagnostic issue{ span, expected
                    ? language(msg::no_matching_function_address, name, spelling(context.declarations.function_type(*expected)))
                    : language(msg::ambiguous_function_address, name) };
                for (const auto id : group) issue.candidates.push_back(context.function_source(id));
                file.binding_diagnostics.push_back(std::move(issue));
                file.function_addresses.erase(node.index);
                return {};
            }

            bound_expression bind_function_address(node_id node, symbol_id callee) {
                const auto& function = callee_declaration(callee);
                const auto& symbol = std::get<function_symbol>(context[callee].value);
                const auto name = nodes[node.index].span.text(source);
                auto invalid = [&](auto message, auto... args) -> bound_expression {
                    report(node, language(message, name, args...));
                    return {};
                };
                if (function.external() && function.external()->c_variadic) return invalid(msg::function_address_modifier, "...");
                if (function.external() && function.external()->dynamic()) return invalid(msg::function_address_modifier, "dynamic import");
                if (function.unsafe_call) return invalid(msg::function_address_modifier, "unsafe");
                if (function.evaluation == evaluation_policy::immediate) return invalid(msg::function_address_modifier, "consteval");
                if (function.inlining == inline_policy::required) return invalid(msg::function_address_modifier, "forceinline");
                if (function.has_receiver() || !function.patterns.empty() || !function.machine_target.empty() || symbol.variadic || context[callee].scalar)
                    return invalid(msg::function_address_invalid);
                if (!function.contracts.memory.empty() || !function.contracts.ownership.empty() ||
                    std::ranges::any_of(function.contracts.conditions, [](const auto& condition) { return !condition.postcondition; }))
                    return invalid(msg::function_address_contract);

                function_signature signature;
                if (function.external()) signature.abi = function.external()->abi;
                signature.result = symbol.return_type;
                for (auto id : symbol.parameters) {
                    const auto& param = std::get<parameter_symbol>(context[id].value);
                    if (param.requires_constant || param.borrow != borrow_kind::none || context[id].scalar)
                        return invalid(msg::function_address_invalid);
                    signature.parameters.push_back(param.type);
                }
                // A deduced return type need not occur in a written signature.
                if ((signature.result != void_type && !function_value_type(signature.result)) ||
                    !std::ranges::all_of(signature.parameters, function_value_type))
                    return invalid(msg::function_address_invalid);
                return { target.context.declarations.intern_signature(std::move(signature)), prvalue };
            }

            bound_expression bind_name(node_id node) {
                if (bindings) {
                    const auto element = bindings->elements.find(node.index);
                    if (element != bindings->elements.end() && !file.symbol_for(node)) {
                        const auto& value = bindings->pack.at(element->second);
                        if (!std::holds_alternative<std::monostate>(value.constant)) return value;
                        if (!std::get<name_expression>(nodes[node.index].value).template_argument)
                            report(node, language(msg::pack_invalid));
                        return {};
                    }
                    const auto found = bindings->values.find(nodes[node.index].span.text(source));
                    if (found != bindings->values.end()) return found->second;
                }
                const auto id = file.symbol_for(node);
                if (!id) return {};

                const auto& declaration = context[*id].value;
                if (const auto* parameter = std::get_if<parameter_symbol>(&declaration)) {
                    if (parameter->inline_block) {
                        // A trailing block borrows its environment for one call.
                        // Only a direct invocation can use the parameter.
                        report(node, language(msg::address_escape));
                        return {};
                    }
                    bound_expression result{ parameter->type, lvalue };
                    result.scalar = context[*id].scalar;
                    return result;
                }

                const auto& variable = std::get<variable_symbol>(declaration);
                bound_expression result{ variable.type.value(), lvalue };
                result.scalar = context[*id].scalar;
                if (variable.read_only && !variable.borrowed_field && result.type != error) {
                    const auto& syntax = std::get<variable_declaration>(nodes[variable.declaration.index].value);
                    if (syntax.iteration_parameter) return result;
                    const auto& initializer = expression(syntax.initializer);
                    if (initializer.converted_type() == result.type &&
                        (syntax.requires_constant || !context.declarations.has_mutable_fields(result.type))) {
                        result.constant = initializer.converted_constant();
                    }
                }
                return result;
            }

            bound_expression bind_fence(const call_expression& call) {
                if (call.arguments.size() != 1) {
                    file.binding_diagnostics.push_back({ call.name, language(msg::argument_count, call.name.text(source), "1", std::to_string(call.arguments.size())) });
                    return {};
                }
                const auto operand = call.arguments.front();
                const auto type = expression(operand).type;
                if (type == error) return {};
                constexpr auto count = static_cast<std::size_t>(fence_order::sequentially_consistent) + 1;
                if (!is_enum_type(type) || context.declarations.definition(type).members.size() != count) {
                    report(operand, language(msg::invalid_intrinsic));
                    return {};
                }
                return { void_type, prvalue };
            }

            std::string_view operand_kind(node_id node) const {
                for (;;) {
                    const auto& syntax = nodes[node.index].value;
                    if (const auto* parens = std::get_if<parenthesized_expression>(&syntax)) {
                        node = parens->expression;
                        continue;
                    }
                    if (const auto* call = std::get_if<call_expression>(&syntax); call && call->instruction == instruction_kind::use_register) {
                        const auto array = file.symbol_for(call->arguments[1]);
                        return array ? std::string_view(context[*array].name) : std::string_view{};
                    }
                    const auto id = file.symbol_for(node);
                    if (!id || &context.files[id->file_index] != &file) return {};
                    if (const auto* param = std::get_if<parameter_symbol>(&context[*id].value)) {
                        if (is_enum_type(param->type)) return {};
                        const auto& fn = std::get<function_symbol>(context[param->function].value);
                        const auto index = std::ranges::find(fn.parameters, *id) - fn.parameters.begin();
                        const auto& type = machine_body->parameters[index].machine_type;
                        return machine::value_type(type) == error ? std::string_view(type) : std::string_view{};
                    }
                    const auto* var = std::get_if<variable_symbol>(&context[*id].value);
                    if (!var || !var->read_only || var->type == array_of(register_value) || var->type == register_value) return {};
                    const auto& decl = std::get<variable_declaration>(nodes[var->declaration.index].value);
                    if (decl.type && var->type != machine_operand) return {};
                    node = decl.initializer;
                }
            }

            bound_expression bind_register_request(const call_expression& call) {
                const auto receiver = call.arguments.front();
                const auto request = call.arguments.back();
                if (!require_type(receiver, machine_operand, argument_position{ 1 })) return {};
                if (expression(request).type == error) return {};
                const auto id = file.symbol_for(request);
                const auto& target = machine_body->machine_target;
                if (!id || !std::holds_alternative<name_expression>(nodes[request.index].value) ||
                    (machine::lookup_register_array(context, target, context[*id].name) != id &&
                     machine::lookup_register(context, target, context[*id].name) != id)) {
                    report(request, language(msg::machine_register_request));
                    return {};
                }
                return { machine_operand, prvalue };
            }

            bool accepts_register(symbol_id array, std::string_view request) const {
                if (context[array].name == request) return true;
                const auto reg = machine::lookup_register(context, machine_body->machine_target, request);
                if (!reg) return false;
                const auto* single = register_initializer(*reg);
                const auto* group = register_initializer(array);
                if (!single || !group) return false;
                // Computed arrays may still depend on a consteval call in
                // another file. Check their final membership at allocation.
                const auto* members = std::get_if<constant_array>(&group->constant);
                return !members || std::ranges::contains((*members)->elements, single->constant);
            }

            // A storage hook may receive any register in the allocation bank.
            // Passing it to an instruction is valid only when every choice fits.
            bool register_subset(std::string_view source, std::string_view destination) const {
                const auto members = [&](std::string_view name) -> const array_value* {
                    const auto id = machine::lookup_register_array(context, machine_body->machine_target, name);
                    const auto* value = id ? register_initializer(*id) : nullptr;
                    const auto* array = value ? std::get_if<constant_array>(&value->constant) : nullptr;
                    return array ? array->get() : nullptr;
                };
                const auto* from = members(source);
                const auto* to = members(destination);
                if (!from || !to) return false;
                return std::ranges::all_of(from->elements, [&](const auto& reg) {
                    return std::ranges::contains(to->elements, reg);
                });
            }

            std::optional<unsigned> machine_conversion(node_id arg, std::string_view parameter, type_symbol bound_type) {
                const auto& value = expression(arg);
                if (is_enum_type(bound_type) || is_machine_record(bound_type)) {
                    if (value.type != bound_type) return {};
                    return 0;
                }
                const auto target = machine::value_type(parameter);
                if (value.type == machine_operand) {
                    if (target == machine_operand) return 0;
                    const auto group = machine::lookup_register_array(context, machine_body->machine_target, parameter);
                    if (!group) return {};
                    const auto requested = operand_kind(arg);
                    if (!requested.empty() && !accepts_register(*group, requested)) return {};
                    return requested.empty() ? 1 : 0;
                }
                const auto kind = std::holds_alternative<name_expression>(nodes[arg.index].value) ? operand_kind(arg) : std::string_view{};
                if (!kind.empty() && parameter == kind) return 0;
                if (!kind.empty() && register_subset(kind, parameter)) return 1;
                if ((!kind.empty() && kind != "stack_slot" && kind != "local_slot") || target == error) return {};
                if (value.type == target) return 0;
                if (conversion_to(value.type, target)) return 1;
                if (is_integer(target) && is_integer(value.type) && !std::holds_alternative<std::monostate>(resize_integer(value.constant, target))) return 1;
                return {};
            }

            bool require_record_register(const machine::record_field& field, node_id arg) {
                const auto& value = expression(arg);
                if (value.type == error) return false;
                const auto& group = field.type.text;
                const auto array = machine::lookup_register_array(context, machine_body->machine_target, group);
                if (value.type == register_value && array) {
                    if (value.operation && is_machine_record(value.operation->operand_type)) {
                        const auto& owner = context.record(value.operation->operand_type);
                        if (owner.syntax.fields.at(value.operation->field_index).type.text == group) return true;
                    }
                    if (const auto id = file.symbol_for(arg); id && accepts_register(*array, context[*id].name)) return true;
                    const auto* init = register_initializer(*array);
                    const auto* registers = init ? std::get_if<constant_array>(&init->constant) : nullptr;
                    if (registers && std::ranges::contains((*registers)->elements, value.constant)) return true;
                }
                if (is_integer(value.type) && std::holds_alternative<name_expression>(nodes[arg.index].value) && operand_kind(arg) == group) return true;
                report(arg, language(msg::machine_record_register, field.id.text, group));
                return false;
            }

            bound_expression construct_record(type_symbol type, const call_expression& call) {
                const auto& record = context.record(type);
                const auto& fields = record.syntax.fields;
                if (call.arguments.size() != fields.size()) {
                    file.binding_diagnostics.push_back({ call.name, language(msg::argument_count, record.syntax.id.text, std::to_string(fields.size()), std::to_string(call.arguments.size())) });
                }
                for (std::size_t i = 0; i < std::min(fields.size(), call.arguments.size()); ++i) {
                    if (record.field_types[i] == register_value) require_record_register(fields[i], call.arguments[i]);
                    else require_type(call.arguments[i], record.field_types[i], argument_position{ i + 1 });
                }
                return { type, prvalue };
            }

            bool needs_component_widths(const call_expression& call, std::span<const symbol_id> candidates) {
                const auto& first = context.function_syntax(candidates.front());
                if (!first.is_instruction && context[candidates.front()].name != "copy") return false;
                for (const auto id : candidates.subspan(1)) {
                    const auto& other = context.function_syntax(id);
                    for (std::size_t i = 0; i < call.arguments.size(); ++i) {
                        if (first.parameters[first.parameter_index(i)].machine_type == other.parameters[other.parameter_index(i)].machine_type) continue;
                        if (expression(call.arguments[i]).type != machine_operand) return false;
                    }
                }
                return true;
            }

            std::optional<symbol_id> resolve_machine_call(node_id node, const call_expression& call) {
                const auto name = path_name(call.name.text(source));
                const auto candidates = machine::lookup(context, machine_body->machine_target, name);
                if (candidates.empty()) {
                    bool ambiguous = false;
                    const auto found = file.scope.lookup_function(context.functions, name, ambiguous);
                    if (found == context.functions.end()) {
                        file.binding_diagnostics.push_back({ call.name, language(ambiguous ? msg::ambiguous_name : msg::undeclared_function, name) });
                        return {};
                    }
                    if (const auto group = context.function_overloads(found->second); !group.empty())
                        return select_overload(node, group);
                    const auto expected = context.function_syntax(found->second).parameters.size();
                    if (expected != call.arguments.size()) {
                        file.binding_diagnostics.push_back({ call.name, language(msg::argument_count, name, std::to_string(expected), std::to_string(call.arguments.size())) });
                        return {};
                    }
                    return found->second;
                }

                std::vector<symbol_id> best;
                using rank = std::pair<unsigned, unsigned>;
                rank best_cost{ UINT_MAX, UINT_MAX };
                const bool symbolic = std::ranges::any_of(call.arguments, [&](node_id id) { return expression(id).type == machine_operand; });
                for (const auto id : candidates) {
                    const auto& fn = context.function_syntax(id);
                    if (fn.argument_count() != call.arguments.size()) continue;
                    if (fn.parameters.size() != call.arguments.size() && !machine_body->selects_instructions()) continue;
                    // A forwarding call in add selects an instruction, even
                    // though the enclosing member matches its operands exactly.
                    if (symbolic && &fn == machine_body) continue;
                    if (symbolic && !fn.is_instruction && !fn.selects_instructions() && name != "copy") continue;
                    const auto& parameters = std::get<function_symbol>(context[id].value).parameters;
                    unsigned conversions = 0;
                    for (std::size_t i = 0; i < call.arguments.size(); ++i) {
                        const auto index = fn.parameter_index(i);
                        const auto type = std::get<parameter_symbol>(context[parameters[index]].value).type;
                        const auto cost = machine_conversion(call.arguments[i], fn.parameters[index].machine_type, type);
                        if (!cost) {
                            conversions = UINT_MAX;
                            break;
                        }
                        conversions += *cost;
                    }
                    if (conversions == UINT_MAX) continue;
                    const unsigned member = fn.is_instruction ? 0 : 1;
                    const auto cost = symbolic ? rank{ member, conversions } : rank{ conversions, member };
                    if (cost < best_cost) {
                        best_cost = cost;
                        best.clear();
                    }
                    if (cost == best_cost) best.push_back(id);
                }
                if (best.empty()) {
                    file.binding_diagnostics.push_back({ call.name, language(msg::machine_overload, name) });
                    for (const auto id : candidates)
                        file.binding_diagnostics.back().candidates.push_back(context.function_source(id));
                    return {};
                }
                const auto first = best.front();
                if (best.size() > 1) {
                    if (!symbolic || !needs_component_widths(call, best)) {
                        file.binding_diagnostics.push_back({ call.name, language(msg::machine_ambiguous, name) });
                        for (const auto id : best)
                            file.binding_diagnostics.back().candidates.push_back(context.function_source(id));
                        return {};
                    }
                    file.machine_overloads.insert_or_assign(node.index, std::move(best));
                }
                return first;
            }

            // The cv qualifiers belong to the selected object, independently
            // of whether the variable containing its address can be reassigned.
            std::optional<unsigned> place(node_id node) {
                const auto& syntax = nodes[node.index].value;
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return place(group->expression);
                if (const auto* op = std::get_if<unary_expression>(&syntax); op && op->operation == token_kind::star)
                    return qualifiers(expression(op->operand).type);
                if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                    const auto type = expression(item->array).type;
                    if (is_fixed_array(type)) return place(item->array);
                    if (is_pointer(type)) return qualifiers(type);
                    if (const auto ptr = context.declarations.span_pointer(type); ptr != error) return qualifiers(ptr);
                }
                const auto& access = expression(node).operation;
                if (access && access->operation == token_kind::dot) {
                    const auto receiver = access->operand_type;
                    const auto record = is_struct_pointer(receiver) ? pointee(receiver) : receiver;
                    if (!is_struct_type(record)) return {};
                    std::optional<unsigned> cv;
                    if (is_struct_pointer(receiver)) cv = qualifiers(receiver);
                    else if (const auto* member = std::get_if<unary_expression>(&syntax)) cv = place(member->operand);
                    else cv = named_place(node);
                    if (!cv) return {};
                    switch (context.declarations.native_definition(record).access.at(access->field_index)) {
                        case field_access::val: *cv |= 1; break;
                        case field_access::var: break;
                        case field_access::mut_var: *cv &= ~1u; break;
                    }
                    return cv;
                }
                if (!std::holds_alternative<name_expression>(syntax)) return {};
                return named_place(node);
            }

            // Only accesses to the receiver's own storage constrain the method.
            // Following a pointer or selecting a mut var field breaks that dependency.
            std::optional<symbol_id> receiver_owner(node_id node) {
                if (!method) return {};
                for (;;) {
                    const auto& syntax = nodes[node.index].value;
                    if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                        node = group->expression;
                        continue;
                    }
                    if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                        if (!is_fixed_array(expression(item->array).type)) return {};
                        node = item->array;
                        continue;
                    }
                    const auto& op = expression(node).operation;
                    if (op && op->operation == token_kind::dot) {
                        if (!is_struct_type(op->operand_type) && !is_class_type(op->operand_type)) return {};
                        if (context.declarations.native_definition(op->operand_type).access.at(op->field_index) != field_access::var)
                            return {};
                        if (const auto* member = std::get_if<unary_expression>(&syntax)) {
                            node = member->operand;
                            continue;
                        }
                    }
                    if (const auto id = file.symbol_for(node)) {
                        const auto* variable = std::get_if<variable_symbol>(&context[*id].value);
                        if (variable && variable->borrowed_field) {
                            node = *variable->borrowed_field;
                            continue;
                        }
                    }
                    const auto& params = std::get<function_symbol>(context[*method].value).parameters;
                    return !params.empty() && file.symbol_for(node) == params.front() ? method : std::nullopt;
                }
            }

            void require_mutable_receiver(node_id node) {
                if (auto owner = receiver_owner(node)) file.receiver_writes.push_back(*owner);
            }

            std::optional<unsigned> named_place(node_id node) {
                const auto id = file.symbol_for(node);
                if (!id) return {};
                const auto& symbol = context[*id].value;
                if (const auto* var = std::get_if<variable_symbol>(&symbol)) {
                    if (std::get<variable_declaration>(nodes[var->declaration.index].value).requires_constant) return {};
                    return var->read_only;
                }
                const auto& param = std::get<parameter_symbol>(symbol);
                if (param.requires_constant) return {};
                return param.view_type || param.implicit_borrow || param.borrow == borrow_kind::view;
            }

            bound_expression bind_text(node_id node, const call_expression& call) {
                using enum instruction_kind;
                const auto op = call.instruction;
                const auto count = call.arguments.size();
                const auto invalid = [&] {
                    report(node, language(msg::text_operation));
                    return bound_expression{};
                };
                const auto target_type = op == text_construct ? lookup_type(call.name.text(source)) : error;
                if (op == text_construct && !count)
                    return { target_type, prvalue, std::make_shared<const std::string>() };
                if (is_string_view(target_type) && count) {
                    const auto first = call.arguments.front();
                    const auto input = expression(first).type;
                    if (is_fixed_array(input)) {
                        // Only immutable storage preserves the checked encoding.
                        if (count != 1 || fixed_element(input) != text_unit(target_type) || place(first) != 1 ||
                            !std::holds_alternative<name_expression>(nodes[first.index].value)) return invalid();
                        return { target_type, prvalue };
                    }
                    if (is_pointer(input)) {
                        if (count != 2 || pointee(input) != text_unit(target_type) || points_to_volatile(input)) return invalid();
                        if (!nodes[node.index].unsafe_context) {
                            report(node, language(msg::unsafe_required));
                            return {};
                        }
                        if (!require_type(call.arguments[1], usize_type, msg::array_index)) return {};
                        return { target_type, prvalue };
                    }
                }
                if (count != (op == text_slice ? 3 : op == text_boundary ? 2 : 1)) return invalid();
                const auto& receiver = expression(call.arguments.front());
                if (receiver.type == error) return {};
                if (!is_text(receiver.type)) return invalid();
                auto result = text_view(receiver.type);
                if (op == text_construct) {
                    if (owning_string(target_type) != owning_string(receiver.type)) return invalid();
                    result = target_type;
                } else if (op == text_size || op == text_bytes) result = usize_type;
                else if (op == text_empty || op == text_boundary) result = boolean;

                // A slice borrows its receiver just like a view parameter.
                if (is_string_view(result) && !is_string_view(receiver.type))
                    expression(call.arguments.front()).conversion = implicit_conversion::borrow_text;
                constant_value indices[2];
                bool known = std::holds_alternative<constant_string>(receiver.constant);
                for (std::size_t i = 1; i < count; ++i) {
                    if (!require_type(call.arguments[i], usize_type, msg::array_index)) return {};
                    indices[i - 1] = expression(call.arguments[i]).converted_constant();
                    known &= std::holds_alternative<sized_integer>(indices[i - 1]);
                }
                auto value = fold_text(op, receiver.type, receiver.constant, indices[0], indices[1]);
                if (known && op == text_slice && std::holds_alternative<std::monostate>(value)) {
                    report(node, language(msg::text_slice));
                    return {};
                }
                return { result, prvalue, std::move(value) };
            }

            void allow_predicates(node_id condition) {
                std::vector<node_id> pending{ condition };
                while (!pending.empty()) {
                    auto term = pending.back();
                    pending.pop_back();
                    while (const auto* group = std::get_if<parenthesized_expression>(&nodes[term.index].value))
                        term = group->expression;
                    const auto* op = std::get_if<binary_expression>(&nodes[term.index].value);
                    if (op && op->operation == token_kind::double_ampersand) {
                        pending.push_back(op->right);
                        pending.push_back(op->left);
                    } else pending_predicates.erase(term.index);
                }
            }

            bool can_copy_default(symbol_id from, symbol_id to) const {
                const auto type = std::get<parameter_symbol>(context[from].value).type;
                return type == std::get<parameter_symbol>(context[to].value).type && context[from].scalar == context[to].scalar &&
                    (is_integer(type) || type == boolean || type == real || is_enum_type(type) || is_text(type));
            }

            // Map source arguments to parameters without changing the call.
            // Only the chosen overload can reorder arguments or evaluate defaults.
            bool argument_order(const call_expression& call, symbol_id id, std::vector<std::size_t>& order, bool diagnose) {
                const auto& fn = std::get<function_symbol>(context[id].value);
                const auto fixed = fn.parameters.size() - fn.variadic;
                const auto count = call.arguments.size();
                const auto& owner = context.files[id.file_index];
                if (call.labels.empty() && (count == fixed || (fn.variadic && count >= fixed))) return true;
                const auto receiver = static_cast<std::size_t>(call.method);
                auto wrong_count = [&] {
                    if (diagnose) file.binding_diagnostics.push_back({ call.name, language(msg::argument_count, call.name.text(source),
                        std::to_string(fixed - receiver), std::to_string(count - receiver)) });
                    return false;
                };
                // Streaming binding only sees complete positional signatures.
                if (owner.syntax.tree.nodes.empty() || count < receiver + call.labels.size()) return wrong_count();
                const auto& parameters = context.function_syntax(id).parameters;
                const auto positional = call.positional_count();
                if (positional > fixed) return wrong_count();
                std::vector<bool> supplied(fixed);
                for (std::size_t i = 0; i < count; ++i) {
                    auto index = i;
                    if (call.is_trailing_lambda(i)) {
                        if (fixed <= receiver || supplied[fixed - 1]) return wrong_count();
                        index = fixed - 1;
                    } else if (i >= positional) {
                        const auto label = call.labels[i - positional];
                        const auto name = label.text(source);
                        index = receiver;
                        while (index < fixed && context[fn.parameters[index]].name != name) ++index;
                        if (index == fixed || supplied[index]) {
                            if (diagnose) file.binding_diagnostics.push_back({ label, language(index == fixed ? msg::unknown_argument : msg::duplicate_argument, name) });
                            return false;
                        }
                    }
                    supplied[index] = true;
                    order.push_back(index);
                }
                for (std::size_t i = positional; i < fixed; ++i) {
                    if (supplied[i]) continue;
                    if (!parameters[i].default_value) {
                        if (call.labels.empty() && std::ranges::none_of(parameters, [](const auto& p) { return p.default_value.has_value(); }))
                            return wrong_count();
                        if (diagnose) file.binding_diagnostics.push_back({ call.name, language(msg::missing_argument, context[fn.parameters[i]].name) });
                        return false;
                    }
                    order.push_back(i);
                }
                return true;
            }

            enum class match_rank { exact, implicit, to_double, constant_fit };

            std::optional<match_rank> argument_rank(node_id node, symbol_id param) {
                const auto& actual = expression(node);
                const auto& expected = context[param];
                const auto& parameter = std::get<parameter_symbol>(expected.value);
                if (parameter.type == error) return {};
                if ((distinct(actual.scalar) || distinct(expected.scalar)) && actual.scalar != expected.scalar) return {};
                if (parameter.borrow != borrow_kind::none) {
                    const auto cv = place(node);
                    if (actual.scalar || !cv || (*cv & 2) || (*cv && parameter.borrow == borrow_kind::mut) || actual.type != parameter.type)
                        return {};
                }
                if (actual.type == parameter.type) return match_rank::exact;
                if (const auto conversion = conversion_to(actual.type, parameter.type))
                    return *conversion == implicit_conversion::integer_to_double ? match_rank::to_double : match_rank::implicit;
                if (callback_conversion(node, actual.type, parameter.type)) return match_rank::implicit;
                auto copy = actual;
                if (fit_constant(copy, parameter.type)) return match_rank::constant_fit;
                return {};
            }

            struct viable_overload {
                symbol_id id;
                std::vector<match_rank> ranks;
                std::size_t defaults;

                // A better conversion on one argument cannot pay for a worse
                // conversion on another. Compare defaults only for equal ranks.
                bool better_than(const viable_overload& other) const {
                    bool better = false;
                    for (std::size_t i = 0; i < ranks.size(); ++i) {
                        if (ranks[i] > other.ranks[i]) return false;
                        if (ranks[i] < other.ranks[i]) better = true;
                    }
                    return better || defaults < other.defaults;
                }
            };

            std::optional<symbol_id> select_overload(node_id node, std::span<const symbol_id> group, std::span<const callable_range> pending = {}) {
                for (const auto arg : std::get<call_expression>(nodes[node.index].value).arguments)
                    if (const auto* value = file.expression_for(arg); value && value->type == error) return {};

                std::vector<viable_overload> viable;
                std::optional<symbol_id> family;
                for (const auto id : group) {
                    if (!context.function_syntax(id).patterns.empty()) {
                        if (!machine_body) family = id;
                        continue;
                    }
                    const auto& call = std::get<call_expression>(nodes[node.index].value);
                    if (!call.template_arguments.empty()) continue;
                    if (machine_body && context.function_syntax(id).parameters.size() != call.arguments.size()) continue;
                    std::vector<std::size_t> order;
                    if (!argument_order(call, id, order, false)) continue;
                    const auto& params = std::get<function_symbol>(context[id].value).parameters;
                    viable_overload candidate{ id, {}, params.size() - call.arguments.size() };
                    for (std::size_t i = call.method; i < call.arguments.size(); ++i) {
                        const auto param = params[order.empty() ? i : order[i]];
                        if (std::ranges::contains(pending, i, &callable_range::argument)) {
                            candidate.ranks.push_back(match_rank::exact);
                            continue;
                        }
                        const auto rank = argument_rank(call.arguments[i], param);
                        if (!rank) break;
                        candidate.ranks.push_back(*rank);
                    }
                    if (candidate.ranks.size() + call.method != call.arguments.size()) continue;
                    // Only request callback results after the other arguments
                    // match. Each deduction can relocate the parameter vector.
                    if (std::ranges::all_of(pending, [&](const auto& range) {
                        const auto position = order.empty() ? range.argument : order[range.argument];
                        const auto param = std::get<function_symbol>(context[id].value).parameters[position];
                        return matches_callable(range, std::get<parameter_symbol>(context[param].value).type);
                    })) viable.push_back(std::move(candidate));
                }

                if (viable.empty() && family) return family;
                const auto& call = std::get<call_expression>(nodes[node.index].value);
                if (!call.template_arguments.empty()) {
                    file.binding_diagnostics.push_back({ call.name, language(msg::not_template, call.name.text(source)) });
                    return {};
                }

                std::vector<symbol_id> best;
                for (const auto& candidate : viable) {
                    if (std::ranges::none_of(viable, [&](const auto& other) { return other.better_than(candidate); }))
                        best.push_back(candidate.id);
                }
                if (best.size() == 1) return best.front();

                std::string arguments;
                for (std::size_t i = call.method; i < call.arguments.size(); ++i) {
                    if (!arguments.empty()) arguments += ", ";
                    if (i >= call.positional_count() && !call.is_trailing_lambda(i))
                        arguments += std::string(call.labels[i - call.positional_count()].text(source)) + ": ";
                    const auto* value = file.expression_for(call.arguments[i]);
                    arguments += value ? type_name(value->type, value->scalar) : nodes[call.arguments[i].index].span.text(source);
                }
                const auto message = best.empty() ? msg::no_matching_overload : msg::ambiguous_overload;
                binding_diagnostic issue{ call.name, language(message, call.name.text(source), arguments) };
                for (const auto id : best.empty() ? group : std::span<const symbol_id>(best))
                    issue.candidates.push_back(context.function_source(id));
                file.binding_diagnostics.push_back(std::move(issue));
                return {};
            }

            bool match_arguments(node_id node, const call_expression& call, symbol_id id) {
                const auto& fn = std::get<function_symbol>(context[id].value);
                const auto fixed = fn.parameters.size() - fn.variadic;
                const auto count = call.arguments.size();
                if (fn.c_variadic) {
                    if (!call.labels.empty() || count < fixed) {
                        report(node, language(msg::ffi_variadic));
                        return false;
                    }
                    for (std::size_t i = fixed; i < count; ++i) {
                        const auto& arg = expression(call.arguments[i]);
                        const auto type = arg.type;
                        const auto width = integer_width(type);
                        if (arg.scalar || !(type == real || type == boolean || is_pointer(type) || is_function_pointer(type) ||
                            type == null_pointer || width == 8 || width == 16 || width == 32 || width == 64))
                            report(call.arguments[i], language(msg::ffi_argument));
                    }
                    return true;
                }
                std::vector<std::size_t> order;
                if (!argument_order(call, id, order, true)) return false;
                if (order.empty()) return true;
                std::vector<node_id> arguments(fixed);
                for (std::size_t i = 0; i < count; ++i) arguments[order[i]] = call.arguments[i];
                auto& bound = std::get<call_expression>(file.syntax.tree.nodes[node.index].value);
                bound.arguments = std::move(arguments);
                bound.evaluation_order = std::move(order);
                bound.defaults_used = fixed - count;
                return true;
            }

            void supply_defaults(call_expression& call, symbol_id primary, symbol_id selected) {
                const auto& owner = context.files[primary.file_index];
                const auto& declaration = context.function_syntax(primary);
                const auto& params = std::get<function_symbol>(context[selected].value).parameters;
                auto append = [&](syntax_value syntax, bound_expression value) {
                    const auto id = file.syntax.tree.append_default(call.name, std::move(syntax));
                    file.expressions.emplace_back(std::move(value));
                    return id;
                };
                auto converted = [&](std::size_t i) {
                    bound_expression value{ std::get<parameter_symbol>(context[params[i]].value).type, prvalue };
                    value.scalar = context[params[i]].scalar;
                    return value;
                };
                for (auto i : std::span(call.evaluation_order).last(call.defaults_used)) {
                    const auto& param = declaration.parameters[i];
                    const auto helper = std::get<parameter_symbol>(context[params[i]].value).default_function;
                    if (helper) {
                        call_expression evaluate{ call.name, {} };
                        for (const auto from : *std::get<function_symbol>(context[*helper].value).default_inputs) {
                            evaluate.arguments.push_back(append(default_argument{ from, call.arguments[from] }, converted(from)));
                        }
                        call.arguments[i] = append(std::move(evaluate), converted(i));
                        file.bindings.emplace(call.arguments[i].index, *helper);
                    } else if (param.default_from) {
                        call.arguments[i] = append(default_argument{ param.default_from, call.arguments[*param.default_from] }, converted(i));
                    } else {
                        const auto& value = *owner.expression_for(*param.default_value);
                        if (value.type == null_pointer) call.arguments[i] = append(null_expression{}, value);
                        else call.arguments[i] = append(default_argument{}, value);
                    }
                }
            }

            bound_expression bind_indirect(node_id node, const call_expression& call, indirect_call target) {
                const auto name = call.name.text(source);
                if (!is_function_pointer(target.type)) {
                    if (target.type != error) file.binding_diagnostics.push_back({ call.name, language(msg::not_function, name) });
                    return {};
                }
                if (!call.template_arguments.empty()) {
                    report(node, language(msg::not_template, name));
                    return {};
                }
                if (!call.labels.empty()) {
                    report(node, language(msg::named_arguments_unsupported));
                    return {};
                }
                const auto& signature = context.declarations.signature(target.type);
                const auto arguments = std::span(call.arguments).subspan(target.binding ? 0 : 1);
                if (signature.parameters.size() != arguments.size()) {
                    file.binding_diagnostics.push_back({ call.name, language(msg::argument_count, name,
                        std::to_string(signature.parameters.size()), std::to_string(arguments.size())) });
                    return {};
                }
                file.indirect_calls.insert_or_assign(node.index, target);
                for (std::size_t i = 0; i < arguments.size(); ++i)
                    require_type(arguments[i], signature.parameters[i], argument_position{ i + 1 });
                return { signature.result, prvalue };
            }

            bound_expression bind_iteration(node_id node, const call_expression& call) {
                const auto item = call.arguments.front();
                const auto source_node = std::get<variable_declaration>(nodes[item.index].value).initializer;
                const auto receiver = expression(source_node).type;
                if (!target.templates || expression(item).type == error || expression(call.arguments.back()).type == error) return {};
                bool ambiguous = false;
                const auto selected = target.templates->default_method(target, receiver, call, bindings, ambiguous);
                if (!selected) {
                    if (ambiguous) report(node, language(msg::ambiguous_name, call.name.text(source)));
                    else report(node, language(msg::vector_iteration));
                    return {};
                }
                const auto& fn = std::get<function_symbol>(context[*selected].value);
                file.bindings.insert_or_assign(node.index, *selected);
                const auto cv = place(source_node);
                file.receiver_calls.push_back({ *selected, receiver_owner(source_node), call.name,
                                               is_struct_type(receiver) && cv && (*cv & 1) != 0 });
                return { fn.return_type, prvalue };
            }

            bound_expression bind_vector_method(node_id node, const call_expression& call, type_symbol element) {
                using enum instruction_kind;
                const auto name = call.name.text(source);
                auto op = instruction_kind::none;
                auto result = void_type;
                auto parameter = void_type;
                if (name == "size") { op = vector_size; result = usize_type; }
                else if (name == "capacity") { op = vector_capacity; result = usize_type; }
                else if (name == "version" && file.scope.name == "std.collections") { op = vector_version; result = usize_type; }
                else if (name == "reserve") { op = vector_reserve; parameter = usize_type; }
                else if (name == "push_back") { op = vector_push; parameter = element; }
                else if (name == "pop_back") { op = vector_pop; result = element; }
                else if (name == "clear") op = vector_clear;
                if (op == instruction_kind::none) return {};
                std::get<call_expression>(file.syntax.tree.nodes[node.index].value).instruction = op;
                if (!call.labels.empty() || !call.template_arguments.empty()) {
                    report(node, language(msg::named_arguments_unsupported));
                    return {};
                }
                const unsigned count = parameter == void_type ? 0 : 1;
                if (call.arguments.size() != count + 1) {
                    report(node, language(msg::argument_count, name, std::to_string(count), std::to_string(call.arguments.size() - 1)));
                    return {};
                }
                if (count && !require_type(call.arguments[1], parameter, argument_position{ 1 })) return {};
                return { result, prvalue };
            }

            bool valid_contract_call(node_id node, const call_expression& call, const bound_expression& result) {
                const auto target = file.symbol_for(node);
                if (!target || !std::holds_alternative<function_symbol>(context[*target].value)) return false;
                const auto& fn = context.function_syntax(*target);
                if (fn.evaluation != evaluation_policy::constant_capable || !fn.body() || fn.unsafe_call ||
                    fn.has_constant_parameters() || call.defaults_used || call.arguments.size() > 32) return false;
                auto supported = [&](const bound_expression& value) {
                    return is_integer(value.type) && integer_width(value.type) <= 64 && !distinct(value.scalar);
                };
                if (!supported(result)) return false;
                for (const auto id : call.arguments) {
                    if (!supported(expression(id))) return false;
                    if (const auto symbol = file.symbol_for(id))
                        if (const auto* param = std::get_if<parameter_symbol>(&context[*symbol].value); param && param->borrow != borrow_kind::none)
                            return false;
                }
                return std::ranges::all_of(fn.parameters, [](const parameter& p) { return p.borrow == borrow_kind::none; });
            }

            bound_expression bind_assertion(node_id node, const call_expression& call) {
                const auto positional = call.arguments.size() - call.labels.size();
                if (positional < 1 || positional > 3 || (positional == 1 && !call.labels.empty())) {
                    file.binding_diagnostics.push_back({ call.name, language(msg::assert_arguments) });
                    return {};
                }
                require_type(call.arguments.front(), boolean, argument_position{ 1 });
                if (positional == 1) return { void_type, prvalue };

                assertion_message message{};
                std::set<std::string_view> translations;
                for (std::size_t i = 1; i < call.arguments.size(); ++i) {
                    const auto argument = call.arguments[i];
                    if (i == 2 && positional == 3) {
                        // The target describes a source location. It need not have a constant value.
                        const auto* input = bindings ? bindings->argument_source(file, argument) : nullptr;
                        if (!input || input->template_argument || !std::holds_alternative<name_expression>(nodes[argument.index].value)) {
                            report(argument, language(msg::assert_input));
                            return {};
                        }
                        message.input = *input;
                        continue;
                    }
                    const auto& value = expression(argument);
                    const auto* text = std::get_if<constant_string>(&value.constant);
                    if (!std::holds_alternative<literal_expression>(nodes[argument.index].value) || value.type != string ||
                        !text || (*text)->empty() || (*text)->contains('\0')) {
                        report(argument, language(msg::assert_message));
                        return {};
                    }
                    if (i == 1) {
                        message.text = *text;
                        continue;
                    }
                    const auto label = call.labels[i - positional];
                    const auto locale = label.text(source);
                    if ((locale != "en" && locale != "zh") || !translations.insert(locale).second) {
                        file.binding_diagnostics.push_back({ label, language(msg::assert_translation) });
                        return {};
                    }
                    if (locale == language(msg::diagnostic_language)) message.text = *text;
                }
                file.assertion_messages.insert_or_assign(node.index, std::move(message));
                return { void_type, prvalue };
            }

            bound_expression bind_call(node_id node, const call_expression& call, std::span<const callable_range> pending) {
                if (call.instruction == instruction_kind::constant_assertion) return bind_assertion(node, call);
                if (iteration_instruction(call.instruction)) return bind_iteration(node, call);
                if (call.invoke_value)
                    return bind_indirect(node, call, { expression(call.arguments.front()).type, {}, {} });
                if (const auto target = file.indirect_calls.find(node.index); target != file.indirect_calls.end() && target->second.binding) {
                    const auto& symbol = context[*target->second.binding];
                    const auto* param = std::get_if<parameter_symbol>(&symbol.value);
                    const auto type = param ? param->type : std::get<variable_symbol>(symbol.value).type.value_or(error);
                    return bind_indirect(node, call, { type, target->second.binding, {} });
                }
                if (!call.labels.empty() && (machine_body || (!call.method && !file.symbol_for(node)) ||
                    (call.method && text_instruction(call.instruction) && is_text(expression(call.arguments.front()).type)))) {
                    report(node, language(msg::named_arguments_unsupported));
                    return {};
                }
                if (call.method) {
                    const auto& value = expression(call.arguments.front());
                    const auto receiver = value.type;
                    const auto member = call.protocol_member.empty() ? call.name.text(source) : call.protocol_member;
                    const auto owner = is_struct_pointer(receiver) ? pointee(receiver) : receiver;
                    if (is_struct_type(owner) || is_class_type(owner)) {
                        const auto& fields = context.declarations.native_definition(owner).fields;
                        const auto field = std::ranges::find_if(fields, [&](const auto& entry) {
                            return entry.first == member && is_function_pointer(entry.second);
                        });
                        if (field != fields.end()) {
                            const auto access = bind_member(node, value, call.name);
                            if (!access.operation) return {};
                            return bind_indirect(node, call, { access.type, {}, access.operation->field_index });
                        }
                    }
                    std::optional<symbol_id> selected;
                    if (is_struct_type(receiver) || is_class_type(receiver)) {
                        const auto& record = context.declarations.native_definition(receiver);
                        if (record.vector_element != error) {
                            const auto result = bind_vector_method(node, call, record.vector_element);
                            if (vector_instruction(call.instruction))
                                return result;
                        }
                        if (record.span_pointer != error && member == "subspan") {
                            if (!call.labels.empty()) {
                                report(node, language(msg::named_arguments_unsupported));
                                return {};
                            }
                            if (!call.template_arguments.empty()) {
                                report(node, language(msg::not_template, member));
                                return {};
                            }
                            if (call.arguments.size() != 3) {
                                file.binding_diagnostics.push_back({ call.name, language(msg::argument_count, member, "2",
                                    std::to_string(call.arguments.size() - 1)) });
                                return {};
                            }
                            if (!require_type(call.arguments[1], usize_type, msg::array_index) ||
                                !require_type(call.arguments[2], usize_type, msg::array_index)) return {};
                            std::get<call_expression>(file.syntax.tree.nodes[node.index].value).instruction = instruction_kind::span_subspan;
                            return { receiver, prvalue };
                        }
                        const auto key = method_key(record.name, member);
                        const auto found = context.functions.find(key);
                        if (found != context.functions.end()) selected = found->second;
                    } else if (is_text(receiver) && text_instruction(call.instruction)) {
                        if (call.template_arguments.empty()) return bind_text(node, call);
                        report(node, language(msg::not_template, member));
                        return {};
                    }
                    bool ambiguous = false;
                    if (!selected && member == "iterator" && target.templates && call.arguments.size() == 1 &&
                        call.template_arguments.empty() && (is_array_type(receiver) || is_fixed_array(receiver) ||
                        context.declarations.span_pointer(receiver) != error)) {
                        const auto cursor = target.templates->indexed_iterator(receiver);
                        if (cursor != error) {
                            std::get<call_expression>(file.syntax.tree.nodes[node.index].value).instruction = instruction_kind::indexed_iterator;
                            return { cursor, prvalue };
                        }
                    }
                    if (!selected && target.templates && receiver != error) {
                        bound_expression probe{};
                        selected = target.templates->default_method(target, receiver, call, bindings, ambiguous, &probe);
                        if (selected && target.probing()) return probe;
                    }
                    if (!selected && !ambiguous) selected = context.lookup_extension(file.scope, receiver, value.scalar, member, ambiguous);
                    if (!selected) {
                        if (ambiguous) file.binding_diagnostics.push_back({ call.name, language(msg::ambiguous_name, member) });
                        else if (receiver != error) file.binding_diagnostics.push_back({ call.name,
                            language(msg::unknown_member, spelling(receiver), member) });
                        return {};
                    }
                    const auto& declaration = context.function_syntax(*selected);
                    if (declaration.is_static) {
                        file.binding_diagnostics.push_back({ call.name, language(msg::static_requires_type, member) });
                        return {};
                    }
                    file.bindings.insert_or_assign(node.index, *selected);
                    std::get<call_expression>(file.syntax.tree.nodes[node.index].value).instruction = instruction_kind::none;
                }
                if (text_instruction(call.instruction)) return bind_text(node, call);
                if (!call.template_arguments.empty() && call.instruction != instruction_kind::none) {
                    report(node, language(msg::not_template, call.name.text(source)));
                    return {};
                }
                if (call.instruction == instruction_kind::native_syscall) {
                    const auto name = call.name.text(source);
                    const std::size_t arity = name == "__syscall6" ? 7 : 4;
                    if (call.arguments.size() != arity) {
                        report(node, language(msg::argument_count, name, std::to_string(arity), std::to_string(call.arguments.size())));
                        return {};
                    }
                    if (!nodes[node.index].unsafe_context) report(node, language(msg::unsafe_required));
                    for (std::size_t i = 0; i < call.arguments.size(); ++i)
                        require_type(call.arguments[i], usize_type, argument_position{ i + 1 });
                    return { isize_type, prvalue };
                }
                if (call.instruction == instruction_kind::exchange_acquire || call.instruction == instruction_kind::store_release) {
                    if (call.arguments.size() != 2) {
                        report(node, language(msg::argument_count, call.name.text(source), "2", std::to_string(call.arguments.size())));
                        return {};
                    }
                    if (!nodes[node.index].unsafe_context) report(node, language(msg::unsafe_required));
                    const auto word = integer_type(32, true);
                    require_type(call.arguments[0], pointer_to(word), argument_position{ 1 });
                    require_type(call.arguments[1], word, argument_position{ 2 });
                    return { call.instruction == instruction_kind::exchange_acquire ? word : void_type, prvalue };
                }
                if (call.instruction == instruction_kind::exclusive) {
                    if (call.arguments.size() != 1 ||
                        !std::holds_alternative<name_expression>(nodes[call.arguments.front().index].value)) {
                        report(node, language(msg::invalid_resource_contract));
                        return {};
                    }
                    pending_predicates.insert(node.index);
                    return { boolean, prvalue };
                }
                if (call.instruction == instruction_kind::assume) {
                    if (call.arguments.size() != 1) {
                        report(node, language(msg::argument_count, "__assume", "1", std::to_string(call.arguments.size())));
                        return {};
                    }
                    const auto condition = call.arguments.front();
                    require_type(condition, boolean, argument_position{ 1 });
                    if (const auto* known = std::get_if<bool>(&expression(condition).constant); known && !*known)
                        report(condition, language(msg::invalid_assumption));
                    if (const auto ownership = ownership_assumption(nodes, condition)) {
                        pending_predicates.erase(ownership->predicate.index);
                        return { void_type, prvalue };
                    }
                    allow_predicates(condition);
                    const auto start = nodes[condition.index].span.offset;
                    for (auto i = condition.index + 1; i && nodes[i - 1].span.offset >= start; --i) {
                        const auto& item = nodes[i - 1].value;
                        const auto* unary = std::get_if<unary_expression>(&item);
                        const auto* nested = std::get_if<call_expression>(&item);
                        if (std::holds_alternative<assignment_expression>(item) || (nested && !memory_predicate(nested->instruction)) ||
                            std::holds_alternative<subscript_expression>(item) || (unary && unary->operation == token_kind::star)) {
                            report(condition, language(msg::invalid_assumption));
                            break;
                        }
                    }
                    return { void_type, prvalue };
                }
                if (call.instruction == instruction_kind::fastfail) {
                    if (!call.arguments.empty()) report(node, language(msg::argument_count, "__fastfail", "0", std::to_string(call.arguments.size())));
                    bound_expression result{ void_type, prvalue };
                    result.noreturn = true;
                    return result;
                }
                if (memory_predicate(call.instruction) || call.instruction == instruction_kind::assume_bounds) {
                    if (call.arguments.size() != 2) {
                        report(node, language(msg::argument_count, call.name.text(source), "2", std::to_string(call.arguments.size())));
                        return {};
                    }
                    const auto ptr = expression(call.arguments.front()).type;
                    const auto aligned = call.instruction == instruction_kind::aligned;
                    if (!is_pointer(ptr) || (!aligned && pointee(ptr) == void_type) ||
                        (call.instruction == instruction_kind::writable && points_to_const(ptr))) {
                        report(node, language(msg::storage_required));
                        return {};
                    }
                    const auto count = call.arguments.back();
                    if (!require_type(count, usize_type, argument_position{ 2 })) return {};
                    if (!aligned && !require_complete(call.arguments.front(), pointee(ptr))) return {};
                    if (call.instruction == instruction_kind::assume_bounds) return { ptr, prvalue };
                    auto pointer = call.arguments.front();
                    while (const auto* group = std::get_if<parenthesized_expression>(&nodes[pointer.index].value))
                        pointer = group->expression;
                    const auto value = expression(count).converted_constant();
                    const auto* bytes = std::get_if<sized_integer>(&value);
                    if (!std::holds_alternative<name_expression>(nodes[pointer.index].value) ||
                        (aligned && (!bytes || !std::has_single_bit(bytes->low_bits())))) {
                        report(node, language(msg::predicate_operands));
                        return {};
                    }
                    pending_predicates.insert(node.index);
                    return { boolean, prvalue };
                }
                if (call.instruction == instruction_kind::use_register) return bind_register_request(call);
                if (call.instruction == instruction_kind::choose) {
                    if (call.arguments.size() != 1) {
                        report(node, language(msg::argument_count, "target.choose", "1", std::to_string(call.arguments.size())));
                        return {};
                    }
                    const auto count = call.arguments.front();
                    if (!require_type(count, integer, argument_position{ 1 })) return {};
                    const auto value = expression(count).converted_constant();
                    if (const auto* n = std::get_if<std::int32_t>(&value); n && *n <= 0) {
                        report(count, language(msg::machine_choice_count));
                        return {};
                    }
                    return { integer, prvalue };
                }
                if (call.instruction == instruction_kind::supports) {
                    if (call.arguments.size() != 1) {
                        report(node, language(msg::argument_count, "target.supports", "1", std::to_string(call.arguments.size())));
                        return {};
                    }
                    const auto type = machine::cpu_feature_type(context, machine_body->machine_target);
                    const auto argument = expression(call.arguments.front()).type;
                    if (argument == error) return {};
                    if (!is_enum_type(type) || argument != type) {
                        report(node, language(msg::machine_feature_type, machine_body->machine_target));
                        return {};
                    }
                    return { boolean, prvalue };
                }
                if (call.instruction == instruction_kind::emit) {
                    if (machine_body->selects_instructions()) {
                        report(node, language(msg::machine_selection_emit));
                        return {};
                    }
                    if (call.arguments.size() != 1) {
                        report(node, language(msg::argument_count, "emit", "1", std::to_string(call.arguments.size())));
                        return {};
                    }
                    const auto& value = expression(call.arguments.front());
                    if (call.word_bits && value.type != error && (!is_integer(value.type) || (!std::holds_alternative<std::monostate>(value.constant) &&
                        std::holds_alternative<std::monostate>(resize_integer(value.constant, integer_type(call.word_bits, true)))))) {
                        report(node, language(msg::machine_encoding, machine_body->name.text(source)));
                    }
                    return { void_type, prvalue };
                }
                if (call.instruction == instruction_kind::fence) return bind_fence(call);
                if (machine_body) {
                    const auto type = machine::lookup_record(context, machine_body->machine_target, call.name.text(source));
                    if (is_machine_record(type)) return construct_record(type, call);
                    const auto target = resolve_machine_call(node, call);
                    if (!target) return {};
                    file.bindings.emplace(node.index, *target);
                }
                auto id = file.symbol_for(node);
                if (!id) {
                    bool ambiguous = false;
                    const auto path = path_name(call.name.text(source));
                    const bool record_template = target.templates && target.templates->has_record(file.scope, path);
                    const auto type = record_template ? target.templates->construct(target, call, bindings)
                                                      : bindings && bindings->types.contains(path) ? bindings->types.at(path)
                                                      : context.declarations.resolve(file.scope, path, ambiguous);
                    if (const auto scalar = context.declarations.scalar(file.scope, path_name(call.name.text(source)))) {
                        const auto& named = context.declarations.scalars[*scalar];
                        if (!named.distinct() || !call.template_arguments.empty()) {
                            report(node, language(msg::scalar_usage));
                            return {};
                        }
                        if (call.arguments.size() != 1) {
                            report(node, language(msg::argument_count, named.name, "1", std::to_string(call.arguments.size())));
                            return {};
                        }
                        const auto arg = call.arguments.front();
                        if (!require_type(arg, named.base, argument_position{ 1 })) return {};
                        bound_expression value{ named.base, prvalue, expression(arg).converted_constant() };
                        value.scalar = scalar;
                        return value;
                    }
                    if (is_struct_type(type) || is_class_type(type)) {
                        if (!require_complete(node, type)) return {};
                        const auto& record = context.declarations.native_definition(type);
                        if (record.cpp_object() && record.file_index != file.scope.file_index) {
                            // Resolve a typed factory like a static method, including
                            // template deduction, overloads, unsafe and throws checks.
                            const auto arity = std::to_string(call.arguments.size());
                            const auto factory = context.functions.find(method_key(record.name, "_cpp_construct" + arity));
                            // Keep the requested specialization even if a
                            // previous pass already provided another factory.
                            file.record_constructors.emplace(node.index, type);
                            if (factory == context.functions.end()) {
                                report(node, language(msg::cpp_constructor, record.name, arity));
                                return {};
                            }
                            file.bindings.insert_or_assign(node.index, factory->second);
                            return bind_call(node, call, pending);
                        }
                        if (record_template) file.record_constructors.emplace(node.index, type);
                        if (record.vector_element != error) {
                            const auto allocator = record.vector_allocator;
                            const bool stateful = !context.declarations.native_definition(allocator).fields.empty();
                            if (call.arguments.size() > 1 || (stateful && call.arguments.empty()) ||
                                !target.templates->prepare_vector(target, call.name, type)) {
                                report(node, language(msg::vector_allocator));
                                return {};
                            }
                            if (!call.arguments.empty() && !require_type(call.arguments.front(), allocator, argument_position{ 1 }))
                                return {};
                            return { type, prvalue };
                        }
                        if (record.is_union) {
                            report(node, language(msg::union_fields));
                            return {};
                        }
                        if (record.opaque_class) {
                            report(node, language(msg::opaque_constructor, record.name));
                            return {};
                        }
                        if (!record_template && !call.template_arguments.empty()) report(node, language(msg::not_template, record.name));
                        if (record.span_pointer != error && call.arguments.size() == 1) {
                            const auto array = call.arguments.front();
                            const auto input = expression(array).type;
                            const auto access = place(array);
                            if (!is_fixed_array(input) || fixed_element(input) != pointee(record.span_pointer) ||
                                !access || (*access & ~qualifiers(record.span_pointer))) {
                                report(array, language(msg::invalid_borrow));
                                return {};
                            }
                            if (!points_to_const(record.span_pointer)) require_mutable_receiver(array);
                            std::get<call_expression>(file.syntax.tree.nodes[node.index].value).instruction = instruction_kind::span_array;
                            return { type, prvalue };
                        }
                        // Preserve the original one-argument std.build constructors.
                        // Materialize the default just like an omitted function argument.
                        if (call.arguments.size() == 1 && record.fields.size() == 2 &&
                            (record.name == "std.build.project" || record.name == "std.build.library") &&
                            record.fields[1].second == type_symbol::string) {
                            auto& bound = std::get<call_expression>(file.syntax.tree.nodes[node.index].value);
                            bound.arguments.push_back(file.syntax.tree.append_default(call.name, default_argument{}));
                            bound.evaluation_order = { 0, 1 };
                            bound.defaults_used = 1;
                            file.expressions.emplace_back(bound_expression{ type_symbol::string, prvalue,
                                std::make_shared<const std::string>("0.1.0") });
                        }
                        if (record.fields.size() != call.arguments.size()) {
                            report(node, language(msg::argument_count, record.name, std::to_string(record.fields.size()), std::to_string(call.arguments.size())));
                            return {};
                        }
                        auto fields = std::make_shared<array_value>();
                        bool constant = is_struct_type(type) && record.span_pointer == error;
                        for (std::size_t i = 0; i < call.arguments.size(); ++i) {
                            const auto arg = call.arguments[i];
                            const auto field_type = record.fields[i].second;
                            if (is_fixed_array(field_type)) {
                                pending_inline_arrays.erase(arg.index);
                                const auto* literal = std::get_if<array_expression>(&nodes[arg.index].value);
                                if (!literal || literal->elements.size() != fixed_length(field_type)) {
                                    report(arg, language(msg::fixed_length));
                                    return {};
                                }
                                auto& array = expression(arg);
                                array.type = field_type;
                                auto items = std::make_shared<array_value>();
                                bool known = true;
                                for (const auto item : literal->elements) {
                                    auto& value = expression(item);
                                    value.conversion = implicit_conversion::identity;
                                    known &= require_type(item, fixed_element(field_type), msg::initializer);
                                    items->elements.push_back(value.converted_constant());
                                    known &= !std::holds_alternative<std::monostate>(items->elements.back());
                                }
                                array.constant = known ? constant_value{ items } : constant_value{};
                            } else {
                                constant &= require_type(arg, field_type, argument_position{ i + 1 });
                            }
                            if (!constant) continue;
                            fields->elements.push_back(expression(arg).converted_constant());
                            constant = !std::holds_alternative<std::monostate>(fields->elements.back());
                        }
                        if (constant) return { type, prvalue, std::move(fields) };
                        return { type, prvalue };
                    }
                    const auto found = instruction_candidates.find(node.index);
                    if (found == instruction_candidates.end()) return {};
                    if (!call.template_arguments.empty()) {
                        report(node, language(msg::not_template, call.name.text(source)));
                        return {};
                    }
                    return machine::bind_instruction_call(context, file, node, call, found->second);
                }

                if (!machine_body && !context.overloads.empty()) {
                    if (const auto group = context.function_overloads(*id); !group.empty()) {
                        id = select_overload(node, group, pending);
                        if (!id) {
                            const auto& arguments = std::get<call_expression>(nodes[node.index].value).arguments;
                            for (const auto& range : pending) {
                                file.function_addresses.erase(range.expression.index);
                                file.expressions[arguments[range.argument].index] = bound_expression{};
                            }
                            file.bindings.erase(node.index);
                            return {};
                        }
                        file.bindings.insert_or_assign(node.index, *id);
                    }
                }
                if (!pending.empty()) bind_callable_arguments(node, *id, pending);
                return bind_direct_call(node, std::get<call_expression>(nodes[node.index].value), *id);
            }

            bound_expression bind_direct_call(node_id node, const call_expression& call, symbol_id primary) {
                std::optional<symbol_id> id = primary;
                if (!machine_body && !match_arguments(node, call, primary)) return {};
                // A failed deduction must not leave unfilled argument slots in
                // the recovered tree. Later analyses still walk invalid calls.
                auto failed_call = [&]() -> bound_expression {
                    auto& failed = std::get<call_expression>(file.syntax.tree.nodes[node.index].value);
                    if (!failed.evaluation_order.empty()) failed.restore_arguments();
                    return {};
                };
                // Interface lookup has already specialized both receiver and method.
                const bool specialized = target.templates && context.function_syntax(*id).interface_default;
                if (!specialized && target.templates && !context.function_syntax(*id).patterns.empty()) {
                    // Evaluating a constraint may append a predicate body in this
                    // very file. Do not retain a reference into the syntax vector.
                    const auto request = call;
                    if (target.probing()) {
                        auto probe = target.templates->probe_call(target, request, *id, bindings);
                        nodes = file.syntax.tree.nodes;
                        return probe;
                    }
                    id = target.templates->instantiate(target, request, *id, bindings);
                    nodes = file.syntax.tree.nodes;
                    if (!id) {
                        file.bindings.erase(node.index);
                        return failed_call();
                    }
                    file.bindings.insert_or_assign(node.index, *id);
                } else if (!specialized && !call.template_arguments.empty()) {
                    report(node, language(msg::not_template, call.name.text(source)));
                    return failed_call();
                }
                return bind_selected_call(std::get<call_expression>(file.syntax.tree.nodes[node.index].value), primary, *id);
            }

            bound_expression bind_selected_call(call_expression& call, symbol_id primary, symbol_id selected) {
                if (call.defaults_used) supply_defaults(call, primary, selected);
                const auto& function = std::get<function_symbol>(context[selected].value);
                const auto count = std::min(call.arguments.size(), function.parameters.size());
                for (std::size_t i = 0; i < count; ++i) {
                    const auto index = machine_body ? context.function_syntax(selected).parameter_index(i) : i;
                    const auto& parameter = std::get<parameter_symbol>(context[function.parameters[index]].value);
                    // Keep a register request symbolic until allocation.
                    if (machine_body && expression(call.arguments[i]).type == machine_operand &&
                        machine::lookup_register_array(context, machine_body->machine_target, context.function_syntax(selected).parameters[index].machine_type)) continue;
                    if (call.method && i == 0) {
                        const auto arg = call.arguments.front();
                        if (context.function_syntax(selected).extension && !is_class_type(parameter.type)) {
                            const auto& actual = expression(arg);
                            if (actual.type != parameter.type || actual.scalar != context[function.parameters[index]].scalar)
                                report(arg, language(msg::template_conflict, "this",
                                    type_name(actual.type, actual.scalar), type_name(parameter.type, context[function.parameters[index]].scalar)));
                            continue;
                        }
                        const auto owner = receiver_owner(arg);
                        const auto cv = place(arg);
                        const bool object = is_class_type(parameter.type);
                        if ((!object && (!cv || (*cv & 2))) || expression(arg).type != parameter.type) {
                            report(arg, language(msg::invalid_borrow));
                            continue;
                        }
                        const bool read_only = object ? owner && context.function_syntax(*owner).receiver_access == borrow_kind::view
                                                      : (*cv & 1) != 0;
                        file.receiver_calls.push_back({ selected, owner, call.name, read_only });
                        continue;
                    }
                    if (parameter.borrow != borrow_kind::none) {
                        if (parameter.borrow == borrow_kind::mut) require_mutable_receiver(call.arguments[i]);
                        const auto cv = place(call.arguments[i]);
                        if (expression(call.arguments[i]).scalar || !cv || (*cv & 2) || (*cv && parameter.borrow == borrow_kind::mut) || expression(call.arguments[i]).type != parameter.type)
                            report(call.arguments[i], language(msg::invalid_borrow));
                        continue;
                    }
                    require_type(call.arguments[i], parameter.type, argument_position{ i + 1 - call.method }, context[function.parameters[index]].scalar);
                }
                bound_expression value{ function.return_type, prvalue };
                value.scalar = context[selected].scalar;
                value.noreturn = function.noreturn;
                return value;
            }

            std::optional<unsigned> bit_position(node_id node) {
                const auto& position = expression(node);
                if (position.type == error) return std::nullopt;
                if (!is_integer(position.type) || std::holds_alternative<std::monostate>(position.constant)) {
                    report(node, language(msg::constant_bit_position));
                    return std::nullopt;
                }
                // Every valid position fits in int. Keep out-of-range values
                // distinct from nonconstant positions for the interval diagnostic.
                const auto value = resize_integer(position.constant, integer);
                const auto* n = std::get_if<std::int32_t>(&value);
                return n && *n >= 0 ? static_cast<unsigned>(*n) : max_integer_width + 1;
            }

            bound_expression bind_interval(const unary_expression& unary, const bound_expression& operand) {
                const auto width = integer_width(operand.type);
                if (!width) {
                    report_invalid_operator(unary.operator_span, operand.type);
                    return {};
                }
                const auto begin = bit_position(unary.interval->begin);
                const auto end = bit_position(unary.interval->end);
                if (!begin || !end) return {};
                if (*begin >= *end || *end > width) {
                    file.binding_diagnostics.push_back({ unary.operator_span, language(msg::invalid_bit_interval, std::to_string(width)) });
                    return {};
                }
                const auto type = integer_type(*end - *begin, true);
                bound_operator op{ unary.operation, operand.type, type };
                op.bit_offset = *begin;
                return { type, prvalue, fold_unary(op, operand.constant), op };
            }

            bound_expression bind_cast(const unary_expression& unary, const bound_expression& operand) {
                const auto name = path_name(unary.operator_span.text(source));
                const auto type = resolve_storage(name);
                if (type == error) {
                    const auto message = invalid_integer_width(language, name, bindings);
                    file.binding_diagnostics.push_back({ unary.operator_span, message ? *message : language(msg::unknown_type, name) });
                    return {};
                }
                if (type == real && operand.type == real && distinct(operand.scalar))
                    return { real, prvalue, operand.constant, bound_operator{ unary.operation, real, real } };
                if (is_pointer(type) && is_integer(operand.type)) fit_constant(expression(unary.operand), usize_type);
                if ((is_pointer(type) && (operand.type == null_pointer || operand.type == usize_type ||
                     (is_pointer(operand.type) && !(qualifiers(operand.type) & ~qualifiers(type)) &&
                      (pointee(type) == pointee(operand.type) || pointee(type) == void_type ||
                       pointee(operand.type) == void_type || pointee(type) == integer_type(8, true))))) ||
                    (type == usize_type && is_pointer(operand.type))) {
                    return { type, prvalue, {}, bound_operator{ unary.operation, operand.type, type } };
                }
                if (!is_integer(type) || (!is_integer(operand.type) && operand.type != boolean)) {
                    file.binding_diagnostics.push_back({ unary.operator_span, language(msg::invalid_cast, spelling(operand.type), name) });
                    return {};
                }
                const bound_operator op{ unary.operation, operand.type, type };
                return { type, prvalue, fold_unary(op, operand.constant), op };
            }

            bound_expression bind_unary_expression(node_id node, const unary_expression& unary) {
                const auto& operand = expression(unary.operand);
                if (operand.type == error) return {};

                if (distinct(operand.scalar) && (unary.operation != token_kind::open_parenthesis ||
                    resolve_storage(path_name(unary.operator_span.text(source))) != operand.type)) {
                    report(unary.operand, language(msg::scalar_usage));
                    return {};
                }
                if (unary.operation == token_kind::ampersand && operand.scalar) {
                    report(unary.operand, language(msg::scalar_usage));
                    return {};
                }
                if (unary.operation == token_kind::ampersand) {
                    const auto cv = place(unary.operand);
                    if (cv && !(*cv & 1)) require_mutable_receiver(unary.operand);
                    const auto ptr = cv ? pointer_to(operand.type, *cv) : error;
                    if (ptr == error) report(unary.operand, language(msg::storage_required));
                    return { ptr, prvalue, {}, bound_operator{ unary.operation, operand.type, ptr } };
                }
                if (unary.operation == token_kind::star && is_pointer(operand.type) && pointee(operand.type) != void_type) {
                    const auto target = pointee(operand.type);
                    if (!require_complete(node, target)) return {};
                    return { target, lvalue, {}, bound_operator{ unary.operation, operand.type, target } };
                }
                if (unary.interval) return bind_interval(unary, operand);
                if (unary.operation == token_kind::dot) {
                    auto member = bind_member(node, operand, unary.operator_span);
                    if (is_struct_type(operand.type) && !place(unary.operand)) member.category = prvalue;
                    return member;
                }
                if (unary.operation == token_kind::open_parenthesis) return bind_cast(unary, operand);

                const auto operation = bind_unary(unary.operation, operand.type);
                if (!operation) {
                    report_invalid_operator(unary.operator_span, operand.type);
                    return {};
                }
                constant_value constant = fold_unary(*operation, operand.constant);
                if (unary.operation == token_kind::minus && operand.type == integer) {
                    const auto* literal = std::get_if<literal_expression>(&nodes[unary.operand.index].value);
                    if (literal && std::holds_alternative<std::uint64_t>(literal->value) && std::get<std::uint64_t>(literal->value) == minimum_magnitude) {
                        constant = std::numeric_limits<std::int32_t>::min();
                    }
                }
                return { operation->result_type, prvalue, std::move(constant), operation };
            }

            bound_expression bind_binary_expression(const binary_expression& binary) {
                auto& left = expression(binary.left);
                auto& right = expression(binary.right);
                if (left.type == error || right.type == error) return {};

                if (distinct(left.scalar) || distinct(right.scalar)) {
                    if (left.scalar != right.scalar || (binary.operation != token_kind::double_equals && binary.operation != token_kind::bang_equals)) {
                        file.binding_diagnostics.push_back({ binary.operator_span, language(msg::binary_operator, binary.operator_text(source),
                            type_name(left.type, left.scalar), type_name(right.type, right.scalar)) });
                        return {};
                    }
                    return { boolean, prvalue, fold_binary(binary.operation, left.constant, right.constant, remaining_concat_bytes),
                             bound_operator{ binary.operation, left.type, boolean } };
                }
                if (binary.operation == token_kind::coalesce && is_optional(left.type)) {
                    const auto type = element_type(left.type);
                    require_type(binary.right, type, msg::right_operand);
                    return { type, prvalue, {}, bound_operator{ binary.operation, left.type, type } };
                }
                if (!is_shift(binary.operation)) fit_integer_operands(left, right);
                if (binary.field_placement && is_unsigned_integer(left.type) && integer_width(left.type) < 32) {
                    require_type(binary.left, integer_type(32, true), msg::left_operand);
                }
                const auto operation = bind_binary(binary.operation, left.converted_type(), right.type);
                if (!operation) {
                    file.binding_diagnostics.push_back({ binary.operator_span, language(msg::binary_operator, binary.operator_text(source),
                        spelling(left.type), spelling(right.type)) });
                    return {};
                }
                if (native_memory(operation->operand_type)) {
                    if (is_pointer(operation->operand_type) && (binary.operation == token_kind::plus || binary.operation == token_kind::minus) &&
                        !require_complete(is_pointer(left.type) ? binary.left : binary.right, pointee(operation->operand_type))) return {};
                    bound_expression result{ operation->result_type, prvalue, {}, operation };
                    if (binary.operation != token_kind::double_equals && binary.operation != token_kind::bang_equals)
                        return result;
                    auto address = [](const bound_expression& value) -> std::optional<static_address> {
                        if (value.type == null_pointer) return static_address{};
                        if (const auto* pointer = std::get_if<static_address>(&value.constant)) return *pointer;
                        return {};
                    };
                    const auto a = address(left);
                    const auto b = address(right);
                    if (a && b) result.constant = (*a == *b) == (binary.operation == token_kind::double_equals);
                    return result;
                }
                require_type(binary.left, operation->operand_type, msg::left_operand);
                if (!is_shift(binary.operation)) require_type(binary.right, operation->operand_type, msg::right_operand);
                auto constant = fold_binary(binary.operation, left.converted_constant(), right.converted_constant(),
                                            remaining_concat_bytes);
                return { operation->result_type, prvalue, std::move(constant), operation };
            }

            bound_expression bind_assignment(const assignment_expression& assignment) {
                auto target_node = assignment.target;
                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[target_node.index].value))
                    target_node = group->expression;
                if (std::holds_alternative<name_expression>(nodes[target_node.index].value)) {
                    if (const auto binding = file.binding_for(target_node)) {
                        const auto* variable = std::get_if<variable_symbol>(&context[*binding].value);
                        if (variable && variable->alias() &&
                            !std::get<variable_declaration>(nodes[variable->declaration.index].value).explicit_alias) {
                            report(target_node, language(msg::readonly_variable, nodes[target_node.index].span.text(source)));
                            return {};
                        }
                    }
                }
                require_mutable_receiver(assignment.target);
                const auto id = file.symbol_for(assignment.target);
                const auto& syntax = nodes[assignment.target.index].value;
                const auto& field = expression(assignment.target).operation;
                if (!machine_body && std::holds_alternative<qualified_name_expression>(syntax) &&
                    field && is_class_type(field->operand_type)) {
                    if (!id || context.declarations.native_definition(field->operand_type).access.at(field->field_index) == field_access::val) {
                        report(assignment.target, language(msg::class_field));
                        return {};
                    }
                } else if (machine_body && std::holds_alternative<qualified_name_expression>(syntax)) {
                    const auto& access = expression(assignment.target);
                    if (access.type == error) return {};
                    if (!id || !access.operation || !is_machine_record(access.operation->operand_type)) {
                        report(assignment.target, language(msg::machine_record_path));
                        return {};
                    }
                    const auto& record = context.record(access.operation->operand_type);
                    const auto& field = record.syntax.fields.at(access.operation->field_index);
                    if (field.read_only) {
                        report(assignment.target, language(msg::machine_record_readonly, field.id.text));
                        return {};
                    }
                    const auto* variable = std::get_if<variable_symbol>(&context[*id].value);
                    if (!variable || variable->read_only) {
                        report(assignment.target, language(msg::machine_record_path));
                        return {};
                    }
                    if (access.type == register_value && assignment.operation == token_kind::equals) {
                        if (!require_record_register(field, assignment.value)) return {};
                        return { register_value, lvalue };
                    }
                } else if (const auto* item = std::get_if<subscript_expression>(&syntax);
                           !item || context.declarations.vector_element(expression(item->array).type) == error) {
                    const auto cv = place(assignment.target);
                    if (!cv || (*cv & 1) || is_fixed_array(expression(assignment.target).type)) {
                        report(assignment.target, language(msg::readonly_variable, nodes[assignment.target.index].span.text(source)));
                        return {};
                    }
                }

                const auto destination = expression(assignment.target).type;
                if (is_class_type(destination) && std::holds_alternative<name_expression>(nodes[target_node.index].value)) {
                    if (const auto slot = file.symbol_for(target_node); slot && &context.files[slot->file_index] == &file) {
                        if (auto* variable = std::get_if<variable_symbol>(&file.symbols[slot->index].value))
                            variable->reassigned = true;
                    }
                }
                const auto source_type = expression(assignment.value).type;
                if (destination == error || source_type == error) return {};

                if (assignment.operation == token_kind::equals) {
                    const auto scalar = expression(assignment.target).scalar;
                    if (!require_type(assignment.value, destination, msg::assignment, scalar)) return {};
                    bound_expression result{ destination, lvalue };
                    result.scalar = scalar;
                    return result;
                }
                if (distinct(expression(assignment.target).scalar) || distinct(expression(assignment.value).scalar)) {
                    report(assignment.target, language(msg::scalar_usage));
                    return {};
                }

                const auto binary = compound_operation(assignment.operation);
                if (destination == integer_type(1) && id && context[*id].is_implicit_local()) {
                    // A signed one-bit range can only advance from -1 to 0.
                    // Its unit bit pattern is not a positive signed literal.
                    auto& step = expression(assignment.value);
                    step.constant = fold_integer_cast(step.constant, destination, 0);
                    step.type = destination;
                }
                if (!is_shift(binary)) fit_constant(expression(assignment.value), destination);
                const auto operation = bind_binary(binary, destination, expression(assignment.value).type);
                if (!operation || operation->result_type != destination) {
                    report_invalid_operator(assignment.operator_span, destination, source_type);
                    return {};
                }
                if (is_pointer(destination) && !require_complete(assignment.target, pointee(destination))) return {};
                if (!is_shift(binary) && !is_pointer(destination)) require_type(assignment.value, operation->operand_type, msg::right_operand);
                return { destination, lvalue, {}, operation };
            }
        };
    } // namespace

    void file_semantics::bind_defaults(symbol_id function) {
        auto& nodes = file.syntax.tree.nodes;
        if (file.expressions.size() < nodes.size()) file.expressions.resize(nodes.size());
        semantic_binder(*this, nodes, nullptr).bind_defaults(function);
    }

    void file_semantics::bind(std::span<const syntax_node> nodes, member_range member, const substitutions* bindings,
                              std::optional<node_id> through) {
        if (file.expressions.size() < nodes.size()) {
            file.expressions.resize(nodes.size());
        }
        semantic_binder(*this, nodes, bindings).bind(member, through.value_or(member.root));
    }
} // namespace mamba::detail
