#include <library_roles.h>
#include <code_analysis/binding/operations.h>
#include <code_analysis/binding/allocation.h>
#include <code_analysis/standard_library.h>
#include <messages.h>

#include <algorithm>
#include <limits>

namespace mamba::detail {
    namespace {
        using enum token_kind;
        using index = std::size_t;
        constexpr auto absent = std::numeric_limits<index>::max();
        constexpr auto word_max = std::numeric_limits<std::uintptr_t>::max();

        // Names are for reports only. Identity and extent proofs always use
        // argument positions, not expression spelling or source offsets.
        struct amount {
            std::string text;
            index parameter = absent;
            std::uint64_t factor = 1;
            std::optional<std::uint64_t> literal;
        };

        struct value {
            enum class kind { unknown, input, number, null, fresh, field } origin = kind::unknown;
            amount size;
            index region = absent;
            std::uint64_t alignment = 0;
            bool requires_nonnull = false;

            static value number(std::uint64_t n) { return {kind::number, {std::to_string(n), absent, 1, n}}; }
            static value computed(std::string text) { return {kind::number, {std::move(text)}}; }
            index input() const { return origin == kind::input ? size.parameter : absent; }
            std::string text() const {
                if (origin == kind::null) return "null";
                if (origin == kind::fresh) return "block" + std::to_string(region);
                return size.text.empty() ? "?" : size.text;
            }
        };

        struct release_event {
            index pointer;
            amount bytes;
            std::uint64_t alignment;
        };

        struct guard {
            index parameter;
            token_kind op;
            std::uint64_t limit;

            bool accepts(std::uint64_t n) const {
                switch (op) {
                    case double_equals: return n == limit;
                    case bang_equals: return n != limit;
                    case less: return n < limit;
                    case greater: return n > limit;
                    case less_equals: return n <= limit;
                    case greater_equals: return n >= limit;
                    default: return true;
                }
            }
        };

        struct path {
            std::vector<guard> constraints;
            std::vector<std::string> guards;
            std::map<index, std::uint64_t> maxima;
            std::set<index> nulls;
            std::set<index> nonnull_regions;
            std::optional<release_event> release;
            bool opaque_write = false;

            std::uint64_t maximum(index parameter) const {
                const auto it = maxima.find(parameter);
                return it == maxima.end() ? word_max : it->second;
            }
            std::string condition() const {
                std::string text;
                for (const auto& guard : guards) {
                    if (!text.empty()) text += " && ";
                    text += guard;
                }
                return text.empty() ? "true" : text;
            }
        };

        struct outcome {
            path facts;
            value result;
        };

        struct unsupported {};
        struct terminated {};
        struct frame {
            const compilation_unit_result& file;
            std::map<index, value> locals;
            path facts;
            std::set<index> visited;

            template<class T>
            const T* get(node_id node) const { return std::get_if<T>(&file.syntax.tree[node].value); }

            type_symbol type(node_id node) const {
                const auto* bound = file.expression_for(node);
                return bound ? bound->type : type_symbol::error;
            }
        };

        token_kind inverse(token_kind op) {
            switch (op) {
                case less: return greater_equals;
                case greater: return less_equals;
                case less_equals: return greater;
                case greater_equals: return less;
                case double_equals: return bang_equals;
                case bang_equals: return double_equals;
                default: return bad_token;
            }
        }

        std::string_view spelling(token_kind op) {
            switch (op) {
                case less: return " < ";
                case greater: return " > ";
                case less_equals: return " <= ";
                case greater_equals: return " >= ";
                case double_equals: return " == ";
                case bang_equals: return " != ";
                case star: return " * ";
                case plus: return " + ";
                case minus: return " - ";
                case slash: return " / ";
                case percent: return " % ";
                case ampersand: return " & ";
                default: return {};
            }
        }

        struct test {
            value lhs;
            token_kind operation;
            value rhs;

            bool assume(path& state, bool truth) const {
                const auto op = truth ? operation : inverse(operation);
                if (op == bad_token) throw unsupported{};
                if (lhs.origin == value::kind::number && rhs.origin == value::kind::number && lhs.size.literal && rhs.size.literal) {
                    return guard{absent, op, *rhs.size.literal}.accepts(*lhs.size.literal);
                }
                if (op == bang_equals) {
                    if (lhs.origin == value::kind::fresh && rhs.origin == value::kind::null) state.nonnull_regions.insert(lhs.region);
                    if (rhs.origin == value::kind::fresh && lhs.origin == value::kind::null) state.nonnull_regions.insert(rhs.region);
                }
                if (lhs.input() != absent) {
                    if (rhs.origin == value::kind::number && rhs.size.literal)
                        state.constraints.push_back({lhs.input(), op, *rhs.size.literal});
                    if (op == double_equals && rhs.origin == value::kind::null) state.nulls.insert(lhs.input());
                    if (rhs.origin == value::kind::number && rhs.size.literal && (op == less_equals || op == double_equals || op == less)) {
                        const auto n = *rhs.size.literal;
                        if (!n && op == less) return false;
                        state.maxima[lhs.input()] = std::min(state.maximum(lhs.input()), n - (op == less));
                    }
                }
                auto description = lhs.text() + std::string(spelling(op)) + rhs.text();
                if (!std::ranges::contains(state.guards, description)) state.guards.push_back(std::move(description));
                return true;
            }
        };

