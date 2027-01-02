#include <code_analysis/binding/construction.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/value_sources.h>
#include <code_analysis/parser/syntax_children.h>
#include <messages.h>

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <set>

namespace mamba::detail {
    namespace {
        using key = std::pair<std::size_t, std::size_t>;
        key identity(symbol_id id) { return { id.file_index, id.index }; }

        // Joining branches keeps both possibilities. A read needs the field
        // on every incoming edge, a val initializer needs it on no edge.
        enum field_state : unsigned char { empty = 1, ready = 2 };
        struct state {
            std::vector<unsigned char> fields;
            bool reachable = false;

            bool merge(const state& other) {
                if (!other.reachable) return false;
                if (!reachable) {
                    *this = other;
                    return true;
                }
                bool changed = false;
                for (std::size_t i = 0; i < fields.size(); ++i) {
                    const auto combined = fields[i] | other.fields[i];
                    changed |= combined != fields[i];
                    fields[i] = combined;
                }
                return changed;
            }
        };

        struct origin {
            const compilation_unit_result& source;
            symbol_id receiver;
            std::optional<source_span> call_site{};
        };
        using handler = std::function<void(exception_domain, const state&)>;

        class initialization {
            compilation_context& context;
            compilation_unit_result& file;
            type_symbol level;
            const native_type& record;
            const function_declaration& constructor;
            std::set<key> reported;
            std::set<key> active;
            bool provisional = false;
            const transfer_frame<state>* frame = nullptr;

            void diagnose(source_span span, std::size_t index, message_id<1> message) {
                if (provisional || !reported.emplace(span.offset, index).second) return;
                auto issue = binding_diagnostic::at(span, file.syntax.language, message, record.fields[index].first);
                issue.detail = binding_diagnostic::field_initialization{constructor.name, level, index};
                file.binding_diagnostics.push_back(std::move(issue));
            }

            void require_all(const state& path, source_span site, bool exiting) {
                if (!path.reachable) return;
                for (std::size_t i = 0; i < path.fields.size(); ++i)
                    if (path.fields[i] != ready) diagnose(site, i, exiting ? msg::field_not_initialized : msg::field_read_before_init);
            }

            std::optional<std::size_t> field(const compilation_unit_result& source, node_id node, symbol_id receiver) const {
                const auto* value = source.expression_for(node);
                if (!value || !value->operation || value->operation->operation != token_kind::dot) return {};
                const auto& op = *value->operation;
                if (op.field_index >= record.fields.size() || !is_native_type(op.operand_type)) return {};
                if (&context.declarations.native_definition(op.operand_type) != &record) return {};
                if (const auto* member = std::get_if<unary_expression>(&source.syntax.tree[node].value)) node = member->operand;
                if (source.symbol_for(node) != receiver) return {};
                return op.field_index;
            }

            bool passes_receiver(const origin& at, node_id arg) const {
                return std::holds_alternative<name_expression>(at.source.syntax.tree[arg].value) && at.source.symbol_for(arg) == at.receiver;
            }

            // A method sees the fields that are ready when the call starts,
            // including initializations performed by later arguments.
            void check_call(const origin& at, const call_expression& call, symbol_id id, source_span site, const state& path) {
                for (std::size_t i = 0; i < call.arguments.size(); ++i) {
                    if (!passes_receiver(at, call.arguments[i])) continue;
                    auto target = id;
                    if (i == 0 && call.method && !call.super_call) {
                        const auto slot = std::get<function_symbol>(context[target].value).virtual_slot;
                        const auto table = context.virtual_tables.find(level);
                        if (slot && table != context.virtual_tables.end() && *slot < table->second.size()) target = table->second[*slot];
                    }
                    const auto& method = std::get<function_symbol>(context[target].value);
                    if (context.function_syntax(target).modifiers.abstract) {
                        if (!provisional && reported.emplace(site.offset, path.fields.size()).second)
                            file.binding_diagnostics.push_back({ site, file.syntax.language(msg::abstract_during_construction, context[target].name) });
                        continue;
                    }
                    if (!record.abstract && std::ranges::all_of(path.fields, [](auto status) { return status == ready; })) continue;
                    const auto& owner = context.files[target.file_index];
                    const auto* body = owner.flow_for(method.declaration);
                    if (!body || i >= method.parameters.size()) {
                        require_all(path, site, false);
                        continue;
                    }
                    const auto parameter = method.parameters[i];
                    if (!active.insert(identity(parameter)).second) continue;
                    // A helper may read initialized fields but cannot establish
                    // definite initialization for its caller.
                    analyze({ owner, parameter, site }, *body, path);
                    active.erase(identity(parameter));
                }
            }

