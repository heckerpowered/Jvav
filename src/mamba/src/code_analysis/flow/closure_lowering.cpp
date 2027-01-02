#include <code_analysis/flow/closures.h>
#include <code_analysis/flow/lowering.h>
#include <code_analysis/binding/construction.h>
#include <code_analysis/binding/native_faults.h>

#include <algorithm>

namespace mamba::detail {
    namespace {
        using key = closure_plan::key;
        using enum type_symbol;

        struct alternative {
            closure_plan::producer producer;
            // Indices of the fields occupied by this body, in capture order.
            std::vector<unsigned> fields;
        };

        struct environment {
            type_symbol type = error;
            std::vector<alternative> cases;
            symbol_id invoke{};
        };

        // Construct ordinary typed expressions. Both native backends already
        // know how to pass records by value and emit these calls and branches.
        class expressions {
            compilation_context& context;
            compilation_unit_result& file;
            source_span site;

        public:
            expressions(compilation_context& context, compilation_unit_result& file, source_span site) :
                context(context), file(file), site(site) {}

            node_id append(syntax_value syntax, std::optional<bound_expression> value = {}) {
                auto& nodes = file.syntax.tree.nodes;
                const node_id id{ nodes.size() };
                nodes.push_back({ site, std::move(syntax) });
                file.expressions.resize(nodes.size());
                file.expressions[id.index] = std::move(value);
                return id;
            }

            node_id name(symbol_id id, type_symbol type) {
                const auto node = append(name_expression{}, bound_expression{ type, value_category::lvalue });
                file.bindings.emplace(node.index, id);
                return node;
            }

            node_id capture(symbol_id source, type_symbol type) {
                // A constexpr local has no run-time home. Its initializer
                // already carries the value for each enclosing instance.
                if (const auto* variable = std::get_if<variable_symbol>(&context[source].value)) {
                    const auto& decl = std::get<variable_declaration>(file.syntax.tree[variable->declaration].value);
                    if (decl.requires_constant) return decl.initializer;
                }
                const auto value = name(source, type);
                const auto* parameter = std::get_if<parameter_symbol>(&context[source].value);
                if (!parameter || !parameter->requires_constant) return value;
                const auto& fn = std::get<function_symbol>(context[parameter->function].value);
                const auto instances = file.instances.find(fn.declaration.index);
                if (instances == file.instances.end()) return value;
                // The instance key contains only the constant parameters.
                std::size_t index = 0;
                for (auto id : fn.parameters) {
                    if (id == source) break;
                    if (std::get<parameter_symbol>(context[id].value).requires_constant) ++index;
                }
                for (auto& instance : instances->second) {
                    instance.evaluated.values.emplace(value.index, bound_expression{ type, value_category::prvalue, instance.arguments.at(index) });
                }
                return value;
            }

            node_id field(node_id receiver, type_symbol type, unsigned position) {
                const auto part = context.declarations.native_definition(type).fields[position].second;
                bound_operator op{ token_kind::dot, type, part };
                op.field_index = position;
                return append(unary_expression{ token_kind::dot, receiver }, bound_expression{ part, value_category::prvalue, {}, op });
            }

            node_id number(std::int32_t index) {
                return append(literal_expression{ std::uint64_t(index) }, bound_expression{ integer, value_category::prvalue, index });
            }

            node_id zero(type_symbol type) {
                if (is_struct_type(type)) {
                    std::vector<node_id> fields;
                    for (const auto& field : context.declarations.native_definition(type).fields) fields.push_back(zero(field.second));
                    return append(call_expression{ site, std::move(fields) }, bound_expression{ type });
                }
                if (is_reference_type(type) || is_pointer(type) || is_function_pointer(type)) return append(null_expression{}, bound_expression{ type });
                constant_value value;
                if (type == boolean) value = false;
                else if (type == single) value = 0.0f;
                else if (type == real) value = 0.0;
                else if (type == integer || is_enum_type(type)) value = std::int32_t(0);
                else value = sized_integer{ type, "0" };
                return append(literal_expression{ std::uint64_t(0) }, bound_expression{ type, value_category::prvalue, std::move(value) });
            }