        struct alternative {
            std::vector<guard> constraints;
            allocation_summary effect;
        };
    }

    struct allocation_summaries {
        bool trusted_heap = false;
        std::optional<symbol_id> try_allocate;
        bool custom_pages = false;
        std::map<std::pair<std::size_t, std::size_t>, allocation_summary> functions;
        std::map<std::pair<std::size_t, std::size_t>, std::vector<alternative>> conditional;
        std::set<std::pair<type_symbol, type_symbol>> default_storage;
    };

    namespace {
        // Interpret bound control flow in the caller's symbolic environment.
        // Only normal exits contribute return guarantees. Unknown effects,
        // recursion and budget exhaustion discard all optimizer permissions.
        class execution {
            const compilation_context& context;
            const allocation_summaries& roots;
            const language_pack& language;
            std::vector<symbol_id> stack;
            unsigned remaining = 2048;
            index regions = 0;
            bool reporting;
            bool partial = false;
            std::vector<std::string> lines;

            void step() {
                if (!remaining) throw unsupported{};
                --remaining;
            }

            void record(std::string text) {
                if (reporting && lines.size() < 16 && !std::ranges::contains(lines, text)) lines.push_back(std::move(text));
            }

            static value literal(const bound_expression* bound) {
                if (bound) {
                    if (const auto* x = std::get_if<sized_integer>(&bound->constant); x && !x->decimal.starts_with('-') && integer_width(x->type) <= 64)
                        return value::number(x->low_bits());
                    if (const auto* x = std::get_if<std::int32_t>(&bound->constant); x && *x >= 0) return value::number(*x);
                    if (const auto* x = std::get_if<bool>(&bound->constant)) return value::number(*x);
                }
                return {};
            }

            value binary(frame& f, node_id node, const binary_expression& expr, unsigned depth) {
                const auto op = expr.operation;
                if (op == double_ampersand || op == double_pipe || op == question || op == coalesce) throw unsupported{};
                auto a = evaluate(f, expr.left, depth + 1);
                auto b = evaluate(f, expr.right, depth + 1);
                if (auto folded = literal(f.file.expression_for(node)); folded.size.literal) return folded;
                if (spelling(op).empty()) throw unsupported{};
                auto text = "(" + a.text() + std::string(spelling(op)) + b.text() + ")";
                if (text.size() > 256) throw unsupported{};
                if (f.type(node) != usize_type || a.origin == value::kind::fresh || b.origin == value::kind::fresh)
                    return value::computed(std::move(text));
                if (op == slash && a.size.literal && b.size.literal && *b.size.literal)
                    return value::number(*a.size.literal / *b.size.literal);
                if (op == star) {
                    if (a.size.literal && b.size.literal && (!*b.size.literal || *a.size.literal <= word_max / *b.size.literal))
                        return value::number(*a.size.literal * *b.size.literal);
                    if (a.size.literal) std::swap(a, b);
                    if (b.size.literal && *b.size.literal && a.size.parameter != absent &&
                        a.size.factor <= word_max / *b.size.literal) {
                        const auto factor = a.size.factor * *b.size.literal;
                        if (f.facts.maximum(a.size.parameter) <= word_max / factor)
                            return {value::kind::number, {std::move(text), a.size.parameter, factor}};
                    }
                }
                return value::computed(std::move(text));
            }

