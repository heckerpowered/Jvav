#include <code_analysis/binding/access.h>
#include <code_analysis/binding/construction.h>
#include <code_analysis/binding/value_sources.h>
#include <code_analysis/parser/syntax_children.h>
#include <messages.h>

#include "file_jobs.h"
#include "incremental_analysis.h"

#include <algorithm>
#include <deque>
#include <set>
#include <utility>

namespace mamba::detail {
    namespace {
        using indices = std::set<std::size_t>;

        // A reference is described at a function boundary by the subset
        // of arguments whose storage must survive the returned value.
        class reference_analysis {
            compilation_context& context;
            compilation_unit_result& file;
            const syntax_tree& tree;
            global_variables globals;
            indices reported;
            indices explicit_copies;

            // Only these signatures can participate in the fixed point.
            // Symbol storage is stable until this reference pass returns.
            struct result_source {
                function_symbol* function;
                bool bearing;
            };
            std::vector<result_source> results;

            using transfer = binding_diagnostic::transfer_error;

            void report(node_id node, message_id<0> message, std::optional<transfer::kind> reason = {}, type_symbol base = type_symbol::error) {
                if (!reported.insert(node.index).second) return;
                file.binding_diagnostics.push_back({ tree[node].span, file.syntax.language(message) });
                if (reason) file.binding_diagnostics.back().detail = transfer{*reason, node, base};
            }

            bool returns_borrow(const function_symbol& fn, const function_declaration& decl) const {
                return decl.result_reference != borrow_kind::none || context.declarations.contains_reference(fn.return_type);
            }

            static std::optional<bool> boolean(const compilation_unit_result& file, node_id node) {
                const auto* bound = file.expression_for(node);
                if (bound) if (const auto* value = std::get_if<bool>(&bound->constant)) return *value;
                return {};
            }

