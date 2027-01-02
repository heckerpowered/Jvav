#include <code_analysis/flow/closures.h>
#include <code_analysis/binding/value_sources.h>
#include <messages.h>

#include <algorithm>
#include <deque>

namespace mamba::detail {
    namespace {
        using key = closure_plan::key;

        // A value, its destinations and the parameters that receive it share
        // one representation. Erased slots link only the callbacks that can
        // flow through the same erased value. Slot zero needs no representation.
        class value_flow {
            compilation_context& context;
            closure_plan& plan;
            std::vector<key> parents{ 0 };
            // An array, native field or foreign call can hide its source.
            // Merge their erased payloads conservatively by exact signature.
            key shared_storage = 0;
            std::map<key, key> conversions;
            std::map<type_symbol, key> concrete_slots;

            key create(type_symbol signature) {
                signature = optional_base(signature);
                if (!is_function_pointer(signature) && !context.declarations.erased(signature)) return 0;
                const auto index = parents.size();
                parents.push_back(index);
                plan.families.push_back({ signature });
                return index;
            }

            key root(key slot) {
                while (parents[slot] != slot) {
                    parents[slot] = parents[parents[slot]];
                    slot = parents[slot];
                }
                return slot;
            }

            // A concrete closure can travel inside any number of generic
            // records. Its type alone identifies the one possible producer.
            key concrete_slot(type_symbol type) {
                const auto signature = context.declarations.callable_type(type);
                if (!is_struct_type(type) || signature == type_symbol::error) return 0;
                auto& slot = concrete_slots[type];
                if (!slot) {
                    slot = create(signature);
                    plan.families[slot].carries_environment = true;
                }
                return slot;
            }

            void join(key a, key b) {
                a = root(a);
                b = root(b);
                if (!a || !b || a == b) return;
                if (a > b) std::swap(a, b);
                parents[b] = a;
                auto& into = plan.families[a];
                auto& from = plan.families[b];
                if (from.native_use) into.native_use = from.native_use;
                into.carries_environment |= from.carries_environment;
                into.producers.insert(into.producers.end(), from.producers.begin(), from.producers.end());
                for (const auto& [position, slot] : from.components) {
                    auto [it, inserted] = into.components.emplace(position, slot);
                    if (!inserted) join(it->second, slot);
                }
            }

            bool erased(key slot) const {
                return slot && context.declarations.erased(plan.families[slot].signature);
            }

            // For erased storage the component key is the full source type,
            // including every optional layer. Such a component determines the
            // payload layout, never the layout of the enclosing `object`.
            key cross_boundary(key storage, type_symbol type, key slot) {
                if (!is_function_pointer(optional_base(type))) return 0;
                if (!slot) slot = create(type);
                if (storage) connect(storage, static_cast<key>(type), slot);
                return slot;
            }

            void connect(key callable, key position, key slot) {
                if (!slot || !callable) return;
                auto& parts = plan.families[root(callable)].components;
                const auto [it, inserted] = parts.emplace(position, slot);
                if (!inserted) join(it->second, slot);
            }

            static key lookup(const std::map<key, key>& slots, key index) {
                const auto it = slots.find(index);
                return it == slots.end() ? 0 : it->second;
            }

            key binding(symbol_id id) const {
                return lookup(plan.units[id.file_index].bindings, id.index);
            }

            key converted(const closure_plan::unit& unit, node_id node) const {
                if (const auto it = conversions.find(node.index); it != conversions.end()) return it->second;
                return lookup(unit.values, node.index);
            }

            void native(key slot, key file, node_id site) {
                if (erased(slot)) join(slot, shared_storage);
                else if (slot) plan.families[root(slot)].native_use = template_source{ file, site.index };
            }

