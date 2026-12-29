#include <code_analysis/binding/field_relations.h>
#include <code_analysis/parser/syntax_children.h>

namespace mamba::detail {
    namespace {
        using enum token_kind;

        struct body_view {
            const compilation_context& context;
            const compilation_unit_result& file;
            unsigned& remaining;

            // A small helper can call another helper repeatedly. Bound the
            // total expansion as well as the depth of any one expression.
            bool enter(unsigned depth) const {
                if (!remaining || depth >= 64) return false;
                --remaining;
                return true;
            }

            bool opaque(node_id node) const {
                if (const auto* local = get<variable_declaration>(node); local && local->explicit_alias) return true;
                return get<lambda_expression>(node) || get<assembly_expression>(node) || get<control_expression>(node) ||
                    get<try_expression>(node) || get<default_argument>(node) || file.syntax.tree[node].ref_prefix;
            }

            template<class T>
            const T* get(node_id node) const { return std::get_if<T>(&file.syntax.tree[node].value); }

            node_id ungroup(node_id node) const {
                while (auto* group = get<parenthesized_expression>(node)) node = group->expression;
                return node;
            }

            node_id expression(node_id node) const {
                if (const auto* stmt = get<expression_statement>(node)) return ungroup(stmt->expression);
                return ungroup(node);
            }

            bool names(node_id node, symbol_id id) const {
                node = ungroup(node);
                return get<name_expression>(node) && file.symbol_for(node) == id;
            }

            bool integer_literal(node_id node, std::uint64_t n) const {
                const auto* literal = get<literal_expression>(ungroup(node));
                const auto* value = literal ? std::get_if<std::uint64_t>(&literal->value) : nullptr;
                return value && *value == n;
            }

            type_symbol type(node_id node) const {
                const auto* value = file.expression_for(node);
                return value ? value->type : type_symbol::error;
            }

            const function_symbol* direct(node_id node) const {
                const auto* call = get<call_expression>(node);
                const auto id = file.symbol_for(node);
                if (!call || !id || call->invoke_value || call->defaults_used || call->read_modify_write) return nullptr;
                const auto* fn = std::get_if<function_symbol>(&context[*id].value);
                if (!fn || fn->virtual_slot || fn->parameters.size() != call->arguments.size() || !fn->is_noexcept()) return nullptr;
                const auto& decl = context.function_syntax(*id);
                if (decl.external() || !decl.body() || decl.has_constant_parameters() || decl.resumable() || decl.contracts.constant_time ||
                    decl.result_reference != borrow_kind::none || decl.dynamic_dispatch || !decl.contracts.conditions.empty()) return nullptr;
                return fn;
            }

            const block_statement* block(symbol_id id) const {
                const auto* root = context.function_syntax(id).body();
                return root ? std::get_if<block_statement>(&context.files[id.file_index].syntax.tree[*root].value) : nullptr;
            }
        };

        // The fast edge requires used < limit. The field identities come from
        // the resolved comparison, including transparent accessor calls.
        struct field_pair {
            std::size_t used;
            std::size_t limit;
            type_symbol type;
        };

        struct receiver_body : body_view {
            symbol_id self;
            type_symbol owner;

            std::optional<std::size_t> field(node_id node) const {
                node = ungroup(node);
                const auto* value = file.expression_for(node);
                if (!get<qualified_name_expression>(node) || file.symbol_for(node) != self || !value || !value->operation ||
                    value->operation->operation != dot || value->operation->bit_projection() || value->operation->operand_type != owner) return {};
                return value->operation->field_index;
            }

            std::optional<std::size_t> projection(node_id node) const {
                node = ungroup(node);
                if (auto index = field(node)) return index;
                const auto* fn = direct(node);
                if (!fn || fn->parameters.size() != 1 || !names(get<call_expression>(node)->arguments.front(), self)) return {};
                const auto id = *file.symbol_for(node);
                const auto* body = block(id);
                if (!body || body->statements.empty() || !context.function_syntax(id).has_receiver()) return {};
                receiver_body getter{{context, context.files[id.file_index], remaining}, fn->parameters.front(), owner};
                const auto* ret = getter.get<return_statement>(body->statements.back());
                if (!ret || !ret->expression || getter.type(*ret->expression) != fn->return_type) return {};
                for (auto stmt : std::span(body->statements).first(body->statements.size() - 1))
                    if (!getter.no_exit_or_write(stmt, getter.self)) return {};
                return getter.field(*ret->expression);
            }