            void write(const origin& at, const assignment_expression& assignment, std::size_t index, source_span site, state& path) {
                auto& status = path.fields[index];
                if (at.call_site && status != ready) diagnose(site, index, msg::field_read_before_init);
                const bool once = record.access[index] == field_access::val || record.access[index] == field_access::ref ||
                    is_fixed_array(record.fields[index].second);
                if (once && (status & ready)) diagnose(site, index, msg::field_reinitialized);
                if (!at.call_site && file.expressions[assignment.target.index]) {
                    auto& value = *file.expressions[assignment.target.index];
                    value.write = status == empty ? field_write::initialization :
                        status == ready ? field_write::assignment : field_write::conditional_initialization;
                }
                status = ready;
            }

            void select(const origin& at, const match_statement& choice, state& path, const handler& unwind, state* absent) {
                if (choice.subject) visit(at, *choice.subject, path, unwind, absent);
                state result;
                for (const auto& arm : choice.arms) {
                    state hit;
                    if (arm.tests.empty()) {
                        hit = path;
                        path.reachable = false;
                    }
                    for (auto test : arm.tests) {
                        visit(at, test, path, unwind, absent);
                        hit.merge(path);
                    }
                    for (auto binding : arm.bindings) visit(at, binding, hit, unwind, absent);
                    if (arm.guard) {
                        visit(at, *arm.guard, hit, unwind, absent);
                        path.merge(hit);
                    }
                    visit(at, arm.body, hit, unwind, absent);
                    result.merge(hit);
                }
                if (choice.fallback) {
                    visit(at, *choice.fallback, path, unwind, absent);
                    result.merge(path);
                }
                path = std::move(result);
            }

            void attempt(const origin& at, const try_expression& expression, state& path, const handler& unwind, state* absent) {
                std::vector<state> caught(expression.handlers.size());
                state empty_result;
                if (provisional) {
                    for (auto& entry : caught) entry = path;
                    if (expression.kind == try_kind::optional) empty_result = path;
                }
                visit(at, expression.body, path, [&](exception_domain e, const state& site) {
                    if (expression.kind == try_kind::forced) return;
                    if (expression.kind == try_kind::optional) {
                        empty_result.merge(site);
                        return;
                    }
                    for (std::size_t i = 0; i < caught.size(); ++i) {
                        const auto& arm = expression.handlers[i];
                        exception_domain filter;
                        arm.for_each_pattern([&](auto pattern) { filter.unite(exception_filter(context, at.source, pattern)); });
                        if (e.intersect(filter).empty()) continue;
                        caught[i].merge(site);
                        if (!arm.guard) e = e.without(filter);
                        if (e.empty()) return;
                    }
                    if (unwind) unwind(e, site);
                }, absent);
                path.merge(empty_result);
                for (std::size_t i = 0; i < caught.size(); ++i) {
                    const auto& arm = expression.handlers[i];
                    if (arm.guard) {
                        visit(at, *arm.guard, caught[i], unwind, absent);
                        for (std::size_t next = i + 1; next < caught.size(); ++next) {
                            if (caught[next].reachable) caught[next].merge(caught[i]);
                        }
                    }
                    visit(at, arm.body, caught[i], unwind, absent);
                    path.merge(caught[i]);
                }
            }

