#include <code_analysis/binding/evaluation.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/match.h>
#include <messages.h>

#include "incremental_analysis.h"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <utility>

namespace mamba::detail {
    bool view_summary::merge(const view_summary& other) {
        bool changed = false;
        for (auto index : other.returned) changed |= returned.insert(index).second;
        for (const auto& [target, inputs] : other.writes) {
            auto [entry, added] = writes.try_emplace(target);
            changed |= added;
            for (auto index : inputs) changed |= entry->second.insert(index).second;
        }
        return changed;
    }

    namespace {
        using key = std::size_t;
        using parameters = view_summary::parameters;
        using summary = view_summary;
        using summaries = view_summaries;

        // An empty set denotes static storage. A parameter of view type
        // names the caller's storage. An owning parameter is a local copy.
        struct loans {
            std::set<key> sources;
            bool temporary = false;
            bool invalid = false;
            key raw_end = SIZE_MAX; // Unsafe external storage is scoped to its block.

            bool merge(const loans& other) {
                const auto count = sources.size();
                const bool changed = (other.temporary && !temporary) || (other.invalid && !invalid) || other.raw_end < raw_end;
                raw_end = std::min(raw_end, other.raw_end);
                sources.insert(other.sources.begin(), other.sources.end());
                temporary |= other.temporary;
                invalid |= other.invalid;
                return changed || sources.size() != count;
            }
        };

        struct state {
            std::map<key, loans> views;
            // A previously created span would not depend on references added later.
            std::set<key> exposed_arrays;
            // Fresh construction sites distinguish independent objects. For
            // parameter passed by references the caller may have passed the same object.
            std::map<key, std::set<key>> handles;
        };

        bool merge(state& into, const state& from) {
            bool changed = false;
            for (auto id : from.exposed_arrays) changed |= into.exposed_arrays.insert(id).second;
            for (const auto& [id, value] : from.views) changed |= into.views[id].merge(value);
            for (const auto& [id, sites] : from.handles) {
                auto& seen = into.handles[id];
                for (auto site : sites) changed |= seen.insert(site).second;
            }
            return changed;
        }

        // Postorder indices put the end of an inner scope before its parent.
        struct lifetimes {
            std::map<key, key> ends;
            std::set<key> globals;

            explicit lifetimes(const compilation_unit_result& source) {
                const auto& tree = source.syntax.tree;
                auto local = [&](node_id declaration, key end) {
                    if (!std::holds_alternative<variable_declaration>(tree[declaration].value)) return;
                    if (auto id = source.symbol_for(declaration)) ends.emplace(id->index, end);
                };
                for (key i = 0; i < tree.nodes.size(); ++i) {
                    const auto& syntax = tree.nodes[i].value;
                    if (const auto* block = std::get_if<block_statement>(&syntax)) {
                        for (auto child : block->statements) local(child, i);
                    } else if (const auto* selection = std::get_if<match_statement>(&syntax)) {
                        if (selection->subject) local(*selection->subject, i);
                        for (const auto& arm : selection->arms)
                            for (auto field : arm.bindings) local(field, arm.body.index);
                    } else if (const auto* loop = std::get_if<for_statement>(&syntax)) {
                        local(loop->initializer, i);
                    } else if (std::holds_alternative<function_declaration>(syntax)) {
                        if (const auto id = source.symbol_for({ i })) {
                            const auto* fn = std::get_if<function_symbol>(&source.symbols[id->index].value);
                            if (fn) for (auto param : fn->parameters) ends[param.index] = i;
                        }
                    }
                }
                for (auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
                    if (std::holds_alternative<variable_declaration>(tree[member].value))
                        if (auto id = source.symbol_for(member)) globals.insert(id->index);
                }
            }

            key end(key id) const {
                if (globals.contains(id)) return SIZE_MAX;
                const auto found = ends.find(id);
                return found == ends.end() ? 0 : found->second;
            }
        };

        // Native byte spans, their data pointers and aggregates that store
        // either can carry a text storage dependency after an as_bytes() projection.
        bool carries_loan(const declaration_index& types, type_symbol type) {
            return contains_string_view(type) || types.contains_pointer(type);
        }

        bool writes_view(const parameter_symbol& param) {
            return param.borrow == borrow_kind::mut && param.by_address() && contains_string_view(param.type);
        }

