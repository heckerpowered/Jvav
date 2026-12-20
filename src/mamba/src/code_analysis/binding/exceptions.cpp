#include <code_analysis/binding/exceptions.h>
#include <messages.h>

#include <algorithm>
#include <deque>
#include <limits>

namespace mamba {
    exception_range exception_pattern(const compilation_context& context, const compilation_unit_result& file, std::optional<node_id> pattern) {
        if (!pattern) return { 1, std::numeric_limits<std::int32_t>::max() };
        const auto* expr = file.expression_for(*pattern);
        if (!expr || !is_enum_type(expr->type)) return { 1, 0 };
        const auto& type = context.declarations.definition(expr->type);
        const auto first = type.first_exception;
        if (const auto* ordinal = std::get_if<std::int32_t>(&expr->constant)) return { first + *ordinal, first + *ordinal };
        return { first, first + static_cast<std::int32_t>(type.members.size()) - 1 };
    }

    std::int32_t exception_code(const compilation_context& context, exception_value value) {
        if (value == import_failure) return import_failure_code;
        return context.declarations.definition(value.type).first_exception + value.ordinal;
    }

    std::string exception_name(const compilation_context& context, exception_value value) {
        if (value == import_failure) return "dynamic_import_error";
        const auto& type = context.declarations.definition(value.type);
        return type.name + "." + type.members.at(value.ordinal);
    }
}

namespace mamba::detail {
    namespace {
        // A call and its argument evaluations share a surrounding handler list.
        // Each catch body starts outside the try it handles.
        class exception_analysis {
            const compilation_context& context;
            const compilation_unit_result& file;

        public:
            exception_analysis(const compilation_context& context, const compilation_unit_result& file) : context(context), file(file) {}

            void collect(node_id root, exception_set& result) const {
                std::vector<node_id> pending{ root };
                while (!pending.empty()) {
                    const auto node = pending.back();
                    pending.pop_back();
                    const auto& value = file.syntax.tree[node].value;
                    const auto* bound = file.expression_for(node);
                    if (bound && !std::holds_alternative<std::monostate>(bound->constant)) continue;
                    if (const auto* var = std::get_if<variable_declaration>(&value)) {
                        pending.push_back(var->initializer);
                    } else if (const auto* call = std::get_if<call_expression>(&value)) {
                        if (const auto id = file.symbol_for(node)) {
                            if (const auto* fn = std::get_if<function_symbol>(&context[*id].value)) {
                                result.insert(fn->exceptions.begin(), fn->exceptions.end());
                            }
                        }
                        pending.insert(pending.end(), call->arguments.begin(), call->arguments.end());
                    } else if (const auto* selection = std::get_if<match_statement>(&value)) {
                        selection->for_each_child([&](node_id child) { pending.push_back(child); });
                    } else if (const auto* attempt = std::get_if<try_expression>(&value)) {
                        if (attempt->kind == try_kind::forced || attempt->kind == try_kind::optional) continue;
                        exception_set nested;
                        collect(attempt->body, nested);
                        for (const auto& handler : attempt->handlers) {
                            const auto range = exception_pattern(context, file, handler.pattern);
                            const auto matched = std::erase_if(nested, [&](auto e) { return range.contains(exception_code(context, e)); });
                            if (matched) pending.push_back(handler.body);
                        }
                        result.insert(nested.begin(), nested.end());
                    } else if (const auto* op = std::get_if<binary_expression>(&value)) {
                        pending.push_back(op->left);
                        pending.push_back(op->right);
                    } else if (const auto* op = std::get_if<unary_expression>(&value)) {
                        pending.push_back(op->operand);
                    } else if (const auto* group = std::get_if<parenthesized_expression>(&value)) {
                        pending.push_back(group->expression);
                    } else if (const auto* assign = std::get_if<assignment_expression>(&value)) {
                        pending.push_back(assign->target);
                        pending.push_back(assign->value);
                    } else if (const auto* item = std::get_if<subscript_expression>(&value)) {
                        pending.push_back(item->array);
                        pending.push_back(item->index);
                    } else if (const auto* array = std::get_if<array_expression>(&value)) {
                        pending.insert(pending.end(), array->elements.begin(), array->elements.end());
                    }
                    // noexcept operands are bound but never executed.
                }
            }