            node_id matches(node_id tag, std::int32_t index) {
                bound_operator op{ token_kind::double_equals, integer, boolean };
                return append(binary_expression{ tag, op.operation, number(index) }, bound_expression{ boolean, value_category::prvalue, {}, op });
            }

            node_id call_body(symbol_id target, std::vector<node_id> args, type_symbol result) {
                const auto call = append(call_expression{ site, std::move(args) }, bound_expression{ result });
                file.bindings.emplace(call.index, target);
                return call;
            }

            node_id invoke(symbol_id target, std::vector<node_id> args, type_symbol result) {
                const auto call = call_body(target, std::move(args), result);
                if (result != void_type) return append(return_statement{ call });
                const auto statement = append(expression_statement{ call });
                const auto done = append(return_statement{ {} });
                return append(block_statement{ { statement, done } });
            }

            node_id new_cache(type_symbol cache) {
                std::vector<node_id> values{ number(0) };
                for (const auto& part : context.declarations.native_definition(cache).fields)
                    if (is_optional(part.second)) values.push_back(append(null_expression{}, bound_expression{ part.second }));
                return append(call_expression{ site, std::move(values) }, bound_expression{ cache });
            }

            // Each forwarding copy holds the same cache handle. The state
            // distinguishes an unevaluated operation from a cached null or
            // void result. Publish success only after construction finishes.
            node_id invoke_cached(symbol_id record, type_symbol storage, symbol_id target, std::vector<node_id> args, type_symbol result) {
                enum state { pending, evaluating, ready, failed };
                enum member : unsigned { status, failure, value };
                const auto& fields = context.declarations.native_definition(storage).fields;
                const auto cache = fields.back().second;
                const auto& parts = context.declarations.native_definition(cache).fields;
                auto read = [&](member slot) {
                    const auto receiver = field(name(record, storage), storage, static_cast<unsigned>(fields.size() - 1));
                    return field(receiver, cache, slot);
                };
                auto store = [&](member slot, node_id input) {
                    const auto type = parts[slot].second;
                    if (is_optional(type)) file.expressions[input.index]->apply_conversion(implicit_conversion::optional_wrap, type);
                    const auto destination = read(slot);
                    // The cache starts empty. Construct an owning payload
                    // directly in it, publishing its optional tag on success.
                    if (slot == value && context.declarations.indirect_result(type))
                        file.expressions[destination.index]->write = field_write::initialization;
                    const auto write = append(assignment_expression{ destination, token_kind::equals, input }, bound_expression{ type });
                    return append(expression_statement{ write });
                };
                auto payload = [&](member slot) {
                    const auto type = parts[slot].second;
                    const auto item = element_type(type);
                    bound_expression output{ item, value_category::prvalue, {}, bound_operator{ token_kind::unwrap, type, item } };
                    if (context.declarations.indirect_result(item)) output.transfer = value_transfer::copy;
                    return append(unary_expression{ token_kind::unwrap, read(slot) }, output);
                };
                std::vector<node_id> statements;
                call_expression trap{ site, {} };
                trap.instruction = instruction_kind::fastfail;
                const auto stop = append(expression_statement{ append(std::move(trap), bound_expression{ .type = void_type, .noreturn = true }) });
                statements.push_back(append(if_statement{ matches(read(status), evaluating), stop, {} }));

                std::vector<node_id> initial{ store(status, number(evaluating)) };
                const auto call = call_body(target, std::move(args), result);
                const auto evaluate = result == void_type ? append(expression_statement{ call }) : store(value, call);
                const bool fallible = !std::get<function_symbol>(context[target].value).is_noexcept();
                if (fallible) {
                    const auto caught = append(caught_value{ site }, bound_expression{ exception_type });
                    const auto handler = append(block_statement{ { store(failure, caught), store(status, number(failed)), append(throw_statement{ payload(failure) }) } });
                    initial.push_back(append(try_expression{ try_kind::statement, evaluate, { exception_handler{ {}, {}, handler } } }));
                } else initial.push_back(evaluate);
                initial.push_back(store(status, number(ready)));
                statements.push_back(append(if_statement{ matches(read(status), pending), append(block_statement{ std::move(initial) }), {} }));
                if (fallible) statements.push_back(append(if_statement{ matches(read(status), failed), append(throw_statement{ payload(failure) }), {} }));
                statements.push_back(result == void_type ? append(return_statement{ {} }) : append(return_statement{ payload(value) }));
                return append(block_statement{ std::move(statements) });
            }