            // The work stack keeps ordinary expressions iterative. A completion
            // runs after every operand, at the exact point a call can fail or a
            // field becomes initialized.
            void visit(const origin& at, node_id root, state& path, const handler& unwind, state* absent = nullptr) {
                const auto& source = at.source;
                struct action { node_id node; bool finish = false; };
                std::vector<action> pending{ { root } };
                while (path.reachable && !pending.empty()) {
                    const auto [node, finish] = pending.back();
                    pending.pop_back();
                    const auto& current = source.syntax.tree[node];
                    const auto site = at.call_site.value_or(current.span);
                    const auto* assignment = std::get_if<assignment_expression>(&current.value);
                    const auto* call = std::get_if<call_expression>(&current.value);
                    const auto* unary = std::get_if<unary_expression>(&current.value);
                    const auto id = call ? source.symbol_for(node) : std::nullopt;
                    const bool known = id && std::holds_alternative<function_symbol>(context[*id].value);
                    if (finish) {
                        if (frame && (std::holds_alternative<break_statement>(current.value) || std::holds_alternative<continue_statement>(current.value)))
                            frame->send(node, path);
                        if (known) check_call(at, *call, *id, site, path);
                        if (unwind) {
                            if (auto raised_set = operation_exceptions(context, source, node, false); !raised_set.empty()) unwind(std::move(raised_set), path);
                            if (const auto* raised = std::get_if<throw_statement>(&current.value))
                                if (auto raised_set = operation_exceptions(context, source, raised->expression, true); !raised_set.empty()) unwind(std::move(raised_set), path);
                        }
                        if (assignment) {
                            if (auto index = field(source, assignment->target, at.receiver)) write(at, *assignment, *index, site, path);
                        }
                        if (absent && unary && unary->operation == token_kind::safe_unwrap) absent->merge(path);
                        if (const auto* value = source.expression_for(node); value && value->noreturn) path.reachable = false;
                        continue;
                    }
                    if (std::holds_alternative<lambda_expression>(current.value) || std::holds_alternative<unevaluated_expression>(current.value) ||
                        std::holds_alternative<layout_expression>(current.value)) continue;
                    pending.push_back({ node, true });
                    if (assignment) {
                        if (assignment->conditional_write) pending.push_back({ assignment->value });
                        if (const auto index = field(source, assignment->target, at.receiver)) {
                            const auto& op = source.expression_for(assignment->target)->operation;
                            if ((assignment->operation != token_kind::equals || (op && op->mapped_access)) && path.fields[*index] != ready)
                                diagnose(site, *index, msg::field_read_before_init);
                        } else if (!assignment->overloaded_compound()) pending.push_back({ assignment->target });
                        if (!assignment->conditional_write) pending.push_back({ assignment->value });
                    } else if (auto index = field(source, node, at.receiver)) {
                        if (path.fields[*index] != ready) diagnose(site, *index, msg::field_read_before_init);
                    } else if (call) {
                        for (auto step = call->arguments.size(); step > 0; --step) {
                            const auto arg = call->arguments[call->parameter_at(step - 1)];
                            if (!known || !passes_receiver(at, arg)) pending.push_back({ arg });
                        }
                    } else if (const auto* choice = std::get_if<match_statement>(&current.value)) {
                        select(at, *choice, path, unwind, absent);
                    } else if (const auto* binary = std::get_if<binary_expression>(&current.value);
                               binary && (binary->operation == token_kind::double_ampersand || binary->operation == token_kind::double_pipe || binary->operation == token_kind::coalesce)) {
                        visit(at, binary->left, path, unwind, absent);
                        auto taken = path;
                        visit(at, binary->right, taken, unwind, absent);
                        path.merge(taken);
                    } else if (unary && unary->operation == token_kind::safe_chain) {
                        state skipped;
                        visit(at, unary->operand, path, unwind, &skipped);
                        path.merge(skipped);
                    } else if (const auto* expression = std::get_if<try_expression>(&current.value)) {
                        attempt(at, *expression, path, unwind, absent);
                    } else if (const auto* control = std::get_if<control_expression>(&current.value)) {
                        if (const auto* graph = source.flow_for(node)) path = analyze(at, *graph, path, unwind);
                        else pending.push_back({ control->statement });
                    } else if (const auto* exit = std::get_if<return_statement>(&current.value); exit && exit->completes_construction) {
                        if (!at.call_site) require_all(path, constructor.name, true);
                    } else {
                        if (std::holds_alternative<name_expression>(current.value) && source.symbol_for(node) == at.receiver)
                            require_all(path, site, false);
                        const auto start = pending.size();
                        auto syntax = current.value;
                        visit_children(syntax, [&](node_id child) { pending.push_back({ child }); });
                        std::reverse(pending.begin() + start, pending.end());
                    }
                }
            }

            state analyze(const origin& at, const control_flow_graph& graph, const state& entry, const handler& outer = {}) {
                std::vector<state> incoming(graph.blocks.size());
                std::deque<block_id> pending{ graph.entry };
                incoming[graph.entry.index] = entry;
                auto merge = [&](block_id target, const state& path) {
                    if (incoming[target.index].merge(path)) pending.push_back(target);
                };
                transfer_frame<state> current{graph, frame, merge};
                frame = &current;
                while (!pending.empty()) {
                    const auto id = pending.front();
                    pending.pop_front();
                    const auto& block = graph.blocks[id.index];
                    auto path = incoming[id.index];
                    handler unwind = outer;
                    if (!block.handlers.empty()) {
                        if (provisional) for (auto arm : block.handlers) merge(arm.target, path);
                        unwind = [&](exception_domain e, const state& site) {
                            for (auto arm : block.handlers) {
                                const auto filter = exception_filter(context, at.source, arm.pattern);
                                if (!e.intersect(filter).empty()) {
                                    merge(arm.target, site);
                                    e = e.without(filter);
                                    if (e.empty()) return;
                                }
                            }
                            if (outer) outer(e, site);
                        };
                    }
                    for (auto node : block.operations) {
                        visit(at, node, path, unwind);
                        if (provisional) for (auto arm : block.handlers) merge(arm.target, path);
                    }
                    if (block.yielded) visit(at, *block.yielded, path, unwind);
                    if (block.loop_exit && std::holds_alternative<unreachable_terminator>(block.terminator))
                        visit(at, *block.loop_exit, path, unwind);
                    if (!path.reachable) continue;
                    const auto& term = block.terminator;
                    if (const auto* branch = std::get_if<conditional_jump>(&term)) {
                        visit(at, branch->condition, path, unwind);
                        merge(branch->if_true, path);
                        merge(branch->if_false, path);
                    } else if (const auto* edge = std::get_if<jump>(&term)) {
                        merge(edge->target, path);
                    } else if (std::holds_alternative<return_terminator>(term)) {
                        if (!at.call_site) require_all(path, constructor.name, true);
                        else visit(at, std::get<return_terminator>(term).statement, path, unwind);
                    } else if (const auto* raised = std::get_if<throw_terminator>(&term)) {
                        visit(at, raised->expression, path, unwind);
                        if (unwind && path.reachable)
                            if (auto raised_set = operation_exceptions(context, at.source, raised->expression, true); !raised_set.empty()) unwind(std::move(raised_set), path);
                    }
                }
                frame = current.outer;
                return std::move(incoming[graph.fallthrough.index]);
            }

