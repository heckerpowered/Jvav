#include <code_analysis/binding/access.h>
#include <code_analysis/binding/construction.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/match.h>
#include <code_analysis/binding/value_sources.h>
#include <code_analysis/parser/syntax_children.h>
#include <messages.h>

#include "file_jobs.h"
#include "incremental_analysis.h"

#include <algorithm>
#include <deque>
#include <set>

namespace mamba::detail {
    namespace {
        using dependents = std::set<std::size_t>;
        enum class loss { moved, replaced };
        struct lifetime_state {
            std::map<std::size_t, loss> lost;
            // Class aliases can designate the same backing allocation. A join
            // retains every possible owner, including the unassigned path.
            std::map<std::size_t, dependents> aliases;
            dependents origins(std::size_t id) const {
                const auto at = aliases.find(id);
                return at == aliases.end() ? dependents{ id } : at->second;
            }
            bool reachable = true;

            static lifetime_state unreachable() { return { .reachable = false }; }

            bool merge(const lifetime_state& incoming) {
                if (!incoming.reachable) return false;
                if (!reachable) {
                    *this = incoming;
                    return true;
                }
                const auto size = lost.size();
                lost.insert(incoming.lost.begin(), incoming.lost.end());
                bool changed = size != lost.size();
                for (auto& [id, owners] : aliases)
                    if (!incoming.aliases.contains(id)) changed |= owners.insert(id).second;
                for (const auto& [id, owners] : incoming.aliases) {
                    auto [it, added] = aliases.try_emplace(id, dependents{ id });
                    const auto before = it->second.size();
                    it->second.insert(owners.begin(), owners.end());
                    changed |= added || it->second.size() != before;
                }
                return changed;
            }
        };

        // Evaluate an expression in its consumer's context. Projections and
        // arguments passed by reference read the original location. A value destination
        // takes ownership and may need a user-defined constructor.
        enum class use { read, value, demand, explicit_copy, result, initialize, reference, replace, begin_binding, bind_handle, invalidate, bind_argument, check_argument, finish, branch, merge, loop_exit };
        using handler = std::function<void(exception_domain, const lifetime_state&)>;

        class lifetime_analysis {
            compilation_context& context;
            compilation_unit_result& file;
            const syntax_tree& tree;
            member_access_scope access;
            restricted_copies* restrictions = nullptr;
            const function_declaration* function = nullptr;
            std::set<type_symbol>* copies = nullptr;
            std::set<std::size_t> reported;
            global_variables globals;
            std::map<std::size_t, dependents> borrows;
            std::map<std::size_t, dependents> indirect_loans;
            bool checking = false;

            bool owns_indirect_storage(type_symbol type) const {
                if (!is_class_type(type)) return false;
                const auto& record = context.declarations.native_definition(type);
                return std::ranges::any_of(record.fields, [&](const auto& field) {
                    return context.declarations.contains_pointer(field.second);
                });
            }

            std::optional<std::size_t> handle(node_id node) const {
                while (const auto* group = std::get_if<parenthesized_expression>(&tree[node].value)) node = group->expression;
                const auto id = file.symbol_for(node);
                if (!id || id->file_index != file.scope.file_index || std::holds_alternative<function_symbol>(context[*id].value)) return {};
                return id->index;
            }

            void bind_handle(node_id node, lifetime_state& state) const {
                const auto* decl = std::get_if<variable_declaration>(&tree[node].value);
                const auto* write = std::get_if<assignment_expression>(&tree[node].value);
                const auto id = handle(decl ? node : write->target);
                if (!id) return;
                const auto source = decl ? decl->initializer : write->value;
                const auto* value = file.expression_for(source);
                if (!value || !owns_indirect_storage(value->type)) return;
                if (write) {
                    if (const auto it = indirect_loans.find(*id); it != indirect_loans.end())
                        for (auto dependent : it->second) state.lost.try_emplace(dependent, loss::replaced);
                }
                const auto input = handle(source);
                state.aliases[*id] = input ? state.origins(*input) : dependents{ file.symbols.size() + source.index };
            }

            void invalidate_indirect(node_id node, lifetime_state& state) const {
                const auto owner = handle(node);
                if (!owner) return;
                const auto changed = state.origins(*owner);
                for (const auto& [other, loans] : indirect_loans) {
                    const auto sources = state.origins(other);
                    if (std::ranges::any_of(sources, [&](auto source) { return changed.contains(source); }))
                        for (auto dependent : loans) state.lost.try_emplace(dependent, loss::replaced);
                }
            }

            // Transfer selection precedes exception inference. Only the final
            // walk follows the inferred edges to handlers and checks liveness.
            bool checking_paths() const { return checking; }
            std::set<std::size_t> argument_loans;
            const transfer_frame<lifetime_state>* frame = nullptr;

            // A reference to a slot survives assignment to that slot. A
            // projection into an active payload or through a class handle
            // depends on the owner still designating the same storage.
            struct location {
                symbol_id root;
                std::vector<std::size_t> fields;
            };
            std::vector<std::pair<location, std::size_t>> projections;

            std::optional<location> storage(node_id node, bool parent = false) const {
                std::vector<std::size_t> fields;
                while (true) {
                    const auto& syntax = tree[node].value;
                    const auto* value = file.expression_for(node);
                    if (!value) return {};
                    if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                        node = group->expression;
                        continue;
                    }
                    if (!parent && value->operation && value->operation->operation == token_kind::dot) {
                        // Match the root-to-leaf location of the explicit path.
                        // Subscripts, including mapped ones, share the array lifetime.
                        if (const auto& path = value->operation->storage_path) {
                            for (auto it = path->rbegin(); it != path->rend(); ++it)
                                if (!is_fixed_array(it->owner)) fields.push_back(it->index);
                        }
                        fields.push_back(value->operation->field_index);
                    }
                    parent = false;
                    if (const auto* op = std::get_if<unary_expression>(&syntax)) {
                        node = op->operand;
                        continue;
                    }
                    if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                        node = item->array;
                        continue;
                    }
                    const auto id = file.symbol_for(node);
                    if (!id || std::holds_alternative<function_symbol>(context[*id].value)) return {};
                    if (const auto* var = std::get_if<variable_symbol>(&context[*id].value);
                        var && id->file_index == file.scope.file_index && var->borrowed_field) {
                        node = *var->borrowed_field;
                        continue;
                    }
                    std::ranges::reverse(fields);
                    return location{ *id, std::move(fields) };
                }
            }

            void track_projection(node_id node, const bound_expression& value, std::size_t dependent) {
                const auto& op = value.operation;
                const bool through_owner = op && op->operation == token_kind::dot &&
                    (is_class_type(op->operand_type) || context.declarations.is_data_enum(op->operand_type));
                if (!through_owner && value.narrowed_from == type_symbol::error &&
                    (!op || op->operation != token_kind::unwrap)) return;
                if (auto owner = storage(node, true)) projections.emplace_back(std::move(*owner), dependent);
            }

            void replace_storage(node_id target, lifetime_state& state) const {
                if (projections.empty()) return;
                const auto changed = storage(target);
                if (!changed) return;
                for (const auto& [owner, dependent] : projections) {
                    if (owner.root == changed->root && changed->fields.size() <= owner.fields.size() &&
                        std::equal(changed->fields.begin(), changed->fields.end(), owner.fields.begin()))
                        state.lost.try_emplace(dependent, loss::replaced);
                }
            }