            value evaluate(frame& f, node_id node, unsigned depth = 0) {
                step();
                if (depth > 48 || f.file.syntax.tree[node].ref_prefix) throw unsupported{};
                const auto id = f.file.symbol_for(node);
                const auto* bound = f.file.expression_for(node);
                if (const auto* group = f.get<parenthesized_expression>(node)) return evaluate(f, group->expression, depth + 1);
                if (f.get<null_expression>(node)) return {value::kind::null};
                if (f.get<literal_expression>(node) || f.get<layout_expression>(node)) return literal(bound);
                if (f.get<name_expression>(node) || f.get<qualified_name_expression>(node)) {
                    if (!id || id->file_index != f.file.scope.file_index || !f.locals.contains(id->index)) {
                        if (auto item = literal(bound); item.size.literal) return item;
                        throw unsupported{};
                    }
                    auto item = f.locals.at(id->index);
                    if (bound && bound->operation && bound->operation->operation == dot) {
                        const auto& access = *bound->operation;
                        if (!is_native_type(access.operand_type)) throw unsupported{};
                        if (f.facts.opaque_write) return {};
                        const auto& fields = context.declarations.native_definition(access.operand_type).fields;
                        if (access.field_index >= fields.size()) throw unsupported{};
                        return {value::kind::field, {item.text() + "." + fields[access.field_index].first}};
                    }
                    return item;
                }
                if (const auto* unary = f.get<unary_expression>(node)) {
                    const auto x = evaluate(f, unary->operand, depth + 1);
                    if (auto folded = literal(bound); folded.size.literal) return folded;
                    if (unary->operation == tilde && x.size.literal && f.type(node) == usize_type)
                        return value::number(~*x.size.literal & word_max);
                    if (unary->operation != open_parenthesis || unary->cast != cast_kind::convert) throw unsupported{};
                    if (f.type(node) == f.type(unary->operand) || (is_pointer(f.type(node)) && is_pointer(f.type(unary->operand)))) return x;
                    if (!is_integer(f.type(node))) throw unsupported{};
                    return value::computed("(" + context.declarations.spelling(f.type(node)) + ")" + x.text());
                }
                if (const auto* expr = f.get<binary_expression>(node)) return binary(f, node, *expr, depth);
                if (const auto* call = f.get<call_expression>(node)) {
                    if (!id && is_struct_type(f.type(node)) && call->arguments.empty()) return {};
                    auto exits = invoke(f, node, *call, depth);
                    if (exits.empty()) throw terminated{};
                    if (exits.size() == 1) {
                        f.facts = std::move(exits.front().facts);
                        return std::move(exits.front().result);
                    }
                    return join(f, exits);
                }
                throw unsupported{};
            }

            std::vector<outcome> invoke(frame& f, node_id node, const call_expression& call, unsigned depth) {
                const auto id = f.file.symbol_for(node);
                if (!id || call.invoke_value || call.defaults_used || call.read_modify_write ||
                    f.file.indirect_calls.contains(node.index) || f.file.instruction_calls.contains(node.index)) throw unsupported{};
                std::vector<value> arguments(call.arguments.size());
                for (index i = 0; i < arguments.size(); ++i) {
                    const auto at = call.parameter_at(i);
                    const auto arg = call.arguments[at];
                    arguments[at] = evaluate(f, arg, depth + 1);
                    const auto* input = f.file.expression_for(arg);
                    if (!input || input->converted_type() != input->type) throw unsupported{};
                }
                step();
                if (stack.size() >= 12 || std::ranges::contains(stack, *id)) throw unsupported{};
                const auto* fn = std::get_if<function_symbol>(&context[*id].value);
                if (!fn || fn->parameters.size() != arguments.size()) throw unsupported{};
                const auto* graph = body_for(*id, *fn);
                // An unknown callee invalidates the proof, unlike a known
                // non-returning call which only ends the current path.
                if (!graph) throw unsupported{};
                return run(*id, *fn, *graph, arguments, f.facts);
            }

            // All successful exits must describe the same extent. Preserve
            // the need for a null check even through a forwarding call.
            value join(frame& caller, const std::vector<outcome>& exits) {
                // A no-op free(null, 0) and a release of the same two
                // arguments describe one lifetime transition at the caller.
                const auto releasing = std::ranges::find_if(exits, [](const outcome& e) { return e.facts.release.has_value(); });
                if (releasing != exits.end()) {
                    const auto& event = *releasing->facts.release;
                    if (event.bytes.parameter == absent) throw unsupported{};
                    for (const auto& exit : exits) {
                        const auto& other = exit.facts.release;
                        if (exit.result.origin != value::kind::unknown || exit.facts.opaque_write) throw unsupported{};
                        if (!other) {
                            if (!exit.facts.nulls.contains(event.pointer) || exit.facts.maximum(event.bytes.parameter) != 0)
                                throw unsupported{};
                        } else if (other->pointer != event.pointer || other->bytes.parameter != event.bytes.parameter ||
                                   other->bytes.factor != event.bytes.factor || other->alignment != event.alignment) throw unsupported{};
                    }
                    caller.facts.release = event;
                    return {};
                }
                value joined;
                bool selected = false;
                for (const auto& exit : exits) {
                    if (exit.facts.opaque_write && !reporting) throw unsupported{};
                    if (exit.result.origin == value::kind::null) continue;
                    if (!selected) {
                        joined = exit.result;
                        selected = true;
                    } else if (joined.origin != exit.result.origin || joined.size.parameter != exit.result.size.parameter ||
                               joined.size.factor != exit.result.size.factor || joined.size.text != exit.result.size.text ||
                               joined.alignment != exit.result.alignment || joined.size.literal != exit.result.size.literal) throw unsupported{};
                    joined.requires_nonnull |= exit.result.requires_nonnull;
                }
                for (const auto& exit : exits) {
                    if (exit.result.origin != value::kind::null) continue;
                    if (joined.origin != value::kind::fresh || (!joined.requires_nonnull && (joined.size.parameter == absent || exit.facts.maximum(joined.size.parameter) != 0)))
                        throw unsupported{};
                }
                return joined;
            }