        bool writes_views(const compilation_context& context, const function_symbol& function) {
            return std::ranges::any_of(function.parameters, [&](auto id) {
                return writes_view(std::get<parameter_symbol>(context[id].value));
            });
        }

        class view_checker {
            const compilation_context& context;
            const declaration_index& types;
            compilation_unit_result& source;
            const lifetimes& scopes;
            const summaries& results;
            const function_body file;
            const syntax_tree& tree;
            const function_symbol* function = nullptr;
            summary effects;
            loans active;
            std::set<key> reported;
            bool diagnose;
            std::optional<state> exceptional;

            // A block or loop expression has its own graph. A break or a
            // continue inside its operands can target a surrounding graph.
            struct graph_frame {
                const control_flow_graph& graph;
                graph_frame* outer;
                std::vector<std::optional<state>> entries;
                std::deque<key> pending;
                loans result;
                std::optional<state> failures;

                graph_frame(const control_flow_graph& graph, graph_frame* outer, state initial) :
                    graph(graph), outer(outer), entries(graph.blocks.size()), pending{graph.entry.index} {
                    entries[graph.entry.index] = std::move(initial);
                }

                void enqueue(block_id target, const state& values) {
                    auto& entry = entries[target.index];
                    if (!entry) entry = values;
                    else if (!merge(*entry, values)) return;
                    pending.push_back(target.index);
                }
            };
            graph_frame* frame = nullptr;

            void record_exception(const state& values) {
                if (exceptional) merge(*exceptional, values);
                else exceptional = values;
            }

            void error(node_id node, message_id<0> message) {
                if (diagnose && reported.insert(node.index).second)
                    source.binding_diagnostics.push_back({ tree[node].span, file.syntax.language(message) });
            }

            void invalidate(state& values, key id, node_id where) {
                if (active.sources.contains(id)) error(where, msg::view_in_use);
                for (auto& [view, loan] : values.views)
                    if (loan.sources.contains(id)) loan.invalid = true;
            }

            void invalidate_fields(state& values, key id, node_id where) {
                invalidate(values, id, where);
                const auto origin = values.handles.find(id);
                if (origin == values.handles.end()) return;
                for (const auto& [other, sites] : values.handles) {
                    if (other == id) continue;
                    if (sites.contains(SIZE_MAX) || origin->second.contains(SIZE_MAX) ||
                        std::ranges::any_of(sites, [&](key site) { return origin->second.contains(site); }))
                        invalidate(values, other, where);
                }
            }

            std::set<key> handle_origins(const state& values, node_id source_node) const {
                const auto node = ungroup(source_node);
                if (std::holds_alternative<call_expression>(tree[node].value)) {
                    const auto target = file.symbol_for(node);
                    if (!target || (std::holds_alternative<function_symbol>(context[*target].value) &&
                        context.function_syntax(*target).constructor != constructor_kind::none)) return {node.index};
                }
                const auto source = from_owner(node);
                std::set<key> sites;
                for (auto owner : source.sources) {
                    const auto found = values.handles.find(owner);
                    if (found == values.handles.end()) return {SIZE_MAX};
                    sites.insert(found->second.begin(), found->second.end());
                }
                if (sites.empty() || source.temporary) return {SIZE_MAX};
                return sites;
            }

            void write(state& values, key id, const loans& value, node_id where) {
                const auto& symbol = source.symbols[id].value;
                const auto* variable = std::get_if<variable_symbol>(&symbol);
                const auto type = variable ? variable->type.value_or(type_symbol::error) : std::get<parameter_symbol>(symbol).type;
                if (carries_loan(types, type)) {
                    if (value.temporary || value.raw_end < scopes.end(id) || std::ranges::any_of(value.sources, [&](key owner) {
                        return scopes.end(owner) < scopes.end(id);
                    })) error(where, msg::view_escape);
                    values.views[id] = value;
                } else {
                    invalidate(values, id, where);
                    if (is_class_type(optional_base(type))) values.handles[id] = handle_origins(values, where);
                }
            }

