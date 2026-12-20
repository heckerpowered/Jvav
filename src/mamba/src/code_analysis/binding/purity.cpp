#include <code_analysis/binding/purity.h>
#include <messages.h>

#include <algorithm>
#include <deque>

namespace mamba::detail {
    void file_effects::collect(const compilation_unit_result& file, std::span<const syntax_node> nodes, member_range member) {
        const auto function = file.symbol_for(member.root);
        if (!function) return; // Missing name during syntax recovery.
        const auto& declaration = std::get<function_declaration>(nodes[member.root.index].value);
        if (declaration.declared_pure || declaration.evaluation != evaluation_policy::ordinary) contracts.push_back(*function);

        if (declaration.contracts.noalloc) noalloc.push_back(*function);
        if (declaration.contracts.isolated) isolated.push_back(*function);
        if (declaration.contracts.constant_time) constant_time.push_back(member);
        if (std::get<function_symbol>(file.symbols.at(function->index).value).allocation == allocation_effect::allocate)
            sites.push_back({ *function, std::nullopt, declaration.name, effect_kind::allocation });
        for (const auto& param : declaration.parameters) {
            if (param.borrow != borrow_kind::none) sites.push_back({ *function, std::nullopt, param.type, effect_kind::borrow });
        }

        auto record_global = [&](node_id name, effect_kind kind) {
            // Recovery can leave a call or another invalid target on the left of '='.
            const auto& syntax = nodes[name.index].value;
            if (!std::holds_alternative<name_expression>(syntax) && !std::holds_alternative<qualified_name_expression>(syntax)) return;
            const auto id = file.symbol_for(name);
            if (!id) return;
            // The only nonlocal values in a machine body are register arrays.
            if (id->file_index != function->file_index) return;
            const auto* variable = std::get_if<variable_symbol>(&file.symbols[id->index].value);
            // Parameters and variables declared inside this member belong to this call.
            if (!variable || variable->declaration.index >= member.first) return;
            const auto& global = std::get<variable_declaration>(nodes[variable->declaration.index].value);
            if (global.requires_constant && kind == effect_kind::read_global) return;
            sites.push_back({ *function, *id, nodes[name.index].span, kind });
        };

        std::vector<node_id> pending;
        const auto& graph = file.control_flow.at(member.root.index);
        for (const auto& block : graph.blocks) {
            if (!block.reachable) continue;
            pending.insert(pending.end(), block.operations.begin(), block.operations.end());
            if (const auto* branch = std::get_if<conditional_jump>(&block.terminator)) {
                pending.push_back(branch->condition);
            } else if (const auto* raised = std::get_if<throw_terminator>(&block.terminator)) {
                pending.push_back(raised->expression);
            } else if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) {
                const auto& statement = std::get<return_statement>(nodes[exit->statement.index].value);
                if (statement.expression) pending.push_back(*statement.expression);
            }
        }