            void index_file(key file_index) {
                const auto& file = context.files[file_index];
                auto& slots = plan.units[file_index];
                for (key i = 0; i < file.symbols.size(); ++i) {
                    const auto& symbol = file.symbols[i];
                    const auto type = std::visit([](const auto& value) {
                        using T = std::decay_t<decltype(value)>;
                        if constexpr (std::is_same_v<T, variable_symbol>) return value.type.value_or(type_symbol::error);
                        else if constexpr (std::is_same_v<T, parameter_symbol>) return value.type;
                        else return value.return_type;
                    }, symbol.value);
                    const auto slot = create(type);
                    if (!slot) continue;
                    slots.bindings.emplace(i, slot);
                    auto owner = symbol_id{ file_index, i };
                    if (const auto* param = std::get_if<parameter_symbol>(&symbol.value)) owner = param->function;
                    const auto* fn = std::get_if<function_symbol>(&context[owner].value);
                    const auto site = fn ? fn->declaration : std::get<variable_symbol>(symbol.value).declaration;
                    if ((fn && context.function_syntax(owner).external()) ||
                        (!erased(slot) && context.declarations.signature(optional_base(type)).abi != external_abi::c)) native(slot, file_index, site);
                }
                for (key i = 0; i < file.expressions.size(); ++i) {
                    const auto& expr = file.expressions[i];
                    if (!expr) continue;
                    if (const auto slot = create(expr->type)) slots.values.emplace(i, slot);
                }
            }

            void produce(key file_index, key index, key slot, symbol_id function, const closure_info* closure,
                         type_symbol source_record = type_symbol::error) {
                if (!slot) return;
                auto& family = plan.families[root(slot)];
                family.producers.push_back({ function, index, file_index, source_record });
                family.carries_environment |= source_record != type_symbol::error || (closure && !closure->captures.empty());
                const auto& fn = std::get<function_symbol>(context[function].value);
                connect(slot, 0, binding(function));
                const auto count = fn.parameters.size() - (closure ? closure->captures.size() : 0);
                for (key i = 0; i < count; ++i) connect(slot, i + 1, binding(fn.parameters[i]));
                if (!closure) return;
                for (const auto& input : closure->captures) join(binding(input.parameter), binding(input.source));
            }

            void connect_call(key index, node_id node, const call_expression& call, key result) {
                const auto& file = context.files[index];
                auto& slots = plan.units[index];
                auto value = [&](node_id n) { return converted(slots, n); };
                if (auto it = file.indirect_calls.find(node.index); it != file.indirect_calls.end()) {
                    const auto& target = it->second;
                    const auto start = target.binding ? 0u : 1u;
                    if (target.field) {
                        native(result, index, node);
                        for (auto arg : call.arguments) native(value(arg), index, arg);
                        return;
                    }
                    const auto slot = is_struct_type(target.type) ? concrete_slot(target.type) :
                        target.binding ? binding(*target.binding) : value(call.arguments.front());
                    if (slot) slots.calls.emplace(node.index, slot);
                    connect(slot, 0, result);
                    for (key i = start; i < call.arguments.size(); ++i)
                        connect(slot, i + 1 - start, value(call.arguments[i]));
                    return;
                }
                const auto id = file.symbol_for(node);
                if (!id || !std::holds_alternative<function_symbol>(context[*id].value)) {
                    if (erased(result) && call.instruction == instruction_kind::none && call.arguments.size() == 1) {
                        join(result, value(call.arguments.front()));
                        return;
                    }
                    for (auto arg : call.arguments) native(value(arg), index, arg);
                    native(result, index, node);
                    return;
                }
                join(result, binding(*id));
                // A synchronous block is invoked synchronously. Its expression
                // result is not a function value passed to the method.
                if (iteration_instruction(call.instruction)) return;
                const auto& fn = std::get<function_symbol>(context[*id].value);
                for (key i = 0; i < std::min(fn.parameters.size(), call.arguments.size()); ++i) {
                    const auto arg = call.arguments[i];
                    const auto parameter = binding(fn.parameters[i]);
                    join(parameter, value(arg));
                    if (parameter && (!value(arg) || context.function_syntax(*id).external())) native(parameter, index, arg);
                }
            }