            bool store_local_element(state& values, node_id target, const loans& value, node_id where) {
                const auto* item = std::get_if<subscript_expression>(&tree[target].value);
                if (!item) return false;
                const auto array = ungroup(item->array);
                if (!std::holds_alternative<name_expression>(tree[array].value)) return false;
                const auto id = file.symbol_for(array);
                if (!id || id->file_index != source.scope.file_index || !scopes.ends.contains(id->index) || values.exposed_arrays.contains(id->index)) return false;
                const auto* local = std::get_if<variable_symbol>(&source.symbols[id->index].value);
                if (!local || local->alias() || !local->type || !is_fixed_array(*local->type) || !carries_loan(types, *local->type)) return false;

                // A dynamic index may leave every other element untouched.
                // Keep all their reference dependencies until the enclosing array leaves scope.
                auto combined = values.views[id->index];
                combined.merge(value);
                write(values, id->index, combined, where);
                return true;
            }

            // A view written to the caller's storage is subject to the same
            // lifetime restrictions as a view returned from the function.
            void export_loan(node_id node, const loans& value, parameters& inputs) {
                if (value.temporary || value.raw_end != SIZE_MAX) error(node, msg::view_escape);
                for (auto id : value.sources) {
                    const auto* param = std::get_if<parameter_symbol>(&source.symbols[id].value);
                    if (!param || !contains_string_view(param->type)) {
                        error(node, msg::view_escape);
                        continue;
                    }
                    const auto& args = function->parameters;
                    auto it = std::ranges::find(args, id, &symbol_id::index);
                    if (it == args.end()) error(node, msg::view_escape);
                    else inputs.insert(it - args.begin());
                }
            }

            void collect_outputs(const state& values, node_id exit) {
                if (!function) return;
                for (key i = 0; i < function->parameters.size(); ++i) {
                    const auto id = function->parameters[i];
                    if (!writes_view(std::get<parameter_symbol>(context[id].value))) continue;
                    if (auto it = values.views.find(id.index); it != values.views.end()) {
                        if (it->second.invalid) error(exit, msg::view_invalidated);
                        export_loan(exit, it->second, effects.writes[i]);
                    }
                }
            }

            void check_return(node_id node, const loans& value) {
                if (function && carries_loan(types, function->return_type)) export_loan(node, value, effects.returned);
            }