            test comparison(frame& f, node_id node) {
                while (auto* group = f.get<parenthesized_expression>(node)) node = group->expression;
                if (const auto* negation = f.get<unary_expression>(node); negation && negation->operation == bang)
                    return {evaluate(f, negation->operand), double_equals, value::number(0)};
                const auto* expr = f.get<binary_expression>(node);
                if (!expr || inverse(expr->operation) == bad_token) return {evaluate(f, node), bang_equals, value::number(0)};
                auto left = evaluate(f, expr->left);
                auto right = evaluate(f, expr->right);
                if (f.type(expr->left) != usize_type && right.size.literal &&
                    expr->operation != double_equals && expr->operation != bang_equals) left = value::computed(left.text());
                return {std::move(left), expr->operation, std::move(right)};
            }

            void operation(frame& f, node_id node) {
                if (const auto* local = f.get<variable_declaration>(node)) {
                    const auto id = f.file.symbol_for(node);
                    if (!id || local->explicit_alias || local->constructing) throw unsupported{};
                    auto result = evaluate(f, local->initializer);
                    const auto* initializer = f.file.expression_for(local->initializer);
                    if (!initializer || initializer->type != initializer->converted_type()) throw unsupported{};
                    f.locals[id->index] = std::move(result);
                    return;
                }
                if (const auto* set = f.get<assignment_expression>(node)) {
                    // Stores into externally visible memory can publish a
                    // result. They never justify a fresh-address guarantee.
                    if (!reporting || set->operation != equals) throw unsupported{};
                    evaluate(f, set->value);
                    if (!f.get<qualified_name_expression>(set->target)) throw unsupported{};
                    f.facts.opaque_write = true;
                    return;
                }
                evaluate(f, node);
            }

            const control_flow_graph* body_for(symbol_id id, const function_symbol& fn) const {
                if (fn.virtual_slot || fn.variadic || (!fn.is_noexcept() && !is_pointer(fn.return_type))) return nullptr;
                const auto& file = context.files[id.file_index];
                const auto* graph = file.flow_for(fn.declaration);
                if (!graph) return nullptr;
                const auto& decl = context.function_syntax(id);
                if (decl.external() || !decl.body() || decl.has_constant_parameters() || decl.resumable() ||
                    !decl.patterns.empty() || decl.result_reference != borrow_kind::none || decl.dynamic_dispatch) return nullptr;
                if (file.syntax.has_errors() || std::ranges::any_of(file.binding_diagnostics, [](const auto& d) {
                    return d.severity == diagnostic_severity::error;
                })) return nullptr;
                return graph;
            }