            bool reads_by_value(node_id node, const function_symbol* fn, std::size_t index) const {
                if (!fn) return !file.symbol_for(node) && context.declarations.span_pointer(type(node)) != type_symbol::error;
                const auto& parameter = std::get<parameter_symbol>(context[fn->parameters[index]].value);
                // Allocator operations borrow the allocator itself. All other
                // field references could give the callee access to storage.
                return !parameter.by_address() || (index == 0 && fn->allocation != allocation_effect::none);
            }

            // The object is fresh and has never been published. Check every
            // use of its handle, including transitive receiver calls. Calls on
            // unrelated values cannot reach it. A projection may be read by
            // value, but taking its address would invalidate that reasoning.
            bool preserves(node_id node, field_pair pair, unsigned depth = 0) const {
                if (!enter(depth) || opaque(node)) return false;
                const auto& syntax = file.syntax.tree[node];
                if (syntax.move_prefix && file.symbol_for(node) == self) return false;
                if (const auto* unary = get<unary_expression>(node); unary && unary->operation == ampersand &&
                    !get<subscript_expression>(ungroup(unary->operand))) return false;
                if (const auto* assignment = get<assignment_expression>(node)) {
                    const auto index = field(assignment->target);
                    if (index == pair.used || index == pair.limit || assignment->overloaded_compound()) return false;
                    if (!index && !get<name_expression>(assignment->target)) return false;
                }
                if (const auto* call = get<call_expression>(node)) {
                    const auto* fn = direct(node);
                    for (std::size_t i = 0; i < call->arguments.size(); ++i) {
                        const auto arg = call->arguments[i];
                        if (names(arg, self)) {
                            if (i || !fn) return false;
                            const auto id = *file.symbol_for(node);
                            const auto& decl = context.function_syntax(id);
                            if (!decl.has_receiver() || decl.extension) return false;
                            receiver_body helper{{context, context.files[id.file_index], remaining}, fn->parameters.front(), owner};
                            if (!helper.preserves(*decl.body(), pair, depth + 1)) return false;
                        } else {
                            // The bundled vector borrows its separate reentrancy
                            // flag during allocation. Keep proving the capacity
                            // postcondition from every path in the method.
                            if (file.syntax.tree[arg].ref_prefix && context.vector_source == self.file_index &&
                                type(arg) == type_symbol::boolean) {
                                const auto index = field(arg);
                                if (index && index != pair.used && index != pair.limit) continue;
                            }
                            if (field(arg) && !reads_by_value(node, fn, i)) return false;
                            if (!preserves(arg, pair, depth + 1)) return false;
                        }
                    }
                    return true;
                }
                if (file.symbol_for(node) == self) return field(node).has_value();
                bool valid = true;
                visit_children(syntax.value, [&](node_id child) {
                    if (valid) valid = preserves(child, pair, depth + 1);
                });
                return valid;
            }

