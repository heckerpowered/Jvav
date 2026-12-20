#include <code_analysis/binding/evaluation.h>
#include <code_analysis/binding/match.h>
#include <messages.h>

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <utility>

namespace mamba::detail {
    namespace {
        using key = std::size_t;
        using parameters = std::set<key>;
        using summaries = std::map<std::pair<key, key>, parameters>;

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

        using state = std::map<key, loans>;

        bool merge(state& into, const state& from) {
            bool changed = false;
            for (const auto& [id, value] : from) changed |= into[id].merge(value);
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

        class view_checker {
            compilation_unit_result& source;
            const lifetimes& scopes;
            const summaries& results;
            const function_body file;
            const syntax_tree& tree;
            const function_symbol* function = nullptr;
            parameters returned;
            loans active;
            std::set<key> reported;
            bool diagnose;
            std::optional<state> exceptional;

            void error(node_id node, message_id<0> message) {
                if (diagnose && reported.insert(node.index).second)
                    source.binding_diagnostics.push_back({ tree[node].span, file.syntax.language(message) });
            }

            void write(state& values, key id, const loans& value, node_id where) {
                const auto& symbol = source.symbols[id].value;
                const auto* variable = std::get_if<variable_symbol>(&symbol);
                const auto type = variable ? variable->type.value_or(type_symbol::error) : std::get<parameter_symbol>(symbol).type;
                if (contains_string_view(type)) {
                    if (value.temporary || value.raw_end < scopes.end(id) || std::ranges::any_of(value.sources, [&](key owner) {
                        return scopes.end(owner) < scopes.end(id);
                    })) error(where, msg::view_escape);
                    values[id] = value;
                } else if (is_text(type)) {
                    if (active.sources.contains(id)) error(where, msg::view_in_use);
                    for (auto& [view, loan] : values)
                        if (loan.sources.contains(id)) loan.invalid = true;
                }
            }

            void check_return(node_id node, const loans& value) {
                if (!function || !contains_string_view(function->return_type)) return;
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
                    else returned.insert(it - args.begin());
                }
            }

            loans call(state& values, node_id node, const call_expression& invocation, bool returns_view,
                       std::span<const loans> outer = {}) {
                const auto target = file.symbol_for(node);
                const auto* used = target && results.contains({ target->file_index, target->index })
                    ? &results.at({ target->file_index, target->index }) : nullptr;
                const auto saved = active;
                loans result;
                std::vector<loans> arguments(invocation.defaults_used ? invocation.arguments.size() : 0);
                for (key step = 0; step < invocation.arguments.size(); ++step) {
                    const auto i = invocation.parameter_at(step);
                    const auto arg = invocation.arguments[i];
                    const auto copy = tree.copied_argument(arg);
                    const auto* evaluator = tree.default_call(invocation, i);
                    const auto value = copy ? (outer.empty() ? arguments[*copy] : outer[*copy]) :
                        evaluator ? call(values, arg, *evaluator, contains_string_view(file.expression_for(arg)->type), arguments) :
                        evaluate(values, arg);
                    if (!arguments.empty()) arguments[i] = value;
                    active.merge(value);
                    if (!returns_view) continue;
                    if (text_instruction(invocation.instruction) ? i == 0 : !used || used->contains(i))
                        result.merge(value);
                }
                active = saved;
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
                if (target) {
                    if (!exceptional) exceptional = values;
                    else merge(*exceptional, values);
                }
                return result;
            }

            node_id ungroup(node_id node) const {
                while (const auto* group = std::get_if<parenthesized_expression>(&tree[node].value)) node = group->expression;
                return node;
            }

            loans from_owner(node_id node) const {
                const auto id = file.symbol_for(node);
                if (!id) return { {}, true };
                if (scopes.globals.contains(id->index)) {
                    const auto& var = std::get<variable_symbol>(source.symbols[id->index].value);
                    return { {}, !var.read_only };
                }
                return { { id->index } };
            }

            loans evaluate(state& values, node_id node) {
                const auto& syntax = tree[node].value;
                if (const auto* var = std::get_if<variable_declaration>(&syntax)) {
                    auto initial = evaluate(values, var->initializer);
                    if (const auto id = file.symbol_for(node)) write(values, id->index, initial, var->initializer);
                    return {};
                }
                const auto* bound = file.expression_for(node);
                if (!bound || bound->evaluated_void) return {};
                if (!std::holds_alternative<std::monostate>(bound->constant)) return {};
                const bool view = contains_string_view(bound->type);
                const bool borrow = bound->conversion == implicit_conversion::borrow_text;
                if (std::holds_alternative<name_expression>(syntax)) {
                    const auto id = file.symbol_for(node);
                    if (!id) return {};
                    if (view) {
                        auto value = values[id->index];
                        if (value.invalid) error(node, msg::view_invalidated);
                        return value;
                    }
                    return borrow ? from_owner(node) : loans{};
                }
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                    auto result = evaluate(values, group->expression);
                    if (borrow) {
                        const auto child = ungroup(group->expression);
                        if (std::holds_alternative<name_expression>(tree[child].value)) return from_owner(child);
                        return { {}, true };
                    }
                    return result;
                }
                loans result;
                if (const auto* invoke = std::get_if<call_expression>(&syntax)) {
                    result = call(values, node, *invoke, view);
                } else if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) {
                    const auto target = ungroup(assignment->target);
                    if (!file.symbol_for(target)) evaluate(values, target);
                    result = evaluate(values, assignment->value);
                    if (auto id = file.symbol_for(target)) write(values, id->index, result, assignment->value);
                    else if (!result.sources.empty() || result.temporary || result.raw_end != SIZE_MAX) error(node, msg::view_escape);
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
                    result = evaluate(values, item->array);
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
                            result.merge(evaluate(branch, handler.body));
                            merge(values, branch);
                        }
                        if (!exceptional) exceptional = *failed;
                        else merge(*exceptional, *failed);
                    }
                } else if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                    evaluate(values, unary->operand);
                }
                if (borrow) return { {}, true };
                return view ? result : loans{};
            }

            void transfer(const basic_block& block, state& values) {
                exceptional.reset();
                for (auto node : block.operations) evaluate(values, node);
                if (const auto* test = std::get_if<conditional_jump>(&block.terminator)) evaluate(values, test->condition);
                if (const auto* raised = std::get_if<throw_terminator>(&block.terminator)) {
                    evaluate(values, raised->expression);
                    if (!exceptional) exceptional = values;
                    else merge(*exceptional, values);
                }
                if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) {
                    const auto result = std::get<return_statement>(tree[exit->statement].value).expression;
                    if (result) check_return(*result, evaluate(values, *result));
                }
            }

        public:
            view_checker(compilation_unit_result& source, const lifetimes& scopes, const summaries& results,
                         const evaluation_result& evaluation, bool diagnose) :
                source(source), scopes(scopes), results(results), file(source, evaluation), tree(file.syntax.tree), diagnose(diagnose) {}

            parameters run(node_id owner) {
                const auto* graph = file.flow_for(owner);
                if (!graph) return {};
                std::vector<std::optional<state>> entries(graph->blocks.size());
                std::deque<key> work{ graph->entry.index };
                auto& start = entries[work.front()].emplace();
                if (auto id = file.symbol_for(owner)) {
                    function = std::get_if<function_symbol>(&source.symbols[id->index].value);
                    if (function) for (auto argument : function->parameters) {
                        if (contains_string_view(std::get<parameter_symbol>(source.symbols[argument.index].value).type))
                            start[argument.index].sources.insert(argument.index);
                    }
                }
                while (!work.empty()) {
                    const auto index = work.front();
                    work.pop_front();
                    const auto& block = graph->blocks[index];
                    auto values = *entries[index];
                    transfer(block, values);
                    block.for_each_successor([&](block_id target) {
                        const bool handler = std::ranges::any_of(block.handlers, [&](auto& h) { return h.target == target; });
                        const auto& next = handler && exceptional ? *exceptional : values;
                        auto& entry = entries[target.index];
                        if (!entry) entry = next;
                        else if (!merge(*entry, next)) return;
                        work.push_back(target.index);
                    });
                }
                return returned;
            }
        };
    }

    void check_view_lifetimes(compilation_context& context) {
        struct task {
            key file_index;
            node_id owner;
            const evaluation_result* evaluation;
            parameters* dependencies;
        };
        std::vector<task> tasks;
        std::map<key, lifetimes> scopes;
        summaries results;
        for (key i = 0; i < context.files.size(); ++i) {
            auto& source = context.files[i];
            if (source.syntax.has_errors() ||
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
                parameters* dependencies = nullptr;
                if (auto id = source.symbol_for(owner)) {
                    const auto* fn = std::get_if<function_symbol>(&context[*id].value);
                    if (fn && contains_string_view(fn->return_type)) dependencies = &results[{ i, id->index }];
                }
                if (const auto instances = source.instances.find(index); instances != source.instances.end()) {
                    for (auto& instance : instances->second) tasks.push_back({ i, owner, &instance.evaluated, dependencies });
                } else tasks.push_back({ i, owner, &source.evaluated, dependencies });
            }
        }

        // Propagate just the view parameters that can reach a return. This
        // also handles recursive calls and forwarding across source files.
        auto analyze = [&](const task& item, bool diagnose) {
            return view_checker(context.files[item.file_index], scopes.at(item.file_index), results,
                                *item.evaluation, diagnose).run(item.owner);
        };
        bool changed;
        do {
            changed = false;
            for (const auto& item : tasks) {
                if (!item.dependencies) continue;
                for (auto index : analyze(item, false)) changed |= item.dependencies->insert(index).second;
            }
        } while (changed);
        for (const auto& item : tasks) analyze(item, true);
    }
} // namespace mamba::detail