            std::vector<outcome> run(symbol_id id, const function_symbol& fn, const control_flow_graph& graph, std::span<const value> inputs, path incoming) {
                if (fn.noreturn || fn.inferred_noreturn) return {};
                if (context.heap && (id == context.heap->allocate || id == roots.try_allocate) && inputs.size() == 2) {
                    if (!roots.trusted_heap) throw unsupported{};
                    const auto& bytes = inputs[0];
                    if (bytes.size.literal == 0) return {{std::move(incoming), {value::kind::null}}};
                    const auto region = ++regions;
                    if (reporting) {
                        auto allocation = incoming;
                        if (!bytes.size.literal) {
                            auto nonzero = bytes;
                            if (bytes.size.parameter != absent && bytes.size.factor != 1) {
                                const auto& owner = std::get<function_symbol>(context[stack.front()].value);
                                nonzero = {value::kind::input, {context[owner.parameters[bytes.size.parameter]].name, bytes.size.parameter}};
                            }
                            test{nonzero, bang_equals, value::number(0)}.assume(allocation, true);
                        }
                        record(language(msg::allocation_request, std::to_string(region), bytes.text(), allocation.condition()));
                    }
                    return {{std::move(incoming), {value::kind::fresh, bytes.size, region, inputs[1].size.literal.value_or(0), id == roots.try_allocate}}};
                }
                if (context.heap && id == context.heap->deallocate && inputs.size() == 3) {
                    if (!roots.trusted_heap || incoming.release || inputs[0].input() == absent) throw unsupported{};
                    incoming.release = release_event{inputs[0].input(), inputs[1].size, inputs[2].size.literal.value_or(0)};
                    return {{std::move(incoming), {}}};
                }

                const auto& decl = context.function_syntax(id);
                frame entry{context.files[id.file_index], {}, std::move(incoming)};
                for (index i = 0; i < inputs.size(); ++i) {
                    const auto parameter = fn.parameters[i];
                    const auto& info = std::get<parameter_symbol>(context[parameter].value);
                    if (info.by_address() && !reporting && !(i == 0 && decl.has_receiver() && info.borrow == borrow_kind::view && is_struct_type(info.type)))
                        throw unsupported{};
                    entry.locals.emplace(parameter.index, inputs[i]);
                }
                stack.push_back(id);
                struct leave_call {
                    std::vector<symbol_id>& stack;
                    ~leave_call() { stack.pop_back(); }
                } pop{stack};
                std::vector<outcome> exits;
                std::vector<std::pair<block_id, frame>> pending;
                pending.emplace_back(graph.entry, std::move(entry));
                while (!pending.empty()) {
                    step();
                    auto [current, state] = std::move(pending.back());
                    pending.pop_back();
                    if (!state.visited.insert(current.index).second || state.visited.size() > 96 || pending.size() + exits.size() > 32)
                        throw unsupported{};
                    const auto& block = graph.blocks.at(current.index);
                    if (std::holds_alternative<unreachable_terminator>(block.terminator) && !reporting) continue;
                    if (!block.handlers.empty() || !block.expression_exits.empty() || block.yielded || block.loop_exit) throw unsupported{};
                    // An unhandled throw produces no pointer for the caller.
                    // Handlers and exceptional cleanup above remain conservative.
                    if (std::holds_alternative<throw_terminator>(block.terminator) && !reporting) continue;
                    try {
                        for (auto op : block.operations) {
                            if (const auto* call = state.get<call_expression>(op); call && call->instruction == instruction_kind::fastfail)
                                throw terminated{};
                            operation(state, op);
                        }
                        if (const auto* edge = std::get_if<jump>(&block.terminator)) {
                            pending.emplace_back(edge->target, std::move(state));
                        } else if (const auto* branch = std::get_if<conditional_jump>(&block.terminator)) {
                            const auto predicate = comparison(state, branch->condition);
                            auto yes = state;
                            if (predicate.assume(state.facts, false)) pending.emplace_back(branch->if_false, std::move(state));
                            if (predicate.assume(yes.facts, true)) pending.emplace_back(branch->if_true, std::move(yes));
                        } else if (const auto* ret = std::get_if<return_terminator>(&block.terminator)) {
                            const auto* stmt = state.get<return_statement>(ret->statement);
                            if (!stmt) throw unsupported{};
                            value result;
                            if (stmt->expression) {
                                // A tail call can forward disjoint return origins
                                // without merging them into a fictitious pointer.
                                const auto node = *stmt->expression;
                                const auto* call = state.get<call_expression>(node);
                                if (call && is_pointer(fn.return_type) && state.type(node) == fn.return_type &&
                                    !state.file.syntax.tree[node].ref_prefix) {
                                    auto forwarded = invoke(state, node, *call, 0);
                                    if (forwarded.size() + exits.size() > 32) throw unsupported{};
                                    for (auto& exit : forwarded) exits.push_back(std::move(exit));
                                    continue;
                                }
                                result = evaluate(state, *stmt->expression);
                                if (state.type(*stmt->expression) != fn.return_type && result.origin != value::kind::null) throw unsupported{};
                                if (result.origin == value::kind::fresh && state.facts.nonnull_regions.contains(result.region))
                                    result.requires_nonnull = false;
                            }
                            exits.push_back({std::move(state.facts), std::move(result)});
                        } else if (std::holds_alternative<end_of_body>(block.terminator)) {
                            exits.push_back({std::move(state.facts), {}});
                        } else if (!std::holds_alternative<unreachable_terminator>(block.terminator)) throw unsupported{};
                    } catch (terminated) {
                        // A failing precondition has no normal continuation.
                    } catch (unsupported) {
                        if (!reporting || !remaining) throw;
                        partial = true;
                    }
                }
                return exits;
            }