            // At a join every continuing path must establish the lower bound.
            // Early returns discharge their own obligation at the return site.
            bool establishes(node_id node, field_pair pair, symbol_id input, bool& bounded) const {
                if (const auto* seq = get<block_statement>(node)) {
                    for (const auto stmt : seq->statements)
                        if (!establishes(stmt, pair, input, bounded)) return false;
                    return true;
                }
                if (const auto* ret = get<return_statement>(node)) return bounded && !ret->expression;
                if (const auto* branch = get<if_statement>(node)) {
                    if (!preserves(branch->condition, pair) || !no_exit_or_write(branch->condition, input)) return false;
                    bool yes = bounded, no = bounded;
                    if (const auto* test = get<binary_expression>(ungroup(branch->condition))) {
                        if (names(test->left, input) && projection(test->right) == pair.limit) {
                            yes |= test->operation == less_equals || test->operation == less;
                            no |= test->operation == greater || test->operation == greater_equals;
                        } else if (names(test->right, input) && projection(test->left) == pair.limit) {
                            yes |= test->operation == greater_equals || test->operation == greater;
                            no |= test->operation == less || test->operation == less_equals;
                        }
                    }
                    if (!establishes(branch->then_branch, pair, input, yes)) return false;
                    if (branch->else_branch && !establishes(*branch->else_branch, pair, input, no)) return false;
                    bounded = yes && no;
                    return true;
                }
                if (const auto* set = get<assignment_expression>(expression(node)); set && field(set->target) == pair.limit) {
                    if (set->operation != equals || !names(set->value, input)) return false;
                    bounded = true;
                    return true;
                }
                // Do not overlook a return hidden inside a loop or a match.
                if (!get<variable_declaration>(node) && !get<expression_statement>(node) && !get<for_statement>(node)) return false;
                return preserves(node, pair) && no_exit_or_write(node, input);
            }

            bool no_exit_or_write(node_id node, symbol_id input, unsigned depth = 0) const {
                if (!enter(depth)) return false;
                if (get<return_statement>(node) || get<control_expression>(node) || get<lambda_expression>(node)) return false;
                if (const auto* set = get<assignment_expression>(node); set && names(set->target, input)) return false;
                if (const auto* call = get<call_expression>(node)) {
                    for (std::size_t i = 0; i < call->arguments.size(); ++i) {
                        const auto arg = call->arguments[i];
                        if (names(arg, input) && !reads_by_value(node, direct(node), i)) return false;
                        if (!no_exit_or_write(arg, input, depth + 1)) return false;
                    }
                    return true;
                }
                bool valid = true;
                visit_children(file.syntax.tree[node].value, [&](node_id child) {
                    if (valid) valid = no_exit_or_write(child, input, depth + 1);
                });
                return valid;
            }

            std::optional<field_pair> transition(const block_statement& body, const if_statement& guard) const {
                const auto* test = get<binary_expression>(ungroup(guard.condition));
                if (!test || (test->operation != double_equals && test->operation != greater_equals)) return {};
                auto used = projection(test->left);
                const auto limit = projection(test->right);
                // An immutable snapshot of the count may feed both the
                // capacity test and the update after construction.
                std::optional<symbol_id> snapshot;
                if (!used && context.vector_source == self.file_index) {
                    snapshot = file.symbol_for(ungroup(test->left));
                    if (!snapshot || !names(test->left, *snapshot)) return {};
                    const auto* local = std::get_if<variable_symbol>(&context[*snapshot].value);
                    if (!local || local->reassigned || local->alias() || !local->read_only) return {};
                    for (auto stmt : body.statements) {
                        if (get<if_statement>(stmt) == &guard) break;
                        if (stmt.index != local->declaration.index) continue;
                        const auto* decl = get<variable_declaration>(stmt);
                        if (decl && type(decl->initializer) == type(test->left)) used = projection(decl->initializer);
                        break;
                    }
                }
                const auto scalar = type(test->left);
                if (!used || !limit || used == limit || !is_integer(scalar) || scalar != type(test->right)) return {};
                const field_pair pair{*used, *limit, scalar};
                bool after = false, advanced = false;
                for (const auto stmt : body.statements) {
                    if (get<if_statement>(stmt) == &guard) {
                        if (!preserves(guard.condition, pair) || (guard.else_branch && !preserves(*guard.else_branch, pair))) return {};
                        after = true;
                        continue;
                    }
                    if (const auto* set = get<assignment_expression>(expression(stmt)); set && field(set->target) == used) {
                        if (!after || advanced) return {};
                        if (set->operation == plus_equals) {
                            if (!integer_literal(set->value, 1)) return {};
                        } else {
                            const auto* add = get<binary_expression>(ungroup(set->value));
                            if (!snapshot || set->operation != equals || !add || add->operation != plus ||
                                !names(add->left, *snapshot) || !integer_literal(add->right, 1) || type(set->value) != scalar) return {};
                        }
                        advanced = true;
                    } else if (!preserves(stmt, pair)) return {};
                }
                return advanced ? std::optional{pair} : std::nullopt;
            }
        };