            // Keep managed records intact so their ordinary copy and drop
            // operations retain and release captured handles together.
            void unpack(node_id value, type_symbol type, std::vector<node_id>& fields, unsigned& next, const alternative& body) {
                if (!is_struct_type(type) || context.declarations.indirect_result(type)) {
                    if (context.declarations.indirect_result(type)) file.expressions[value.index]->transfer = value_transfer::copy;
                    fields[body.fields.at(next++)] = value;
                    return;
                }
                const auto& parts = context.declarations.native_definition(type).fields;
                for (unsigned i = 0; i < parts.size(); ++i) unpack(field(value, type, i), parts[i].second, fields, next, body);
            }

            node_id pack(symbol_id record, type_symbol storage, type_symbol type, unsigned& next, const alternative& body) {
                if (!is_struct_type(type) || context.declarations.indirect_result(type)) {
                    const auto value = name(record, storage);
                    const auto input = body.producer.source_record == error
                        ? field(value, storage, body.fields.at(next++))
                        : field(field(value, storage, body.fields.front()), body.producer.source_record, next++);
                    if (context.declarations.indirect_result(type)) file.expressions[input.index]->transfer = value_transfer::copy;
                    return input;
                }
                std::vector<node_id> args;
                for (const auto& [field, part] : context.declarations.native_definition(type).fields)
                    args.push_back(pack(record, storage, part, next, body));
                return append(call_expression{ site, std::move(args) }, bound_expression{ type });
            }
        };

        class closure_lowering {
            compilation_context& context;
            const closure_plan& plan;
            std::vector<environment> layouts;

            type_symbol lowered_type(key slot, type_symbol type) const {
                if (layouts[slot].type == error) return type;
                if (is_optional(type)) return optional_of(lowered_type(slot, element_type(type)));
                return is_function_pointer(type) ? layouts[slot].type : type;
            }

            type_symbol component(key slot, key position, type_symbol fallback) const {
                const auto& members = plan.families[slot].components;
                const auto found = members.find(position);
                return found == members.end() ? fallback : lowered_type(found->second, fallback);
            }

            std::span<const closure_capture> captures(const alternative& body) const {
                if (body.producer.source_record != error) {
                    const auto& record = context.declarations.native_definition(body.producer.source_record);
                    return context.files[record.file_index].closures.at(record.node_index).captures;
                }
                const auto& closures = context.files[body.producer.file].closures;
                const auto found = closures.find(body.producer.expression);
                return found == closures.end() ? std::span<const closure_capture>{} : found->second.captures;
            }

            type_symbol capture_type(const closure_capture& input) const {
                const auto id = input.parameter;
                const auto type = std::get<parameter_symbol>(context[id].value).type;
                const auto& bindings = plan.units[id.file_index].bindings;
                const auto found = bindings.find(id.index);
                return found == bindings.end() ? type : lowered_type(found->second, type);
            }