            std::vector<outcome> explore(symbol_id id) {
                const auto& fn = std::get<function_symbol>(context[id].value);
                // Imported signatures often have no executable graph. Skip
                // them before constructing inputs or entering the interpreter.
                const auto* graph = body_for(id, fn);
                if (!graph) return {};
                std::vector<value> inputs;
                inputs.reserve(fn.parameters.size());
                for (auto param : fn.parameters) inputs.push_back({value::kind::input, {context[param].name, inputs.size()}});
                try {
                    step();
                    return run(id, fn, *graph, inputs, {});
                } catch (unsupported) {
                    partial = true;
                    return {};
                }
            }

            std::optional<index> count_for(const function_symbol& fn, type_symbol pointer, const amount& bytes, std::uint64_t alignment) const {
                if (!is_pointer(pointer) || bytes.parameter >= fn.parameters.size()) return {};
                const auto& input = std::get<parameter_symbol>(context[fn.parameters[bytes.parameter]].value);
                if (input.type != usize_type || input.by_address()) return {};
                const auto layout = context.declarations.layout_of(pointee(pointer));
                if (layout.size != bytes.factor || !layout.size || !layout.alignment || alignment != layout.alignment) return {};
                return bytes.parameter;
            }

        public:
            execution(const compilation_context& context, const allocation_summaries& roots, symbol_id id, bool reporting) :
                context(context), roots(roots), language(context.files[id.file_index].syntax.language), reporting(reporting) {}

            allocation_summary infer(symbol_id id, allocation_summaries& results) {
                auto exits = explore(id);
                auto common = summarize(id, exits);
                common.single_request = regions == 1;
                if (exits.size() > 1 && !common.elements && !common.alias && is_pointer(std::get<function_symbol>(context[id].value).return_type)) {
                    std::vector<alternative> choices;
                    bool informative = false;
                    for (auto& exit : exits) {
                        auto effect = summarize(id, std::span(&exit, 1));
                        informative |= effect.alias.has_value() || effect.elements.has_value() || effect.fixed_elements.has_value();
                        choices.push_back({std::move(exit.facts.constraints), effect});
                    }
                    if (informative) results.conditional.emplace(std::pair{id.file_index, id.index}, std::move(choices));
                }
                return common;
            }

            allocation_summary summarize(symbol_id id, std::span<const outcome> exits) const {
                const auto& fn = std::get<function_symbol>(context[id].value);
                if (exits.empty()) return {};
                allocation_summary summary;
                if (fn.return_type == type_symbol::void_type) {
                    for (const auto& exit : exits) {
                        const auto& event = exit.facts.release;
                        if (!event) continue;
                        const auto pointer = std::get<parameter_symbol>(context[fn.parameters[event->pointer]].value).type;
                        const auto count = count_for(fn, pointer, event->bytes, event->alignment);
                        if (!count || (summary.release && summary.release != std::pair{event->pointer, *count})) return {};
                        summary.release = std::pair{event->pointer, *count};
                    }
                    if (summary.release) {
                        const auto [pointer, count] = *summary.release;
                        for (const auto& exit : exits)
                            if (!exit.facts.release && (!exit.facts.nulls.contains(pointer) || exit.facts.maximum(count) != 0)) return {};
                    }
                    return summary;
                }

                const auto first = exits.front().result.input();
                if (first != absent && std::ranges::all_of(exits, [&](const auto& e) { return e.result.input() == first && !e.facts.release; })) {
                    const auto& argument = std::get<parameter_symbol>(context[fn.parameters[first]].value);
                    if (fn.is_noexcept() && !argument.by_address() && argument.type == fn.return_type) summary.alias = first;
                    return summary;
                }
                for (const auto& exit : exits) {
                    if (exit.facts.release) return {};
                    const auto& item = exit.result;
                    if (item.origin == value::kind::null) continue;
                    if (item.origin != value::kind::fresh) return {};
                    summary.requires_nonnull |= item.requires_nonnull;
                    const auto count = count_for(fn, fn.return_type, item.size, item.alignment);
                    std::optional<std::uint64_t> fixed;
                    if (item.size.literal && is_pointer(fn.return_type)) {
                        const auto layout = context.declarations.layout_of(pointee(fn.return_type));
                        if (layout.size && item.alignment == layout.alignment && *item.size.literal % layout.size == 0)
                            fixed = *item.size.literal / layout.size;
                    }
                    std::optional<index> bytes;
                    if (item.size.parameter < fn.parameters.size() && item.size.factor == 1) {
                        const auto& input = std::get<parameter_symbol>(context[fn.parameters[item.size.parameter]].value);
                        if (input.type == usize_type && !input.by_address()) bytes = item.size.parameter;
                    }
                    if (!summary.fresh) {
                        summary.fresh = true;
                        summary.elements = count;
                        summary.fixed_elements = fixed;
                        summary.bytes = bytes;
                    } else {
                        if (summary.fixed_elements != fixed) summary.fixed_elements.reset();
                        if (summary.elements != count) summary.elements.reset();
                        if (summary.bytes != bytes) summary.bytes.reset();
                    }
                }
                for (const auto& exit : exits) {
                    if (exit.result.origin != value::kind::null) continue;
                    if (summary.requires_nonnull) continue;
                    summary.fixed_elements.reset();
                    if (summary.elements && exit.facts.maximum(*summary.elements) != 0) summary.elements.reset();
                    if (summary.bytes && exit.facts.maximum(*summary.bytes) != 0) summary.bytes.reset();
                }
                return summary;
            }