            // A virtual slot and all its implementations must agree on the
            // representation of both arguments and results. Receiver types
            // differ by construction and are handled by the dispatch table.
            void connect_overrides(key index) {
                const auto& symbols = context.files[index].symbols;
                for (key i = 0; i < symbols.size(); ++i) {
                    const auto* method = std::get_if<function_symbol>(&symbols[i].value);
                    if (!method) continue;
                    for (const auto& [owner, target] : method->dispatch_targets) {
                        join(binding({ index, i }), binding(target));
                        const auto& implementation = std::get<function_symbol>(context[target].value);
                        for (key p = 1; p < method->parameters.size(); ++p)
                            join(binding(method->parameters[p]), binding(implementation.parameters.at(p)));
                    }
                }
            }

            void connect_file(key index) {
                const auto& file = context.files[index];
                auto& slots = plan.units[index];
                auto value = [&](node_id n) { return converted(slots, n); };
                conversions.clear();
                for (key i = 0; i < file.expressions.size(); ++i) {
                    const auto& expr = file.expressions[i];
                    if (!expr || (expr->conversion != implicit_conversion::interface_wrap && expr->conversion != implicit_conversion::borrow_erased)) continue;
                    const auto slot = create(expr->converted_type());
                    conversions.emplace(i, slot);
                    cross_boundary(slot, expr->type, lookup(slots.values, i));
                }
                auto assign = [&](key slot, node_id source) {
                    if (slot && !value(source)) native(slot, index, source);
                    else join(slot, value(source));
                };
                for (key i = 0; i < file.syntax.tree.nodes.size(); ++i) {
                    const node_id node{ i };
                    const auto& syntax = file.syntax.tree[node].value;
                    const auto slot = lookup(slots.values, i);
                    const auto id = file.symbol_for(node);
                    if (const auto closure = file.closures.find(i); closure != file.closures.end()) {
                        const auto* bound = file.expression_for(node);
                        const auto producer = slot || !bound ? slot : concrete_slot(bound->type);
                        produce(index, i, producer, closure->second.function, &closure->second);
                    } else if (const auto address = file.function_addresses.find(i); address != file.function_addresses.end()) {
                        produce(index, i, slot, address->second, nullptr);
                    } else if (const auto* var = std::get_if<variable_declaration>(&syntax)) {
                        if (id) assign(binding(*id), var->initializer);
                    } else if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                        const auto* input = file.expression_for(group->expression);
                        if (slot && input && is_struct_type(input->type) && context.declarations.callable_type(input->type) != type_symbol::error) {
                            const auto& record = context.declarations.native_definition(input->type);
                            const auto& closure = context.files[record.file_index].closures.at(record.node_index);
                            produce(index, i, slot, closure.function, &closure, input->type);
                        } else join(slot, value(group->expression));
                    } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                        if (file.expression_for(node)) connect_call(index, node, *call, slot);
                    } else if (const auto* store = std::get_if<assignment_expression>(&syntax)) {
                        join(slot, value(store->target));
                        assign(value(store->target), store->value);
                    } else if (std::holds_alternative<name_expression>(syntax) && id) {
                        join(slot, binding(*id));
                    } else if (const auto* op = std::get_if<binary_expression>(&syntax)) {
                        const auto left = value(op->left);
                        const auto right = value(op->right);
                        const auto* bound = file.expression_for(node);
                        if (bound && bound->operation && is_optional(bound->operation->operand_type)) {
                            slots.operations.emplace(i, left ? left : right);
                            if (op->operation == token_kind::coalesce) {
                                join(slot, left);
                                join(slot, right);
                            }
                        } else {
                            native(left, index, node);
                            native(right, index, node);
                        }
                    } else if (const auto* op = std::get_if<unary_expression>(&syntax)) {
                        const auto input = value(op->operand);
                        const auto* bound = file.expression_for(node);
                        if (!bound) continue;
                        if (op->operation == token_kind::open_parenthesis && bound->operation && bound->operation->dynamic_target != type_symbol::error) {
                            const auto target = bound->operation->dynamic_target;
                            if (erased(input) && erased(slot)) join(input, slot);
                            else if (erased(input)) {
                                if (const auto family = cross_boundary(input, target, slot)) slots.operations.emplace(i, family);
                            } else if (input) {
                                cross_boundary(slot, bound->operation->operand_type, input);
                                slots.operations.emplace(i, input);
                            }
                        } else if (op->operation == token_kind::unwrap || op->operation == token_kind::safe_unwrap ||
                                   op->operation == token_kind::safe_chain || op->operation == token_kind::open_parenthesis ||
                                   (op->operation == token_kind::dot && input)) {
                            join(slot, input);
                            if (input) slots.operations.emplace(i, input);
                        } else {
                            native(input, index, node);
                            native(slot, index, node);
                        }
                    } else if (const auto* array = std::get_if<array_expression>(&syntax)) {
                        for (const auto element : array->elements) native(value(element), index, element);
                    } else if (slot && !std::holds_alternative<null_expression>(syntax)) {
                        if (!visit_alternatives(file, node, syntax, [&](node_id result) { join(slot, value(result)); }))
                            native(slot, index, node);
                    }
                }
                for (const auto& [owner, graph] : file.control_flow) {
                    const auto function = file.symbol_for({ owner });
                    if (!function || !binding(*function)) continue;
                    auto connect_return = [&](node_id statement) {
                        const auto* result = std::get_if<return_statement>(&file.syntax.tree[statement].value);
                        if (result && result->expression) assign(binding(*function), *result->expression);
                    };
                    for (const auto& block : graph.blocks) {
                        if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) connect_return(exit->statement);
                        for (const auto& edge : block.expression_exits) if (!edge.target) connect_return(edge.statement);
                    }
                }
            }

            void compact() {
                auto canonical = [&](auto& map) {
                    for (auto& [index, slot] : map) slot = root(slot);
                };
                for (auto& file : plan.units) {
                    canonical(file.bindings);
                    canonical(file.values);
                    canonical(file.calls);
                    canonical(file.operations);
                }
                // A factory returning a closure, or a function taking one, also
                // needs the internal call convention even without captures.
                std::vector<std::vector<key>> parents_of(plan.families.size());
                std::deque<key> pending;
                for (key i = 1; i < plan.families.size(); ++i) {
                    if (root(i) != i || erased(i)) continue;
                    auto& family = plan.families[i];
                    canonical(family.components);
                    for (const auto& [position, component] : family.components) parents_of[component].push_back(i);
                    if (family.carries_environment) pending.push_back(i);
                }
                while (!pending.empty()) {
                    const auto id = pending.front();
                    pending.pop_front();
                    for (auto caller : parents_of[id]) {
                        if (plan.families[caller].carries_environment) continue;
                        plan.families[caller].carries_environment = true;
                        pending.push_back(caller);
                    }
                }
            }

            void constrain_callbacks() {
                // Resolve paths after merging. The call and the declaration
                // that supplies its signature can be in different files.
                for (key f = 0; f < plan.units.size(); ++f) {
                    const auto& file = context.files[f];
                    for (const auto& [symbol, paths] : file.native_callbacks) {
                        const auto id = symbol_id{ f, symbol };
                        const auto site = std::visit([&](const auto& item) -> node_id {
                            if constexpr (std::is_same_v<std::decay_t<decltype(item)>, parameter_symbol>)
                                return std::get<function_symbol>(context[item.function].value).declaration;
                            else return item.declaration;
                        }, context[id].value);
                        for (const auto& path : paths) {
                            auto slot = binding(id);
                            for (const auto position : path) {
                                if (!slot) break;
                                slot = lookup(plan.families[slot].components, position);
                            }
                            if (slot && !plan.families[slot].native_use) native(slot, f, site);
                        }
                    }
                }
            }

            void report_boundary(key slot) {
                const auto& family = plan.families[slot];
                auto site = family.native_use;
                if (!site) {
                    // A component with an explicit native requirement already
                    // identifies the offending value more precisely.
                    for (const auto& [position, part] : family.components)
                        if (plan.families[part].native_use && plan.families[part].carries_environment) return;
                    for (key f = 0; f < plan.units.size() && !site; ++f)
                        for (auto [n, target] : plan.units[f].calls)
                            if (target == slot) site = template_source{ f, n };
                }
                if (!site) return;
                const auto& use = context.files[site->file_index].syntax.tree.nodes[site->node_index].value;
                if (std::holds_alternative<function_declaration>(use) || std::holds_alternative<variable_declaration>(use)) {
                    for (const auto& source : family.producers) {
                        const auto& closures = context.files[source.file].closures;
                        const auto producer = closures.find(source.expression);
                        if (producer == closures.end() || producer->second.captures.empty()) continue;
                        site = template_source{ source.file, source.expression };
                        break;
                    }
                }
                auto& file = context.files[site->file_index];
                const auto message = std::holds_alternative<binary_expression>(use) ? msg::lambda_compare : msg::lambda_native;
                file.binding_diagnostics.push_back({ file.syntax.tree.nodes[site->node_index].span, file.syntax.language(message) });
            }

            void order_environments() {
                std::vector<key> dependencies(plan.families.size());
                std::vector<std::vector<key>> users(plan.families.size());
                for (key i = 1; i < plan.families.size(); ++i) {
                    const auto& family = plan.families[i];
                    if (root(i) != i) continue;
                    if (!family.carries_environment) {
                        if (!family.native_use && !family.producers.empty()) plan.captureless.push_back(i);
                        continue;
                    }
                    if (family.native_use || family.producers.empty()) {
                        report_boundary(i);
                        continue;
                    }
                    for (const auto& source : family.producers) {
                        const auto& closures = context.files[source.file].closures;
                        const auto closure = closures.find(source.expression);
                        if (closure == closures.end()) continue;
                        for (const auto& capture : closure->second.captures) {
                            const auto part = binding(capture.source);
                            if (part && plan.families[part].carries_environment && !plan.families[part].native_use && !plan.families[part].producers.empty()) {
                                ++dependencies[i];
                                users[part].push_back(i);
                            }
                        }
                    }
                    if (!dependencies[i]) plan.order.push_back(i);
                }
                for (key n = 0; n < plan.order.size(); ++n)
                    for (auto user : users[plan.order[n]])
                        if (--dependencies[user] == 0) plan.order.push_back(user);
                for (key i = 1; i < dependencies.size(); ++i) {
                    if (!dependencies[i]) continue;
                    const auto& source = plan.families[i].producers.front();
                    auto& file = context.files[source.file];
                    file.binding_diagnostics.push_back({ file.syntax.tree.nodes[source.expression].span, file.syntax.language(msg::lambda_recursive) });
                }
            }

        public:
            value_flow(compilation_context& context, closure_plan& plan) : context(context), plan(plan) {}

            void run() {
                plan.families.push_back({ type_symbol::error });
                shared_storage = create(object_type);
                plan.units.resize(context.files.size());
                for (key i = 0; i < context.files.size(); ++i) index_file(i);
                for (key i = 0; i < context.files.size(); ++i) {
                    connect_overrides(i);
                    connect_file(i);
                }
                compact();
                constrain_callbacks();
                order_environments();
            }
        };
    }

    void analyze_closures(compilation_context& context) {
        context.closure_layouts.reset();
        if (std::ranges::none_of(context.files, [](const auto& file) { return !file.closures.empty(); })) return;
        for (const auto& file : context.files) {
            if (file.syntax.has_errors() || std::ranges::any_of(file.binding_diagnostics, [](const auto& d) {
                return d.severity == diagnostic_severity::error;
            })) return;
        }
        auto plan = std::make_shared<closure_plan>();
        value_flow(context, *plan).run();
        context.closure_layouts = std::move(plan);
    }
} // namespace mamba::detail