            void layout(key slot) {
                auto& storage = layouts[slot];
                const auto& producers = plan.families[slot].producers;
                auto& declarations = context.declarations;
                const auto& first = producers.front();
                const auto type = context.files[first.file].expression_for({ first.expression })->type;
                if (is_struct_type(type) && declarations.callable_type(type) != error) {
                    // Generic fields already use this layout. The capture
                    // leaves occupy consecutive fields in declaration order.
                    storage.type = type;
                    auto& body = storage.cases.emplace_back(first, std::vector<unsigned>{});
                    const auto count = declarations.native_definition(type).fields.size();
                    for (unsigned i = 0; i < count; ++i) body.fields.push_back(i);
                    return;
                }
                storage.type = static_cast<type_symbol>(first_struct_type + declarations.native_types.size());
                native_type record{ "$environment$" + std::to_string(slot), producers.front().file, producers.front().expression, {} };
                record.closure_environment = true;
                record.final_ = true;
                if (producers.size() > 1) record.fields.emplace_back("tag", integer);
                // Distinct alternatives share a field whenever its type agrees.
                // Each alternative can occupy it only once.
                std::map<type_symbol, std::vector<unsigned>> offsets;
                for (const auto& producer : producers) {
                    auto& body = storage.cases.emplace_back(producer, std::vector<unsigned>{});
                    std::map<type_symbol, unsigned> used;
                    auto insert = [&](this auto& self, type_symbol type) -> void {
                        if (is_struct_type(type) && type != producer.source_record && !declarations.indirect_result(type)) {
                            for (const auto& [field, part] : declarations.native_definition(type).fields) self(part);
                            return;
                        }
                        auto& indices = offsets[type];
                        const auto n = used[type]++;
                        if (n == indices.size()) {
                            indices.push_back(static_cast<unsigned>(record.fields.size()));
                            record.fields.emplace_back("value" + std::to_string(record.fields.size()), type);
                        }
                        body.fields.push_back(indices[n]);
                    };
                    if (producer.source_record != error) insert(producer.source_record);
                    else for (const auto& capture : captures(body)) insert(capture_type(capture));
                }
                if (record.fields.empty()) record.fields.emplace_back("tag", integer);
                record.access.resize(record.fields.size(), field_access::val);
                declarations.native_types.push_back(std::move(record));
                declarations.native_types.back().layout = declarations.layout_of(storage.type);
            }

            void specialize(key index) {
                auto& file = context.files[index];
                auto& tree = file.syntax.tree;
                auto& unit = std::get<compilation_unit>(tree.nodes[tree.root.index].value);
                for (const auto& [i, info] : file.closures) {
                    if (!file.expression_for({ i })) continue;
                    const auto& lambda = std::get<lambda_expression>(tree.nodes[i].value);
                    auto& fn = std::get<function_declaration>(tree.nodes[lambda.declaration.index].value);
                    if (info.receiver && (fn.parameters.empty() || fn.parameters.front().name.length))
                        fn.parameters.insert(fn.parameters.begin(), parameter{ context[*info.receiver].name_span, {} });
                    for (const auto& captured : info.captures)
                        fn.parameters.push_back({ context[captured.parameter].name_span, {} });
                    unit.members.push_back(lambda.declaration);
                    if (info.captures.empty()) file.function_addresses.emplace(i, info.function);
                }
                const auto& slots = plan.units[index];
                for (auto [symbol, slot] : slots.bindings) {
                    if (layouts[slot].type == error) continue;
                    auto& binding = file.symbols[symbol].value;
                    if (auto* var = std::get_if<variable_symbol>(&binding)) var->type = lowered_type(slot, *var->type);
                    else if (auto* fn = std::get_if<function_symbol>(&binding)) fn->return_type = lowered_type(slot, fn->return_type);
                    else {
                        auto& param = std::get<parameter_symbol>(binding);
                        param.type = lowered_type(slot, param.type);
                    }
                }
                for (auto [i, slot] : slots.values) {
                    if (layouts[slot].type == error) continue;
                    auto& value = *file.expressions[i];
                    const auto original = value.type;
                    value.type = lowered_type(slot, value.type);
                    // Lifetime binding saw a function pointer. After specialization
                    // a by-value read must copy the owning environment. Direct
                    // invocations still use the original address.
                    if (original != value.type && value.transfer == value_transfer::none && context.declarations.indirect_result(value.type) &&
                        std::holds_alternative<name_expression>(file.syntax.tree.nodes[i].value))
                        value.transfer = value_transfer::copy;
                    value.narrowed_from = lowered_type(slot, value.narrowed_from);
                    value.conversion_target = lowered_type(slot, value.conversion_target);
                    if (value.conversion == implicit_conversion::interface_wrap) context.erased_types.insert(value.type);
                    if (value.conversion == implicit_conversion::borrow_erased) context.erased_borrows.insert(value.type);
                    file.evaluated.values.erase(i);
                }
                for (auto [i, slot] : slots.operations) {
                    auto& operation = file.expressions[i]->operation;
                    if (!operation || layouts[slot].type == error) continue;
                    operation->operand_type = lowered_type(slot, operation->operand_type);
                    operation->result_type = lowered_type(slot, operation->result_type);
                    operation->dynamic_target = lowered_type(slot, operation->dynamic_target);
                    if (context.declarations.erased(operation->dynamic_target)) context.erased_types.insert(operation->operand_type);
                    file.evaluated.values.erase(i);
                }
            }