            loans call(state& values, node_id node, const call_expression& invocation, bool returns_view,
                       std::span<const loans> outer = {}) {
                const auto target = file.symbol_for(node);
                const auto* fn = target ? std::get_if<function_symbol>(&context[*target].value) : nullptr;
                auto depends_on = [&](key index) {
                    auto uses = [&](symbol_id method) {
                        const auto result = results.find({ method.file_index, method.index });
                        return result == results.end() || result->second.returned.contains(index);
                    };
                    if (!fn || uses(*target)) return true;
                    if (!invocation.super_call)
                        for (const auto& [type, witness] : fn->dispatch_targets)
                            if (uses(witness)) return true;
                    return false;
                };
                const bool outputs = fn && writes_views(context, *fn);
                std::vector<node_id> writes;
                const auto saved = active;
                loans result;
                std::vector<loans> arguments(invocation.defaults_used || outputs ? invocation.arguments.size() : 0);
                for (key step = 0; step < invocation.arguments.size(); ++step) {
                    const auto i = invocation.parameter_at(step);
                    const auto arg = invocation.arguments[i];
                    const auto copy = tree.copied_argument(arg);
                    const auto* evaluator = tree.default_call(invocation, i);
                    const auto value = copy ? (outer.empty() ? arguments[*copy] : outer[*copy]) :
                        evaluator ? call(values, arg, *evaluator, carries_loan(types, file.expression_for(arg)->type), arguments) :
                        evaluate(values, arg);
                    if (!arguments.empty()) arguments[i] = value;
                    active.merge(value);
                    if (fn && i < fn->parameters.size()) {
                        const auto& param = std::get<parameter_symbol>(context[fn->parameters[i]].value);
                        if ((param.borrow == borrow_kind::mut || (i == 0 && invocation.method && fn->mutable_receiver)) &&
                            (owns_handle(param.type) || is_struct_type(param.type))) writes.push_back(arg);
                    }
                    if (!returns_view) continue;
                    // The summary only describes text parameters. A forwarded
                    // byte span or pointer may still carry the original lifetime dependency.
                    if (text_instruction(invocation.instruction) ? i == 0 :
                        depends_on(i) || (file.expression_for(arg) && types.contains_pointer(file.expression_for(arg)->type)))
                        result.merge(value);
                }
                // A write through mut ref can release the owner after all
                // arguments have been evaluated, also on an exceptional exit.
                for (const auto arg : writes)
                    for (auto owner : from_owner(arg).sources) invalidate_fields(values, owner, arg);
                active = saved;
                if (outputs) {
                    // The old input is a dependency only on paths where it
                    // survives to an exit. A definite replacement ends its dependence on that storage.
                    for (key index = 0; index < fn->parameters.size() && index < invocation.arguments.size(); ++index) {
                        if (!writes_view(std::get<parameter_symbol>(context[fn->parameters[index]].value))) continue;
                        const auto dst = invocation.arguments[index];
                        const auto owners = from_owner(dst);
                        loans transferred;
                        auto include = [&](symbol_id id) {
                            auto known = results.find({id.file_index, id.index});
                            if (known == results.end()) {
                                for (const auto& arg : arguments) transferred.merge(arg);
                                return;
                            }
                            auto output = known->second.writes.find(index);
                            if (output == known->second.writes.end()) return;
                            for (auto i : output->second) if (i < arguments.size()) transferred.merge(arguments[i]);
                        };
                        include(*target);
                        if (!invocation.super_call)
                            for (const auto& [type, witness] : fn->dispatch_targets) include(witness);
                        if (owners.sources.empty() && (!transferred.sources.empty() || transferred.temporary || transferred.raw_end != SIZE_MAX))
                            error(dst, msg::view_escape);
                        for (auto owner : owners.sources) {
                            auto updated = transferred;
                            if (owners.sources.size() > 1) updated.merge(values.views[owner]);
                            write(values, owner, updated, dst);
                        }
                    }
                }
                if (invocation.instruction == instruction_kind::text_construct && !invocation.arguments.empty()) {
                    const auto arg = invocation.arguments.front();
                    const auto input = file.expression_for(arg)->type;
                    if (is_fixed_array(input)) {
                        const auto id = file.symbol_for(arg)->index;
                        if (!scopes.globals.contains(id)) result.sources.insert(id);
                    } else if (is_pointer(input)) {
                        result.raw_end = 0;
                        for (key i = node.index + 1; i < tree.nodes.size(); ++i) {
                            const auto& block = tree.nodes[i];
                            if (std::holds_alternative<block_statement>(block.value) && block.span.offset <= tree[node].span.offset) {
                                result.raw_end = i;
                                break;
                            }
                        }
                    }
                }
                // A throw can bypass a later assignment in the same expression.
                if (fn && !fn->is_noexcept()) record_exception(values);
                return result;
            }

            node_id ungroup(node_id node) const {
                while (const auto* group = std::get_if<parenthesized_expression>(&tree[node].value)) node = group->expression;
                return node;
            }

            loans from_owner(node_id node) const {
                loans result;
                std::vector<node_id> pending{node};
                std::set<key> seen;
                while (!pending.empty()) {
                    const auto current = ungroup(pending.back());
                    pending.pop_back();
                    if (!seen.insert(current.index).second) continue;
                    const auto& syntax = tree[current].value;
                    const auto id = file.symbol_for(current);
                    if (const auto* field = std::get_if<unary_expression>(&syntax)) {
                        if (field->operation == token_kind::dot || field->operation == token_kind::safe_unwrap) {
                            pending.push_back(field->operand);
                            continue;
                        }
                    } else if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                        pending.push_back(item->array);
                        continue;
                    } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                        if (id && std::holds_alternative<function_symbol>(context[*id].value) &&
                            context.function_syntax(*id).result_reference != borrow_kind::none) {
                            const auto& refs = std::get<function_symbol>(context[*id].value).references;
                            for (auto i : refs.parameters) if (i < call->arguments.size()) pending.push_back(call->arguments[i]);
                            if (!refs.parameters.empty()) continue;
                        }
                    } else if (id && (std::holds_alternative<name_expression>(syntax) || std::holds_alternative<qualified_name_expression>(syntax))) {
                        const auto* variable = std::get_if<variable_symbol>(&context[*id].value);
                        if (id->file_index != source.scope.file_index || scopes.globals.contains(id->index)) {
                            if (!variable || !variable->read_only) result.temporary = true;
                        } else if (variable && variable->borrowed_field) pending.push_back(*variable->borrowed_field);
                        else result.sources.insert(id->index);
                        continue;
                    }
                    result.temporary = true;
                }
                return result;
            }