        public:
            initialization(compilation_context& context, compilation_unit_result& file, type_symbol level, const function_declaration& constructor, bool provisional) :
                context(context), file(file), level(level), record(context.declarations.native_definition(level)), constructor(constructor), provisional(provisional) {}

            void check(const control_flow_graph& graph, symbol_id receiver, bool delegated) {
                analyze({ file, receiver }, graph, { std::vector<unsigned char>(record.fields.size(), delegated ? ready : empty), true });
            }
        };
    }

    void check_construction(compilation_context& context, bool after_inference) {
        std::map<key, key> delegates;
        for (auto& file : context.files) {
            const bool exceptions = context.allocation_error || file.syntax.has_exception_syntax;
            if (file.syntax.has_errors() || (after_inference && !exceptions)) continue;
            const bool provisional = !after_inference && exceptions;
            const auto& tree = file.syntax.tree;
            for (const auto& [index, graph] : file.control_flow) {
                const node_id node{ index };
                const auto* fn = std::get_if<function_declaration>(&tree[node].value);
                if (!fn || !fn->body() || fn->constructor == constructor_kind::field_defaults) continue;
                if (fn->constructor == constructor_kind::none && !fn->destructor) continue;
                const auto ctor = file.symbol_for(node);
                if (!ctor) continue;
                const auto& signature = std::get<function_symbol>(context[*ctor].value);
                if (fn->destructor && !signature.parameters.empty()) {
                    const auto receiver = signature.parameters.front();
                    const auto type = std::get<parameter_symbol>(context[receiver].value).type;
                    if (is_native_type(type) && context.declarations.native_definition(type).abstract)
                        initialization(context, file, type, *fn, provisional).check(graph, receiver, true);
                }
                if (fn->constructor == constructor_kind::none) continue;
                const auto& statements = std::get<block_statement>(tree[*fn->body()].value).statements;
                if (statements.empty()) continue;
                const auto* variable = std::get_if<variable_declaration>(&tree[statements.front()].value);
                const auto receiver = file.symbol_for(statements.front());
                if (!variable || !variable->constructing || !receiver) continue;
                const auto type = signature.return_type;
                if (!is_native_type(type)) continue;
                const auto& record = context.declarations.native_definition(type);
                // A copy or move constructor keeps its special-member kind
                // when it delegates. The receiver initializer records : this.
                const auto* initializer = std::get_if<call_expression>(&tree[variable->initializer].value);
                const bool delegated = initializer && initializer->delegation && !initializer->base_init;
                if (!after_inference && delegated) {
                    if (const auto callee = file.symbol_for(variable->initializer)) delegates.emplace(identity(*ctor), identity(*callee));
                } else if (!after_inference && record.base != type_symbol::error) {
                    const auto* next = statements.size() > 1 ? std::get_if<expression_statement>(&tree[statements[1]].value) : nullptr;
                    const auto* call = next ? std::get_if<call_expression>(&tree[next->expression].value) : nullptr;
                    if (!call || !call->base_init) file.binding_diagnostics.push_back(binding_diagnostic::at(fn->name, file.syntax.language, msg::missing_base_constructor));
                }
                initialization(context, file, type, *fn, provisional).check(graph, *receiver, delegated);
            }
        }
        std::set<key> done;
        for (const auto& [from, to] : delegates) {
            std::set<key> path;
            for (auto current = from; delegates.contains(current) && !done.contains(current); current = delegates.at(current)) {
                if (path.insert(current).second) continue;
                auto& file = context.files[current.first];
                file.binding_diagnostics.push_back({ file.symbols[current.second].name_span, file.syntax.language(msg::constructor_cycle) });
                break;
            }
            done.insert(path.begin(), path.end());
        }
    }
} // namespace mamba::detail
