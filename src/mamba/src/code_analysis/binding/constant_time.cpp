#include <code_analysis/binding/operators.h>
#include <code_analysis/binding/purity.h>
#include <code_analysis/binding/operations.h>
#include <messages.h>

#include <algorithm>
#include <limits>
#include <ranges>

namespace mamba::detail {
    namespace {
        using enum token_kind;

        bool word(type_symbol type) {
            return type == type_symbol::boolean || (is_integer(type) && has_native_scalar_layout(type));
        }

        bool allowed_binary(token_kind op) {
            switch (op) {
                case plus: case minus: case star: case slash: case percent:
                case ampersand: case token_kind::pipe: case hat:
                case double_equals: case bang_equals: case less: case greater: case less_equals: case greater_equals:
                case shift_left: case shift_right:
                    return true;
                default: return false;
            }
        }

        using function_key = std::pair<std::size_t, std::size_t>;
        struct edge { function_key target; source_span site; };
        using call_graph = std::map<function_key, std::vector<edge>>;

        // A recursive call has no proved bound, even if every body in the
        // cycle passes the local checks. Walk iteratively for long call chains.
        void reject_cycles(compilation_context& context, const call_graph& graph) {
            enum class state { unseen, active, done };
            std::map<function_key, state> states;
            struct frame { function_key key; std::size_t next = 0; };
            std::vector<frame> stack;
            for (const auto& [root, calls] : graph) {
                if (states[root] != state::unseen) continue;
                stack.push_back({ root });
                while (!stack.empty()) {
                    auto& [caller, next] = stack.back();
                    states[caller] = state::active;
                    const auto& edges = graph.at(caller);
                    if (next == edges.size()) {
                        states[caller] = state::done;
                        stack.pop_back();
                        continue;
                    }
                    const auto& call = edges[next++];
                    if (!graph.contains(call.target) || states[call.target] == state::active) {
                        auto& file = context.files[caller.first];
                        file.binding_diagnostics.push_back({ call.site, file.syntax.language(msg::constant_time_call) });
                    } else if (states[call.target] == state::unseen) {
                        stack.push_back({ call.target });
                    }
                }
            }
        }

        class body_check {
            const compilation_context& context;
            compilation_unit_result& file;
            const syntax_tree& tree;
            member_range member;
            symbol_id id;
            std::vector<edge>& calls;
            std::set<std::size_t> counters;
            std::set<std::size_t> updates;
            std::map<type_symbol, bool> records;
            struct public_use { node_id expression; message_id<1> reason; };
            std::vector<public_use> public_uses;
            std::map<std::size_t, std::vector<node_id>> writes;
            std::map<std::size_t, node_id> borrowed;

            void reject(source_span span, message_id<0> reason) {
                file.binding_diagnostics.push_back({ span, file.syntax.language(reason) });
            }

            bool value_type(type_symbol type) {
                if (word(type)) return true;
                if (is_fixed_array(type)) return value_type(fixed_element(type));
                if (!is_struct_type(type)) return false;
                // An incomplete or cyclic record must not acquire a proof.
                auto [entry, fresh] = records.emplace(type, false);
                if (fresh) {
                    const auto& fields = context.declarations.native_definition(type).fields;
                    entry->second = std::ranges::all_of(fields, [&](const auto& field) { return value_type(field.second); });
                }
                return entry->second;
            }

            bool byte_span(type_symbol type) const {
                const auto pointer = context.declarations.span_pointer(type);
                return pointer != type_symbol::error && is_byte_storage(pointee(pointer));
            }

            node_id ungroup(node_id node) const {
                while (const auto* group = std::get_if<parenthesized_expression>(&tree[node].value))
                    node = group->expression;
                return node;
            }

            bool span_parameter(node_id node) const {
                const auto ref = file.symbol_for(node);
                if (!ref || !std::holds_alternative<name_expression>(tree[node].value)) return false;
                const auto* param = std::get_if<parameter_symbol>(&context[*ref].value);
                return param && param->function == id && byte_span(param->type);
            }

            bool counter(node_id node) const {
                node = ungroup(node);
                const auto ref = file.symbol_for(node);
                return ref && ref->file_index == id.file_index && counters.contains(ref->index);
            }

            bool constant(node_id node) const {
                const auto* value = file.expression_for(node);
                return value && !std::holds_alternative<std::monostate>(value->constant);
            }