            // A reference to a local variable, a value containing references
            // and a copy of the handle in that variable have different origins.
            enum class source_kind { place, embedded, handle };
            template<typename Parameter, typename Projection>
            void trace(node_id root, source_kind kind, bool& local, Parameter parameter, Projection projection, const function_symbol* enclosing = nullptr) const {
                std::set<std::pair<std::size_t, bool>> seen;
                const bool handle = kind == source_kind::handle;
                std::vector<std::pair<node_id, bool>> work{ { root, kind == source_kind::place } };
                while (!work.empty()) {
                    const auto [node, slot] = work.back();
                    work.pop_back();
                    if (!seen.emplace(node.index, slot).second) continue;
                    const auto& syntax = tree[node].value;
                    const auto* bound = file.expression_for(node);
                    if (!bound || bound->type == type_symbol::error || bound->noreturn) continue;
                    // A wrapper passed by reference occupies a temporary in this frame,
                    // even if its payload originated in the caller's storage.
                    if (enclosing && slot && (bound->conversion == implicit_conversion::borrow_erased || bound->constructs_wrapper())) {
                        local = true;
                        continue;
                    }
                    // An empty optional carries no embedded reference.
                    if (!slot && std::holds_alternative<null_expression>(syntax)) continue;
                    if (projection(node, *bound)) continue;
                    const auto id = file.symbol_for(node);
                    if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                        work.emplace_back(group->expression, slot);
                    } else if (const auto* op = std::get_if<unary_expression>(&syntax)) {
                        const auto& field = bound->operation;
                        const bool indirect = field && field->operation == token_kind::dot && is_struct_type(field->operand_type) &&
                            context.declarations.native_definition(field->operand_type).reference(field->field_index);
                        work.emplace_back(op->operand, !indirect && slot);
                    } else if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                        // A temporary span refers to its source elements.
                        // The address of an element is not in the span descriptor.
                        const auto* base = file.expression_for(item->array);
                        const auto* span = std::get_if<call_expression>(&tree[item->array].value);
                        if (base && span && !file.symbol_for(item->array) &&
                            context.declarations.span_pointer(base->type) != type_symbol::error &&
                            !span->arguments.empty())
                            work.emplace_back(span->arguments.front(), !handle);
                        else work.emplace_back(item->array, !handle);
                    } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                        if (id && std::holds_alternative<function_symbol>(context[*id].value)) {
                            const auto& target = std::get<function_symbol>(context[*id].value);
                            const auto& decl = context.function_syntax(*id);
                            if (slot && decl.result_reference == borrow_kind::none) {
                                local = true;
                                continue;
                            }
                            if (slot && decl.external() && decl.contracts.result_sources.parameters.empty()) {
                                // unsafe permits the call. It cannot prove that a
                                // non-owning result outlives the current frame.
                                local = true;
                                continue;
                            }
                            const auto& sources = target.references;
                            std::optional<bool> guard;
                            if (sources.condition && *sources.condition < call->arguments.size()) guard = boolean(file, call->arguments[*sources.condition]);
                            for (std::size_t i = 0; i < sources.parameters.size(); ++i) {
                                if (guard && i != (*guard ? 0 : 1)) continue;
                                const auto source = sources.parameters[i];
                                if (source >= call->arguments.size() || source >= target.parameters.size()) continue;
                                const auto& param = std::get<parameter_symbol>(context[target.parameters[source]].value);
                                work.emplace_back(call->arguments[source], !handle && (param.by_address() || param.borrowed_handle()));
                            }
                        } else if (const auto it = file.indirect_calls.find(node.index); it != file.indirect_calls.end()) {
                            if (slot) local = true;
                            else visit_indirect_sources(context.declarations, it->second, *call, [&](node_id arg, type_symbol type) {
                                work.emplace_back(arg, !handle && is_class_type(type));
                            });
                        } else if (!slot && is_struct_type(bound->type)) {
                            const auto& record = context.declarations.native_definition(bound->type);
                            for (std::size_t i = 0; i < call->arguments.size() && i < record.fields.size(); ++i)
                                if (record.reference(i) || context.declarations.contains_reference(record.fields[i].second))
                                    work.emplace_back(call->arguments[i], !handle && record.reference(i));
                        } else local = true;
                    } else if (visit_alternatives(file, node, syntax, [&](node_id value) { work.emplace_back(value, slot); })) {
                        continue;
                    } else if (id && id->file_index == file.scope.file_index && !globals.contains(file, id->index)) {
                        const auto& source = context[*id].value;
                        const auto& field = bound->operation;
                        const bool member = field && field->operation == token_kind::dot;
                        const bool indirect = member && is_struct_type(field->operand_type) &&
                            context.declarations.native_definition(field->operand_type).reference(field->field_index);
                        if (const auto* param = std::get_if<parameter_symbol>(&source)) {
                            if (slot && !indirect && !param->by_address() && !(member && param->borrowed_handle())) local = true;
                            else parameter(*id);
                        } else if (const auto* var = std::get_if<variable_symbol>(&source)) {
                            const auto& decl = std::get<variable_declaration>(tree[var->declaration].value);
                            if (var->borrowed_field) work.emplace_back(*var->borrowed_field, !handle);
                            else if (slot && !indirect) local = true;
                            else if (decl.constructing) {
                                if (enclosing) for (auto input : enclosing->parameters) {
                                    const auto& param = std::get<parameter_symbol>(context[input].value);
                                    if (param.reference || context.declarations.contains_reference(param.type)) parameter(input);
                                }
                            } else work.emplace_back(decl.initializer, false);
                        }
                    } else if (!id) local = true;
                }
            }

            indices origins(const function_symbol& fn, node_id root, bool reference, bool& local) const {
                indices result;
                trace(root, reference ? source_kind::place : source_kind::embedded, local, [&](symbol_id input) {
                    const auto it = std::ranges::find(fn.parameters, input);
                    if (it == fn.parameters.end()) local = true;
                    else result.insert(it - fn.parameters.begin());
                }, [](node_id, const bound_expression&) { return false; }, &fn);
                return result;
            }

            // Each bit represents one value of the condition in a source
            // contract. A nested return removes only the paths that took it.
            struct return_paths {
                const compilation_unit_result& file;
                std::optional<symbol_id> condition;
                std::map<std::size_t, unsigned> results;
                const transfer_frame<unsigned>* frame = nullptr;

                unsigned branch(node_id test, unsigned mask, bool truth) const {
                    if (const auto known = boolean(file, test)) return *known == truth ? mask : 0;
                    while (true) {
                        const auto& syntax = file.syntax.tree[test].value;
                        if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) test = group->expression;
                        else if (const auto* op = std::get_if<unary_expression>(&syntax); op && op->operation == token_kind::bang) {
                            truth = !truth;
                            test = op->operand;
                        } else break;
                    }
                    if (!condition || file.symbol_for(test) != condition) return mask;
                    return mask & (truth ? 2u : 1u);
                }

                unsigned select(const match_statement& choice, unsigned mask) {
                    if (choice.subject) mask = visit(*choice.subject, mask);
                    unsigned exits = 0;
                    for (const auto& arm : choice.arms) {
                        unsigned hits = 0;
                        for (auto test : arm.tests) {
                            mask = visit(test, mask);
                            hits |= branch(test, mask, true);
                            mask = branch(test, mask, false);
                        }
                        if (arm.tests.empty()) hits = std::exchange(mask, 0);
                        for (auto binding : arm.bindings) hits = visit(binding, hits);
                        if (arm.guard) {
                            hits = visit(*arm.guard, hits);
                            mask |= branch(*arm.guard, hits, false);
                            hits = branch(*arm.guard, hits, true);
                        }
                        exits |= visit(arm.body, hits);
                    }
                    if (choice.fallback) exits |= visit(*choice.fallback, mask);
                    return exits;
                }

                unsigned visit(node_id root, unsigned mask) {
                    std::vector<node_id> pending{ root };
                    while (mask && !pending.empty()) {
                        const auto node = pending.back();
                        pending.pop_back();
                        const auto& syntax = file.syntax.tree[node].value;
                        if (std::holds_alternative<lambda_expression>(syntax) || std::holds_alternative<function_declaration>(syntax) ||
                            std::holds_alternative<layout_expression>(syntax) || std::holds_alternative<unevaluated_expression>(syntax)) continue;
                        if (std::holds_alternative<break_statement>(syntax) || std::holds_alternative<continue_statement>(syntax)) {
                            if (const auto* exit = std::get_if<break_statement>(&syntax); exit && exit->expression)
                                mask = visit(*exit->expression, mask);
                            if (frame) frame->send(node, mask);
                            return 0;
                        }
                        if (const auto* exit = std::get_if<return_statement>(&syntax)) {
                            if (exit->expression) {
                                const auto paths = visit(*exit->expression, mask);
                                if (paths) results[exit->expression->index] |= paths;
                            }
                            return 0;
                        }
                        if (const auto* control = std::get_if<control_expression>(&syntax)) {
                            if (const auto* inner = file.flow_for(node)) mask = analyze(*inner, mask);
                            else mask = visit(control->statement, mask);
                        } else if (const auto* choice = std::get_if<match_statement>(&syntax)) {
                            mask = select(*choice, mask);
                        } else if (const auto* attempt = std::get_if<try_expression>(&syntax)) {
                            auto exits = visit(attempt->body, mask);
                            for (const auto& handler : attempt->handlers) {
                                auto branch_mask = mask;
                                if (handler.guard) {
                                    branch_mask = visit(*handler.guard, mask);
                                    mask |= branch_mask;
                                }
                                exits |= visit(handler.body, branch_mask);
                            }
                            mask = attempt->kind == try_kind::optional ? mask : exits;
                        } else if (const auto* op = std::get_if<binary_expression>(&syntax); op &&
                            (op->operation == token_kind::coalesce || op->operation == token_kind::double_ampersand || op->operation == token_kind::double_pipe)) {
                            mask = visit(op->left, mask);
                            if (op->operation == token_kind::coalesce) visit(op->right, mask);
                            else {
                                const bool truth = op->operation == token_kind::double_ampersand;
                                mask = branch(op->left, mask, !truth) | visit(op->right, branch(op->left, mask, truth));
                            }
                        } else {
                            const auto previous = pending.size();
                            visit_children(syntax, [&](node_id child) { pending.push_back(child); });
                            std::reverse(pending.begin() + previous, pending.end());
                        }
                    }
                    return mask;
                }

                unsigned analyze(const control_flow_graph& graph, unsigned initial = 3) {
                    std::vector<unsigned> masks(graph.blocks.size());
                    std::deque<block_id> pending{ graph.entry };
                    masks[graph.entry.index] = initial;
                    auto merge = [&](block_id id, unsigned mask) {
                        if (!(mask & ~masks[id.index])) return;
                        masks[id.index] |= mask;
                        pending.push_back(id);
                    };
                    transfer_frame<unsigned> current{graph, frame, merge};
                    frame = &current;
                    while (!pending.empty()) {
                        const auto id = pending.front();
                        pending.pop_front();
                        auto mask = masks[id.index];
                        const auto& block = graph.blocks[id.index];
                        for (auto handler : block.handlers) merge(handler.target, mask);
                        for (auto operation : block.operations) mask = visit(operation, mask);
                        if (block.yielded) mask = visit(*block.yielded, mask);
                        if (block.loop_exit && std::holds_alternative<unreachable_terminator>(block.terminator))
                            visit(*block.loop_exit, mask);
                        if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) visit(exit->statement, mask);
                        if (const auto* raised = std::get_if<throw_terminator>(&block.terminator)) visit(raised->expression, mask);
                        if (const auto* edge = std::get_if<jump>(&block.terminator)) merge(edge->target, mask);
                        if (const auto* test = std::get_if<conditional_jump>(&block.terminator)) {
                            mask = visit(test->condition, mask);
                            merge(test->if_true, branch(test->condition, mask, true));
                            merge(test->if_false, branch(test->condition, mask, false));
                        }
                    }
                    frame = current.outer;
                    return masks[graph.fallthrough.index];
                }
            };

            bool carries_handle(type_symbol type) const {
                type = optional_base(type);
                return is_class_type(type) || is_array_type(type) || context.declarations.erased(type);
            }

            template<typename Escape>
            void collect_escapes(node_id root, Escape escape) {
                std::vector<node_id> pending{ root };
                while (!pending.empty()) {
                    const auto node = pending.back();
                    pending.pop_back();
                    const auto& syntax = tree[node].value;
                    if (std::holds_alternative<lambda_expression>(syntax) || std::holds_alternative<function_declaration>(syntax)) continue;
                    auto escaping = [&](node_id value) {
                        const auto* input = file.expression_for(value);
                        if (input && carries_handle(input->type)) escape(value);
                    };
                    // Array spans refer to element storage. No array handle is
                    // passed by value, and the memory checker tracks the span.
                    if (const auto* call = std::get_if<call_expression>(&syntax); call && call->instruction != instruction_kind::span_array) {
                        const auto id = file.symbol_for(node);
                        const auto* target = id ? std::get_if<function_symbol>(&context[*id].value) : nullptr;
                        const auto* result = file.expression_for(node);
                        const auto* record = !target && !file.indirect_calls.contains(node.index) && result && is_struct_type(result->type)
                            ? &context.declarations.native_definition(result->type) : nullptr;
                        for (std::size_t i = 0; i < call->arguments.size(); ++i) {
                            if (record && record->reference(i) && tree[call->arguments[i]].ref_prefix) continue;
                            if (target && i < target->parameters.size()) {
                                const auto& param = std::get<parameter_symbol>(context[target->parameters[i]].value);
                                if (param.borrow != borrow_kind::none || (i == 0 && call->method)) continue;
                            }
                            escaping(call->arguments[i]);
                        }
                    } else if (const auto* array = std::get_if<array_expression>(&syntax)) {
                        for (auto item : array->elements) escaping(item);
                    } else if (const auto* write = std::get_if<assignment_expression>(&syntax)) {
                        // Binding a ref field stores an alias. Its lifetime follows
                        // the enclosing struct, and a later handle copy is checked at use.
                        if (!initializes_reference_field(context, file.expression_for(write->target))) escaping(write->value);
                    } else if (const auto* end = std::get_if<return_statement>(&syntax); end && end->expression && !tree[*end->expression].ref_prefix)
                        escaping(*end->expression);
                    else if (const auto* thrown = std::get_if<throw_statement>(&syntax)) escaping(thrown->expression);
                    visit_children(syntax, [&](node_id child) { pending.push_back(child); });
                }
            }

        public:
            reference_analysis(compilation_context& context, compilation_unit_result& file) : context(context), file(file), tree(file.syntax.tree) {}

            // A non-owning `object` can designate an uncopyable value. An
            // operation on it imposes a requirement on the actual argument,
            // including through aliases, returned references and overrides.
            using requirement = borrow_requirement;
            struct use {
                reference_analysis* owner;
                node_id node;
            };
            struct requirements {
                const restricted_copies& restrictions;
                std::map<const parameter_symbol*, std::vector<use>> inputs;
                std::set<std::pair<const parameter_symbol*, requirement>> seen;
                std::vector<std::pair<use, requirement>> pending;
            };

            void collect_requirements(borrow_sites& work) {
                if (file.syntax.has_errors() || tree.nodes.empty()) return;
                const auto& types = context.declarations;
                for (const auto& symbol : file.symbols) {
                    const auto* fn = std::get_if<function_symbol>(&symbol.value);
                    if (!fn || !file.flow_for(fn->declaration)) continue;
                    const auto& decl = std::get<function_declaration>(tree[fn->declaration].value);
                    if (decl.external() || !decl.patterns.empty() || !decl.body()) continue;
                    collect_escapes(*decl.body(), [&](node_id node) {
                        work.pending.push_back({ node, requirement::escape });
                    });
                }
                for (std::size_t i = 0; i < file.expressions.size(); ++i) {
                    if (!file.expressions[i]) continue;
                    const node_id node{ i };
                    const auto& value = *file.expressions[i];
                    const auto& syntax = tree[node].value;
                    auto require = [&](node_id argument, requirement::action mode, bool erasing = false) {
                        const auto* input = file.expression_for(argument);
                        if (!input) return;
                        if (types.erased(input->type)) work.pending.push_back({ argument, mode });
                        else if (is_struct_type(input->type) && types.native_definition(input->type).has_derived) {
                            if (!erasing && mode == requirement::copy) mode = requirement::whole_value;
                            work.pending.push_back({ argument, { mode, input->type } });
                        }
                    };
                    if (value.transfer == value_transfer::copy) require(node, requirement::copy, value.conversion == implicit_conversion::interface_wrap);
                    if (const auto* write = std::get_if<assignment_expression>(&syntax)) {
                        if (const auto* target = file.expression_for(write->target); target && !target->initializes_field())
                            require(write->target, requirement::replace);
                    } else if (const auto* cast = std::get_if<unary_expression>(&syntax); cast && value.operation &&
                        types.erased(value.operation->dynamic_target) && (cast->cast == cast_kind::convert || cast->cast == cast_kind::checked)) {
                        require(cast->operand, requirement::copy, true);
                    } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                        if (call->copy_construction && !call->arguments.empty()) {
                            auto source = call->arguments.front();
                            while (const auto* group = std::get_if<parenthesized_expression>(&tree[source].value)) source = group->expression;
                            work.explicit_copies.insert(source.index);
                        }
                        const auto id = file.symbol_for(node);
                        const auto* fn = id ? std::get_if<function_symbol>(&context[*id].value) : nullptr;
                        if (!fn) continue;
                        auto connect = [&](const function_symbol& callee) {
                            for (std::size_t j = 0; j < std::min(call->arguments.size(), callee.parameters.size()); ++j) {
                                const auto& parameter = std::get<parameter_symbol>(context[callee.parameters[j]].value);
                                if (parameter.reference || (parameter.origin != argument_origin::ordinary && carries_handle(parameter.type)) ||
                                    (j == 0 && call->method) || types.erased(parameter.type) ||
                                    types.contains_reference(parameter.type) ||
                                    (parameter.by_address() && is_struct_type(parameter.type) && types.native_definition(parameter.type).has_derived))
                                    work.inputs.emplace_back(callee.parameters[j], call->arguments[j]);
                            }
                        };
                        connect(*fn);
                        for (const auto& [type, target] : fn->dispatch_targets)
                            connect(std::get<function_symbol>(context[target].value));
                    }
                }
            }

            void connect_requirements(requirements& work, const borrow_sites& uses) {
                explicit_copies = uses.explicit_copies;
                for (const auto& [node, mode] : uses.pending) work.pending.push_back({ { this, node }, mode });
                for (const auto& [id, node] : uses.inputs) {
                    const auto& parameter = std::get<parameter_symbol>(context[id].value);
                    work.inputs[&parameter].push_back({ this, node });
                }
            }

            void require_copy(const requirements& work, node_id node, const bound_expression& value) {
                const auto& types = context.declarations;
                if (!types.can_copy(value.type) || types.contains_reference(value.type)) report(node, msg::object_copy);
                else if (const auto it = work.restrictions.find(&value); it != work.restrictions.end()) {
                    if (reported.insert(node.index).second)
                        file.binding_diagnostics.push_back({ tree[node].span, file.syntax.language(msg::member_inaccessible,
                            types.spelling(it->second.owner), visibility_spelling(it->second.visibility)) });
                } else context.erased_types.insert(value.type);
            }

            void check_requirement(requirements& work, node_id root, requirement mode) {
                if (mode.operation == requirement::whole_value && explicit_copies.contains(root.index)) return;
                bool local = false;
                const auto& types = context.declarations;
                const bool escape = mode.operation == requirement::escape;
                trace(root, escape ? source_kind::handle : source_kind::place, local, [&](symbol_id input) {
                    const auto* param = &std::get<parameter_symbol>(context[input].value);
                    if (escape) {
                        const auto& decl = context.function_syntax(param->function);
                        const bool receiver = decl.has_receiver() && context[input].name == "this";
                        // Inferred read access describes the operations in this body.
                        // Follow a forwarded handle back to its caller to enforce any
                        // explicit view restriction at the actual source.
                        const bool forwarded = param->origin != argument_origin::ordinary && !param->view_type;
                        if (receiver ? decl.receiver_access == borrow_kind::view : !forwarded && !param->reference && param->borrow == borrow_kind::view) {
                            report(root, msg::borrow_escape);
                            return;
                        }
                        if (!receiver && !param->reference && !forwarded) return;
                    }
                    if (!work.seen.emplace(param, mode).second) return;
                    const auto sites = work.inputs.find(param);
                    if (sites == work.inputs.end()) return;
                    for (auto arg : sites->second) work.pending.emplace_back(arg, mode);
                }, [&](node_id node, const bound_expression& value) {
                    if (escape) {
                        // Owning erasure copies a struct into separate storage.
                        // Copying a class handle still designates the same object.
                        if (value.conversion == implicit_conversion::borrow_erased || value.conversion == implicit_conversion::interface_wrap)
                            return !carries_handle(value.type);
                        const auto& op = value.operation;
                        return op && types.erased(op->dynamic_target) && !carries_handle(op->operand_type);
                    }
                    if (mode.base != type_symbol::error) {
                        if (!types.derives(value.type, mode.base)) return false;
                        if (value.type != mode.base) {
                            if (mode.operation == requirement::replace) report(node, msg::invalid_borrow);
                            else if (mode.operation == requirement::whole_value || !types.polymorphic_base(mode.base))
                                report(node, msg::implicit_slice, transfer::slice, mode.base);
                        }
                        if (mode.operation == requirement::copy) require_copy(work, node, value);
                        // An inline member is its own complete value. Only
                        // a reference field can lead back to a base subobject.
                        const auto& op = value.operation;
                        if (op && op->operation == token_kind::dot && is_native_type(op->operand_type) &&
                            !types.native_definition(op->operand_type).reference(op->field_index)) return true;
                        // Defaulted equality explicitly selects the base part.
                        if (mode.operation == requirement::whole_value && op && op->operation == token_kind::plus &&
                            op->operand_type != value.type && types.derives(op->operand_type, value.type)) return true;
                        return !types.native_definition(value.type).has_derived;
                    }
                    if (mode.operation == requirement::replace && value.conversion == implicit_conversion::upcast && types.erased(value.type)) {
                        report(node, msg::invalid_borrow);
                        return true;
                    }
                    if (value.conversion != implicit_conversion::borrow_erased) return false;
                    if (mode.operation == requirement::replace) report(node, msg::invalid_borrow);
                    else if (is_struct_type(value.type) && types.native_definition(value.type).has_derived)
                        work.pending.push_back({ { this, node }, { requirement::copy, value.type } });
                    else require_copy(work, node, value);
                    return true;
                });
            }

            bool valid_source(const function_symbol& fn, const function_declaration& decl, std::size_t index) const {
                if (index >= fn.parameters.size()) return false;
                if (!decl.external()) return true;
                // An external function cannot return an address into a copy
                // passed in registers or stored in the callee's stack frame.
                const auto& param = std::get<parameter_symbol>(context[fn.parameters[index]].value);
                if (!param.reference) return is_pointer(param.type) && (decl.result_reference != borrow_kind::mut || !param.view_type);
                return decl.result_reference != borrow_kind::mut || param.borrow == borrow_kind::mut ||
                    context.declarations.has_mutable_fields(param.type);
            }

            void collect_results() {
                if (file.syntax.has_errors() || tree.nodes.empty()) return;
                for (auto& symbol : file.symbols) {
                    auto* fn = std::get_if<function_symbol>(&symbol.value);
                    if (!fn) continue;
                    const auto& decl = std::get<function_declaration>(tree[fn->declaration].value);
                    if (!decl.patterns.empty()) continue;
                    const bool bearing = returns_borrow(*fn, decl);
                    if (bearing || !decl.contracts.result_sources.parameters.empty() || !fn->overrides.empty())
                        results.push_back({ fn, bearing });
                }
            }

            bool run(bool diagnose) {
                bool changed = false;
                for (const auto [fn, bearing] : results) {
                    const auto& decl = std::get<function_declaration>(tree[fn->declaration].value);
                    auto contract = decl.contracts.result_sources;
                    for (auto inherited : fn->overrides) {
                        const auto& requirement = context.function_syntax(inherited).contracts.result_sources;
                        if (requirement.parameters.empty()) continue;
                        if (contract.parameters.empty()) contract = requirement;
                        else if (diagnose && (requirement.condition ? contract != requirement :
                            !std::ranges::all_of(contract.parameters, [&](auto i) { return std::ranges::contains(requirement.parameters, i); })))
                            report(fn->declaration, msg::ref_source_mismatch);
                    }
                    if (!contract.parameters.empty()) {
                        if (diagnose && (!bearing || std::ranges::any_of(contract.parameters, [&](auto i) { return !valid_source(*fn, decl, i); }) ||
                            (contract.condition && (*contract.condition >= fn->parameters.size() ||
                            std::get<parameter_symbol>(context[fn->parameters[*contract.condition]].value).type != type_symbol::boolean))))
                            report(fn->declaration, msg::invalid_source_contract);
                    } else if (decl.external() && bearing) {
                        // No proof is available for an unsafe foreign result.
                        // Keep all possible input sources alive while it is used.
                        for (std::size_t i = 0; i < fn->parameters.size(); ++i)
                            if (std::get<parameter_symbol>(context[fn->parameters[i]].value).reference)
                                contract.parameters.push_back(i);
                    }
                    if (!contract.parameters.empty() && fn->references != contract) {
                        fn->references = contract;
                        changed = true;
                    }
                    const auto* graph = file.flow_for(fn->declaration);
                    if (!graph) continue;
                    if (!bearing) continue;
                    return_paths paths{ file, {}, {} };
                    if (contract.condition && *contract.condition < fn->parameters.size()) paths.condition = fn->parameters[*contract.condition];
                    paths.analyze(*graph);
                    indices possible;
                    for (const auto& [expression, mask] : paths.results) {
                        bool local = false;
                        const auto sources = origins(*fn, node_id{ expression }, decl.result_reference != borrow_kind::none, local);
                        if (local && diagnose) report({ expression }, msg::invalid_ref_return, transfer::local_return);
                        for (auto index : sources) {
                            if (diagnose && !contract.parameters.empty()) {
                                const bool allowed = contract.condition && contract.parameters.size() == 2
                                    ? (!(mask & 1) || contract.parameters[1] == index) && (!(mask & 2) || contract.parameters[0] == index)
                                    : std::ranges::contains(contract.parameters, index);
                                if (!allowed) report({ expression }, msg::ref_source_mismatch, transfer::wrong_source);
                            }
                            possible.insert(index);
                        }
                    }
                    if (contract.parameters.empty()) {
                        for (const auto& [type, target] : fn->dispatch_targets) {
                            const auto& related = std::get<function_symbol>(context[target].value).references.parameters;
                            possible.insert(related.begin(), related.end());
                        }
                        std::vector<std::size_t> inferred(possible.begin(), possible.end());
                        if (fn->references.parameters != inferred) {
                            fn->references.parameters = std::move(inferred);
                            changed = true;
                        }
                    }
                }
                return changed;
            }
        };
    }

    void check_borrow_requirements(compilation_context& context, const restricted_copies& restrictions, std::size_t worker_count) {
        std::vector<borrow_sites> sites;
        check_borrow_requirements(context, restrictions, sites, {}, worker_count);
    }

    void check_borrow_requirements(compilation_context& context, const restricted_copies& restrictions, std::vector<borrow_sites>& sites, lifetime_scope scope, std::size_t worker_count) {
        std::vector<reference_analysis> analyses;
        analyses.reserve(context.files.size());
        sites.resize(context.files.size());
        for (auto& file : context.files) analyses.emplace_back(context, file);

        // Collection only reads settled transfers and signatures. Connect
        // the resulting edges in file order before propagating requirements.
        auto collect = [&](std::size_t i) {
            sites[i] = {};
            analyses[i].collect_requirements(sites[i]);
        };
        if (scope.consumer) {
            for (std::size_t i = 0; i < analyses.size(); ++i)
                if (scope.includes(i)) collect(i);
        } else for_each_file(context, worker_count, collect);
        reference_analysis::requirements work{ restrictions, {}, {}, {} };
        for (std::size_t i = 0; i < analyses.size(); ++i)
            analyses[i].connect_requirements(work, sites[i]);
        while (!work.pending.empty()) {
            const auto [use, mode] = work.pending.back();
            work.pending.pop_back();
            use.owner->check_requirement(work, use.node, mode);
        }
    }

    void check_references(compilation_context& context) {
        check_references(context, {});
    }

    void check_references(compilation_context& context, lifetime_scope scope) {
        // A struct nested in a heap object must not extend a reference beyond its scope.
        // Check after specialization, when inferred field types are available.
        for (const auto& record : context.declarations.native_types) {
            if (!scope.includes(record.file_index)) continue;
            if (record.fields.empty() || record.closure_environment || record.file_index >= context.files.size()) continue;
            auto& file = context.files[record.file_index];
            const auto& tree = file.syntax.tree;
            if (record.node_index >= tree.nodes.size()) continue;
            const auto* decl = std::get_if<native_type_declaration>(&tree.nodes[record.node_index].value);
            if (!decl || !decl->is_class || !decl->fields) continue;
            for (std::size_t i = 0; i < std::min(decl->fields->size(), record.fields.size()); ++i)
                if (context.declarations.contains_reference(record.fields[i].second))
                    file.binding_diagnostics.push_back({ (*decl->fields)[i].name, file.syntax.language(msg::class_borrowed_field) });
        }

        std::vector<reference_analysis> analyses;
        for (std::size_t i = 0; i < context.files.size(); ++i)
            if (scope.includes(i)) analyses.emplace_back(context, context.files[i]).collect_results();
        bool changed;
        do {
            changed = false;
            for (auto& analysis : analyses) changed |= analysis.run(false);
        } while (changed);
        for (auto& analysis : analyses) analysis.run(true);
    }
} // namespace mamba::detail
