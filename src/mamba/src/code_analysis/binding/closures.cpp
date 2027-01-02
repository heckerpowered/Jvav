#include <code_analysis/binding/operations.h>
#include <code_analysis/binding/closures.h>
#include <code_analysis/binding/namespaces.h>
#include <code_analysis/flow/lowering.h>
#include <messages.h>

namespace mamba::detail {
    namespace {
        using enum type_symbol;

        type_symbol binding_type(const symbol& binding) {
            if (const auto* param = std::get_if<parameter_symbol>(&binding.value)) return param->type;
            if (const auto* var = std::get_if<variable_symbol>(&binding.value)) return var->type.value_or(error);
            return error;
        }

        bool can_capture(const compilation_context& context, type_symbol type, bool retain_handles = false) {
            const auto& declarations = context.declarations;
            type = optional_base(type);
            if (retain_handles && ((is_text(type) && !is_string_view(type)) || is_array_type(type))) return true;
            if (is_class_type(type)) {
                const auto& record = declarations.native_definition(type);
                // Synchronization handles retain the same shared state across workers.
                return !record.opaque_class && (retain_handles || model(context, record, "handle_policy") == "shared");
            }
            if (is_struct_type(type)) {
                const auto& definition = declarations.native_definition(type);
                // A local closure can retain class handles through ordinary
                // record storage. User-defined copying and reference bindings stay excluded.
                if (definition.deferred || definition.recursive || definition.is_union || declarations.contains_reference(type) || declarations.is_data_enum(type)) return false;
                if (declarations.indirect_result(type) && (!retain_handles || definition.hierarchy() || definition.erased() ||
                    definition.has_destructor || definition.copy != special_member::implicit || definition.move != special_member::implicit)) return false;
                return std::ranges::all_of(definition.fields, [&](const auto& field) { return can_capture(context, field.second, retain_handles); });
            }
            return is_descriptor(type) || type == boolean || is_enum_type(type) || (has_native_scalar_layout(declarations.representation(type)) && !is_pointer(type));
        }

        void bind_receiver(file_semantics& owner, node_id node, const function_signature* expected) {
            auto& file = owner.file;
            auto& closure = file.closures.at(node.index);
            if (expected && expected->receiver && !closure.receiver) {
                const auto type = expected->parameters.front();
                const auto& syntax = owner.context.function_syntax(closure.function);
                if (type == error) file.binding_diagnostics.push_back({ syntax.name, file.syntax.language(msg::lambda_context, "this") });
                const bool reuse = implicit_receiver_slot(syntax, *expected);
                if (!reuse) file.symbols.push_back({ "this", { syntax.name.offset, 0 }, parameter_symbol{ closure.function, type } });
                auto& parameters = std::get<function_symbol>(file.symbols[closure.function.index].value).parameters;
                if (!reuse) parameters.insert(parameters.begin(), symbol_id{ closure.function.file_index, file.symbols.size() - 1 });
                const auto id = parameters.front();
                auto& binding = file.symbols[id.index];
                binding.name = "this";
                auto& parameter = std::get<parameter_symbol>(binding.value);
                parameter.type = type;
                parameter.implicit_borrow = is_class_type(type);
                closure.receiver = id;

                // Name binding precedes contextual typing. A method enclosing
                // this closure may already have supplied a provisional this.
                const auto& lambda = std::get<lambda_expression>(file.syntax.tree[node].value);
                std::erase_if(closure.captures, [&](const closure_capture& capture) {
                    if (owner.context[capture.source].name != "this") return false;
                    visit_closure_bindings(file, file.syntax.tree.nodes, lambda, [&](symbol_id& use) {
                        if (use == capture.parameter) use = id;
                    });
                    std::erase(parameters, capture.parameter);
                    return true;
                });
            }

            if (!closure.receiver) return diagnose_unresolved_names(owner, closure);
            auto& nodes = file.syntax.tree.nodes;
            const auto id = *closure.receiver;
            for (const auto use : closure.receiver_uses) {
                auto& syntax = nodes[use.index];
                if (auto* call = std::get_if<call_expression>(&syntax.value)) {
                    if (file.bindings.contains(use.index)) {
                        const auto type = std::get<parameter_symbol>(file.symbols[id.index].value).type;
                        const auto name = call->name.text(owner.source);
                        auto declares = [&](const auto& methods) {
                            const auto group = methods.find(type);
                            return group != methods.end() && group->second.contains(name);
                        };
                        if (!declares(owner.context.methods) && !declares(owner.context.method_templates)) {
                            if (!is_native_type(type)) continue;
                            const auto key = method_key(owner.context.declarations.native_definition(type).name, name);
                            const auto found = owner.context.functions.find(key);
                            if (found == owner.context.functions.end() || !owner.context.function_syntax(found->second).has_receiver()) continue;
                        }
                        file.bindings.erase(use.index);
                    }
                    const auto candidate = *call->implicit_receiver;
                    if (!call->method) call->arguments.insert(call->arguments.begin(), candidate);
                    call->method = true;
                    call->instruction = instruction_kind::none;
                    file.bindings.insert_or_assign(candidate.index, id);
                } else {
                    if (std::holds_alternative<name_expression>(syntax.value) && syntax.span.text(owner.source) != "this")
                        syntax.value = qualified_name_expression{ {}, syntax.span.offset, syntax.span };
                    file.bindings.insert_or_assign(use.index, id);
                }
            }
        }