        // Visit each reachable expression once. A folded value already accounts
        // for short-circuiting and does not read a runtime storage location.
        std::ranges::reverse(pending);
        while (!pending.empty()) {
            const auto node = pending.back();
            pending.pop_back();
            const auto& current = node.index < nodes.size() ? nodes[node.index] : file.syntax.tree[node];
            const auto& syntax = current.value;
            if (const auto* code = std::get_if<assembly_expression>(&syntax)) {
                sites.push_back({ *function, std::nullopt, code->instructions.front().span, effect_kind::instruction });
                continue;
            }
            if (const auto* variable = std::get_if<variable_declaration>(&syntax)) {
                pending.push_back(variable->initializer);
                continue;
            }
            const auto* bound = file.expression_for(node);
            if (bound && is_class_type(bound->type) && std::holds_alternative<call_expression>(syntax) && !file.symbol_for(node))
                sites.push_back({ *function, std::nullopt, current.span, effect_kind::allocation });
            if (bound && bound->operation && (is_class_type(bound->operation->operand_type) || is_struct_pointer(bound->operation->operand_type)) &&
                bound->operation->operation == token_kind::dot)
                sites.push_back({ *function, std::nullopt, current.span, effect_kind::memory });
            const auto* attempt = std::get_if<try_expression>(&syntax);
            // Even a constant array can require fresh storage on a managed target.
            if ((bound && is_array_type(bound->type) && (std::holds_alternative<array_expression>(syntax) ||
                 std::holds_alternative<constant_array>(bound->constant))) ||
                (attempt && attempt->kind == try_kind::optional))
                sites.push_back({ *function, std::nullopt, current.span, effect_kind::allocation });
            if (bound && !std::holds_alternative<std::monostate>(bound->constant)) continue;
            if (bound && is_text(bound->type) && bound->operation && bound->operation->operation == token_kind::plus)
                sites.push_back({ *function, std::nullopt, current.span, effect_kind::allocation });

            if (std::holds_alternative<name_expression>(syntax) || std::holds_alternative<qualified_name_expression>(syntax)) {
                record_global(node, effect_kind::read_global);
            } else if (const auto* selection = std::get_if<match_statement>(&syntax)) {
                selection->for_each_child([&](node_id child) { pending.push_back(child); });
            } else if (attempt) {
                for (const auto& handler : attempt->handlers) pending.push_back(handler.body);
                pending.push_back(attempt->body);
            } else if (const auto* array = std::get_if<array_expression>(&syntax)) {
                pending.insert(pending.end(), array->elements.rbegin(), array->elements.rend());
            } else if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                if (const auto* base = file.expression_for(item->array); base && (is_pointer(base->type) || is_class_type(base->type)))
                    sites.push_back({ *function, std::nullopt, current.span, effect_kind::memory });
                pending.push_back(item->index);
                pending.push_back(item->array);
            } else if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) {
                if (const auto* place = file.expression_for(assignment->target); place && place->operation &&
                    (is_class_type(place->operation->operand_type) || is_struct_pointer(place->operation->operand_type)))
                    sites.push_back({ *function, std::nullopt, current.span, effect_kind::memory });
                record_global(assignment->target, effect_kind::write_global);
                pending.push_back(assignment->value);
                if (!file.symbol_for(assignment->target)) pending.push_back(assignment->target);
            } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                if (iteration_instruction(call->instruction) || vector_instruction(call->instruction))
                    sites.push_back({ *function, std::nullopt, call->name, effect_kind::memory });
                if (call->instruction == instruction_kind::vector_reserve || call->instruction == instruction_kind::vector_push)
                    sites.push_back({ *function, std::nullopt, call->name, effect_kind::allocation });
                if (call->instruction == instruction_kind::text_construct && bound && !is_string_view(bound->type) &&
                    !call->arguments.empty() && is_string_view(file.expression_for(call->arguments.front())->type))
                    sites.push_back({ *function, std::nullopt, call->name, effect_kind::allocation });
                const bool raw_view = call->instruction == instruction_kind::text_construct && call->arguments.size() == 2;
                if (raw_view || call->instruction == instruction_kind::exchange_acquire || call->instruction == instruction_kind::store_release ||
                    call->instruction == instruction_kind::fastfail || call->instruction == instruction_kind::assume_bounds ||
                    memory_predicate(call->instruction) || call->instruction == instruction_kind::exclusive || call->instruction == instruction_kind::native_syscall) {
                    sites.push_back({ *function, std::nullopt, call->name, effect_kind::memory });
                } else if (call->instruction == instruction_kind::fence) {
                    sites.push_back({ *function, std::nullopt, call->name, effect_kind::fence });
                } else if (file.indirect_calls.contains(node.index)) {
                    sites.push_back({ *function, {}, call->name, effect_kind::indirect_call });
                } else if (file.instruction_calls.contains(node.index)) {
                    sites.push_back({ *function, file.symbol_for(node), call->name, effect_kind::instruction });
                } else if (const auto target = file.symbol_for(node)) {
                    sites.push_back({ *function, *target, call->name, effect_kind::call });
                }
                for (auto step = call->arguments.size(); step; --step)
                    pending.push_back(call->arguments[call->parameter_at(step - 1)]);
            } else if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                pending.push_back(group->expression);
            } else if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                if (unary->operation == token_kind::star || unary->operation == token_kind::ampersand)
                    sites.push_back({ *function, std::nullopt, unary->operator_span, effect_kind::memory });
                pending.push_back(unary->operand);
            } else if (const auto* binary = std::get_if<binary_expression>(&syntax)) {
                pending.push_back(binary->right);
                pending.push_back(binary->left);
            }
        }
    }

    namespace {
        struct function_summary {
            std::vector<const effect_site*> callers;
            // The first path to an observable effect or an unverified foreign call.
            const effect_site* cause = nullptr;
        };

        enum class property { purity, noalloc, isolated };

        bool violates(property rule, effect_kind kind) {
            if (kind == effect_kind::call || kind == effect_kind::indirect_call || kind == effect_kind::instruction) return true;
            if (rule == property::noalloc) return kind == effect_kind::allocation;
            if (rule == property::isolated && kind == effect_kind::borrow) return false;
            return kind != effect_kind::allocation;
        }

        class effect_checker {
        public:
            explicit effect_checker(compilation_context& context) : context(context), summaries(context.files.size()) {}

            void check(std::span<const file_effects> files, property rule, std::vector<symbol_id> file_effects::* requests) {
                for (const auto& file : files) {
                    for (const auto& site : file.sites) {
                        if (site.kind == effect_kind::call && !context.function_syntax(*site.target).external() && context.function_syntax(*site.target).body()) {
                            summary(*site.target).callers.push_back(&site);
                            // Managed calls that can throw need a status array.
                            if (rule == property::noalloc && !std::get<function_symbol>(context[*site.target].value).is_noexcept())
                                mark_unproven(site);
                        } else if (violates(rule, site.kind)) {
                            mark_unproven(site);
                        }
                    }
                }

                // Propagate backwards only from actual obstacles. A recursive
                // cycle without a path to one needs no special annotation.
                while (!pending.empty()) {
                    const auto callee = pending.front();
                    pending.pop_front();
                    for (const auto* call : summary(callee).callers) mark_unproven(*call);
                }

                for (const auto& [name, id] : context.functions) {
                    auto& file = context.files[id.file_index];
                    auto& fn = std::get<function_symbol>(file.symbols[id.index].value);
                    const bool proven = !context.function_syntax(id).external() && file.flow_for(fn.declaration) && !summary(id).cause;
                    if (rule == property::purity) fn.inferred_pure = proven;
                    if (rule == property::isolated) fn.inferred_isolated = proven;
                    if (rule == property::noalloc) fn.inferred_noalloc = proven;
                }
                for (const auto& file : files) {
                    for (const auto id : file.*requests) {
                        if (const auto* cause = summary(id).cause) {
                            auto& unit = context.files[id.file_index];
                            const auto& declaration = context.function_syntax(id);
                            const auto reason = rule == property::noalloc ? unit.syntax.language(msg::noalloc_effect, context[id].name)
                                              : rule == property::isolated ? unit.syntax.language(msg::isolated_effect, context[id].name)
                                              : declaration.declared_pure ? explain(*cause) : unit.syntax.language(msg::constant_effect, context[id].name);
                            unit.binding_diagnostics.push_back({ cause->span, reason });
                        }
                    }
                }
            }

        private:
            compilation_context& context;
            std::vector<std::unordered_map<std::size_t, function_summary>> summaries;
            std::deque<symbol_id> pending;

            function_summary& summary(symbol_id id) {
                return summaries[id.file_index][id.index];
            }

            void mark_unproven(const effect_site& site) {
                auto& caller = summary(site.function);
                if (caller.cause) return;
                caller.cause = &site;
                pending.push_back(site.function);
            }

            std::string explain(const effect_site& first) {
                const auto& language = context.files[first.function.file_index].syntax.language;
                auto path = context[first.function].name;
                auto* site = &first;
                while (site->kind == effect_kind::call) {
                    const auto& callee = context[*site->target];
                    if (context.function_syntax(*site->target).external()) {
                        return language(msg::pure_external, path, callee.name);
                    }
                    path += " -> " + callee.name;
                    site = summary(*site->target).cause;
                }

                if (site->kind == effect_kind::memory || site->kind == effect_kind::borrow) return language(msg::pure_memory, path);
                if (site->kind == effect_kind::fence) return language(msg::pure_fence, path);
                if (site->kind == effect_kind::indirect_call) return language(msg::pure_indirect, path);
                if (site->kind == effect_kind::instruction) {
                    if (!site->target) return language(msg::pure_assembly, path);
                    return language(msg::pure_instruction, path, context[*site->target].name);
                }
                const auto& global = context[*site->target];
                if (site->kind == effect_kind::write_global) {
                    return language(msg::pure_write, path, global.name);
                }
                if (std::get<variable_symbol>(global.value).read_only) {
                    return language(msg::pure_val, path, global.name);
                }
                return language(msg::pure_read, path, global.name);
            }
        };
    } // namespace

    void check_purity(compilation_context& context, std::span<const file_effects> files) {
        auto check = [&](property rule, auto requests) {
            effect_checker(context).check(files, rule, requests);
        };
        check(property::purity, &file_effects::contracts);
        check(property::noalloc, &file_effects::noalloc);
        check(property::isolated, &file_effects::isolated);
    }
} // namespace mamba::detail
