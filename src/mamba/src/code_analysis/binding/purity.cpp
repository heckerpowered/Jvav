#include <code_analysis/binding/purity.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/allocation.h>
#include <code_analysis/binding/construction.h>
#include <code_analysis/binding/evaluation.h>
#include <messages.h>

#include "file_jobs.h"
#include "incremental_analysis.h"

#include <algorithm>
#include <deque>

namespace mamba::detail {
    void file_effects::collect(const compilation_context& context, const compilation_unit_result& file, std::span<const syntax_node> nodes, member_range member) {
        const auto function = file.symbol_for(member.root);
        if (!function) return; // Missing name during syntax recovery.
        const auto& declaration = std::get<function_declaration>(nodes[member.root.index].value);
        if (declaration.declared_pure || declaration.evaluation != evaluation_policy::ordinary) contracts.push_back(*function);

        if (declaration.contracts.noalloc) noalloc.push_back(*function);
        if (declaration.contracts.isolated) isolated.push_back(*function);
        if (declaration.contracts.constant_time) constant_time.push_back(member);
        const auto& signature = std::get<function_symbol>(file.symbols.at(function->index).value);
        const auto& frame = signature.frame;
        if (declaration.resumable() || frame.allocates())
            sites.push_back({ *function, std::nullopt, declaration.name, effect_kind::allocation });
        // The native operations can resume arbitrary user code or run destructors.
        if (frame.calls_user_code())
            sites.push_back({ *function, std::nullopt, declaration.name, effect_kind::indirect_call });
        else if (frame)
            sites.push_back({ *function, std::nullopt, declaration.name, effect_kind::memory });
        // The receiver is a synthetic parameter. Its initial mode is only
        // a placeholder until receiver inference has seen the implementations.
        for (std::size_t i = declaration.has_receiver() ? 1 : 0; i < declaration.parameters.size(); ++i) {
            const auto& param = declaration.parameters[i];
            if (param.borrow == borrow_kind::none) continue;
            const bool handle = !param.reference && i < signature.parameters.size() && is_class_type(std::get<parameter_symbol>(context[signature.parameters[i]].value).type);
            sites.push_back({ *function, std::nullopt, param.type, handle ? effect_kind::handle_borrow : effect_kind::borrow });
        }
        if (declaration.receiver_access == borrow_kind::mut) {
            const bool handle = !signature.parameters.empty() && is_class_type(std::get<parameter_symbol>(context[signature.parameters.front()].value).type);
            sites.push_back({ *function, std::nullopt, declaration.name, handle ? effect_kind::handle_borrow : effect_kind::borrow });
        }

        auto syntax_at = [&](node_id node) -> const syntax_node& {
            return node.index < nodes.size() ? nodes[node.index] : file.syntax.tree[node];
        };
        auto record_global = [&](node_id name, effect_kind kind) {
            // Recovery can leave a call or another invalid target on the left of '='.
            const auto& syntax = syntax_at(name).value;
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
            sites.push_back({ *function, *id, syntax_at(name).span, kind });
        };

        auto field_effect = [&](const bound_expression& value, bool write) -> std::optional<effect_kind> {
            const auto& op = value.operation;
            if (!op || op->operation != token_kind::dot) return {};
            if (is_struct_pointer(op->operand_type)) return effect_kind::storage;
            if (!is_native_type(op->operand_type)) return {};
            const auto& fields = context.declarations.native_definition(op->operand_type).access;
            if (op->field_index >= fields.size()) return {};
            const auto access = fields[op->field_index];
            if (is_class_type(op->operand_type) && (write || access != field_access::val)) return effect_kind::storage;
            if (reference_field(access)) return effect_kind::borrow;
            return {};
        };

        // Follow the written storage, including aliases of fields. A mut var
        // write need not require a mutable receiver, but it still changes the
        // caller's object. The same write on a value parameter is local.
        auto record_write = [&](node_id node) {
            const auto span = syntax_at(node).span;
            for (;;) {
                const auto& syntax = syntax_at(node).value;
                const auto* value = file.expression_for(node);
                if (!value) return;
                if (value->reference_result) {
                    sites.push_back({ *function, {}, span, effect_kind::borrow });
                    return;
                }
                if (const auto kind = field_effect(*value, true)) {
                    sites.push_back({ *function, {}, span, *kind });
                    return;
                }
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                    node = group->expression;
                } else if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                    if (const auto* base = file.expression_for(item->array); base && is_array_type(base->type)) {
                        sites.push_back({ *function, {}, span, effect_kind::storage });
                        return;
                    }
                    node = item->array;
                } else if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                    if (unary->operation == token_kind::star) return; // Recorded on the dereference.
                    node = unary->operand;
                } else {
                    const auto id = file.symbol_for(node);
                    if (!id || id->file_index != function->file_index) return;
                    const auto& binding = file.symbols[id->index].value;
                    if (const auto* alias = std::get_if<variable_symbol>(&binding); alias && alias->borrowed_field) {
                        node = *alias->borrowed_field;
                        continue;
                    }
                    if (const auto* param = std::get_if<parameter_symbol>(&binding); param && param->by_address())
                        sites.push_back({ *function, {}, span, effect_kind::borrow });
                    else record_global(node, effect_kind::write_global);
                    return;
                }
            }
        };

        // An address obtained through a replaceable handle can require a
        // runtime owner entry even though the pointer itself is non-owning.
        auto record_object_borrow = [&](node_id node, bool raw_object) {
            while (const auto* group = std::get_if<parenthesized_expression>(&syntax_at(node).value))
                node = group->expression;
            const auto* value = file.expression_for(node);
            if (!value) return;
            const auto& field = value->operation;
            const bool member_access = field && field->operation == token_kind::dot && is_class_type(field->operand_type);
            // &local designates the variable itself. Only &object.field and
            // __addressof(object) need to keep an object alive.
            bool qualified_receiver = false;
            if (!raw_object) {
                if (!member_access) return;
                if (const auto* access = std::get_if<unary_expression>(&syntax_at(node).value)) node = access->operand;
                else qualified_receiver = true;
            } else if (!is_class_type(value->type) && !is_array_type(value->type)) return;
            while (const auto* group = std::get_if<parenthesized_expression>(&syntax_at(node).value))
                node = group->expression;
            const auto id = file.symbol_for(node);
            if (id && id->file_index == function->file_index &&
                (qualified_receiver || std::holds_alternative<name_expression>(syntax_at(node).value))) {
                const auto& binding = file.symbols[id->index].value;
                if (const auto* var = std::get_if<variable_symbol>(&binding);
                    var && (var->read_only || (!var->reassigned && var->declaration.index >= member.first))) return;
                if (const auto* param = std::get_if<parameter_symbol>(&binding); param && param->borrowed_handle()) return;
            }
            sites.push_back({ *function, std::nullopt, syntax_at(node).span, effect_kind::allocation });
        };

        std::vector<node_id> pending;
        auto visit_graph = [&](const control_flow_graph& graph) {
            for (const auto& block : graph.blocks) {
                if (!block.reachable) continue;
                pending.insert(pending.end(), block.operations.begin(), block.operations.end());
                for (auto node : block.operations) {
                    const auto& syntax = nodes[node.index].value;
                    if (std::holds_alternative<assignment_expression>(syntax)) continue;
                    const auto* value = file.expression_for(node);
                    if (std::holds_alternative<variable_declaration>(syntax) || (value && context.declarations.needs_drop(value->type)))
                        releases.emplace_back(*function, node);
                }
                if (block.yielded) pending.push_back(*block.yielded);
                if (block.loop_exit && std::holds_alternative<unreachable_terminator>(block.terminator)) pending.push_back(*block.loop_exit);
                if (const auto* branch = std::get_if<conditional_jump>(&block.terminator)) {
                    pending.push_back(branch->condition);
                } else if (const auto* raised = std::get_if<throw_terminator>(&block.terminator)) {
                    pending.push_back(raised->expression);
                } else if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) {
                    const auto& statement = std::get<return_statement>(nodes[exit->statement.index].value);
                    if (statement.expression) pending.push_back(*statement.expression);
                }
            }

        };
        visit_graph(file.control_flow.at(member.root.index));

        // Visit each reachable expression once. A folded value already accounts
        // for short-circuiting and does not read a runtime storage location.
        std::ranges::reverse(pending);
        while (!pending.empty()) {
            const auto node = pending.back();
            pending.pop_back();
            const auto& current = syntax_at(node);
            const auto& syntax = current.value;
            if (const auto* control = std::get_if<control_expression>(&syntax)) {
                if (const auto* nested = file.flow_for(node)) visit_graph(*nested);
                else pending.push_back(control->statement);
                continue;
            }
            if (const auto* jump = std::get_if<return_statement>(&syntax); jump && jump->expression) pending.push_back(*jump->expression);
            if (const auto* jump = std::get_if<break_statement>(&syntax); jump && jump->expression) pending.push_back(*jump->expression);
            if (const auto* raised = std::get_if<throw_statement>(&syntax)) pending.push_back(raised->expression);
            if (const auto* code = std::get_if<assembly_expression>(&syntax)) {
                sites.push_back({ *function, std::nullopt, code->instructions.front().span, effect_kind::instruction });
                continue;
            }
            if (const auto* variable = std::get_if<variable_declaration>(&syntax)) {
                pending.push_back(variable->initializer);
                continue;
            }
            const auto* bound = file.expression_for(node);
            if (bound && is_class_type(bound->type) && (bound->variant_index || std::holds_alternative<call_expression>(syntax)) && !file.symbol_for(node)) {
                sites.push_back({ *function, std::nullopt, current.span, effect_kind::allocation });
            }
            if (bound) {
                if (const auto kind = field_effect(*bound, false)) sites.push_back({ *function, {}, current.span, *kind });
            }
            if (bound && (context.declarations.indirect_result(bound->type) ||
                (bound->operation && bound->operation->dynamic_target != type_symbol::error)))
                transfers.emplace_back(*function, node);
            const auto* attempt = std::get_if<try_expression>(&syntax);
            // Even a constant array can require fresh storage on a managed target.
            if (bound && ((bound->conversion == implicit_conversion::interface_wrap && !context.declarations.inline_erased(bound->type)) ||
                (is_array_type(bound->type) && (std::holds_alternative<array_expression>(syntax) ||
                 std::holds_alternative<constant_array>(bound->constant)))))
                sites.push_back({ *function, std::nullopt, current.span, effect_kind::allocation });
            if (bound && !std::holds_alternative<std::monostate>(bound->constant)) continue;
            if (bound && bound->operation && bound->operation->operand_type == type_symbol::exception_type &&
                bound->operation->operation == token_kind::dot && bound->operation->field_index == static_cast<std::size_t>(exception_property::message)) {
                sites.push_back({ *function, std::nullopt, current.span, effect_kind::allocation });
                sites.push_back({ *function, std::nullopt, current.span, effect_kind::fence });
            }
            if (bound && is_text(bound->type) && bound->operation && bound->operation->operation == token_kind::plus)
                sites.push_back({ *function, std::nullopt, current.span, effect_kind::allocation });

            if (std::holds_alternative<name_expression>(syntax) || std::holds_alternative<qualified_name_expression>(syntax)) {
                record_global(node, effect_kind::read_global);
            } else if (const auto* selection = std::get_if<match_statement>(&syntax)) {
                selection->for_each_child([&](node_id child) { pending.push_back(child); });
            } else if (attempt) {
                for (const auto& handler : attempt->handlers) {
                    if (handler.guard) pending.push_back(*handler.guard);
                    pending.push_back(handler.body);
                }
                pending.push_back(attempt->body);
            } else if (const auto* array = std::get_if<array_expression>(&syntax)) {
                pending.insert(pending.end(), array->elements.rbegin(), array->elements.rend());
            } else if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                if (const auto* base = file.expression_for(item->array); base && (is_pointer(base->type) || is_class_type(base->type)))
                    sites.push_back({ *function, std::nullopt, current.span, effect_kind::storage });
                pending.push_back(item->index);
                pending.push_back(item->array);
            } else if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) {
                if (bound && context.declarations.needs_drop(bound->type)) releases.emplace_back(*function, node);
                record_write(assignment->target);
                pending.push_back(assignment->value);
                if (!assignment->overloaded_compound() && !file.symbol_for(assignment->target)) pending.push_back(assignment->target);
            } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                if (call->instruction == instruction_kind::array_construct)
                    sites.push_back({ *function, std::nullopt, current.span, effect_kind::allocation });
                if ((call->instruction == instruction_kind::object_address || call->instruction == instruction_kind::span_array) && call->arguments.size() == 1)
                    record_object_borrow(call->arguments.front(), true);
                if (iteration_instruction(call->instruction))
                    sites.push_back({ *function, std::nullopt, call->name, effect_kind::memory });
                if (call->instruction == instruction_kind::text_construct && bound && !is_string_view(bound->type) &&
                    !call->arguments.empty() && is_string_view(file.expression_for(call->arguments.front())->type))
                    sites.push_back({ *function, std::nullopt, call->name, effect_kind::allocation });
                const bool raw_view = call->instruction == instruction_kind::text_construct && call->arguments.size() == 2;
                if (raw_view || atomic_instruction(call->instruction) || call->instruction == instruction_kind::object_address || call->instruction == instruction_kind::exchange_acquire || call->instruction == instruction_kind::store_release ||
                    call->instruction == instruction_kind::fastfail || call->instruction == instruction_kind::assume_bounds ||
                    memory_predicate(call->instruction) || call->instruction == instruction_kind::exclusive || call->instruction == instruction_kind::fault_transfer || call->instruction == instruction_kind::native_syscall) {
                    sites.push_back({ *function, std::nullopt, call->name, call->instruction == instruction_kind::fastfail ? effect_kind::trap : effect_kind::memory });
                } else if (call->instruction == instruction_kind::fence) {
                    sites.push_back({ *function, std::nullopt, call->name, effect_kind::fence });
                } else if (const auto it = file.indirect_calls.find(node.index); it != file.indirect_calls.end()) {
                    const auto type = it->second.type;
                    if (is_struct_type(type) && context.declarations.callable_type(type) != type_symbol::error) {
                        const auto& record = context.declarations.native_definition(type);
                        const auto& closure = context.files[record.file_index].closures.at(record.node_index);
                        sites.push_back({ *function, closure.function, call->name, effect_kind::call });
                    } else sites.push_back({ *function, {}, call->name, effect_kind::indirect_call });
                } else if (file.instruction_calls.contains(node.index)) {
                    sites.push_back({ *function, file.symbol_for(node), call->name, effect_kind::instruction });
                } else if (const auto target = file.symbol_for(node)) {
                    sites.push_back({ *function, *target, call->name, call->super_call ? effect_kind::super_call : effect_kind::call });
                }
                for (auto step = call->arguments.size(); step; --step)
                    pending.push_back(call->arguments[call->parameter_at(step - 1)]);
            } else if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                pending.push_back(group->expression);
            } else if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                if (unary->operation == token_kind::ampersand) record_object_borrow(unary->operand, false);
                if (unary->operation == token_kind::star || unary->operation == token_kind::ampersand)
                    sites.push_back({ *function, std::nullopt, unary->operator_span, effect_kind::storage });
                pending.push_back(unary->operand);
            } else if (const auto* binary = std::get_if<binary_expression>(&syntax)) {
                if (!bound || !bound->operation || !bound->operation->variant_test) pending.push_back(binary->right);
                pending.push_back(binary->left);
            }
        }
    }

    namespace {
        struct function_summary {
            std::vector<const effect_site*> callers;
            // The first path to an observable effect or an unverified foreign call.
            const effect_site* cause = nullptr;
            const effect_site* body_cause = nullptr;
        };

        enum class property { purity, noalloc, isolated, constant };

        bool calls_function(effect_kind kind) {
            return kind == effect_kind::call || kind == effect_kind::super_call || kind == effect_kind::override_target;
        }

        bool violates(property rule, effect_kind kind) {
            if (calls_function(kind) || kind == effect_kind::indirect_call || kind == effect_kind::instruction) return true;
            if (rule == property::noalloc) return kind == effect_kind::allocation;
            // The interpreter checks the provenance and write permission of
            // every referenced slot. A borrow alone observes no runtime state.
            if (rule == property::constant && (kind == effect_kind::storage || kind == effect_kind::trap || kind == effect_kind::handle_borrow || kind == effect_kind::borrow)) return false;
            if (rule == property::isolated && (kind == effect_kind::borrow || kind == effect_kind::handle_borrow)) return false;
            return kind != effect_kind::allocation;
        }

        class effect_checker {
        public:
            explicit effect_checker(compilation_context& context) : context(context), summaries(context.files.size()) {}

            void check(std::span<const file_effects> files, std::span<const effect_site> transfers, std::span<const symbol_id> bodies, property rule, std::vector<symbol_id> file_effects::* requests, effect_failures* failures, std::optional<std::size_t> changed) {
                auto collect = [&](std::span<const effect_site> sites) {
                    for (const auto& site : sites) {
                        // An explicitly noalloc naked body owns the machine code.
                        // Direct symbol operands are checked against each specialization.
                        if (rule == property::noalloc && site.kind == effect_kind::instruction) {
                            const auto& fn = context.function_syntax(site.function);
                            if (fn.naked && fn.unsafe_call && fn.contracts.noalloc) continue;
                        }
                        if (calls_function(site.kind)) {
                            const auto& callee = std::get<function_symbol>(context[*site.target].value);
                            if (rule == property::constant && storage_primitive_for(context, *site.target) != storage_primitive::none) continue;
                            if (callee.indexed_effects) {
                                const bool proven = rule == property::purity || rule == property::constant ? callee.inferred_pure :
                                    rule == property::isolated ? callee.inferred_isolated : callee.inferred_noalloc && callee.is_noexcept();
                                if (!proven) mark_unproven(site);
                                continue;
                            }
                        }
                        if (calls_function(site.kind) && !context.function_syntax(*site.target).external() && context.function_syntax(*site.target).body()) {
                            if (changed && site.target->file_index != *changed) {
                                const auto& prior = (*failures)[site.target->file_index];
                                const auto found = prior.find(site.target->index);
                                if (found != prior.end() && (site.kind != effect_kind::super_call || found->second == effect_failure::body))
                                    mark_unproven(site);
                            } else summary(*site.target).callers.push_back(&site);
                            // Managed calls that can throw need a status array.
                            if (rule == property::noalloc && !std::get<function_symbol>(context[*site.target].value).is_noexcept())
                                mark_unproven(site);
                        } else if (violates(rule, site.kind)) {
                            mark_unproven(site);
                        }
                    }
                };
                for (const auto& file : files) collect(file.sites);
                collect(transfers);

                // Propagate backwards only from actual obstacles. A recursive
                // cycle without a path to one needs no special annotation.
                while (!pending.empty()) {
                    const auto [callee, direct] = pending.front();
                    pending.pop_front();
                    for (const auto* call : summary(callee).callers)
                        if ((call->kind == effect_kind::super_call) == direct) mark_unproven(*call);
                }

                if (failures) {
                    failures->resize(summaries.size());
                    for (std::size_t i = 0; i < summaries.size(); ++i) {
                        if (changed && i != *changed) continue;
                        auto& output = (*failures)[i];
                        output.clear();
                        for (const auto& [index, entry] : summaries[i])
                            if (entry.cause) output.emplace(index, entry.body_cause ? effect_failure::body : effect_failure::dispatch_only);
                    }
                }
                for (const auto id : bodies) {
                    auto& fn = std::get<function_symbol>(context.files[id.file_index].symbols[id.index].value);
                    const bool proven = !summary(id).cause;
                    if (rule == property::purity) fn.inferred_pure = proven;
                    if (rule == property::isolated) fn.inferred_isolated = proven;
                    if (rule == property::noalloc) fn.inferred_noalloc = proven;
                }
                for (const auto& file : files) {
                    for (const auto id : file.*requests) {
                        if (const auto* cause = summary(id).cause) {
                            auto& unit = context.files[id.file_index];
                            const auto& declaration = context.function_syntax(id);
                            if (rule == property::purity && !declaration.declared_pure) continue;
                            if (rule == property::constant && declaration.declared_pure) continue;
                            const auto reason = rule == property::noalloc ? unit.syntax.language(msg::noalloc_effect, context[id].name)
                                              : rule == property::isolated ? unit.syntax.language(msg::isolated_effect, context[id].name)
                                              : declaration.declared_pure ? explain(*cause) : unit.syntax.language(msg::constant_effect, context[id].name);
                            unit.binding_diagnostics.push_back({ cause->span, reason });
                            using effect = binding_diagnostic::function_effect;
                            const auto kind = rule == property::noalloc ? effect::allocation : rule == property::isolated ? effect::isolation :
                                              declaration.declared_pure ? effect::purity : effect::constant;
                            unit.binding_diagnostics.back().detail = effect{kind, std::get<function_symbol>(context[id].value).declaration};
                        }
                    }
                }
            }

        private:
            compilation_context& context;
            std::vector<std::unordered_map<std::size_t, function_summary>> summaries;
            std::deque<std::pair<symbol_id, bool>> pending;

            function_summary& summary(symbol_id id) {
                return summaries[id.file_index][id.index];
            }

            void mark_unproven(const effect_site& site) {
                auto& caller = summary(site.function);
                // A super call bypasses overrides, but virtual calls made
                // inside the selected implementation still dispatch normally.
                if (site.kind != effect_kind::override_target && !caller.body_cause) {
                    caller.body_cause = &site;
                    pending.emplace_back(site.function, true);
                }
                if (!caller.cause) {
                    caller.cause = &site;
                    pending.emplace_back(site.function, false);
                }
            }

            std::string explain(const effect_site& first) {
                const auto& language = context.files[first.function.file_index].syntax.language;
                auto path = context[first.function].name;
                auto* site = &first;
                while (calls_function(site->kind)) {
                    const auto& callee = context[*site->target];
                    if (std::get<function_symbol>(callee.value).indexed_effects || context.function_syntax(*site->target).external() || !context.function_syntax(*site->target).body()) {
                        return language(msg::pure_external, path, callee.name);
                    }
                    path += " -> " + callee.name;
                    const auto& target = summary(*site->target);
                    site = site->kind == effect_kind::super_call ? target.body_cause : target.cause;
                }

                if (site->kind == effect_kind::memory || site->kind == effect_kind::storage || site->kind == effect_kind::trap ||
                    site->kind == effect_kind::borrow || site->kind == effect_kind::handle_borrow) return language(msg::pure_memory, path);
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

    static void analyze_effects(compilation_context& context, std::span<const file_effects> files, std::span<const symbol_id> flows, std::size_t worker_count, incremental_analysis* cache, std::optional<std::size_t> changed) {
        // Cached file effects predate overload and lifetime resolution.
        // Re-evaluate implicit transfers against the current constructors.
        std::vector<effect_site> transfers;
        if (context.heap) {
            const auto mark_allocation = [&](symbol_id id) {
                if (!changed || id.file_index == *changed) transfers.push_back({ id, {}, context[id].name_span, effect_kind::allocation });
            };
            mark_allocation(context.heap->allocate);
            if (const auto attempt = fallible_heap_allocator(context)) mark_allocation(*attempt);
        }
        // Classify parameters and virtual targets independently. The first
        // failing effect determines the diagnostic, so merge in symbol order.
        std::vector<std::vector<effect_site>> implicit(context.files.size());
        const auto weight = [&](std::size_t i) { return context.files[i].symbols.size(); };
        auto classify = [&](std::size_t index) {
            const auto& file = context.files[index];
            auto& sites = implicit[index];
            destructor_index destructors(context);
            for (std::size_t i = 0; i < file.symbols.size(); ++i) {
                const auto& symbol = file.symbols[i];
                if (const auto* fn = std::get_if<function_symbol>(&symbol.value)) {
                    const symbol_id method{ file.scope.file_index, i };
                    for (const auto& [type, target] : fn->dispatch_targets)
                        sites.push_back({ method, target, symbol.name_span, effect_kind::override_target });
                    continue;
                }
                const auto* param = std::get_if<parameter_symbol>(&symbol.value);
                if (!param || context.class_destructors.empty() || param->by_address() || param->borrowed_handle() || param->requires_constant) continue;
                for (auto id : destructors.lookup(param->type))
                    sites.push_back({ param->function, id, symbol.name_span, effect_kind::call });
            }
        };
        if (changed) {
            classify(*changed);
            files = files.subspan(*changed, 1);
        } else {
            std::size_t symbols = 0;
            for (const auto& file : context.files) symbols += file.symbols.size();
            for_each_file_group(context.files.size(), worker_count, symbols / 8192, weight, classify);
        }
        for (const auto& sites : implicit) transfers.insert(transfers.end(), sites.begin(), sites.end());

        destructor_index destructors(context);
        auto release = [&](symbol_id function, source_span span, type_symbol type) {
            for (auto id : destructors.lookup(type)) transfers.push_back({ function, id, span, effect_kind::call });
        };
        for (const auto& effects : files) {
            for (const auto& [function, node] : effects.releases) {
                const auto& file = context.files[function.file_index];
                const auto& syntax = file.syntax.tree[node];
                if (const auto* decl = std::get_if<variable_declaration>(&syntax.value)) {
                    const auto id = file.binding_for(node);
                    if (!id || decl->constructing || decl->requires_constant) continue;
                    const auto* var = std::get_if<variable_symbol>(&context[*id].value);
                    if (var && var->type && !var->alias() && !var->return_slot) release(function, decl->name, *var->type);
                    continue;
                }
                if (const auto* write = std::get_if<assignment_expression>(&syntax.value)) {
                    const auto* target = file.expression_for(write->target);
                    if (!target || target->initializes_field()) continue;
                }
                if (const auto* value = file.expression_for(node)) release(function, syntax.span, value->type);
            }
            for (const auto& [function, node] : effects.transfers) {
                const auto& file = context.files[function.file_index];
                const auto* value = file.expression_for(node);
                if (!value) continue;
                const auto& syntax = file.syntax.tree[node];
                const auto call = file.indirect_calls.find(node.index);
                const bool cached = call != file.indirect_calls.end() && is_struct_type(call->second.type) &&
                    context.declarations.native_definition(call->second.type).memoized;
                const auto actions = cached
                    ? transfer_operations(context, bound_expression{ .type = value->type, .transfer = value_transfer::copy }, name_expression{})
                    : transfer_operations(context, *value, syntax.value);
                if (std::holds_alternative<lambda_expression>(syntax.value) && is_struct_type(value->type) &&
                    context.declarations.native_definition(value->type).memoized)
                    transfers.push_back({ function, {}, syntax.span, effect_kind::allocation });
                if (actions.allocates) transfers.push_back({ function, {}, syntax.span, effect_kind::allocation });
                for (const auto id : actions.calls) transfers.push_back({ function, id, syntax.span, effect_kind::call });
            }
        }
        // All properties require the same locally defined body.
        std::vector<symbol_id> bodies;
        bodies.reserve(flows.size());
        for (const auto id : flows) {
            if (changed && id.file_index != *changed) continue;
            auto& fn = std::get<function_symbol>(context.files[id.file_index].symbols[id.index].value);
            if (!context.function_syntax(id).external())
                bodies.push_back(id);
            else
                fn.inferred_pure = fn.inferred_isolated = fn.inferred_noalloc = false;
        }
        auto check = [&](property rule, auto requests) {
            auto* failures = cache ? &cache->unproven[static_cast<std::size_t>(rule)] : nullptr;
            effect_checker(context).check(files, transfers, bodies, rule, requests, failures, changed);
        };
        check(property::purity, &file_effects::contracts);
        // Heap writes are checked against the active evaluation at execution.
        // They must never make an ordinary runtime call infer pure or isolated.
        check(property::constant, &file_effects::contracts);
        check(property::noalloc, &file_effects::noalloc);
        check(property::isolated, &file_effects::isolated);
    }

    void check_purity(compilation_context& context, std::span<const file_effects> files, std::span<const symbol_id> flows, std::size_t worker_count) {
        analyze_effects(context, files, flows, worker_count, nullptr, {});
    }

    void check_purity(compilation_context& context, std::span<const file_effects> files, std::span<const symbol_id> flows, incremental_analysis& cache, std::optional<std::size_t> changed) {
        // Explicit contracts need the original first failing site and the
        // complete diagnostic path, including effects in dependency files.
        if (changed) {
            const auto& file = files[*changed];
            if (!file.contracts.empty() || !file.noalloc.empty() || !file.isolated.empty()) changed.reset();
        }
        cache.purity.update(context, changed, [&](auto local) { analyze_effects(context, files, flows, 0, &cache, local); });
    }
} // namespace mamba::detail