            void collect(const control_flow_graph& graph, exception_set& result, control_flow_graph* refined = nullptr) const {
                std::vector<bool> reached(graph.blocks.size());
                std::vector<block_id> pending;
                auto visit = [&](block_id id) {
                    if (!reached[id.index]) pending.push_back(id);
                    reached[id.index] = true;
                };
                visit(graph.entry);
                while (!pending.empty()) {
                    const auto id = pending.back();
                    pending.pop_back();
                    const auto& block = graph.blocks[id.index];
                    exception_set raised;
                    for (const auto node : block.operations) collect(node, raised);
                    if (const auto* edge = std::get_if<jump>(&block.terminator)) {
                        visit(edge->target);
                    } else if (const auto* branch = std::get_if<conditional_jump>(&block.terminator)) {
                        collect(branch->condition, raised);
                        visit(branch->if_true);
                        visit(branch->if_false);
                    } else if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) {
                        const auto& ret = std::get<return_statement>(file.syntax.tree[exit->statement].value);
                        if (ret.expression) collect(*ret.expression, raised);
                    } else if (const auto* statement = std::get_if<throw_terminator>(&block.terminator)) {
                        const auto node = statement->expression;
                        collect(node, raised);
                        const auto* expr = file.expression_for(node);
                        if (expr && is_enum_type(expr->type)) {
                            if (const auto* member = std::get_if<std::int32_t>(&expr->constant)) {
                                raised.insert({ expr->type, *member });
                            } else {
                                const auto count = context.declarations.definition(expr->type).members.size();
                                for (std::size_t i = 0; i < count; ++i) raised.insert({ expr->type, static_cast<std::int32_t>(i) });
                            }
                        }
                    }
                    if (refined) refined->blocks[id.index].handlers.clear();
                    for (const auto& handler : block.handlers) {
                        const auto range = exception_pattern(context, file, handler.pattern);
                        if (!std::erase_if(raised, [&](auto e) { return range.contains(exception_code(context, e)); })) continue;
                        visit(handler.target);
                        if (refined) refined->blocks[id.index].handlers.push_back(handler);
                    }
                    result.insert(raised.begin(), raised.end());
                }
                if (!refined) return;
                for (std::size_t i = 0; i < reached.size(); ++i) {
                    refined->blocks[i].reachable = reached[i];
                    refined->blocks[i].predecessors.clear();
                }
                for (std::size_t i = 0; i < reached.size(); ++i) {
                    refined->blocks[i].for_each_successor([&](block_id target) {
                        refined->blocks[target.index].predecessors.push_back({ i });
                    });
                }
            }
        };
    }

    void infer_exceptions(compilation_context& context) {
        // Rebuild even for unchanged callers. A callee can gain or lose a
        // throw without changing its name, parameters or normal result.
        const bool active = std::ranges::any_of(context.files, [](const auto& file) { return file.syntax.has_exception_syntax; });
        struct dependencies {
            std::vector<symbol_id> callers;
            bool queued = false;
        };
        std::vector<std::vector<dependencies>> functions(context.files.size());
        std::deque<symbol_id> pending;
        auto enqueue = [&](symbol_id id) {
            auto& entry = functions[id.file_index][id.index];
            if (entry.queued) return;
            entry.queued = true;
            pending.push_back(id);
        };
        for (std::size_t i = 0; i < context.files.size(); ++i) {
            auto& file = context.files[i];
            if (active) functions[i].resize(file.symbols.size());
            for (std::size_t j = 0; j < file.symbols.size(); ++j) {
                auto* fn = std::get_if<function_symbol>(&file.symbols[j].value);
                if (!fn) continue;
                fn->exceptions.clear();
                if (context.has_dynamic_imports) {
                    const auto* declaration = std::get_if<function_declaration>(&file.syntax.tree[fn->declaration].value);
                    const auto* external = declaration ? declaration->external() : nullptr;
                    if (external && external->dynamic() && !external->optional() && !external->fallback)
                        fn->exceptions.insert(import_failure);
                }
                if (active && file.flow_for(fn->declaration)) enqueue({ i, j });
            }
        }
        if (!active) return;
        for (const auto id : pending) {
            const auto& file = context.files[id.file_index];
            const auto& tree = file.syntax.tree;
            const auto body = *context.function_syntax(id).body();
            for (auto i = body.index; i && tree.nodes[i - 1].span.offset >= tree[body].span.offset; --i) {
                if (!std::holds_alternative<call_expression>(tree.nodes[i - 1].value)) continue;
                auto depend = [&](node_id call) {
                    const auto target = file.symbol_for(call);
                    if (!target) return;
                    auto& callers = functions[target->file_index][target->index].callers;
                    if (callers.empty() || callers.back() != id) callers.push_back(id);
                };
                depend({ i - 1 });
                const auto& call = std::get<call_expression>(tree.nodes[i - 1].value);
                for (const auto arg : std::span(call.evaluation_order).last(call.defaults_used))
                    depend(call.arguments[arg]);
            }
        }

        while (!pending.empty()) {
            const auto id = pending.front();
            pending.pop_front();
            auto& entry = functions[id.file_index][id.index];
            entry.queued = false;
            auto& file = context.files[id.file_index];
            auto& fn = std::get<function_symbol>(file.symbols[id.index].value);
            const auto before = fn.exceptions.size();
            exception_analysis(context, file).collect(*file.flow_for(fn.declaration), fn.exceptions);
            if (before == fn.exceptions.size()) continue;
            for (const auto caller : entry.callers) enqueue(caller);
        }

        for (auto& file : context.files) {
            const auto& tree = file.syntax.tree;
            const auto& language = file.syntax.language;
            exception_analysis analysis(context, file);
            // A throwing function has an extra status parameter. Check this
            // only after exception inference across all translation units.
            for (const auto& [node, target] : file.function_addresses) {
                if (!std::get<function_symbol>(context[target].value).is_noexcept())
                    file.binding_diagnostics.push_back({ tree.nodes[node].span, language(msg::function_address_throwing, context[target].name) });
            }
            for (const auto& symbol : file.symbols) {
                const auto* fn = std::get_if<function_symbol>(&symbol.value);
                if (!fn || fn->is_noexcept()) continue;
                const auto& declaration = std::get<function_declaration>(tree[fn->declaration].value);
                if (declaration.is_lambda) {
                    file.binding_diagnostics.push_back({ symbol.name_span, language(msg::lambda_throw) });
                } else if (declaration.declared_noexcept || !declaration.machine_target.empty()) {
                    file.binding_diagnostics.push_back({ symbol.name_span, language(msg::noexcept_violation, symbol.name, exception_name(context, *fn->exceptions.begin())) });
                }
            }
            // Only keep exceptional edges that can actually reach a handler.
            // Preserve the original graph for later incremental revisions.
            for (const auto& [owner, graph] : file.control_flow) {
                if (std::ranges::none_of(graph.blocks, [](const auto& block) { return !block.handlers.empty(); })) continue;
                auto& refined = file.evaluated.flows.emplace(owner, graph).first->second;
                exception_set ignored;
                analysis.collect(graph, ignored, &refined);
            }
            if (const auto* graph = file.flow_for(tree.root)) {
                exception_set escaping;
                analysis.collect(*graph, escaping);
                if (!escaping.empty()) file.binding_diagnostics.push_back({ tree[tree.root].span, language(msg::uncaught_exception, exception_name(context, *escaping.begin())) });
            }
            for (std::size_t i = 0; i < tree.nodes.size(); ++i) {
                const auto* query = std::get_if<noexcept_expression>(&tree.nodes[i].value);
                if (!query || !file.expression_for({ i })) continue;
                exception_set escaping;
                analysis.collect(query->operand, escaping);
                auto result = *file.expression_for({ i });
                result.constant = escaping.empty();
                file.evaluated.values.insert_or_assign(i, std::move(result));
            }
        }
    }
}