        type_symbol parameter_type(const compilation_context& context, type_symbol type, std::size_t position) {
            const auto callable = context.declarations.callable_type(type);
            if (callable == error) return error;
            const auto& params = context.declarations.signature(callable).parameters;
            return position < params.size() ? params[position] : error;
        }
    }

    void diagnose_unresolved_names(file_semantics& owner, const closure_info& closure) {
        auto& file = owner.file;
        for (const auto use : closure.receiver_uses) {
            const auto& syntax = file.syntax.tree[use];
            const auto* call = std::get_if<call_expression>(&syntax.value);
            if (call && file.bindings.contains(use.index)) continue;
            if (call && !call->method && !call->global && !call->arguments.empty() && !call->name.text(owner.source).contains('.')) {
                owner.pending_adl.insert(use.index);
                continue;
            }
            const auto site = call ? call->name : syntax.span;
            file.binding_diagnostics.push_back({ site, file.syntax.language(call ? msg::undeclared_function : msg::undeclared_name, site.text(owner.source)) });
            file.binding_diagnostics.back().detail = call ? binding_diagnostic::unknown_name::function : binding_diagnostic::unknown_name::value;
        }
    }

    expression_contexts collect_destinations(const file_semantics& owner, std::span<const syntax_node> nodes, std::size_t first, node_id last,
                                             std::optional<node_id> discarded_return) {
        const auto& file = owner.file;
        expression_contexts result;
        result.first = first;
        std::unordered_map<std::size_t, value_destination> loop_results;
        std::unordered_set<std::size_t> yielded;
        auto discard = [&](node_id child) {
            while (child.index < nodes.size()) {
                if (const auto* group = std::get_if<parenthesized_expression>(&nodes[child.index].value)) {
                    child = group->expression;
                    continue;
                }
                if (const auto* chain = std::get_if<unary_expression>(&nodes[child.index].value); chain && chain->operation == token_kind::safe_chain) {
                    child = chain->operand;
                    continue;
                }
                if (std::holds_alternative<assignment_expression>(nodes[child.index].value))
                    result.discarded_expressions.insert(child.index);
                const auto* binary = std::get_if<binary_expression>(&nodes[child.index].value);
                if (!binary || binary->operation != token_kind::coalesce) break;
                result.discarded_expressions.insert(child.index);
                child = binary->right;
            }
        };
        const bool addresses = !file.function_addresses.empty() && !owner.context.overloads.empty();
        auto overloaded = [&](node_id node) {
            if (!addresses) return false;
            const auto it = file.function_addresses.find(node.index);
            return it != file.function_addresses.end() && !owner.context.function_overloads(it->second).empty();
        };
        for (auto i = last.index + 1; i > first;) {
            const node_id node{ --i };
            const auto& syntax = nodes[i].value;
            auto record = [&](node_id child, value_destination destination) {
                if (child.index >= nodes.size()) return;
                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[child.index].value)) child = group->expression;
                const auto& value = nodes[child.index].value;
                if (child.index < first || child.index > last.index) return;
                const auto* name = std::get_if<name_expression>(&value);
                const auto* path = std::get_if<qualified_name_expression>(&value);
                if ((path && path->contextual_enum()) || (name && name->declared_argument) || std::holds_alternative<call_expression>(value) || std::holds_alternative<lambda_expression>(value) || overloaded(child) ||
                    std::holds_alternative<match_statement>(value) || std::holds_alternative<control_expression>(value) ||
                    std::holds_alternative<try_expression>(value) || std::holds_alternative<array_expression>(value)) {
                    // Node IDs are dense within the current body. Allocate only
                    // if an expression actually receives a contextual type.
                    if (result.values.empty()) result.values.resize(last.index + 1 - first);
                    auto& slot = result.values[child.index - first];
                    if (!slot) slot = destination;
                }
            };
            const auto* lambda = std::get_if<lambda_expression>(&syntax);
            if (lambda || overloaded(node)) {
                const auto begin = lambda ? lambda->body.index + 1 - lambda->body_nodes : i;
                auto& range = result.callables.emplace_back(begin, node, std::nullopt);
                if (const auto* found = result.destination(node); found && !found->array_depth &&
                    !std::holds_alternative<match_statement>(nodes[found->parent.index].value)) {
                    range.destination = found->parent;
                    range.argument = found->argument;
                }
                i = begin;
            } else if (const auto* variable = std::get_if<variable_declaration>(&syntax)) record(variable->initializer, { node });
            else if (const auto* statement = std::get_if<expression_statement>(&syntax)) {
                if (!yielded.contains(statement->expression.index)) discard(statement->expression);
            } else if (const auto* exit = std::get_if<return_statement>(&syntax); exit && exit->expression) {
                if (discarded_return && discarded_return->index == i) discard(*exit->expression);
                record(*exit->expression, { node });
            } else if (const auto* assign = std::get_if<assignment_expression>(&syntax)) record(assign->value, { node });
            else if (const auto* binary = std::get_if<binary_expression>(&syntax)) {
                if (binary->operation == token_kind::coalesce) {
                    if (!result.discarded_expressions.contains(i)) record(binary->right, { node });
                } else {
                    record(binary->left, { node, 0 });
                    record(binary->right, { node, 1 });
                }
            } else if (const auto* branch = std::get_if<if_statement>(&syntax)) record(branch->condition, { node });
            else if (const auto* loop = std::get_if<while_statement>(&syntax)) record(loop->condition, { node });
            else if (const auto* loop = std::get_if<do_while_statement>(&syntax)) record(loop->condition, { node });
            else if (const auto* loop = std::get_if<for_statement>(&syntax)) {
                record(loop->condition, { node });
                discard(loop->update);
            } else if (const auto* exit = std::get_if<break_statement>(&syntax); exit && exit->expression) {
                if (const auto loop = file.loop_targets.find(i); loop != file.loop_targets.end()) {
                    const auto destination = loop_results.find(loop->second.index);
                    if (destination != loop_results.end()) record(*exit->expression, destination->second);
                }
            } else if (const auto* cast = std::get_if<unary_expression>(&syntax); cast && cast->operation == token_kind::open_parenthesis &&
                     (cast->cast == cast_kind::convert || cast->cast == cast_kind::checked)) {
                auto operand = cast->operand;
                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[operand.index].value)) operand = group->expression;
                if (overloaded(operand) || std::holds_alternative<lambda_expression>(nodes[operand.index].value))
                    record(operand, { node });
            } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                for (std::size_t j = 0; j < call->arguments.size(); ++j) record(call->arguments[j], { node, j });
            } else if (const auto* choice = std::get_if<match_statement>(&syntax); choice && choice->form == match_form::value) {
                for (const auto& arm : choice->arms) record(arm.body, { node });
                if (choice->fallback) record(*choice->fallback, { node });
            } else if (const auto* block = std::get_if<control_expression>(&syntax); block && block->kind == control_kind::block) {
                // A block's final expression supplies its value even when
                // the surrounding expression has no expected type.
                const auto* destination = result.destination(node);
                for (auto site : block_results(nodes, block->statement)) {
                    yielded.insert(site);
                    const auto* lambda = std::get_if<lambda_expression>(&nodes[site].value);
                    if (destination && !(lambda && lambda->deferred)) record({ site }, *destination);
                }
            } else if (const auto* found = result.destination(node)) {
                auto destination = *found;
                if (const auto* attempt = std::get_if<try_expression>(&syntax); attempt && attempt->kind == try_kind::value) {
                    record(attempt->body, destination);
                    for (const auto& arm : attempt->handlers) record(arm.body, destination);
                } else if (const auto* loop = std::get_if<control_expression>(&syntax); loop && loop->kind == control_kind::loop) {
                    loop_results.emplace(loop->statement.index, destination);
                } else if (const auto* array = std::get_if<array_expression>(&syntax)) {
                    ++destination.array_depth;
                    for (auto item : array->elements) record(item, destination);
                }
            }
        }
        return result;
    }

    type_symbol destination_type(const file_semantics& owner, std::span<const syntax_node> nodes, node_id parent, std::size_t argument, type_symbol result) {
        const auto& file = owner.file;
        const auto& context = owner.context;
        const auto& syntax = nodes[parent.index].value;
        if (std::holds_alternative<return_statement>(syntax)) return result;
        if (std::holds_alternative<if_statement>(syntax) || std::holds_alternative<while_statement>(syntax) ||
            std::holds_alternative<do_while_statement>(syntax) || std::holds_alternative<for_statement>(syntax)) return boolean;
        if (const auto* binary = std::get_if<binary_expression>(&syntax); binary && binary->operation == token_kind::coalesce) {
            const auto* left = file.expression_for(binary->left);
            return left ? fallback_type(left->type) : error;
        }
        if (const auto* assign = std::get_if<assignment_expression>(&syntax)) {
            const auto* value = file.expression_for(assign->target);
            return value ? value->type : error;
        }
        const auto id = file.symbol_for(parent);
        if (std::holds_alternative<variable_declaration>(syntax)) return id ? binding_type(context[*id]) : error;
        const auto& call = std::get<call_expression>(syntax);
        if (call.invoke_value && argument) {
            const auto* target = file.expression_for(call.arguments.front());
            return target ? parameter_type(context, target->type, argument - 1) : error;
        }
        if (const auto it = file.indirect_calls.find(parent.index); it != file.indirect_calls.end() && it->second.binding)
            return parameter_type(context, optional_base(binding_type(context[*it->second.binding])), argument);
        if (!id) {
            if (call.method && argument) {
                const auto* receiver = file.expression_for(call.arguments.front());
                if (!receiver) return error;
                const auto payload = optional_base(receiver->type);
                const auto record = is_struct_pointer(payload) ? pointee(payload) : payload;
                if (!is_native_type(record)) return error;
                for (const auto& [name, type] : context.declarations.native_definition(record).fields)
                    if (name == call.name.text(owner.source)) return parameter_type(context, optional_base(type), argument - 1);
                return error;
            }
            if (call.invoke_value || call.method || call.instruction != instruction_kind::none) return error;
            bool ambiguous = false;
            const auto type = context.declarations.resolve(file.scope, path_name(call.name.text(owner.source)), ambiguous);
            if (ambiguous || !is_native_type(type)) return error;
            const auto& fields = context.declarations.native_definition(type).fields;
            if (call.is_trailing_lambda(argument)) return fields.empty() ? error : fields.back().second;
            const auto positional = call.positional_count();
            if (argument >= positional) {
                const auto name = call.labels[argument - positional].text(owner.source);
                for (const auto& field : fields)
                    if (field.first == name) return field.second;
                return error;
            }
            return argument < fields.size() ? fields[argument].second : error;
        }
        const auto* fn = std::get_if<function_symbol>(&context[*id].value);
        if (!fn) return error;
        if (call.is_trailing_lambda(argument))
            return fn->parameters.empty() ? error : binding_type(context[fn->parameters.back()]);
        const auto positional = call.positional_count();
        if (argument >= positional) {
            const auto label = call.labels[argument - positional].text(owner.source);
            for (auto param : fn->parameters)
                if (context[param].name == label) return binding_type(context[param]);
            return error;
        }
        return argument < fn->parameters.size() ? binding_type(context[fn->parameters[argument]]) : error;
    }

    function_signature bind_lambda_parameters(file_semantics& owner, node_id node, std::optional<function_signature> expected, bool concrete) {
        auto& file = owner.file;
        const auto& context = owner.context;
        const auto& declarations = context.declarations;
        const auto& lambda = std::get<lambda_expression>(file.syntax.tree[node].value);
        if (lambda.implicit_parameters && expected && expected->parameters.size() == 1 + std::size_t(expected->receiver)) {
            auto& syntax = std::get<function_declaration>(file.syntax.tree.mutable_node(lambda.declaration).value);
            if (syntax.parameters.empty()) {
                // An unused it still occupies the argument slot in the callback ABI.
                const auto function = file.closures.at(node.index).function;
                const source_span site{ syntax.name.offset, 0 };
                file.syntax.tree.remember(lambda.declaration);
                syntax.parameters.push_back({ site, {} });
                file.symbols.push_back({ "it", site, parameter_symbol{ function, error } });
                auto& parameters = std::get<function_symbol>(file.symbols[function.index].value).parameters;
                parameters.insert(parameters.begin(), symbol_id{ function.file_index, file.symbols.size() - 1 });
            }
        }
        // A short method block reserves an implicit "it". A zero-argument
        // destination needs no slot unless the body actually used that name.
        if (expected && expected->parameters.empty()) {
            auto& syntax = std::get<function_declaration>(file.syntax.tree.mutable_node(lambda.declaration).value);
            auto& fn = std::get<function_symbol>(file.symbols[file.closures.at(node.index).function.index].value);
            if (syntax.parameters.size() == 1 && !syntax.parameters.front().name.length && !fn.parameters.empty()) {
                bool used = false;
                visit_closure_bindings(file, file.syntax.tree.nodes, lambda, [&](symbol_id id) { used |= id == fn.parameters.front(); });
                if (!used) {
                    file.syntax.tree.remember(lambda.declaration);
                    syntax.parameters.clear();
                    fn.parameters.erase(fn.parameters.begin());
                }
            }
        }
        bind_receiver(owner, node, expected ? &*expected : nullptr);
        const auto& closure = file.closures.at(node.index);
        const auto& fn = std::get<function_symbol>(context[closure.function].value);
        const auto& syntax = context.function_syntax(closure.function);
        auto report = [&](source_span site, auto message, auto... args) {
            file.binding_diagnostics.push_back({ site, file.syntax.language(message, args...) });
        };
        const std::size_t offset = expected && expected->receiver && !implicit_receiver_slot(syntax, *expected);
        const auto expected_arity = expected ? expected->parameters.size() - offset : syntax.parameters.size();
        function_signature signature;
        signature.result = error;
        if (expected) {
            signature = std::move(*expected);
            if (expected_arity != syntax.parameters.size()) {
                report(syntax.name, msg::lambda_arity, std::to_string(expected_arity), std::to_string(syntax.parameters.size()));
                file.binding_diagnostics.back().detail = binding_diagnostic::lambda_arity{fn.declaration, expected_arity};
            }
        }
        signature.parameters.resize(syntax.parameters.size() + offset, error);
        for (std::size_t i = 0; i < syntax.parameters.size(); ++i) {
            auto& param = file.symbols[fn.parameters[i + offset].index];
            const auto& written = syntax.parameters[i];
            auto& parameter = std::get<parameter_symbol>(param.value);
            auto& type = parameter.type;
            auto& required = signature.parameters[i + offset];
            if (!written.type.length) {
                type = required;
                if (type == error && i < expected_arity) {
                    report(written.name, msg::lambda_context, param.name);
                    file.binding_diagnostics.back().detail = binding_diagnostic::lambda_parameter{written.name, error};
                }
            } else if (required != error && type != error && type != required) {
                report(written.type, msg::lambda_parameter, param.name, declarations.spelling(type), declarations.spelling(required));
                file.binding_diagnostics.back().detail = binding_diagnostic::lambda_parameter{written.name, required};
                required = error;
                continue;
            }
            if (type != error && !function_value_type(type)) {
                report(written.type, msg::function_type_invalid, written.type.text(owner.source));
                type = error;
            }
            // The callback ABI lends class arguments, including when the
            // parameter type was inferred from the destination signature.
            parameter.implicit_borrow = is_class_type(type);
            required = type;
        }
        for (const auto& capture : closure.captures) {
            const auto& original = context[capture.source];
            const auto type = binding_type(original);
            auto& copy = file.symbols[capture.parameter.index];
            copy.scalar = original.scalar;
            std::get<parameter_symbol>(copy.value).type = type;
            const auto* param = std::get_if<parameter_symbol>(&original.value);
            const auto* variable = std::get_if<variable_symbol>(&original.value);
            if ((variable && (variable->alias() || variable->restricted_view)) || (param && param->inline_block)) report(syntax.name, msg::address_escape);
            else if (param && (param->by_address() || param->borrow != borrow_kind::none)) report(syntax.name, msg::lambda_borrow, original.name);
            else if (type != error && !can_capture(context, type, lambda.deferred || signature.receiver || !concrete)) report(syntax.name, msg::lambda_capture, original.name, declarations.spelling(type));
        }
        return signature;
    }

    type_symbol concrete_lambda_type(file_semantics& owner, node_id node, type_symbol signature) {
        auto& context = owner.context;
        auto& declarations = context.declarations;
        const auto& closure = owner.file.closures.at(node.index);
        const auto& name = context[closure.function].name;
        if (const auto found = declarations.types.find(name); found != declarations.types.end()) return found->second;

        // The record must have its final layout before a surrounding generic
        // record is instantiated. A function-valued capture with unknown
        // producers still needs the later, flow-dependent closure layout.
        native_type record{ name, closure.function.file_index, node.index, {} };
        record.closure_environment = true;
        record.closure_signature = signature;
        record.deferred = std::get<lambda_expression>(owner.file.syntax.tree[node].value).deferred;
        record.final_ = true;
        auto append = [&](this auto& self, type_symbol type) -> bool {
            if (type == error || is_function_pointer(optional_base(type))) return false;
            if (is_struct_type(type) && !declarations.indirect_result(type)) {
                for (const auto& field : declarations.native_definition(type).fields)
                    if (!self(field.second)) return false;
            } else {
                record.fields.emplace_back("$" + std::to_string(record.fields.size()), type);
            }
            return true;
        };
        for (const auto& input : closure.captures) {
            const auto type = binding_type(context[input.parameter]);
            const auto& parameter = std::get<parameter_symbol>(context[input.parameter].value);
            if (parameter.reference) record.fields.emplace_back("$" + std::to_string(record.fields.size()), pointer_to(type));
            else if (!can_capture(context, type, record.deferred) || !append(type)) return signature;
        }
        if (record.deferred) {
            // Reserve the same handle slot before generic layout is fixed.
            // Single-use producers leave it empty and need no cache allocation.
            const auto result = declarations.signature(signature).result;
            native_type cache{ name + "$cache", record.file_index, node.index, {} };
            cache.closure_environment = true;
            cache.final_ = true;
            cache.fields.emplace_back("state", integer);
            cache.fields.emplace_back("failure", optional_of(exception_type));
            if (result != void_type && optional_of(result) != error) cache.fields.emplace_back("value", optional_of(result));
            cache.access.resize(cache.fields.size(), field_access::var);
            const auto handle = static_cast<type_symbol>(first_class_type + declarations.native_types.size());
            declarations.native_types.push_back(std::move(cache));
            record.fields.emplace_back("$cache", handle);
        }
        if (record.fields.empty()) record.fields.emplace_back("$empty", boolean);
        record.access.resize(record.fields.size(), field_access::val);
        const auto type = static_cast<type_symbol>(first_struct_type + declarations.native_types.size());
        declarations.native_types.push_back(std::move(record));
        declarations.native_types.back().layout = declarations.layout_of(type);
        declarations.types.emplace(name, type);
        return type;
    }

    void publish_closures(compilation_context& context, std::span<file_effects> effects) {
        for (auto& file : context.files) {
            auto& tree = file.syntax.tree;
            for (const auto& [index, closure] : file.closures) {
                const auto& lambda = std::get<lambda_expression>(tree.nodes[index].value);
                const auto id = closure.function;
                const auto& fn = std::get<function_symbol>(context[id].value);
                if (!file.expression_for({ index }) || fn.return_type == error) continue;
                context.functions.emplace(context[id].name, id);
                if (fn.return_type == void_type && context.function_syntax(id).expression_body) {
                    const auto last = std::get<block_statement>(tree[lambda.body].value).statements.back();
                    auto& statement = tree.nodes[last.index].value;
                    if (const auto* exit = std::get_if<return_statement>(&statement); exit && exit->expression)
                        statement = expression_statement{ *exit->expression };
                }
                if (!file.flow_for(lambda.declaration)) lower_function(file, tree.nodes, lambda.declaration);
                effects[id.file_index].collect(context, file, tree.nodes, { lambda.body.index + 1 - lambda.body_nodes, lambda.declaration });
            }
        }
    }
}