            // Resolve the actual sources of a returned reference or view at this call.
            // A statically known selector can eliminate one lifetime.
            void record_loan(std::size_t dependent, node_id root, bool slot) {
                std::set<std::pair<std::size_t, bool>> seen;
                std::vector<std::pair<node_id, bool>> pending{ { root, slot } };
                while (!pending.empty()) {
                    const auto [node, storage] = pending.back();
                    pending.pop_back();
                    if (!seen.emplace(node.index, storage).second) continue;
                    const auto& syntax = tree[node].value;
                    const auto* value = file.expression_for(node);
                    if (!value || value->type == type_symbol::error) continue;
                    if (storage) track_projection(node, *value, dependent);
                    const auto id = file.symbol_for(node);
                    if (const auto* call = std::get_if<call_expression>(&syntax)) {
                        if (id && std::holds_alternative<function_symbol>(context[*id].value)) {
                            const auto& fn = std::get<function_symbol>(context[*id].value);
                            const auto& result = fn.references;
                            std::optional<bool> guard;
                            if (result.condition && *result.condition < call->arguments.size()) {
                                if (const auto* condition = file.expression_for(call->arguments[*result.condition]))
                                    if (const auto* known = std::get_if<bool>(&condition->constant)) guard = *known;
                            }
                            for (std::size_t i = 0; i < result.parameters.size(); ++i) {
                                const auto origin = result.parameters[i];
                                if (origin >= call->arguments.size() || origin >= fn.parameters.size() || (guard && i != (*guard ? 0 : 1))) continue;
                                const auto& param = std::get<parameter_symbol>(context[fn.parameters[origin]].value);
                                const auto arg = call->arguments[origin];
                                pending.emplace_back(arg, param.by_address() || param.borrowed_handle());
                                if (owns_indirect_storage(param.type))
                                    if (auto owner = handle(arg)) indirect_loans[*owner].insert(dependent);
                            }
                        } else if (const auto it = file.indirect_calls.find(node.index); it != file.indirect_calls.end()) {
                            visit_indirect_sources(context.declarations, it->second, *call, [&](node_id arg, type_symbol type) {
                                pending.emplace_back(arg, is_class_type(type));
                                if (owns_indirect_storage(type))
                                    if (auto owner = handle(arg)) indirect_loans[*owner].insert(dependent);
                            });
                        } else if (is_struct_type(value->type)) {
                            const auto& record = context.declarations.native_definition(value->type);
                            for (std::size_t i = 0; i < call->arguments.size(); ++i) {
                                if (record.reference(i)) pending.emplace_back(call->arguments[i], true);
                                else if (i < record.fields.size() && context.declarations.contains_reference(record.fields[i].second))
                                    pending.emplace_back(call->arguments[i], false);
                            }
                        }
                    } else if (const auto* op = std::get_if<unary_expression>(&syntax)) pending.emplace_back(op->operand, true);
                    else if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) pending.emplace_back(group->expression, storage);
                    else if (const auto* subscript = std::get_if<subscript_expression>(&syntax)) {
                        pending.emplace_back(subscript->array, true);
                    } else if (id && id->file_index == file.scope.file_index) {
                        if (storage) borrows[id->index].insert(dependent);
                        if (const auto* var = std::get_if<variable_symbol>(&context[*id].value)) {
                            if (var->borrowed_field) pending.emplace_back(*var->borrowed_field, true);
                            else if (!storage) pending.emplace_back(std::get<variable_declaration>(tree[var->declaration].value).initializer, false);
                        }
                    }
                }
            }

            using transfer = binding_diagnostic::transfer_error;

            void report(node_id node, std::string message, std::optional<transfer::kind> reason = {}, bool movable = false) {
                if (copies || !reported.insert(node.index).second) return;
                file.binding_diagnostics.push_back({ tree[node].span, std::move(message) });
                if (reason) file.binding_diagnostics.back().detail = transfer{*reason, node, type_symbol::error, movable};
            }

            bool owner(symbol_id id) const {
                if (id.file_index != file.scope.file_index || globals.contains(file, id.index)) return false;
                const auto& binding = context[id].value;
                if (const auto* var = std::get_if<variable_symbol>(&binding)) return !var->alias();
                if (const auto* param = std::get_if<parameter_symbol>(&binding))
                    return !param->by_address() && context[id].name != "this";
                return false;
            }

            std::optional<symbol_id> returned_owner(node_id input, type_symbol result) const {
                for (;;) {
                    const auto& syntax = tree[input];
                    const auto* value = file.expression_for(input);
                    if (!value || value->type != result || value->conversion != implicit_conversion::identity ||
                        value->operation || value->narrowed_from != type_symbol::error || syntax.move_prefix) return {};
                    if (const auto* group = std::get_if<parenthesized_expression>(&syntax.value)) {
                        input = group->expression;
                        continue;
                    }
                    if (!std::holds_alternative<name_expression>(syntax.value)) return {};
                    const auto id = file.binding_for(input);
                    if (!id || !owner(*id)) return {};
                    const auto* var = std::get_if<variable_symbol>(&context[*id].value);
                    return var && var->type == result ? id : std::nullopt;
                }
            }

            // Every normal return must designate the same local. Different
            // expressions could overwrite it while it is still observable,
            // e.g. while unwinding a failed return into a local catch.
            void select_return_slot(node_id declaration, const control_flow_graph& graph) {
                if (!function->body() || function->result_reference != borrow_kind::none || function->constructor != constructor_kind::none) return;
                const auto symbol = file.symbol_for(declaration);
                if (!symbol) return;
                const auto declared = std::get<function_symbol>(context[*symbol].value).return_type;
                const auto result = function->resumable() ? context.declarations.body_result(declared) : declared;
                if (!is_struct_type(result) || !context.declarations.indirect_result(result)) return;
                std::optional<symbol_id> selected;
                for (const auto& block : graph.blocks) {
                    if (!block.reachable) continue;
                    const auto* exit = std::get_if<return_terminator>(&block.terminator);
                    if (!exit) continue;
                    const auto input = std::get<return_statement>(tree[exit->statement].value).expression;
                    if (!input) return;
                    const auto id = returned_owner(*input, result);
                    if (!id || (selected && selected != id)) return;
                    selected = id;
                }
                if (!selected) return;
                auto& variable = std::get<variable_symbol>(file.symbols[selected->index].value);
                // Nested expression blocks have their own CFG and may return
                // from the enclosing function.
                for (auto i = variable.declaration.index; i < declaration.index; ++i) {
                    if (const auto* jump = std::get_if<return_statement>(&tree[node_id{ i }].value);
                        jump && (!jump->expression || returned_owner(*jump->expression, result) != selected)) return;
                }
                variable.return_slot = true;
            }

            void check_access(node_id node, type_symbol type, lifetime_operation action) {
                if (const auto denied = access.denied(type, action)) {
                    const auto name = context.declarations.spelling(denied->owner);
                    report(node, file.syntax.language(msg::member_inaccessible, action == lifetime_operation::destroy ? "~" + name : name, visibility_spelling(denied->visibility)));
                }
            }

            void check_lifetime_access(node_id node, const bound_expression& value, const syntax_value& syntax) {
                const auto* call = std::get_if<call_expression>(&syntax);
                const bool base_copy = call && call->base_copy;
                const bool erase = value.conversion == implicit_conversion::interface_wrap;
                const auto* op = std::get_if<unary_expression>(&syntax);
                const bool awaited = op && op->operation == token_kind::await_expression && is_struct_type(value.type);
                frame_contract frame;
                if (call && is_struct_type(value.type)) {
                    if (const auto id = file.symbol_for(node))
                        if (const auto* fn = std::get_if<function_symbol>(&context[*id].value)) frame = fn->frame;
                }
                const bool copy = base_copy || value.transfer == value_transfer::copy || awaited || frame.copies_value();
                const bool move = value.transfer == value_transfer::move || frame.moves_value();
                if (value.transfer == value_transfer::copy_payload) check_access(node, element_type(value.type), lifetime_operation::copy);
                else if (copy || erase) check_access(node, value.type, lifetime_operation::copy);
                else if (is_struct_type(value.type) && (value.conversion == implicit_conversion::borrow_erased ||
                    context.declarations.native_definition(value.type).base != type_symbol::error)) {
                    if (auto denied = access.denied(value.type, lifetime_operation::copy))
                        restrictions->emplace(&value, *denied);
                }
                if (move) check_access(node, value.type, lifetime_operation::move);
                if (copy || move || (call && !call->delegation && !value.reference_result))
                    check_access(node, value.type, lifetime_operation::destroy);
                if (!op || (op->cast != cast_kind::checked && op->cast != cast_kind::convert) || !value.operation ||
                    value.operation->dynamic_target == type_symbol::error) return;
                const auto from = value.operation->operand_type;
                const auto to = value.operation->dynamic_target;
                const auto& types = context.declarations;
                const auto payload = types.erased(to) || types.accepts_variant(to, from) ? from : to;
                check_access(node, payload, lifetime_operation::copy);
                check_access(node, payload, lifetime_operation::destroy);
            }

            bool deferred(node_id node) const {
                const auto* value = file.expression_for(node);
                return value && context.declarations.deferred_result(value->type) != type_symbol::error;
            }

            static bool takes_ownership(use mode) {
                return mode == use::value || mode == use::initialize || mode == use::result;
            }

            void check_live(node_id node, lifetime_state& moved) {
                const auto& syntax = tree[node];
                const auto id = file.symbol_for(node);
                if (id && id->file_index == file.scope.file_index && moved.lost.contains(id->index) &&
                    (std::holds_alternative<name_expression>(syntax.value) || std::holds_alternative<qualified_name_expression>(syntax.value))) {
                    const bool consumed = moved.lost.at(id->index) == loss::moved;
                    report(node, file.syntax.language(consumed ? msg::moved_value : msg::invalidated_reference, context[*id].name), consumed ? transfer::use_after_move : transfer::expired_reference);
                }
                // Moving a raw field consumes the pointee, not the pointer.
                if (!syntax.move_prefix || !std::holds_alternative<name_expression>(syntax.value)) return;
                const auto binding = file.binding_for(node);
                if (!binding || !owner(*binding)) return;
                moved.lost.emplace(binding->index, loss::moved);
                if (const auto it = borrows.find(binding->index); it != borrows.end())
                    for (auto dependent : it->second) moved.lost.emplace(dependent, loss::moved);
            }

            bool raw_storage(node_id node, const bound_expression& value) const {
                if (!tree[node].unsafe_context || value.category != value_category::lvalue) return false;
                if (const auto* item = std::get_if<subscript_expression>(&tree[node].value)) {
                    const auto pointer = file.expression_for(item->array)->type;
                    return is_pointer(pointer) && !qualifiers(pointer);
                }
                const auto& op = value.operation;
                if (!op || op->operation != token_kind::dot || !is_struct_pointer(op->operand_type) ||
                    qualifiers(op->operand_type)) return false;
                const auto& record = context.declarations.native_definition(pointee(op->operand_type));
                const auto access = op->mapped_access.value_or(record.access.at(op->field_index));
                return access == field_access::var || access == field_access::mut_var;
            }

            void select_transfer(node_id node, use kind) {
                auto& value = *file.expressions[node.index];
                const auto& syntax = tree[node];
                const auto& declarations = context.declarations;
                const auto& language = file.syntax.language;
                const auto binding = file.binding_for(node);
                const bool name = std::holds_alternative<name_expression>(syntax.value);
                if (syntax.ref_prefix && kind != use::reference) report(node, language(msg::ref_context), transfer::misplaced_ref);

                const auto type = value.type;
                if (type == type_symbol::error || value.noreturn) return;
                const bool pending = deferred(node);
                if (pending && (kind == use::demand || takes_ownership(kind))) {
                    const bool global = binding && binding->file_index == file.scope.file_index && globals.contains(file, binding->index);
                    if ((name || value.designates_storage()) && (!name || !binding || (!global && !owner(*binding)) || value.operation || value.narrowed_from != type_symbol::error)) {
                        report(node, language(msg::defer_owner));
                        return;
                    }
                    if (kind == use::demand) {
                        const auto result = declarations.deferred_result(type);
                        if (declarations.native_definition(type).memoized && result != type_symbol::void_type) {
                            if (optional_of(result) == type_symbol::error) report(node, language(msg::lambda_result, declarations.spelling(result)));
                            else if (!declarations.can_copy(result)) report(node, language(msg::defer_copy, declarations.spelling(result)));
                            else if (copies) copies->insert(result);
                            else check_access(node, result, lifetime_operation::copy);
                        }
                        return;
                    }
                }
                if (syntax.move_prefix || (pending && name && kind == use::value && !declarations.native_definition(type).memoized)) {
                    // The unsafe caller must own the live slot and prevent
                    // further reads or destruction until it is reinitialized.
                    if (kind != use::reference && kind != use::read && value.narrowed_from == type_symbol::error &&
                        raw_storage(node, value)) {
                        if (!declarations.can_move(type)) report(node, language(msg::move_unavailable, declarations.spelling(type)), transfer::cannot_move);
                        else if (!copies) value.transfer = value_transfer::move;
                        return;
                    }
                    if (!name || !binding || !owner(*binding) || value.operation || kind == use::reference || value.narrowed_from != type_symbol::error) {
                        report(node, language(msg::move_source), transfer::invalid_move);
                        return;
                    }
                    if (!declarations.can_move(type)) report(node, language(msg::move_unavailable, declarations.spelling(type)), transfer::cannot_move);
                    // Class parameters receive a reference by value. When the ABI
                    // uses its handle without retaining it, the caller still owns the original count.
                    const auto* parameter = std::get_if<parameter_symbol>(&context[*binding].value);
                    if (!copies && (!parameter || !parameter->borrowed_handle())) value.transfer = value_transfer::move;
                    return;
                }
                if (value.transfer == value_transfer::copy_payload) {
                    const auto payload = element_type(type);
                    if (!declarations.can_copy(payload)) report(node, language(msg::copy_unavailable, declarations.spelling(payload)));
                    else if (copies) copies->insert(payload);
                    return;
                }
                if (!declarations.indirect_result(type)) return;
                const auto* binary = std::get_if<binary_expression>(&syntax.value);
                const auto* unary = std::get_if<unary_expression>(&syntax.value);
                const bool fallback = binary && binary->operation == token_kind::coalesce;
                const bool unwrap = unary && (unary->operation == token_kind::unwrap || unary->operation == token_kind::safe_unwrap);
                if (fallback || (unwrap && kind != use::read && kind != use::reference)) {
                    // Taking a payload by value transfers its resources just
                    // as a direct binding would. A checked reference merely
                    // projects a location and never disarms its owner.
                    auto origin = fallback ? binary->left : unary->operand;
                    while (const auto* group = std::get_if<parenthesized_expression>(&tree[origin].value)) origin = group->expression;
                    const auto* source = file.expression_for(origin);
                    const bool temporary = source && !source->designates_storage() &&
                        !std::holds_alternative<name_expression>(tree[origin].value);
                    if ((temporary || tree[origin].move_prefix) && declarations.can_move(type)) {
                        if (!copies) value.transfer = value_transfer::move;
                    } else if (!declarations.can_copy(type, kind == use::explicit_copy)) {
                        report(node, language(msg::copy_unavailable, declarations.spelling(type)));
                    } else if (copies) copies->insert(type);
                    else value.transfer = value_transfer::copy;
                    return;
                }
                if (kind == use::read || kind == use::reference) return;
                if (!name && !value.designates_storage()) return;
                if (name && binding && owner(*binding) && !value.operation && value.narrowed_from == type_symbol::error) {
                    if (kind == use::result) {
                        const auto* var = std::get_if<variable_symbol>(&context[*binding].value);
                        if (var && (var->return_slot || std::get<variable_declaration>(tree[var->declaration].value).constructing)) {
                            if (!copies) value.transfer = value_transfer::relocate;
                            return;
                        }
                        if (declarations.can_move(type)) {
                            if (!copies) value.transfer = value_transfer::move;
                            return;
                        }
                    }
                    if (kind == use::initialize && std::holds_alternative<parameter_symbol>(context[*binding].value)) {
                        // A generated field parameter already owns its value.
                        if (!copies) value.transfer = value_transfer::relocate;
                        return;
                    }
                }
                if (!declarations.can_copy(type, kind == use::explicit_copy)) {
                    const bool movable = name && binding && owner(*binding) && !value.operation &&
                        value.narrowed_from == type_symbol::error && declarations.can_move(type);
                    report(node, language(msg::copy_unavailable, declarations.spelling(type)), transfer::cannot_copy, movable);
                    return;
                }
                if (copies) copies->insert(type);
                else value.transfer = value_transfer::copy;
            }

            // A direct ref v[i] has no local symbol. Give the argument a
            // lifetime between its evaluation and entry into the callee.
            void collect_argument_loans() {
                for (std::size_t i = 0; i < file.expressions.size(); ++i) {
                    if (!file.expressions[i]) continue;
                    const node_id node{ i };
                    const auto* call = std::get_if<call_expression>(&tree[node].value);
                    if (!call || call->arguments.size() < 2) continue;
                    const auto id = file.symbol_for(node);
                    const auto* fn = id ? std::get_if<function_symbol>(&context[*id].value) : nullptr;
                    if (!fn) continue;
                    for (std::size_t j = 0; j < std::min(call->arguments.size(), fn->parameters.size()); ++j) {
                        if (!std::get<parameter_symbol>(context[fn->parameters[j]].value).by_address()) continue;
                        const auto argument = call->arguments[j];
                        auto source = argument;
                        while (const auto* group = std::get_if<parenthesized_expression>(&tree[source].value)) source = group->expression;
                        const auto* value = file.expression_for(source);
                        if (!value || !(value->reference_result || std::holds_alternative<subscript_expression>(tree[source].value))) continue;
                        argument_loans.insert(argument.index);
                        record_loan(file.symbols.size() + argument.index, source, true);
                    }
                }
            }

            void visit_try(const try_expression& attempt, lifetime_state& moved, const handler& unwind, lifetime_state* absent) {
                const auto initial = checking_paths() ? lifetime_state::unreachable() : moved;
                std::vector<lifetime_state> caught(attempt.handlers.size(), initial);
                auto failed = initial;
                visit(attempt.body, use::value, moved, [&](exception_domain e, const lifetime_state& path) {
                    if (attempt.kind == try_kind::forced) return;
                    if (attempt.kind == try_kind::optional) {
                        failed.merge(path);
                        return;
                    }
                    for (std::size_t i = 0; i < caught.size(); ++i) {
                        const auto& arm = attempt.handlers[i];
                        exception_domain filter;
                        arm.for_each_pattern([&](auto pattern) { filter.unite(exception_filter(context, file, pattern)); });
                        if (e.intersect(filter).empty()) continue;
                        caught[i].merge(path);
                        if (!arm.guard) e = e.without(filter);
                        if (e.empty()) return;
                    }
                    if (unwind) unwind(e, path);
                }, absent);
                moved.merge(failed);
                for (std::size_t i = 0; i < caught.size(); ++i) {
                    const auto& arm = attempt.handlers[i];
                    if (arm.guard) {
                        visit(*arm.guard, use::value, caught[i], unwind, absent);
                        for (std::size_t next = i + 1; next < caught.size(); ++next) {
                            if (caught[next].reachable) caught[next].merge(caught[i]);
                        }
                    }
                    visit(arm.body, use::value, caught[i], unwind, absent);
                    moved.merge(caught[i]);
                }
            }

            use right_operand_use(node_id node, const binary_expression& op) const {
                const auto* result = file.expression_for(node);
                return op.operation == token_kind::coalesce && result && result->type != type_symbol::void_type ? use::value : use::read;
            }

            std::optional<bool> evaluates_right(const binary_expression& op) const {
                const auto* input = file.expression_for(op.left);
                if (!input) return {};
                if (op.operation == token_kind::coalesce) return needs_fallback(input->constant);
                if (const auto* flag = std::get_if<bool>(&input->constant)) return *flag == (op.operation == token_kind::double_ampersand);
                return {};
            }

            void visit(node_id root, use kind, lifetime_state& moved, const handler& unwind = {}, lifetime_state* absent = nullptr) {
                std::vector<std::pair<node_id, use>> pending{ { root, kind } };
                std::vector<lifetime_state> skipped;
                while (!pending.empty()) {
                    auto [node, mode] = pending.back();
                    pending.pop_back();
                    if (mode == use::merge) {
                        moved.merge(skipped.back());
                        skipped.pop_back();
                        continue;
                    }
                    if (!moved.reachable) continue;
                    if (mode == use::loop_exit) {
                        if (frame) frame->send(node, moved);
                        continue;
                    }
                    if (mode == use::branch) {
                        const auto& op = std::get<binary_expression>(tree[node].value);
                        const auto take = evaluates_right(op);
                        if (take == false) continue;
                        if (!take.has_value()) {
                            skipped.push_back(moved);
                            pending.emplace_back(node, use::merge);
                        }
                        pending.emplace_back(op.right, right_operand_use(node, op));
                        continue;
                    }
                    if (mode == use::finish) {
                        if (unwind) {
                            if (auto raised_set = operation_exceptions(context, file, node, false); !raised_set.empty()) unwind(std::move(raised_set), moved);
                            if (const auto* raised = std::get_if<throw_statement>(&tree[node].value))
                                if (auto raised_set = operation_exceptions(context, file, raised->expression, true); !raised_set.empty()) unwind(std::move(raised_set), moved);
                        }
                        const auto* op = std::get_if<unary_expression>(&tree[node].value);
                        if (absent && op && op->operation == token_kind::safe_unwrap) {
                            const auto* value = file.expression_for(op->operand);
                            const auto* items = value ? std::get_if<constant_array>(&value->constant) : nullptr;
                            if (!items || (*items)->elements.empty()) absent->merge(moved);
                            if (items && (*items)->elements.empty()) moved.reachable = false;
                        }
                        if (const auto* value = file.expression_for(node); value && value->noreturn) moved.reachable = false;
                        continue;
                    }
                    if (mode == use::replace) {
                        replace_storage(node, moved);
                        continue;
                    }
                    if (mode == use::begin_binding) {
                        if (const auto id = file.symbol_for(node)) moved.lost.erase(id->index);
                        continue;
                    }
                    if (mode == use::bind_handle) {
                        bind_handle(node, moved);
                        continue;
                    }
                    if (mode == use::invalidate) {
                        invalidate_indirect(node, moved);
                        continue;
                    }
                    if (mode == use::bind_argument) {
                        moved.lost.erase(file.symbols.size() + node.index);
                        continue;
                    }
                    if (mode == use::check_argument) {
                        if (moved.lost.contains(file.symbols.size() + node.index)) report(node, file.syntax.language(msg::invalidated_argument));
                        else if (const auto id = file.symbol_for(node); id && id->file_index == file.scope.file_index &&
                            moved.lost.contains(id->index) && !std::holds_alternative<function_symbol>(context[*id].value))
                            report(node, file.syntax.language(msg::invalidated_reference, context[*id].name), transfer::expired_reference);
                        continue;
                    }
                    const auto& syntax = tree[node].value;
                    if (const auto* decl = std::get_if<variable_declaration>(&syntax)) {
                        if (decl->ignored_binding) continue;
                        // A mutating initializer can invalidate earlier references, including
                        // the previous iteration's binding. Its result is a new reference.
                        pending.emplace_back(node, use::begin_binding);
                        if (!indirect_loans.empty() && !decl->explicit_alias) pending.emplace_back(node, use::bind_handle);
                        pending.emplace_back(decl->initializer, decl->explicit_alias ? use::reference : use::value);
                        continue;
                    }
                    if (const auto* jump = std::get_if<return_statement>(&syntax)) {
                        if (jump->expression) pending.emplace_back(*jump->expression,
                            function && function->result_reference != borrow_kind::none ? use::reference : use::result);
                        continue;
                    }
                    if (std::holds_alternative<break_statement>(syntax) || std::holds_alternative<continue_statement>(syntax)) {
                        pending.emplace_back(node, use::loop_exit);
                        if (const auto* exit = std::get_if<break_statement>(&syntax); exit && exit->expression)
                            pending.emplace_back(*exit->expression, use::value);
                        continue;
                    }
                    if (const auto* raised = std::get_if<throw_statement>(&syntax)) {
                        if (checking_paths() && unwind) pending.emplace_back(node, use::finish);
                        pending.emplace_back(raised->expression, use::read);
                        continue;
                    }
                    if (node.index >= file.expressions.size() || !file.expressions[node.index]) continue;
                    if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                        pending.emplace_back(group->expression, mode);
                        continue;
                    }
                    if (checking_paths()) {
                        check_live(node, moved);
                        if (unwind || absent || file.expressions[node.index]->noreturn) pending.emplace_back(node, use::finish);
                    } else {
                        select_transfer(node, mode);
                        if (restrictions) check_lifetime_access(node, *file.expressions[node.index], syntax);
                    }
                    if (const auto* call = std::get_if<call_expression>(&syntax)) {
                        const auto id = file.symbol_for(node);
                        if (copies && call->base_copy) copies->insert(file.expression_for(node)->type);
                        // The callee only gets to mutate its arguments after
                        // the last argument has been evaluated.
                        const auto* fn = id ? std::get_if<function_symbol>(&context[*id].value) : nullptr;
                        if (fn && checking_paths() && call->arguments.size() > 1) {
                            for (std::size_t i = 0; i < std::min(call->arguments.size(), fn->parameters.size()); ++i)
                                if (std::get<parameter_symbol>(context[fn->parameters[i]].value).by_address())
                                    pending.emplace_back(call->arguments[i], use::check_argument);
                        }
                        if (fn && !indirect_loans.empty()) {
                            for (std::size_t i = 0; i < std::min(call->arguments.size(), fn->parameters.size()); ++i) {
                                const auto& param = std::get<parameter_symbol>(context[fn->parameters[i]].value);
                                if (owns_indirect_storage(param.type) && (param.borrow == borrow_kind::mut || (i == 0 && fn->mutable_receiver)))
                                    pending.emplace_back(call->arguments[i], use::invalidate);
                            }
                        }
                        if (fn && !projections.empty()) {
                            for (std::size_t i = 0; i < std::min(call->arguments.size(), fn->parameters.size()); ++i) {
                                const auto& param = std::get<parameter_symbol>(context[fn->parameters[i]].value);
                                if (param.reference && param.borrow == borrow_kind::mut)
                                    pending.emplace_back(call->arguments[i], use::replace);
                            }
                        }
                        for (std::size_t step = call->arguments.size(); step; --step) {
                            const auto i = call->parameter_at(step - 1);
                            auto arg = use::value;
                            if (i == 0 && call->invoke_value && deferred(call->arguments[i])) arg = use::demand;
                            else if (call->base_copy) arg = use::read;
                            else if (call->copy_construction) arg = use::explicit_copy;
                            else if (!fn && !file.indirect_calls.contains(node.index) && is_struct_type(file.expression_for(node)->type) &&
                                     context.declarations.native_definition(file.expression_for(node)->type).reference(i)) arg = use::reference;
                            else if (fn && i < fn->parameters.size()) {
                                const auto& param = std::get<parameter_symbol>(context[fn->parameters[i]].value);
                                const auto* input = file.expression_for(call->arguments[i]);
                                if (param.reference) arg = use::reference;
                                else if (input && is_optional(param.type) && input->converted_type() != input->type) arg = use::value;
                                else if (param.by_address() || param.borrowed_handle()) arg = use::read;
                            } else if (call->assemble_fields) arg = use::initialize;
                            else if (call->instruction != instruction_kind::none) arg = use::read;
                            if (argument_loans.contains(call->arguments[i].index)) pending.emplace_back(call->arguments[i], use::bind_argument);
                            pending.emplace_back(call->arguments[i], arg);
                        }
                    } else if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) {
                        const auto* target = file.expression_for(assignment->target);
                        const bool primary = function && (function->constructor == constructor_kind::primary || function->constructor == constructor_kind::inherited_fields) &&
                            target && target->initializes_field();
                        const bool reference = initializes_reference_field(context, target);
                        if (restrictions && target && target->write != field_write::initialization && is_struct_type(optional_base(target->type)) &&
                            !context.declarations.can_move(target->type) && !context.declarations.can_copy(target->type))
                            report(node, file.syntax.language(msg::move_unavailable, context.declarations.spelling(target->type)));
                        if (restrictions && reference && !tree[assignment->value].ref_prefix) report(assignment->value, file.syntax.language(msg::ref_argument));
                        if (!indirect_loans.empty() && assignment->operation == token_kind::equals && target && owns_indirect_storage(target->type))
                            pending.emplace_back(node, use::bind_handle);
                        if (!projections.empty() && assignment->operation == token_kind::equals) pending.emplace_back(assignment->target, use::replace);
                        if (!assignment->conditional_write) pending.emplace_back(assignment->target, use::read);
                        pending.emplace_back(assignment->value, reference ? use::reference : primary ? use::initialize : use::value);
                        if (assignment->conditional_write) pending.emplace_back(assignment->target, use::read);
                    } else if (const auto* binary = std::get_if<binary_expression>(&syntax);
                               binary && (binary->operation == token_kind::coalesce || binary->operation == token_kind::double_ampersand || binary->operation == token_kind::double_pipe)) {
                        if (checking_paths()) pending.emplace_back(node, use::branch);
                        else pending.emplace_back(binary->right, right_operand_use(node, *binary));
                        pending.emplace_back(binary->left, use::read);
                    } else if (const auto* op = std::get_if<unary_expression>(&syntax); op && op->operation == token_kind::yield_value) {
                        pending.emplace_back(op->operand, use::value);
                    } else if (const auto* op = std::get_if<unary_expression>(&syntax); op && op->operation == token_kind::safe_chain) {
                        auto empty = lifetime_state::unreachable();
                        visit(op->operand, use::value, moved, unwind, &empty);
                        moved.merge(empty);
                    } else if (const auto* choice = std::get_if<match_statement>(&syntax)) {
                        analyze_match(*choice, moved,
                            [&](lifetime_state& state, node_id child) { visit(child, use::read, state, unwind, absent); },
                            [&](lifetime_state& state, node_id test, bool truth) {
                                const auto* result = file.expression_for(test);
                                if (!checking_paths() || !result) return;
                                if (const auto* flag = std::get_if<bool>(&result->constant); flag && *flag != truth) state.reachable = false;
                            },
                            [](lifetime_state& target, const lifetime_state& input) { target.merge(input); },
                            [&](lifetime_state& state, node_id body) { visit(body, use::value, state, unwind, absent); });
                    } else if (const auto* attempt = std::get_if<try_expression>(&syntax)) {
                        visit_try(*attempt, moved, unwind, absent);
                    } else if (const auto* control = std::get_if<control_expression>(&syntax)) {
                        if (const auto* inner = file.flow_for(node)) moved = analyze(*inner, moved, unwind);
                        else pending.emplace_back(control->statement, use::read);
                    } else if (const auto* items = std::get_if<array_expression>(&syntax)) {
                        for (auto it = items->elements.rbegin(); it != items->elements.rend(); ++it) pending.emplace_back(*it, use::value);
                    } else if (!std::holds_alternative<lambda_expression>(syntax) && !std::holds_alternative<unevaluated_expression>(syntax) &&
                               !std::holds_alternative<layout_expression>(syntax)) {
                        const auto previous = pending.size();
                        visit_children(syntax, [&](node_id child) { pending.emplace_back(child, use::read); });
                        std::reverse(pending.begin() + previous, pending.end());
                    }
                }
            }

            // A binding must still be alive on every path reaching a use.
            // A declaration on a loop back edge starts a new lifetime.
            lifetime_state analyze(const control_flow_graph& graph, const lifetime_state& initial = {}, const handler& outer = {}) {
                std::vector<lifetime_state> incoming(graph.blocks.size(), lifetime_state::unreachable());
                std::deque<block_id> work{ graph.entry };
                incoming[graph.entry.index] = initial;
                auto merge = [&](block_id id, const lifetime_state& state) {
                    if (incoming[id.index].merge(state)) work.push_back(id);
                };
                transfer_frame<lifetime_state> current{graph, frame, merge};
                frame = &current;
                while (!work.empty()) {
                    const auto id = work.front();
                    work.pop_front();
                    const auto& block = graph.blocks[id.index];
                    if (!block.reachable) continue;
                    auto state = incoming[id.index];
                    handler unwind = outer;
                    if (!block.handlers.empty()) {
                        if (!checking_paths()) for (const auto& arm : block.handlers) merge(arm.target, state);
                        else unwind = [&](exception_domain e, const lifetime_state& path) {
                            for (const auto& arm : block.handlers) {
                                const auto filter = exception_filter(context, file, arm.pattern);
                                if (!e.intersect(filter).empty()) {
                                    merge(arm.target, path);
                                    e = e.without(filter);
                                    if (e.empty()) return;
                                }
                            }
                            if (outer) outer(e, path);
                        };
                    }
                    for (auto node : block.operations) visit(node, use::read, state, unwind);
                    if (block.yielded) visit(*block.yielded, use::value, state, unwind);
                    if (block.loop_exit && std::holds_alternative<unreachable_terminator>(block.terminator))
                        visit(*block.loop_exit, use::read, state, unwind);
                    if (!state.reachable) continue;
                    const auto& term = block.terminator;
                    if (const auto* test = std::get_if<conditional_jump>(&term)) {
                        visit(test->condition, use::read, state, unwind);
                        const auto* result = file.expression_for(test->condition);
                        const auto* known = checking_paths() && result ? std::get_if<bool>(&result->constant) : nullptr;
                        if (!known || *known) merge(test->if_true, state);
                        if (!known || !*known) merge(test->if_false, state);
                    } else if (const auto* edge = std::get_if<jump>(&term)) merge(edge->target, state);
                    else if (const auto* end = std::get_if<return_terminator>(&term)) visit(end->statement, use::read, state, unwind);
                    else if (const auto* raised = std::get_if<throw_terminator>(&term)) {
                        visit(raised->expression, use::read, state, unwind);
                        if (unwind && state.reachable)
                            if (auto raised_set = operation_exceptions(context, file, raised->expression, true); !raised_set.empty()) unwind(std::move(raised_set), state);
                    }
                }
                frame = current.outer;
                return std::move(incoming[graph.fallthrough.index]);
            }

            void run() {
                if (file.control_flow.empty() || file.syntax.has_errors() || tree.nodes.empty()) return;
                if (checking_paths()) for (std::size_t i = 0; i < file.symbols.size(); ++i) {
                    const auto* variable = std::get_if<variable_symbol>(&file.symbols[i].value);
                    if (!variable || !variable->type) continue;
                    if (variable->borrowed_field) record_loan(i, *variable->borrowed_field, true);
                    else if (context.declarations.contains_reference(*variable->type))
                        record_loan(i, std::get<variable_declaration>(tree[variable->declaration].value).initializer, false);
                }
                if (checking_paths()) {
                    collect_argument_loans();
                    if (borrows.empty() && projections.empty() && indirect_loans.empty() && argument_loans.empty() &&
                        std::ranges::none_of(tree.nodes, &syntax_node::move_prefix)) return;
                }
                for (const auto& [index, graph] : file.control_flow) {
                    function = std::get_if<function_declaration>(&tree[node_id{ index }].value);
                    access.caller = function ? file.symbol_for({ index }) : std::nullopt;
                    access.access_owner = function && !function->extension ? function->owner : source_span{};
                    if (function && !checking_paths()) select_return_slot({ index }, graph);
                    if (function || index == tree.root.index) analyze(graph);
                }
            }

        public:
            lifetime_analysis(compilation_context& context, compilation_unit_result& file, std::string_view source = {}) :
                context(context), file(file), tree(file.syntax.tree), access{ context, file, source, {}, {} } {}

            void collect_copies(std::set<type_symbol>& requests) {
                copies = &requests;
                run();
            }

            void bind_transfers(restricted_copies& deferred) {
                restrictions = &deferred;
                run();
            }

            void check_paths() {
                checking = true;
                run();
            }
        };
    }

    // Dynamic conversions materialize a value only on a successful match.
    // Tests and projections by reference leave the source in its original slot.
    static type_symbol copied_payload(const declaration_index& types, const bound_expression& value, const syntax_value& syntax) {
        const auto* cast = std::get_if<unary_expression>(&syntax);
        if (!cast || !value.operation || value.operation->dynamic_target == type_symbol::error ||
            (cast->cast != cast_kind::convert && cast->cast != cast_kind::checked)) return type_symbol::error;
        const auto from = value.operation->operand_type;
        const auto to = value.operation->dynamic_target;
        return types.erased(to) || types.accepts_variant(to, from) ? from : to;
    }

    // Include unchanged files when rebinding. A reference through a polymorphic
    // base needs the descriptor of whichever concrete record supplies the slot.
    static void collect_erased_types(compilation_context& context, incremental_analysis* cache = nullptr, lifetime_scope scope = {}) {
        const auto& types = context.declarations;
        context.erased_types.clear();
        context.erased_borrows.clear();
        auto add = [&](type_symbol type, bool borrow) {
            auto& candidates = borrow ? context.erased_borrows : context.erased_types;
            if (type == type_symbol::error || types.erased(type) || !candidates.insert(type).second || !types.polymorphic_base(type)) return;
            for (const auto& [actual, table] : context.virtual_tables) {
                if (!types.derives(actual, type)) continue;
                if (borrow || (types.can_copy(actual) && !types.contains_reference(actual))) candidates.insert(actual);
            }
        };
        // Re-expand against the current virtual tables, but rescan expressions
        // only in files whose transfers were just rebound.
        if (cache) cache->erased_inputs.resize(context.files.size());
        for (std::size_t index = 0; index < context.files.size(); ++index) {
            auto& file = context.files[index];
            auto* inputs = cache ? &cache->erased_inputs[index] : nullptr;
            if (inputs && !scope.includes(index)) {
                for (const auto& [type, borrow] : *inputs) add(type, borrow);
                continue;
            }
            if (inputs) inputs->clear();
            const auto record = [&](type_symbol type, bool borrow) {
                if (inputs) inputs->emplace_back(type, borrow);
                add(type, borrow);
            };
            for (std::size_t i = 0; i < file.expressions.size(); ++i) {
                auto& value = file.expressions[i];
                if (!value) continue;
                if (value->conversion == implicit_conversion::interface_wrap || value->conversion == implicit_conversion::borrow_erased)
                    record(value->type, value->conversion == implicit_conversion::borrow_erased);
                if (value->conversion == implicit_conversion::interface_wrap && types.polymorphic_base(value->type)) {
                    // The lifetime pass sees through parentheses, while the
                    // surrounding conversion lives on the outer expression.
                    node_id place{ i };
                    while (const auto* group = std::get_if<parenthesized_expression>(&file.syntax.tree[place].value)) place = group->expression;
                    if (place.index != i && file.expressions[place.index] && file.expressions[place.index]->transfer == value_transfer::copy) {
                        file.expressions[place.index]->transfer = value_transfer::none;
                        value->transfer = value_transfer::copy;
                    }
                }
                if (value->operation && types.erased(value->operation->dynamic_target))
                    record(copied_payload(types, *value, file.syntax.tree[node_id{ i }].value), false);
            }
        }
    }

    transfer_effects transfer_operations(const compilation_context& context, const bound_expression& value, const syntax_value& syntax) {
        const auto& types = context.declarations;
        const auto payload = copied_payload(types, value, syntax);
        const bool move = value.transfer == value_transfer::move;
        const auto* call = std::get_if<call_expression>(&syntax);
        const bool copy_payload = value.transfer == value_transfer::copy_payload;
        if (!move && !copy_payload && value.transfer != value_transfer::copy && payload == type_symbol::error && !(call && call->base_copy)) return {};
        const auto root = copy_payload ? element_type(value.type) : payload != type_symbol::error ? payload : value.type;
        transfer_effects effects;
        if (payload != type_symbol::error && types.erased(value.operation->dynamic_target) && !types.erased(root))
            effects.allocates = !types.inline_erased(root);
        std::set<type_symbol> visited;
        auto collect = [&](auto self, type_symbol type) -> void {
            if (type == type_symbol::error || !visited.insert(type).second) return;
            if (types.erased(type)) {
                // Moving a handle only transfers the two words. Copying an
                // unknown payload can require storage outside the handle.
                if (move) return;
                effects.allocates = true;
                for (const auto candidate : context.erased_types)
                    if (types.subtype(candidate, type)) self(self, candidate);
                return;
            }
            const auto& methods = move ? context.move_constructors : context.copy_constructors;
            if (const auto it = methods.find(type); it != methods.end()) effects.calls.push_back(it->second);
            else if (inline_optional(type)) self(self, element_type(type));
            else if (is_fixed_array(type)) self(self, fixed_element(type));
            else if (is_struct_type(type)) {
                const auto& record = types.native_definition(type);
                if (record.recursive || record.invalid_layout) return;
                self(self, record.base);
                for (std::size_t i = 0; i < record.fields.size(); ++i) self(self, record.storage_type(i));
            }
        };
        collect(collect, root);
        if (types.polymorphic_base(root) && ((payload != type_symbol::error && types.erased(value.operation->dynamic_target)) ||
            (value.conversion == implicit_conversion::interface_wrap && value.transfer == value_transfer::copy))) {
            for (auto actual : context.erased_types)
                if (types.derives(actual, root)) collect(collect, actual);
        }
        return effects;
    }

    std::span<const symbol_id> destructor_index::lookup(type_symbol type) {
        const auto& types = context.declarations;
        if (context.class_destructors.empty() || (!is_native_type(type) && !is_fixed_array(type) && !has_array_storage(type))) return {};
        auto [entry, inserted] = callees.try_emplace(type);
        auto& result = entry->second;
        // Cache negative results too. The same aggregate may be passed
        // by value in thousands of signatures across this compilation.
        if (!inserted || !types.needs_drop(type)) return result;
        std::set<type_symbol> visited, dynamic;
        auto include = [&](auto self, type_symbol item, bool exact = false) -> void {
            if (is_fixed_array(item)) return self(self, fixed_element(item));
            if (has_array_storage(item)) return self(self, element_type(item));
            if (!is_native_type(item)) return;
            const auto& record = types.native_definition(item);
            if (record.invalid_layout || record.incomplete) return;
            if (is_class_type(item) && !exact && record.has_derived && dynamic.insert(item).second) {
                for (std::size_t i = 0; i < types.native_types.size(); ++i) {
                    if (types.native_types[i].base != item) continue;
                    self(self, static_cast<type_symbol>(first_class_type + i));
                }
            }
            if (!visited.insert(item).second) return;
            if (record.erased()) {
                for (auto candidate : context.erased_types)
                    if (types.subtype(candidate, item)) self(self, candidate);
                return;
            }
            if (const auto it = context.class_destructors.find(item); it != context.class_destructors.end()) result.push_back(it->second);
            self(self, record.base, true);
            for (std::size_t i = 0; i < record.fields.size(); ++i)
                if (!record.reference(i)) self(self, record.fields[i].second);
        };
        include(include, type);
        return result;
    }

    // A concrete producer type follows a deferred expression through generic
    // parameters and returns. A second read anywhere along this chain needs
    // shared storage. A single syntactic read in a loop may also be repeated.
    static bool plan_deferred_results(compilation_context& context) {
        auto& types = context.declarations;
        if (std::ranges::none_of(types.native_types, &native_type::deferred)) return false;
        std::set<type_symbol> shared;
        for (const auto& file : context.files) {
            const auto& tree = file.syntax.tree;
            global_variables globals;
            std::set<std::size_t> seen;
            for (std::size_t i = 0; i < file.expressions.size(); ++i) {
                const node_id node{ i };
                const auto* value = file.expression_for(node);
                if (!value || types.deferred_result(value->type) == type_symbol::error ||
                    !std::holds_alternative<name_expression>(tree[node].value)) continue;
                const auto id = file.symbol_for(node);
                if (!id || id->file_index != file.scope.file_index || globals.contains(file, id->index) || !seen.insert(id->index).second)
                    shared.insert(value->type);
            }
            if (seen.empty()) continue;
            std::vector<node_id> repeated;
            for (const auto& [index, graph] : file.control_flow)
                for (const auto& loop : graph.loops) repeated.push_back(loop.owner);
            std::set<std::size_t> in_loop;
            while (!repeated.empty()) {
                const auto node = repeated.back();
                repeated.pop_back();
                if (!in_loop.insert(node.index).second) continue;
                const auto& syntax = tree[node].value;
                if (std::holds_alternative<lambda_expression>(syntax)) continue;
                if (std::holds_alternative<name_expression>(syntax)) {
                    const auto* value = file.expression_for(node);
                    if (value && types.deferred_result(value->type) != type_symbol::error) shared.insert(value->type);
                }
                visit_children(syntax, [&](node_id child) { repeated.push_back(child); });
            }
        }
        bool changed = false;
        for (std::size_t i = 0; i < types.native_types.size(); ++i) {
            auto& record = types.native_types[i];
            if (!record.deferred) continue;
            const bool cache = shared.contains(static_cast<type_symbol>(first_struct_type + i));
            changed |= record.memoized != cache;
            record.memoized = cache;
        }
        return changed;
    }

    std::set<type_symbol> required_copies(compilation_context& context) {
        // Reuse the destination rules before instantiating copy bodies.
        // A move-only specialization can be stored and moved without ever
        // requiring its generic copy operation to be well formed.
        plan_deferred_results(context);
        collect_erased_types(context);
        auto types = context.erased_types;
        for (const auto& [name, id] : context.functions) {
            const auto& fn = std::get<function_symbol>(context[id].value);
            if (fn.frame.copies_value() && is_struct_type(fn.return_type)) types.insert(fn.return_type);
        }
        for (auto& file : context.files) {
            lifetime_analysis(context, file).collect_copies(types);
            for (std::size_t i = 0; i < file.expressions.size(); ++i) {
                const auto& value = file.expressions[i];
                if (!value) continue;
                if (is_struct_type(value->type)) {
                    const auto* op = std::get_if<unary_expression>(&file.syntax.tree[node_id{ i }].value);
                    if (op && op->operation == token_kind::await_expression) types.insert(value->type);
                }
                if (!value->operation || value->operation->dynamic_target == type_symbol::error) continue;
                const auto payload = copied_payload(context.declarations, *value, file.syntax.tree[node_id{ i }].value);
                if (payload != type_symbol::error) types.insert(payload);
            }
        }
        std::vector<type_symbol> pending(types.begin(), types.end());
        auto include = [&](type_symbol type) {
            if (types.insert(type).second) pending.push_back(type);
        };
        while (!pending.empty()) {
            const auto type = pending.back();
            pending.pop_back();
            if (context.declarations.erased(type)) {
                for (const auto candidate : context.erased_borrows)
                    if (context.declarations.subtype(candidate, type) && context.declarations.can_copy(candidate)) include(candidate);
            } else if (inline_optional(type)) include(element_type(type));
            else if (is_fixed_array(type)) include(fixed_element(type));
            else if (is_struct_type(type)) {
                const auto& record = context.declarations.native_definition(type);
                if (record.copy == special_member::custom || record.recursive || record.invalid_layout) continue;
                if (is_struct_type(record.base)) include(record.base);
                for (std::size_t i = 0; i < record.fields.size(); ++i) include(record.storage_type(i));
            }
        }
        return types;
    }

    static void bind_transfers(compilation_context& context, const source_lookup& source, restricted_copies& restrictions, lifetime_scope scope, std::size_t worker_count) {
        if (scope.consumer || worker_count == 1 || context.files.size() == 1) {
            for (auto& file : context.files) {
                if (!scope.includes(file.scope.file_index)) continue;
                lifetime_analysis(context, file, source(file.scope.file_index)).bind_transfers(restrictions);
            }
            return;
        }
        // Transfer flags and return slots belong to the defining file. Merge
        // deferred access checks before tracking references across files.
        std::vector<restricted_copies> deferred(context.files.size());
        for_each_file(context, worker_count, [&](std::size_t i) {
            lifetime_analysis(context, context.files[i], source(i)).bind_transfers(deferred[i]);
        });
        for (auto& local : deferred) restrictions.merge(local);
    }

    void bind_lifetimes(compilation_context& context, const source_lookup& source, std::size_t worker_count) {
        plan_deferred_results(context);
        check_references(context);
        restricted_copies restrictions;
        bind_transfers(context, source, restrictions, {}, worker_count);
        collect_erased_types(context);
        check_borrow_requirements(context, restrictions, worker_count);
    }

    void bind_lifetimes(compilation_context& context, const source_lookup& source, incremental_analysis& cache, std::optional<std::size_t>& changed) {
        // Reuse in a consumer can change transfers in the producer's file.
        if (plan_deferred_results(context)) {
            changed.reset();
            cache.extension.reset();
        }
        cache.update_lifetimes(cache.references, context, changed, [&](auto local) { check_references(context, local); });
        restricted_copies restrictions;
        // Access restrictions use expression addresses. Reconstruct them
        // instead of carrying pointers across a replaced syntax tree.
        if (cache.has_restricted_copies) {
            changed.reset();
            cache.extension.reset();
        }
        cache.update_lifetimes(cache.transfers, context, changed, [&](auto local) { bind_transfers(context, source, restrictions, local, 0); });
        cache.has_restricted_copies = !restrictions.empty();
        const auto scope = cache.lifetime_files(changed);
        collect_erased_types(context, &cache, scope);
        check_borrow_requirements(context, restrictions, cache.borrows, scope);
    }

    void check_lifetime_paths(compilation_context& context) {
        for (auto& file : context.files) lifetime_analysis(context, file).check_paths();
    }

    void check_lifetime_paths(compilation_context& context, incremental_analysis& cache, std::optional<std::size_t>& changed) {
        cache.update_lifetimes(cache.paths, context, changed, [&](auto scope) {
            if (!scope.consumer) {
                for_each_file(context, 0, [&](std::size_t i) { lifetime_analysis(context, context.files[i]).check_paths(); });
                return;
            }
            for (auto& file : context.files)
                if (scope.includes(file.scope.file_index)) lifetime_analysis(context, file).check_paths();
        });
    }
} // namespace mamba::detail