            void transfer_control(state& values, node_id statement) {
                const auto& syntax = tree[statement].value;
                if (const auto* exit = std::get_if<return_statement>(&syntax)) {
                    if (exit->expression) check_return(*exit->expression, evaluate(values, *exit->expression));
                    collect_outputs(values, statement);
                    return;
                }
                if (const auto* raised = std::get_if<throw_statement>(&syntax)) {
                    evaluate(values, raised->expression);
                    record_exception(values);
                    return;
                }
                const auto* exit = std::get_if<break_statement>(&syntax);
                loans result;
                if (exit && exit->expression) result = evaluate(values, *exit->expression);
                const auto target = source.loop_targets.find(statement.index);
                if (target == source.loop_targets.end()) return;
                for (auto* scope = frame; scope; scope = scope->outer) {
                    for (const auto& loop : scope->graph.loops) {
                        if (loop.owner.index != target->second.index) continue;
                        if (loop.yields) scope->result.merge(result);
                        scope->enqueue(exit ? loop.exit : loop.resume, values);
                        return;
                    }
                }
            }

            loans evaluate_control(state& values, node_id node, const control_expression& control) {
                if (control.kind == control_kind::transfer) {
                    transfer_control(values, control.statement);
                    return {};
                }
                const auto* graph = file.flow_for(node);
                if (!graph) return {};
                graph_frame inner(*graph, frame, values);
                auto saved = std::exchange(exceptional, std::nullopt);
                analyze(inner);
                exceptional = std::move(saved);
                if (inner.failures) record_exception(*inner.failures);
                if (auto& exit = inner.entries[graph->fallthrough.index]) values = std::move(*exit);
                return std::move(inner.result);
            }