            std::optional<std::size_t> local_name(node_id node) const {
                node = ungroup(node);
                if (!std::holds_alternative<name_expression>(tree[node].value)) return {};
                const auto ref = file.symbol_for(node);
                if (!ref || ref->file_index != id.file_index ||
                    !std::holds_alternative<variable_symbol>(context[*ref].value)) return {};
                return ref->index;
            }

            // Only local reads need a link in the explanation. Arithmetic and
            // casts pass their enclosing local on to both operands.
            struct dependency {
                node_id expression;
                std::optional<std::size_t> dependent;
            };

            void reject_dependency(public_use use, const std::vector<dependency>& path, dependency source) {
                const auto& language = file.syntax.language;
                binding_diagnostic diagnostic{ tree[use.expression].span, {} };
                if (file.instantiation_sites.contains(id.index)) diagnostic.instance = id;
                auto& notes = diagnostic.notes;
                const auto node = source.expression;
                const auto& syntax = tree[node].value;
                const auto ref = file.symbol_for(node);
                std::string flow;
                if (const auto local = local_name(node); local && borrowed.contains(*local)) {
                    flow = language(msg::constant_time_borrow_source, file.symbols[*local].name);
                    notes.push_back({ tree[borrowed.at(*local)].span,
                                      language(msg::constant_time_borrow_origin, file.symbols[*local].name) });
                } else if (ref && std::holds_alternative<name_expression>(syntax) &&
                           std::holds_alternative<parameter_symbol>(context[*ref].value)) {
                    const auto& param = context[*ref];
                    flow = language(msg::constant_time_parameter_source, param.name);
                    notes.push_back({ param.name_span.length ? param.name_span : tree[node].span,
                                      language(msg::constant_time_parameter_origin, param.name) });
                } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                    if (ref) {
                        const auto name = short_name(context[*ref].name);
                        flow = language(msg::constant_time_call_source, name.substr(0, name.find('$')));
                    } else {
                        flow = language(msg::constant_time_unnamed_result);
                    }
                    notes.push_back({ call->name, language(msg::constant_time_call_origin) });
                } else if (const auto* read = std::get_if<subscript_expression>(&syntax)) {
                    const auto base = ungroup(read->array);
                    const auto buffer = file.symbol_for(base);
                    flow = buffer && std::holds_alternative<name_expression>(tree[base].value)
                        ? language(msg::constant_time_read_source, context[*buffer].name)
                        : language(msg::constant_time_unnamed_read);
                    notes.push_back({ tree[node].span, language(msg::constant_time_read_origin) });
                } else {
                    flow = language(msg::constant_time_unknown_source);
                    notes.push_back({ tree[node].span, language(msg::constant_time_unknown_origin) });
                }

                // Each arrow points to the value that depends on its left side.
                // Keep source notes in the same order as the summary.
                while (source.dependent) {
                    const auto parent = path[*source.dependent];
                    const auto output = file.symbol_for(parent.expression).value();
                    flow += " → ";
                    flow += context[output].name;
                    const auto input = file.symbol_for(source.expression);
                    if (input && std::holds_alternative<name_expression>(tree[source.expression].value)) {
                        notes.push_back({ tree[source.expression].span,
                                          language(msg::constant_time_dependency, context[output].name, context[*input].name) });
                    }
                    source = parent;
                }
                diagnostic.message = language(use.reason, flow);
                file.binding_diagnostics.push_back(std::move(diagnostic));
            }

            // Walk backwards from observable uses after collecting the whole
            // body. Every write contributes, including a later loop iteration
            // and the previous value read by a compound assignment.
            void check_public_uses() {
                std::set<std::size_t> visited;
                std::set<std::size_t> expanded;
                std::vector<dependency> pending;
                auto enqueue = [&](node_id node, std::optional<std::size_t> dependent) {
                    node = ungroup(node);
                    if (visited.insert(node.index).second) pending.push_back({ node, dependent });
                };
                for (const auto& use : public_uses) {
                    pending.clear();
                    enqueue(use.expression, std::nullopt);
                    for (std::size_t i = 0; i < pending.size(); ++i) {
                        const auto current = pending[i];
                        const auto node = current.expression;
                        const auto& syntax = tree[node].value;
                        if (const auto local = local_name(node)) {
                            if (!expanded.insert(*local).second) continue;
                            const auto defs = writes.find(*local);
                            if (defs == writes.end() || borrowed.contains(*local))
                                return reject_dependency(use, pending, current);
                            for (const auto value : defs->second) enqueue(value, i);
                        } else if (constant(node)) {
                            continue;
                        } else if (const auto* op = std::get_if<binary_expression>(&syntax)) {
                            enqueue(op->left, current.dependent);
                            enqueue(op->right, current.dependent);
                        } else if (const auto* op = std::get_if<unary_expression>(&syntax); op && op->operation != dot) {
                            enqueue(op->operand, current.dependent);
                        } else {
                            // Parameters, memory contents and call results are
                            // secret even when the address or arguments are public.
                            return reject_dependency(use, pending, current);
                        }
                    }
                }
            }