            void construct(const environment& storage, unsigned index) {
                const auto& body = storage.cases[index];
                auto& file = context.files[body.producer.file];
                auto& nodes = file.syntax.tree.nodes;
                const auto node = body.producer.expression;
                const auto site = nodes[node].span;
                expressions build(context, file, site);
                const auto& fields = context.declarations.native_definition(storage.type).fields;
                const node_id unused{ std::size_t(-1) };
                std::vector<node_id> args(fields.size(), unused);
                if (storage.cases.size() > 1) args.front() = build.number(index);
                if (body.producer.source_record != error) {
                    args[body.fields.front()] = std::get<parenthesized_expression>(nodes[node].value).expression;
                } else {
                    unsigned next = 0;
                    for (const auto& input : captures(body)) {
                        const auto type = capture_type(input);
                        const auto value = build.capture(input.source, type);
                        if (std::get<parameter_symbol>(context[input.parameter].value).reference) {
                            const auto pointer = pointer_to(type);
                            const auto address = build.append(unary_expression{ token_kind::ampersand, value }, bound_expression{ pointer, value_category::prvalue, {}, bound_operator{ token_kind::ampersand, type, pointer } });
                            build.unpack(address, pointer, args, next, body);
                        } else build.unpack(value, type, args, next, body);
                    }
                }
                if (context.declarations.native_definition(storage.type).memoized)
                    args.back() = build.new_cache(fields.back().second);
                for (unsigned i = 0; i < args.size(); ++i)
                    if (args[i].index == unused.index) args[i] = build.zero(fields[i].second);
                file.function_addresses.erase(node);
                nodes[node].value = call_expression{ site, std::move(args) };
            }