            loans evaluate(state& values, node_id node, bool element_destination = false) {
                const auto& syntax = tree[node].value;
                if (const auto* var = std::get_if<variable_declaration>(&syntax)) {
                    auto initial = evaluate(values, var->initializer);
                    if (const auto id = file.symbol_for(node)) {
                        values.exposed_arrays.erase(id->index);
                        write(values, id->index, initial, var->initializer);
                    }
                    return {};
                }
                const auto* bound = file.expression_for(node);
                if (!bound || bound->evaluated_void) return {};
                if (!std::holds_alternative<std::monostate>(bound->constant)) return {};
                const bool view = carries_loan(types, bound->type);
                const bool borrow = bound->conversion == implicit_conversion::borrow_text;
                if (tree[node].move_prefix)
                    for (auto owner : from_owner(node).sources) invalidate(values, owner, node);
                // In a qualified access such as bytes.data the symbol names the
                // receiver directly. There is no separate operand to visit.
                const bool field = std::holds_alternative<qualified_name_expression>(syntax) && bound->operation &&
                    bound->operation->operation == token_kind::dot;
                if (field || std::holds_alternative<name_expression>(syntax)) {
                    const auto id = file.symbol_for(node);
                    if (!id) return {};
                    if (borrow) return from_owner(node);
                    if (!element_destination && view && is_fixed_array(bound->type) && id->file_index == source.scope.file_index)
                        values.exposed_arrays.insert(id->index);
                    if (view || field) {
                        auto value = values.views[id->index];
                        if (value.invalid) error(node, msg::view_invalidated);
                        return view ? value : loans{};
                    }
                    return {};
                }
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                    auto result = evaluate(values, group->expression, element_destination);
                    return borrow ? from_owner(node) : result;
                }
                loans result;
                if (const auto* control = std::get_if<control_expression>(&syntax)) {
                    result = evaluate_control(values, node, *control);
                } else if (const auto* invoke = std::get_if<call_expression>(&syntax)) {
                    result = call(values, node, *invoke, view);
                } else if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) {
                    const auto target = ungroup(assignment->target);
                    if (!assignment->overloaded_compound() && !file.symbol_for(target)) evaluate(values, target, true);
                    result = evaluate(values, assignment->value);
                    const auto id = file.symbol_for(target);
                    if (id && id->file_index == source.scope.file_index && std::holds_alternative<name_expression>(tree[target].value))
                        write(values, id->index, result, assignment->value);
                    else {
                        if ((!result.sources.empty() || result.temporary || result.raw_end != SIZE_MAX) && !store_local_element(values, target, result, node))
                            error(node, msg::view_escape);
                        const auto* place = file.expression_for(target);
                        if (place && (owns_handle(place->type) || is_struct_type(place->type)))
                            for (auto owner : from_owner(target).sources) invalidate_fields(values, owner, target);
                    }
                } else if (const auto* op = std::get_if<binary_expression>(&syntax)) {
                    const auto left = evaluate(values, op->left);
                    if (op->operation == token_kind::double_ampersand || op->operation == token_kind::double_pipe ||
                        op->operation == token_kind::coalesce) {
                        auto branch = values;
                        result = left;
                        result.merge(evaluate(branch, op->right));
                        merge(values, branch);
                    } else {
                        const auto saved = active;
                        active.merge(left);
                        evaluate(values, op->right);
                        active = saved;
                    }
                } else if (const auto* array = std::get_if<array_expression>(&syntax)) {
                    const auto saved = active;
                    for (auto item : array->elements) {
                        auto element = evaluate(values, item);
                        active.merge(element);
                        result.merge(element);
                    }
                    active = saved;
                } else if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                    const auto saved = active;
                    result = evaluate(values, item->array, element_destination);
                    active.merge(result);
                    evaluate(values, item->index);
                    active = saved;
                } else if (const auto* selection = std::get_if<match_statement>(&syntax)) {
                    analyze_match(*selection, values,
                        [&](state& path, node_id child) { evaluate(path, child); },
                        [](state&, node_id, bool) {},
                        [](state& into, const state& from) { merge(into, from); },
                        [&](state& path, node_id body) { result.merge(evaluate(path, body)); });
                } else if (const auto* attempt = std::get_if<try_expression>(&syntax)) {
                    auto outer = std::exchange(exceptional, std::nullopt);
                    result = evaluate(values, attempt->body);
                    auto failed = std::exchange(exceptional, std::move(outer));
                    if (failed) {
                        if (attempt->kind == try_kind::optional) merge(values, *failed);
                        for (const auto& handler : attempt->handlers) {
                            auto branch = *failed;
                            if (handler.guard) {
                                evaluate(branch, *handler.guard);
                                merge(*failed, branch);
                            }
                            result.merge(evaluate(branch, handler.body));
                            merge(values, branch);
                        }
                        if (attempt->kind == try_kind::value && std::ranges::none_of(attempt->handlers, [&](const auto& arm) { return !arm.guard && catches_all(file.source, arm.pattern); }))
                            record_exception(*failed);
                    }
                } else if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                    result = evaluate(values, unary->operand);
                }
                if (bound->throws_empty) record_exception(values);
                if (borrow) return from_owner(node);
                return view ? result : loans{};
            }

            void transfer(const basic_block& block, state& values) {
                exceptional.reset();
                for (auto node : block.operations) evaluate(values, node);
                if (block.yielded) frame->result.merge(evaluate(values, *block.yielded));
                if (block.loop_exit && std::holds_alternative<unreachable_terminator>(block.terminator))
                    transfer_control(values, *block.loop_exit);
                if (const auto* test = std::get_if<conditional_jump>(&block.terminator)) evaluate(values, test->condition);
                if (const auto* raised = std::get_if<throw_terminator>(&block.terminator)) {
                    evaluate(values, raised->expression);
                    record_exception(values);
                }
                if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) transfer_control(values, exit->statement);
            }

            void analyze(graph_frame& scope) {
                frame = &scope;
                while (!scope.pending.empty()) {
                    const auto index = scope.pending.front();
                    scope.pending.pop_front();
                    const auto& block = scope.graph.blocks[index];
                    auto values = *scope.entries[index];
                    transfer(block, values);
                    if (exceptional && std::ranges::none_of(block.handlers, [&](const auto& arm) { return catches_all(file.source, arm.pattern); })) {
                        if (scope.failures) merge(*scope.failures, *exceptional);
                        else scope.failures = *exceptional;
                    }
                    block.for_each_branch([&](block_id target) {
                        const bool handler = std::ranges::any_of(block.handlers, [&](const auto& h) { return h.target == target; });
                        scope.enqueue(target, handler && exceptional ? *exceptional : values);
                    });
                }
                frame = scope.outer;
            }

        public:
            view_checker(const compilation_context& context, compilation_unit_result& source, const lifetimes& scopes, const summaries& results,
                         const evaluation_result& evaluation, bool diagnose) :
                context(context), types(context.declarations), source(source), scopes(scopes), results(results), file(source, evaluation), tree(file.syntax.tree), diagnose(diagnose) {}

            summary run(node_id owner) {
                const auto* graph = file.flow_for(owner);
                if (!graph) return {};
                state start;
                if (auto id = file.symbol_for(owner)) {
                    function = std::get_if<function_symbol>(&source.symbols[id->index].value);
                    if (function) for (auto argument : function->parameters) {
                        const auto type = std::get<parameter_symbol>(source.symbols[argument.index].value).type;
                        if (contains_string_view(type)) start.views[argument.index].sources.insert(argument.index);
                        if (is_class_type(optional_base(type))) start.handles[argument.index].insert(SIZE_MAX);
                    }
                }
                graph_frame body(*graph, nullptr, std::move(start));
                analyze(body);
                if (const auto& end = body.entries[graph->fallthrough.index]) collect_outputs(*end, owner);
                if (body.failures) collect_outputs(*body.failures, owner);
                return std::move(effects);
            }
        };
    }

    static void analyze_views(compilation_context& context, summaries& results, lifetime_scope scope) {
        struct task {
            key file_index;
            node_id owner;
            const evaluation_result* evaluation;
            summary* dependencies;
        };
        std::vector<task> tasks;
        std::map<key, lifetimes> scopes;
        if (scope.consumer) std::erase_if(results, [&](const auto& entry) { return scope.includes(entry.first.first); });
        else results.clear();
        for (key i = 0; i < context.files.size(); ++i) {
            if (!scope.includes(i)) continue;
            auto& source = context.files[i];
            if (source.control_flow.empty() || source.syntax.has_errors() ||
                std::ranges::any_of(source.binding_diagnostics, [](const auto& d) { return d.severity == diagnostic_severity::error; }))
                continue;
            const auto& tree = source.syntax.tree;
            std::set<key> needed;
            key first = 0;
            for (auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto* declaration = std::get_if<function_declaration>(&tree[member].value);
                for (key index = first; index <= member.index; ++index) {
                    const auto* expr = source.expression_for({ index });
                    if (expr && (contains_string_view(expr->type) || contains_string_view(expr->converted_type()))) {
                        needed.insert(declaration ? member.index : tree.root.index);
                        break;
                    }
                }
                first = member.index + 1;
            }
            if (needed.empty()) continue;
            scopes.try_emplace(i, source);
            for (const auto& [index, graph] : source.control_flow) {
                const node_id owner{ index };
                if (!needed.contains(index) && !std::holds_alternative<block_statement>(tree[owner].value)) continue;
                const auto* declaration = std::get_if<function_declaration>(&tree[owner].value);
                if (declaration && !declaration->machine_target.empty()) continue;
                summary* dependencies = nullptr;
                if (auto id = source.symbol_for(owner)) {
                    const auto* fn = std::get_if<function_symbol>(&context[*id].value);
                    if (fn && (carries_loan(context.declarations, fn->return_type) || writes_views(context, *fn)))
                        dependencies = &results[{ i, id->index }];
                }
                if (const auto instances = source.instances.find(index); instances != source.instances.end()) {
                    for (auto& instance : instances->second) tasks.push_back({ i, owner, &instance.evaluated, dependencies });
                } else tasks.push_back({ i, owner, &source.evaluated, dependencies });
            }
        }

        // Propagate just the view parameters that can reach a return. This
        // also handles recursive calls and forwarding across source files.
        auto analyze = [&](const task& item, bool diagnose) {
            return view_checker(context, context.files[item.file_index], scopes.at(item.file_index), results,
                                *item.evaluation, diagnose).run(item.owner);
        };
        bool changed;
        do {
            changed = false;
            for (const auto& item : tasks) {
                if (!item.dependencies) continue;
                changed |= item.dependencies->merge(analyze(item, false));
            }
        } while (changed);
        for (const auto& item : tasks) analyze(item, true);
    }

    void check_view_lifetimes(compilation_context& context) {
        summaries results;
        analyze_views(context, results, {});
    }

    void check_view_lifetimes(compilation_context& context, incremental_analysis& cache, std::optional<std::size_t>& changed) {
        cache.update_lifetimes(cache.views, context, changed, [&](auto local) { analyze_views(context, cache.view_results, local); });
    }
} // namespace mamba::detail