            std::optional<std::uint64_t> integer_bits(node_id node) const {
                const auto* expression = file.expression_for(node);
                if (!expression) return {};
                const auto value = expression->converted_constant();
                if (const auto* number = std::get_if<std::int32_t>(&value)) return static_cast<std::uint32_t>(*number);
                if (const auto* number = std::get_if<sized_integer>(&value)) return number->low_bits();
                return {};
            }

            bool fixed_loop(const for_statement& loop) {
                const auto* range = std::get_if<range_initializer>(&tree[loop.initializer].value);
                const auto counter = range ? range->counter : loop.initializer;
                const auto* init = std::get_if<variable_declaration>(&tree[counter].value);
                const auto* test = std::get_if<binary_expression>(&tree[loop.condition].value);
                const auto* step = std::get_if<assignment_expression>(&tree[loop.update].value);
                const auto local = file.symbol_for(counter);
                if (!init || !test || !step || !local || !constant(init->initializer) || !constant(test->right) ||
                    !std::holds_alternative<name_expression>(tree[test->left].value) ||
                    !std::holds_alternative<name_expression>(tree[step->target].value) ||
                    file.symbol_for(test->left) != local || file.symbol_for(step->target) != local ||
                    integer_bits(step->value) != 1) return false;

                const auto* index = file.expression_for(test->left);
                if (!index || !is_integer(index->type) || !word(index->type) || index->converted_type() != index->type)
                    return false;
                const bool up = test->operation == less || test->operation == less_equals;
                if (!up && test->operation != greater && test->operation != greater_equals) return false;
                if (step->operation != (up ? plus_equals : minus_equals)) return false;
                // A closed range skips the increment on its last iteration.
                if (!loop.last_iteration && (test->operation == less_equals || test->operation == greater_equals)) {
                    const auto bound = integer_bits(test->right);
                    const auto bits = integer_width(index->type);
                    const auto mask = std::numeric_limits<std::uint64_t>::max() >> (64 - bits);
                    const auto minimum = is_unsigned_integer(index->type) ? 0 : std::uint64_t{1} << (bits - 1);
                    if (!bound || (*bound & mask) == (up ? mask ^ minimum : minimum)) return false;
                }
                counters.insert(local->index);
                updates.insert(loop.update.index);
                auto record_test = [&](node_id condition) {
                    public_uses.push_back({ condition, msg::constant_time_secret_loop });
                    file.constant_time_loops.insert(condition.index);
                };
                record_test(loop.condition);
                if (loop.last_iteration) record_test(*loop.last_iteration);
                return true;
            }

            // A choice may speculate only values already available. No calls,
            // indexing, writes or potentially trapping operations in either arm.
            std::optional<node_id> returned_value(const basic_block& block) const {
                const auto* exit = std::get_if<return_terminator>(&block.terminator);
                if (!exit || !block.operations.empty()) return {};
                const auto result = std::get<return_statement>(tree[exit->statement].value).expression;
                if (!result) return {};
                const auto* value = file.expression_for(*result);
                if (!value || !word(value->converted_type())) return {};
                const auto& syntax = tree[ungroup(*result)].value;
                if (!std::holds_alternative<name_expression>(syntax) && !std::holds_alternative<literal_expression>(syntax))
                    return {};
                return result;
            }

            void check_branches() {
                const auto* graph = file.flow_for(member.root);
                if (!graph) return;
                for (const auto& block : graph->blocks) {
                    const auto* branch = std::get_if<conditional_jump>(&block.terminator);
                    if (!branch || file.constant_time_loops.contains(branch->condition.index)) continue;
                    const auto yes = returned_value(graph->blocks[branch->if_true.index]);
                    const auto no = returned_value(graph->blocks[branch->if_false.index]);
                    if (!yes || !no) return reject(tree[branch->condition].span, msg::constant_time_control);
                    file.constant_time_choices.emplace(branch->condition.index,
                        compilation_unit_result::return_choice{ *yes, *no });
                }
            }