        struct counted_region : body_view {
            symbol_id counter;
            std::optional<symbol_id> count;
            type_symbol domain;
            std::uint64_t constant_count = 0;

            bool names_count(node_id node) const { return count && names(node, *count); }

            // The induction variable and the captured trip count must stay
            // independent of all writes, including ref arguments and closures.
            bool independent(node_id node, symbol_id object, std::optional<node_id> allowed, unsigned depth = 0) const {
                if (!enter(depth)) return false;
                const auto& syntax = file.syntax.tree[node];
                if (opaque(node) || syntax.move_prefix) return false;
                if (file.symbol_for(node) == object) return allowed && allowed->index == node.index;
                if (const auto* set = get<assignment_expression>(node)) {
                    if (names(set->target, counter) || names_count(set->target) || set->overloaded_compound()) return false;
                }
                if (const auto* unary = get<unary_expression>(node); unary && unary->operation == ampersand) return false;
                if (const auto* call = get<call_expression>(node)) {
                    for (auto arg : call->arguments) {
                        if (names_count(arg) || names(arg, counter)) {
                            const auto* fn = direct(node);
                            if (!fn) return false;
                            for (auto param : fn->parameters)
                                if (std::get<parameter_symbol>(context[param].value).by_address()) return false;
                        }
                        if (!independent(arg, object, allowed, depth + 1)) return false;
                    }
                    return true;
                }
                bool valid = true;
                visit_children(syntax.value, [&](node_id child) {
                    if (valid) valid = independent(child, object, allowed, depth + 1);
                });
                return valid;
            }

            static bool starts_at_zero(const body_view& caller, node_id node, type_symbol owner, field_pair pair, unsigned depth = 0) {
                const auto& [context, file, remaining] = caller;
                const auto* fn = caller.direct(node);
                if (!fn || fn->return_type != owner || depth >= 8) return false;
                const auto id = *file.symbol_for(node);
                const auto* ctor = caller.block(id);
                if (context.function_syntax(id).constructor == constructor_kind::none || !ctor || ctor->statements.size() < 2) return false;
                const auto& source = context.files[id.file_index];
                const auto self = source.symbol_for(ctor->statements.front());
                if (!self) return false;
                receiver_body init{{context, source, remaining}, *self, owner};
                const auto* local = init.get<variable_declaration>(ctor->statements.front());
                const auto* ret = init.get<return_statement>(ctor->statements.back());
                if (!local || !ret || !ret->expression || !init.names(*ret->expression, *self)) return false;
                const auto* create = init.get<call_expression>(local->initializer);
                if (!create) return false;
                bool zero = false;
                if (!create->assemble_fields) {
                    zero = starts_at_zero(init, local->initializer, owner, pair, depth + 1);
                    if (!zero) return false;
                }
                for (auto stmt : std::span(ctor->statements).subspan(1, ctor->statements.size() - 2)) {
                    if (const auto* set = init.get<assignment_expression>(init.expression(stmt))) {
                        const auto index = init.field(set->target);
                        if (!index || set->operation != equals || !init.preserves(set->value, pair)) return false;
                        if (index == pair.used) zero = init.integer_literal(set->value, 0);
                    } else if (!init.preserves(stmt, pair) || !init.no_exit_or_write(stmt, *self)) return false;
                }
                return zero;
            }