            std::vector<std::string> describe(symbol_id id) {
                const auto& fn = std::get<function_symbol>(context[id].value);
                const auto exits = explore(id);
                if (is_pointer(fn.return_type)) {
                    for (const auto& exit : exits) {
                        const auto& item = exit.result;
                        if (exit.facts.opaque_write || exit.facts.release) continue;
                        if (item.input() != absent || item.origin == value::kind::field)
                            record(language(msg::allocation_alias, item.text(), exit.facts.condition()));
                        if (item.origin == value::kind::fresh)
                            record(language(msg::allocation_fresh, item.text(), exit.facts.condition()));
                    }
                }
                if (partial && !lines.empty()) lines.push_back(language(msg::allocation_partial));
                return std::move(lines);
            }
        };
    }

    std::optional<symbol_id> fallible_heap_allocator(const compilation_context& context) {
        return context.find_function(library_roles::try_allocate);
    }

    void bind_allocation_roots(compilation_context& context, const std::function<std::string_view(std::size_t)>& source) {
        auto roots = std::make_shared<allocation_summaries>();
        for (const auto& unit : context.files) {
            const auto& scope = unit.scope;
            if (scope.name == library_roles::pages) {
                const auto text = source(scope.file_index);
                if (!std::ranges::any_of(all_library_sources(), [&](const auto& item) {
                    return text == item.text;
                })) roots->custom_pages = true;
            }
            if (context.heap && context.heap->allocate.file_index == scope.file_index && context.heap->deallocate.file_index == scope.file_index) {
                roots->trusted_heap = std::ranges::any_of(all_library_sources(), [&](const auto& item) {
                    return source(scope.file_index) == item.text;
                });
            }
        }
        if (roots->trusted_heap) {
            const auto attempt = fallible_heap_allocator(context);
            if (attempt && attempt->file_index == context.heap->allocate.file_index) roots->try_allocate = attempt;
        }
        context.allocations = std::move(roots);
    }

    void infer_allocations(compilation_context& context, std::span<const symbol_id> candidates) {
        if (!context.allocations) return;
        auto results = std::make_shared<allocation_summaries>();
        results->trusted_heap = context.allocations->trusted_heap;
        results->try_allocate = context.allocations->try_allocate;
        results->custom_pages = context.allocations->custom_pages;
        // Only an executable heap root can produce a fresh region or a
        // release event. An editor index may contain just its declaration.
        // Returning an input pointer can still prove an alias in that case.
        const auto has_body = [&](symbol_id id) {
            const auto& fn = std::get<function_symbol>(context[id].value);
            return context.files[id.file_index].flow_for(fn.declaration) != nullptr;
        };
        const bool can_allocate = results->trusted_heap && context.heap &&
            (has_body(context.heap->allocate) || (results->try_allocate && has_body(*results->try_allocate)));
        const bool can_release = results->trusted_heap && context.heap && has_body(context.heap->deallocate);
        std::set<std::pair<type_symbol, type_symbol>> allocated, released;
        for (const auto id : candidates) {
            auto& fn = std::get<function_symbol>(context.files[id.file_index].symbols[id.index].value);
            if (fn.allocation == allocation_effect::allocate || fn.allocation == allocation_effect::deallocate) fn.allocation = allocation_effect::none;
            if (is_pointer(fn.return_type)) {
                if (!can_allocate && (!fn.is_noexcept() || std::ranges::none_of(fn.parameters, [&](symbol_id param) {
                    const auto& input = std::get<parameter_symbol>(context[param].value);
                    return !input.by_address() && input.type == fn.return_type;
                }))) continue;
            } else if (!can_release || fn.return_type != type_symbol::void_type || std::ranges::none_of(fn.parameters, [&](symbol_id param) {
                return is_pointer(std::get<parameter_symbol>(context[param].value).type);
            })) continue;
            auto facts = execution(context, *results, id, false).infer(id, *results);
            // Raw allocation facts do not grant permission to invoke an
            // arbitrary unsafe function outside an unsafe region.
            const auto primitive = storage_primitive_for(context, id);
            if (primitive == storage_primitive::allocate || primitive == storage_primitive::deallocate) {
                const auto type = [&](index i) { return std::get<parameter_symbol>(context[fn.parameters[i]].value).type; };
                if (primitive == storage_primitive::allocate && facts.elements && !facts.requires_nonnull && fn.is_noexcept()) {
                    fn.allocation = allocation_effect::allocate;
                    allocated.emplace(type(0), pointee(fn.return_type));
                }
                if (primitive == storage_primitive::deallocate && facts.release) {
                    fn.allocation = allocation_effect::deallocate;
                    released.emplace(type(0), pointee(type(facts.release->first)));
                }
            }
            if (facts.fresh || facts.alias || facts.release) results->functions.emplace(std::pair{id.file_index, id.index}, facts);
        }
        for (const auto& entry : allocated)
            if (released.contains(entry)) results->default_storage.insert(entry);
        context.allocations = std::move(results);
    }