        public:
            body_check(const compilation_context& context, compilation_unit_result& file, member_range member, symbol_id id, std::vector<edge>& calls)
                : context(context), file(file), tree(file.syntax.tree), member(member), id(id), calls(calls) {}

            void check() {
                const auto& fn = std::get<function_symbol>(context[id].value);
                const auto& decl = context.function_syntax(id);
                if (!decl.body() || !fn.is_noexcept()) return reject(decl.name, msg::constant_time_control);
                if (fn.return_type != type_symbol::void_type && !value_type(fn.return_type))
                    return reject(decl.return_type.value_or(decl.name), msg::constant_time_type);
                for (const auto param : fn.parameters) {
                    const auto& symbol = context[param];
                    const auto& p = std::get<parameter_symbol>(symbol.value);
                    if (!value_type(p.type) && !byte_span(p.type))
                        return reject(symbol.name_span.length ? symbol.name_span : decl.name, msg::constant_time_type);
                }

                // Include dead source. Folding must not hide a forbidden operation.
                std::vector<node_id> pending{ *decl.body() };
                while (!pending.empty()) {
                    const auto node = pending.back();
                    pending.pop_back();
                    const auto& syntax = tree[node].value;
                    const auto span = tree[node].span;
                    const auto* value = file.expression_for(node);
                    if (const auto* block = std::get_if<block_statement>(&syntax)) {
                        pending.insert(pending.end(), block->statements.rbegin(), block->statements.rend());
                        continue;
                    }
                    if (const auto* var = std::get_if<variable_declaration>(&syntax)) {
                        if (const auto ref = file.symbol_for(node)) writes[ref->index].push_back(var->initializer);
                        pending.push_back(var->initializer);
                        continue;
                    }
                    if (const auto* stmt = std::get_if<expression_statement>(&syntax)) {
                        pending.push_back(stmt->expression);
                        continue;
                    }
                    if (const auto* exit = std::get_if<return_statement>(&syntax)) {
                        if (exit->expression) pending.push_back(*exit->expression);
                        continue;
                    }
                    if (const auto* range = std::get_if<range_initializer>(&syntax)) {
                        pending.insert(pending.end(), { range->limit, range->counter });
                        continue;
                    }
                    if (const auto* loop = std::get_if<for_statement>(&syntax)) {
                        if (!fixed_loop(*loop)) return reject(span, msg::constant_time_loop);
                        if (loop->last_iteration) pending.push_back(*loop->last_iteration);
                        pending.insert(pending.end(), { loop->body, loop->update, loop->condition, loop->initializer });
                        continue;
                    }
                    if (const auto* selection = std::get_if<match_statement>(&syntax)) {
                        if (selection->form == match_form::value) return reject(span, msg::constant_time_control);
                        if (selection->fallback) pending.push_back(*selection->fallback);
                        for (const auto& arm : std::views::reverse(selection->arms)) {
                            pending.push_back(arm.body);
                            if (arm.guard) pending.push_back(*arm.guard);
                            pending.insert(pending.end(), arm.bindings.rbegin(), arm.bindings.rend());
                            pending.insert(pending.end(), arm.tests.rbegin(), arm.tests.rend());
                        }
                        if (selection->subject) pending.push_back(*selection->subject);
                        continue;
                    }
                    if (const auto* branch = std::get_if<if_statement>(&syntax)) {
                        if (branch->else_branch) pending.push_back(*branch->else_branch);
                        pending.push_back(branch->then_branch);
                        pending.push_back(branch->condition);
                        continue;
                    }

                    if (std::holds_alternative<name_expression>(syntax) || std::holds_alternative<qualified_name_expression>(syntax)) {
                        const auto ref = file.symbol_for(node);
                        if (ref) {
                            const auto* var = std::get_if<variable_symbol>(&context[*ref].value);
                            if (ref->file_index != id.file_index || (var && (var->declaration.index < member.first ||
                                var->declaration.index >= member.root.index))) return reject(span, msg::constant_time_address);
                        }
                        if (std::holds_alternative<qualified_name_expression>(syntax) &&
                            (!value || !value->operation || value->operation->operation != dot ||
                             !is_struct_type(value->operation->operand_type) || !value_type(value->operation->operand_type)))
                            return reject(span, msg::constant_time_address);
                    } else if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                        pending.push_back(group->expression);
                    } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                        const auto callee = file.symbol_for(node);
                        if (!callee) {
                            if (!value || !is_struct_type(value->type) || call->instruction != instruction_kind::none)
                                return reject(call->name, msg::constant_time_call);
                            pending.insert(pending.end(), call->arguments.begin(), call->arguments.end());
                        } else {
                            const auto* signature = std::get_if<function_symbol>(&context[*callee].value);
                            if (!signature || signature->parameters.size() != call->arguments.size())
                                return reject(call->name, msg::constant_time_call);
                            const auto& target = context.function_syntax(*callee);
                            if (target.contracts.constant_time) {
                                calls.push_back({ { callee->file_index, callee->index }, call->name });
                            } else if (!public_length_primitive(context, *callee)) {
                                return reject(call->name, msg::constant_time_call);
                            }
                            if (target.parameters.size() != call->arguments.size()) return reject(call->name, msg::constant_time_call);
                            for (std::size_t i = 0; i < call->arguments.size(); ++i) {
                                const auto arg = call->arguments[i];
                                const auto& param = std::get<parameter_symbol>(context[signature->parameters[i]].value);
                                if (param.borrow != borrow_kind::none) {
                                    if (counter(arg)) return reject(tree[arg].span, msg::constant_time_loop);
                                    if (const auto local = local_name(arg)) borrowed.try_emplace(*local, arg);
                                }
                                if (!span_parameter(arg)) pending.push_back(arg);
                            }
                        }
                    } else if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                        const auto* base = file.expression_for(item->array);
                        if (!base) return reject(span, msg::constant_time_address);
                        public_uses.push_back({ item->index, msg::constant_time_secret_index });
                        if (is_fixed_array(base->type)) pending.push_back(item->array);
                        else if (!span_parameter(item->array)) return reject(span, msg::constant_time_address);
                        pending.push_back(item->index);
                    } else if (const auto* array = std::get_if<array_expression>(&syntax)) {
                        if (!value || !is_fixed_array(value->type)) return reject(span, msg::constant_time_type);
                        pending.insert(pending.end(), array->elements.begin(), array->elements.end());
                    } else if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                        switch (unary->operation) {
                            case plus: case minus: case tilde: case bang: case open_parenthesis: case dot:
                                pending.push_back(unary->operand);
                                break;
                            default: return reject(unary->operator_span, msg::constant_time_address);
                        }
                    } else if (const auto* binary = std::get_if<binary_expression>(&syntax)) {
                        if (!allowed_binary(binary->operation)) return reject(binary->operator_span, msg::constant_time_operator);
                        if (is_shift(binary->operation))
                            public_uses.push_back({ binary->right, msg::constant_time_secret_shift });
                        pending.push_back(binary->right);
                        pending.push_back(binary->left);
                    } else if (const auto* assign = std::get_if<assignment_expression>(&syntax)) {
                        if (counter(assign->target) && !updates.contains(node.index)) return reject(span, msg::constant_time_loop);
                        if (const auto local = local_name(assign->target)) writes[*local].push_back(assign->value);
                        if (assign->operation != equals) {
                            const auto op = compound_operation(assign->operation);
                            if (!allowed_binary(op)) return reject(assign->operator_span, msg::constant_time_operator);
                            if (is_shift(op)) public_uses.push_back({ assign->value, msg::constant_time_secret_shift });
                        }
                        pending.push_back(assign->value);
                        pending.push_back(assign->target);
                    } else if (!std::holds_alternative<literal_expression>(syntax) && !std::holds_alternative<default_argument>(syntax)) {
                        return reject(span, msg::constant_time_control);
                    }
                    if (!value || value->type == type_symbol::error) continue;
                    if (value->type != type_symbol::void_type && (!value_type(value->type) || !value_type(value->converted_type())))
                        return reject(span, msg::constant_time_type);
                }
                check_public_uses();
                check_branches();
            }
        };
    }

    void check_constant_time(compilation_context& context, std::span<const file_effects> files) {
        call_graph graph;
        for (std::size_t i = 0; i < files.size(); ++i) {
            auto& file = context.files[i];
            file.constant_time_loops.clear();
            file.constant_time_choices.clear();
            for (const auto member : files[i].constant_time) {
                const auto id = file.symbol_for(member.root);
                if (!id) continue;
                body_check(context, file, member, *id, graph[{ i, id->index }]).check();
            }
        }
        reject_cycles(context, graph);
    }
} // namespace mamba::detail