            void dispatcher(key slot) {
                auto& storage = layouts[slot];
                const auto& source = storage.cases.front().producer;
                auto& file = context.files[source.file];
                auto& tree = file.syntax.tree;
                const auto site = tree.nodes[source.expression].span;
                const auto& type = context.declarations.signature(plan.families[slot].signature);
                const auto result = component(slot, 0, type.result);
                const auto name = "$invoke$" + std::to_string(slot);
                const symbol_id id{ source.file, file.symbols.size() };
                storage.invoke = id;
                file.symbols.push_back({ name, site, function_symbol{ {}, result, {} } });
                context.functions.emplace(name, id);

                std::vector<symbol_id> parameters;
                std::vector<parameter> syntax;
                auto parameter = [&](std::string name, type_symbol value) {
                    parameters.push_back({ source.file, file.symbols.size() });
                    file.symbols.push_back({ std::move(name), site, parameter_symbol{ id, value } });
                    syntax.push_back({ site, {} });
                };
                parameter("environment", storage.type);
                // Invocation reads the capture record. Consuming a shallow
                // copy would release handles still owned by the closure.
                if (context.declarations.indirect_result(storage.type))
                    std::get<parameter_symbol>(file.symbols[parameters.front().index].value).borrow = borrow_kind::view;
                for (key i = 0; i < type.parameters.size(); ++i) {
                    const auto input = component(slot, i + 1, type.parameters[i]);
                    parameter("arg" + std::to_string(i), input);
                    std::get<parameter_symbol>(file.symbols[parameters.back().index].value).implicit_borrow = is_class_type(input);
                }

                // A concrete closure can access an argument in place for this call.
                // Preserve the reference ABI through the synthesized thunk.
                if (storage.cases.size() == 1) {
                    const auto& fn = std::get<function_symbol>(context[storage.cases.front().producer.function].value);
                    for (key i = 0; i < type.parameters.size() && i < fn.parameters.size(); ++i) {
                        const auto& input = std::get<parameter_symbol>(context[fn.parameters[i]].value);
                        if (!input.reference) continue;
                        auto& forwarded = std::get<parameter_symbol>(file.symbols[parameters[i + 1].index].value);
                        forwarded.implicit_borrow = input.implicit_borrow;
                        forwarded.reference = true;
                        forwarded.borrow = input.borrow;
                    }
                }

                // Evaluate the callable once, before the user arguments, then
                // select the body. A single possible body needs no selector.
                expressions build(context, file, site);
                const auto record = parameters.front();
                std::vector<node_id> statements;
                for (unsigned i = 0; i < storage.cases.size(); ++i) {
                    const auto& body = storage.cases[i];
                    std::optional<node_id> test;
                    if (i + 1 != storage.cases.size())
                        test = build.matches(build.field(build.name(record, storage.type), storage.type, 0), i);
                    std::vector<node_id> args;
                    for (auto param : std::span(parameters).subspan(1)) {
                        const auto& input = std::get<parameter_symbol>(context[param].value);
                        const auto arg = build.name(param, input.type);
                        // The caller already initialized the value parameter.
                        // Transfer its storage to the selected body exactly once.
                        if (!input.by_address() && context.declarations.indirect_result(input.type))
                            file.expressions[arg.index]->transfer = value_transfer::relocate;
                        args.push_back(arg);
                    }
                    unsigned next = 0;
                    for (const auto& input : captures(body)) {
                        const auto type = capture_type(input);
                        if (std::get<parameter_symbol>(context[input.parameter].value).reference) {
                            const auto pointer = pointer_to(type);
                            const auto address = build.pack(record, storage.type, pointer, next, body);
                            args.push_back(build.append(unary_expression{ token_kind::star, address }, bound_expression{ type, value_category::lvalue, {}, bound_operator{ token_kind::star, pointer, type } }));
                        } else args.push_back(build.pack(record, storage.type, type, next, body));
                    }
                    const auto exit = context.declarations.native_definition(storage.type).memoized
                        ? build.invoke_cached(record, storage.type, body.producer.function, std::move(args), result)
                        : build.invoke(body.producer.function, std::move(args), result);
                    statements.push_back(test ? build.append(if_statement{ *test, exit, {} }) : exit);
                }
                const auto block = build.append(block_statement{ std::move(statements) });
                function_declaration declaration{ site, std::move(syntax), {}, block };
                declaration.contracts.file_private = true;
                declaration.is_lambda = true;
                const auto member = build.append(std::move(declaration));
                auto& fn = std::get<function_symbol>(file.symbols[id.index].value);
                fn.declaration = member;
                for (const auto& body : storage.cases) {
                    const auto& errors = std::get<function_symbol>(context[body.producer.function].value).exceptions;
                    fn.exceptions.fixed.unite(errors.upper_bound());
                }
                if (context.declarations.native_definition(storage.type).memoized && is_struct_type(result)) {
                    const auto effects = transfer_operations(context, bound_expression{ .type = result, .transfer = value_transfer::copy }, name_expression{});
                    if (effects.allocates && context.allocation_error) fn.exceptions.insert({ *context.allocation_error, 0 });
                    for (const auto callee : effects.calls) {
                        const auto& errors = std::get<function_symbol>(context[callee].value).exceptions;
                        fn.exceptions.fixed.unite(errors.upper_bound());
                    }
                }
                fn.parameters = std::move(parameters);
                file.bindings.emplace(member.index, id);
                std::get<compilation_unit>(tree.nodes[tree.root.index].value).members.push_back(member);
                lower_function(file, tree.nodes, member);
            }