    const allocation_summary& allocation_for(const compilation_context& context, symbol_id id) {
        static const allocation_summary unknown{};
        if (!context.allocations) return unknown;
        const auto& table = context.allocations->functions;
        const auto it = table.find({id.file_index, id.index});
        return it == table.end() ? unknown : it->second;
    }

    // The constant heap reclaims its own slots. It cannot stand in for
    // observable cleanup by a user allocator or an unrelated destructor.
    bool uses_trivial_storage(const compilation_context& context, type_symbol type) {
        if (!is_class_type(type)) return false;
        const auto& record = context.declarations.native_definition(type);
        if (model(context, record) != "contiguous" || record.type_arguments.size() != 2) return false;
        const auto pool = record.type_arguments.back().type;
        if (!is_struct_type(pool)) return false;
        const auto& allocator = context.declarations.native_definition(pool);
        return model(context, allocator) == "default_storage" && allocator.type_arguments.size() == 1 &&
            allocator.type_arguments.front().type == record.type_arguments.front().type;
    }

    storage_primitive storage_primitive_for(const compilation_context& context, symbol_id id) {
        using enum storage_primitive;
        const auto memory = operation(context, id, "memory_operation");
        if (memory == "relocate") return relocate;
        if (memory == "aligned") return aligned;
        const auto method = operation(context, id, "storage_operation");
        if (method.empty()) return none;
        const auto& fn = std::get<function_symbol>(context[id].value);
        if (fn.parameters.empty() || !context.function_syntax(id).has_receiver()) return none;
        const auto owner = std::get<parameter_symbol>(context[fn.parameters.front()].value).type;
        if (!is_struct_type(owner) || model(context, context.declarations.native_definition(owner)) != "default_storage") return none;
        if (method == "allocate") return allocate;
        if (method == "try_allocate") return try_allocate;
        if (method == "deallocate") return deallocate;
        if (method == "construct_at") return construct_at;
        if (method == "destroy_at") return destroy_at;
        return none;
    }

    bool uses_default_heap(const compilation_context& context) {
        return context.allocations && (!context.heap || context.allocations->trusted_heap);
    }

    bool uses_native_heap(const compilation_context& context) {
        return uses_default_heap(context) && !context.allocations->custom_pages;
    }

    bool uses_default_storage(const compilation_context& context, type_symbol pool, type_symbol element) {
        return context.allocations && context.allocations->default_storage.contains({pool, element});
    }

    allocation_summary allocation_at_call(const compilation_context& context, symbol_id id, const std::function<std::optional<std::uint64_t>(std::size_t)>& known) {
        const auto& common = allocation_for(context, id);
        if (!context.allocations) return common;
        const auto it = context.allocations->conditional.find({id.file_index, id.index});
        if (it == context.allocations->conditional.end()) return common;
        const auto& fn = std::get<function_symbol>(context[id].value);
        const allocation_summary* selected = nullptr;
        for (const auto& choice : it->second) {
            if (std::ranges::any_of(choice.constraints, [&](const guard& test) {
                const auto& param = std::get<parameter_symbol>(context[fn.parameters[test.parameter]].value);
                if (param.by_address() || (param.type != usize_type && param.type != type_symbol::boolean)) return false;
                const auto actual = known(test.parameter);
                return actual && !test.accepts(*actual);
            })) continue;
            // An unknown condition keeps both alternatives feasible.
            if (selected) return common;
            selected = &choice.effect;
        }
        return selected ? *selected : common;
    }

    std::vector<std::string> describe_allocations(const compilation_context& context, symbol_id id) {
        if (!context.allocations) return {};
        return execution(context, *context.allocations, id, true).describe(id);
    }
}