            bool establishes_limit(node_id site, symbol_id object, type_symbol owner, field_pair pair) const {
                const auto* fn = direct(site);
                if (!fn || fn->parameters.size() != 2) return false;
                const auto& args = get<call_expression>(site)->arguments;
                const auto& input = std::get<parameter_symbol>(context[fn->parameters[1]].value);
                if (input.type != pair.type || input.by_address() || !names(args[0], object)) return false;
                auto value = ungroup(args[1]);
                if (const auto* cast = get<unary_expression>(value)) {
                    if (cast->operation != open_parenthesis || cast->cast != cast_kind::convert || type(value) != pair.type) return false;
                    value = ungroup(cast->operand);
                }
                // Only positive counts enter the loop. Their entire domain
                // must survive the conversion to the field's integer type.
                if (count) {
                    if (!names_count(value) || integer_width(domain) - !is_unsigned_integer(domain) >
                        integer_width(pair.type) - !is_unsigned_integer(pair.type)) return false;
                } else {
                    const auto maximum = integer_limit(pair.type, "max_value");
                    const auto source = integer_limit(type(value), "max_value");
                    if (!maximum || !source || constant_count > maximum->magnitude || constant_count > source->magnitude ||
                        !integer_literal(value, constant_count)) return false;
                }
                const auto id = *file.symbol_for(site);
                const auto& decl = context.function_syntax(id);
                if (!decl.has_receiver() || decl.extension) return false;
                receiver_body setter{{context, context.files[id.file_index], remaining}, fn->parameters.front(), owner};
                bool bounded = false;
                return setter.establishes(*decl.body(), pair, fn->parameters[1], bounded) && bounded;
            }

            bool proven(std::span<const node_id> prefix, node_id work, node_id receiver, field_pair pair) const {
                const auto object = file.symbol_for(receiver);
                if (!object || !get<name_expression>(receiver)) return false;
                const auto* local = std::get_if<variable_symbol>(&context[*object].value);
                if (!local || !local->read_only || local->alias() || local->reassigned || !independent(work, *object, receiver)) return false;
                const auto owner = type(receiver);
                const auto& record = context.declarations.native_definition(owner);
                if (record.hierarchy() || record.erased() || pair.used >= record.access.size() || pair.limit >= record.access.size() ||
                    reference_field(record.access[pair.used]) || reference_field(record.access[pair.limit])) return false;
                bool fresh = false, bounded = false;
                const auto* local_count = count ? std::get_if<variable_symbol>(&context[*count].value) : nullptr;
                if (local_count && std::ranges::none_of(prefix, [&](auto stmt) { return stmt.index == local_count->declaration.index; })) return false;
                for (auto stmt : prefix) {
                    if (stmt.index == local->declaration.index) {
                        const auto* binding = get<variable_declaration>(stmt);
                        if (!binding || !independent(binding->initializer, *object, {}) || !starts_at_zero(*this, binding->initializer, owner, pair)) return false;
                        fresh = true;
                        continue;
                    }
                    if (fresh && !bounded && establishes_limit(expression(stmt), *object, owner, pair)) {
                        bounded = true;
                        continue;
                    }
                    if (!independent(stmt, *object, {})) return false;
                }
                return bounded;
            }

            void inspect(std::span<const node_id> prefix, node_id work, node_id stmt, std::vector<field_relations>& result) const {
                // Only descend through single-execution edges. A nested loop
                // would multiply the effect even if it had one syntactic call.
                if (const auto* body = get<block_statement>(stmt)) {
                    for (auto child : body->statements) inspect(prefix, work, child, result);
                    return;
                }
                if (const auto* branch = get<if_statement>(stmt)) {
                    inspect(prefix, work, branch->then_branch, result);
                    if (branch->else_branch) inspect(prefix, work, *branch->else_branch, result);
                    return;
                }
                const auto site = expression(stmt);
                const auto* fn = direct(site);
                if (!fn || fn->parameters.empty()) return;
                const auto receiver = get<call_expression>(site)->arguments.front();
                const auto owner = type(receiver);
                if (!is_class_type(owner)) return;
                const auto id = *file.symbol_for(site);
                const auto* body = block(id);
                const auto& decl = context.function_syntax(id);
                if (!body || !decl.has_receiver() || decl.extension) return;
                receiver_body method{{context, context.files[id.file_index], remaining}, fn->parameters.front(), owner};
                for (auto op : body->statements) {
                    const auto* guard = method.get<if_statement>(op);
                    if (!guard) continue;
                    const auto pair = method.transition(*body, *guard);
                    if (!pair || !proven(prefix, work, receiver, *pair)) continue;
                    const auto condition = method.ungroup(guard->condition).index;
                    result[counter.file_index].false_at_call.emplace(site.index, condition);
                    result[id.file_index].conditions.insert(condition);
                    return;
                }
            }
        };