            void rewrite_calls(key index) {
                auto& file = context.files[index];
                auto& nodes = file.syntax.tree.nodes;
                for (auto [i, slot] : plan.units[index].calls) {
                    const auto& storage = layouts[slot];
                    if (storage.type == error) continue;
                    const auto target = file.indirect_calls.at(i);
                    if (target.binding) {
                        expressions build(context, file, nodes[i].span);
                        const auto receiver = build.name(*target.binding, storage.type);
                        auto& args = std::get<call_expression>(nodes[i].value).arguments;
                        args.insert(args.begin(), receiver);
                    }
                    auto& call = std::get<call_expression>(nodes[i].value);
                    call.invoke_value = false;
                    file.indirect_calls.erase(i);
                    file.bindings.insert_or_assign(i, storage.invoke);
                }
            }

        public:
            explicit closure_lowering(compilation_context& context) :
                context(context), plan(*context.closure_layouts), layouts(plan.families.size()) {}

            void run(closure_target target) {
                // The managed hosts do not accept raw code addresses. Give
                // ordinary functions a selector before packing larger values.
                std::vector<key> order;
                std::set<key> guarded;
                if (target == closure_target::native) {
                    for (key i = 0; i < context.files.size(); ++i) {
                        const auto& file = context.files[i];
                        if (!file.fault_accesses) continue;
                        for (auto [node, slot] : plan.units[i].calls)
                            if (!plan.families[slot].native_use && file.protects_call({node}, true)) guarded.insert(slot);
                    }
                }
                for (auto slot : plan.captureless) {
                    const auto& family = plan.families[slot];
                    // Preserve raw addresses for ordinary nonthrowing functions.
                    // Throwing lambdas need the dispatcher even without captures.
                    if (target == closure_target::managed || guarded.contains(slot) || std::ranges::any_of(family.producers, [&](const auto& producer) {
                        return !std::get<function_symbol>(context[producer.function].value).is_noexcept();
                    })) order.push_back(slot);
                }
                order.insert(order.end(), plan.order.begin(), plan.order.end());
                for (const auto slot : order) layout(slot);
                for (key f = 0; f < context.files.size(); ++f) specialize(f);
                for (const auto slot : order) {
                    auto& storage = layouts[slot];
                    for (unsigned i = 0; i < storage.cases.size(); ++i) construct(storage, i);
                    dispatcher(slot);
                }
                for (key f = 0; f < context.files.size(); ++f) rewrite_calls(f);
            }
        };
    }

    std::unique_ptr<compilation_context> lower_closures(const compilation_context& source, closure_target target) {
        if (!source.closure_layouts) return {};
        auto result = std::make_unique<compilation_context>(source);
        closure_lowering(*result).run(target);
        // Include the synthesized dispatcher and its concrete call sites.
        if (target == closure_target::native && std::ranges::any_of(source.files, [](const auto& f) { return f.fault_accesses.has_value(); }))
            plan_fault_accesses(*result);
        return result;
    }
} // namespace mamba::detail