        std::optional<counted_region> induction(const body_view& body, const for_statement& loop) {
            const auto* init = body.get<variable_declaration>(loop.initializer);
            const auto* test = body.get<binary_expression>(body.ungroup(loop.condition));
            const auto* step = body.get<assignment_expression>(loop.update);
            if (!init || !test || !step || loop.last_iteration || test->operation != less || step->operation != plus_equals ||
                !body.integer_literal(init->initializer, 0) || !body.integer_literal(step->value, 1)) return {};
            const auto counter = body.file.symbol_for(loop.initializer);
            const auto count = body.file.symbol_for(body.ungroup(test->right));
            if (!counter || !body.names(test->left, *counter) || !body.names(step->target, *counter)) return {};
            const auto domain = body.type(test->left);
            if (!is_integer(domain) || domain != body.type(test->right) || integer_width(domain) > 64) return {};
            if (!count) {
                const auto* literal = body.get<literal_expression>(body.ungroup(test->right));
                const auto* n = literal ? std::get_if<std::uint64_t>(&literal->value) : nullptr;
                const auto maximum = integer_limit(domain, "max_value");
                if (!n || !*n || !maximum || *n > maximum->magnitude) return {};
                return counted_region{body, *counter, {}, domain, *n};
            }
            if (!body.names(test->right, *count)) return {};
            const auto& symbol = body.context[*count];
            const auto* param = std::get_if<parameter_symbol>(&symbol.value);
            const auto* local = std::get_if<variable_symbol>(&symbol.value);
            if (!(param && !param->by_address()) && !(local && local->read_only && !local->alias() && !local->reassigned)) return {};
            return counted_region{body, *counter, count, domain};
        }

        // Each execution of an inner block must create and reserve its own
        // receiver. Never include the enclosing loop's prefix in its proof.
        void inspect_block(const body_view& body, const block_statement& block, std::vector<field_relations>& result, unsigned depth) {
            if (!body.enter(depth)) return;
            const std::span statements(block.statements);
            for (std::size_t i = 0; i < statements.size(); ++i) {
                const auto* loop = body.get<for_statement>(statements[i]);
                if (!loop) continue;
                // Initially used = i = 0. At most one unit advance, possibly
                // skipped, preserves used <= i on the backedge. Thus at the
                // call used <= i < count <= limit, also excluding overflow.
                if (auto region = induction(body, *loop)) {
                    // In a nested block an outer parameter might already be
                    // aliased. A local trip count must be declared in this
                    // prefix (checked in proven), and a literal cannot change.
                    if (!depth || !region->count || std::holds_alternative<variable_symbol>(body.context[*region->count].value))
                        region->inspect(statements.first(i), loop->body, loop->body, result);
                }
                if (const auto* nested = body.get<block_statement>(loop->body)) inspect_block(body, *nested, result, depth + 1);
            }
        }
    }

    std::vector<field_relations> infer_field_relations(const compilation_context& context) {
        std::vector<field_relations> result(context.files.size());
        for (const auto& [name, id] : context.functions) {
            const auto& decl = context.function_syntax(id);
            if (!decl.body() || !decl.patterns.empty() || decl.has_constant_parameters() || decl.contracts.constant_time || decl.resumable()) continue;
            unsigned remaining = 16384;
            body_view body{context, context.files[id.file_index], remaining};
            if (const auto* block = body.block(id)) inspect_block(body, *block, result, 0);
        }
        if (std::ranges::none_of(result, [](const auto& file) { return !file.false_at_call.empty(); })) result.clear();
        return result;
    }
}
