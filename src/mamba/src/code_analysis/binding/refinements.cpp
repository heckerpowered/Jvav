#include <code_analysis/binding/semantics.h>

#include <algorithm>

namespace mamba::detail {
    namespace {
        using enum token_kind;

        class presence_analysis {
            const compilation_context& context;
            const compilation_unit_result& file;
            std::string_view source;
            std::span<const syntax_node> nodes;
            std::set<std::size_t> exposed;
            std::vector<member_range> loops;
            std::size_t first;
            std::set<std::size_t> reads;
            std::map<std::size_t, node_id>& type_tests;
            std::set<std::size_t> preserve;
            std::set<std::size_t> cast_inputs;

            node_id ungroup(node_id node) const {
                while (auto* group = std::get_if<parenthesized_expression>(&nodes[node.index].value)) node = group->expression;
                return node;
            }

            // This pass precedes type checking. A named alias may therefore
            // not yet have its final borrowed_from link.
            std::optional<symbol_id> origin(node_id node) const {
                node = ungroup(node);
                auto id = file.symbol_for(node);
                while (id && id->file_index == file.scope.file_index) {
                    const auto* var = std::get_if<variable_symbol>(&context[*id].value);
                    if (!var || var->declaration.index >= node.index) break;
                    const auto& decl = std::get<variable_declaration>(nodes[var->declaration.index].value);
                    if (!decl.explicit_alias) break;
                    node = ungroup(decl.initializer);
                    if (!std::holds_alternative<name_expression>(nodes[node.index].value)) break;
                    id = file.symbol_for(node);
                }
                return id;
            }

            // This pass precedes binding. Only use operands already known to
            // supply a value and incapable of changing the slot being tested.
            bool plain_value(node_id node) const {
                node = ungroup(node);
                if (std::holds_alternative<literal_expression>(nodes[node.index].value)) return true;
                if (!std::holds_alternative<name_expression>(nodes[node.index].value)) return false;
                const auto id = file.symbol_for(node);
                if (!id) return false;
                const auto& symbol = context[*id].value;
                auto type = type_symbol::error;
                if (const auto* param = std::get_if<parameter_symbol>(&symbol)) type = param->type;
                if (const auto* var = std::get_if<variable_symbol>(&symbol)) type = var->type.value_or(type_symbol::error);
                return type != type_symbol::error && type != type_symbol::null_pointer && !is_optional(type);
            }

            bool presence_test(node_id node) const {
                const auto* path = std::get_if<qualified_name_expression>(&nodes[node.index].value);
                return path && path->qualifier.length && path->member.text(source) == "has_value";
            }

            void mark(node_id subject, node_id witness, node_id through, std::size_t begin, node_id end, std::optional<node_id> predicate = {}) {
                subject = ungroup(subject);
                if (!std::holds_alternative<name_expression>(nodes[subject.index].value) && !presence_test(subject)) return;
                const auto id = file.symbol_for(subject);
                const auto slot = origin(subject);
                if (!id || !slot) return;
                const auto& symbol = context[*slot].value;
                const auto* variable = std::get_if<variable_symbol>(&symbol);
                const auto* parameter = std::get_if<parameter_symbol>(&symbol);
                if (!variable && !parameter) return;
                const bool alias = variable && slot->file_index == file.scope.file_index &&
                    std::get<variable_declaration>(nodes[variable->declaration.index].value).explicit_alias;
                const bool stable = variable ? variable->read_only && !alias : !parameter->reference && parameter->borrow != borrow_kind::mut;
                if (variable && !stable && (slot->file_index != file.scope.file_index || variable->declaration.index < first)) return;
                const bool shared = !stable && (parameter || alias || exposed.contains(slot->index));
                auto invalidates = [&](std::size_t i) {
                    const auto& value = nodes[i].value;
                    if (const auto* a = std::get_if<assignment_expression>(&value)) {
                        const auto target = ungroup(a->target);
                        if (!std::holds_alternative<name_expression>(nodes[target.index].value)) return shared;
                        if (origin(target) == slot) return true;
                        if (shared) {
                            const auto other = file.symbol_for(target);
                            if (other) {
                                const auto* p = std::get_if<parameter_symbol>(&context[*other].value);
                                if (p && p->reference) return true;
                            }
                        }
                    }
                    if (const auto* op = std::get_if<unary_expression>(&value); op && op->operation == ampersand && origin(op->operand) == slot) return true;
                    return shared && std::holds_alternative<call_expression>(value);
                };

                // A test on the left of && is already true when its right
                // operand runs. A write on the right cancels that fact before
                // the branch. The same applies to a non-exiting then branch.
                for (auto i = witness.index + 1; i <= through.index; ++i) if (invalidates(i)) return;
                auto limit = end.index + 1;
                if (!stable) {
                    // A write late in an iteration may precede an early read
                    // on the next iteration. Tests in the loop are re-evaluated.
                    for (const auto& loop : loops) {
                        if (loop.first < begin || loop.first >= limit) continue;
                        for (auto i = loop.first; i <= loop.root.index; ++i) {
                            if (!invalidates(i)) continue;
                            limit = loop.first;
                            break;
                        }
                    }
                }
                for (std::size_t i = begin; i < limit; ++i) {
                    if (invalidates(i)) break;
                    const auto& value = nodes[i].value;
                    if (!predicate && std::holds_alternative<call_expression>(value)) {
                        const auto callee = file.indirect_calls.find(i);
                        if (callee != file.indirect_calls.end() && callee->second.binding == id) reads.insert(i);
                    }
                    if (file.symbol_for({ i }) == id && (std::holds_alternative<name_expression>(value) ||
                        std::holds_alternative<qualified_name_expression>(value))) {
                        if (predicate) type_tests.try_emplace(i, *predicate);
                        else reads.insert(i);
                    }
                }
            }

            void assume(node_id condition, bool truth, std::size_t begin, node_id end, std::optional<node_id> through = {}) {
                const auto witness = ungroup(condition);
                const auto last = through.value_or(condition);
                const auto& value = nodes[witness.index].value;
                if (const auto* op = std::get_if<unary_expression>(&value); op && op->operation == bang)
                    return assume(op->operand, !truth, begin, end, last);
                if (const auto* op = std::get_if<unary_expression>(&value); op &&
                    op->cast == (truth ? cast_kind::test : cast_kind::negated_test)) {
                    mark(op->operand, witness, last, begin, end, witness);
                    return;
                }
                if (truth && presence_test(witness)) return mark(witness, witness, last, begin, end);
                const auto* op = std::get_if<binary_expression>(&value);
                if (!op) return;
                if (op->operation == (truth ? double_ampersand : double_pipe)) {
                    assume(op->left, truth, begin, end, last);
                    assume(op->right, truth, begin, end, last);
                } else if (op->operation == (truth ? double_equals : bang_equals)) {
                    // Only a comparison of the slot itself proves presence.
                    // Comparing x.has_value with false proves the opposite.
                    auto check = [&](node_id slot, node_id other) {
                        if (std::holds_alternative<name_expression>(nodes[ungroup(slot).index].value) && plain_value(other))
                            mark(slot, witness, last, begin, end);
                    };
                    check(op->left, op->right);
                    check(op->right, op->left);
                } else if (op->operation == (truth ? bang_equals : double_equals)) {
                    if (std::holds_alternative<null_expression>(nodes[ungroup(op->right).index].value)) mark(op->left, witness, last, begin, end);
                    if (std::holds_alternative<null_expression>(nodes[ungroup(op->left).index].value)) mark(op->right, witness, last, begin, end);
                }
            }

            bool exits(node_id statement) const {
                const auto& value = nodes[statement.index].value;
                if (const auto* block = std::get_if<block_statement>(&value))
                    return !block->statements.empty() && exits(block->statements.back());
                return std::holds_alternative<return_statement>(value) || std::holds_alternative<throw_statement>(value) ||
                    std::holds_alternative<break_statement>(value) || std::holds_alternative<continue_statement>(value);
            }

            void after_statement(node_id statement, node_id end) {
                const auto& value = nodes[statement.index].value;
                if (const auto* branch = std::get_if<if_statement>(&value)) {
                    if (exits(branch->then_branch) && !branch->else_branch)
                        assume(branch->condition, false, statement.index + 1, end);
                    if (branch->else_branch && exits(*branch->else_branch))
                        assume(branch->condition, true, statement.index + 1, end, branch->then_branch);
                }
                auto root = statement;
                if (const auto* expr = std::get_if<expression_statement>(&value)) root = expr->expression;
                if (const auto* decl = std::get_if<variable_declaration>(&value)) root = decl->initializer;
                root = ungroup(root);
                if (const auto* op = std::get_if<binary_expression>(&nodes[root.index].value); op && op->operation == coalesce) {
                    const auto* fallback = std::get_if<control_expression>(&nodes[ungroup(op->right).index].value);
                    if (fallback && fallback->kind == control_kind::transfer)
                        mark(op->left, root, statement, statement.index + 1, end);
                }
                if (const auto* op = std::get_if<unary_expression>(&nodes[root.index].value); op && op->operation == unwrap)
                    mark(op->operand, root, statement, statement.index + 1, end);
            }

        public:
            presence_analysis(const file_semantics& target, std::span<const syntax_node> nodes, std::size_t first, std::map<std::size_t, node_id>& type_tests) :
                context(target.context), file(target.file), source(target.source), nodes(nodes), first(first), type_tests(type_tests) {}

            std::set<std::size_t> run(node_id through) {
                bool can_narrow = !type_tests.empty();
                auto expose = [&](node_id argument) {
                    if (const auto id = origin(argument)) exposed.insert(id->index);
                };
                for (auto i = first; i <= through.index; ++i) {
                    const auto& value = nodes[i].value;
                    if (nodes[i].ref_prefix) expose({ i });
                    if (const auto* op = std::get_if<unary_expression>(&value)) {
                        if (op->operation == ampersand) expose(op->operand);
                        if (op->operation == unwrap) can_narrow = true;
                    }
                    if (const auto* op = std::get_if<binary_expression>(&value); op &&
                        (op->operation == double_ampersand || op->operation == double_pipe || op->operation == coalesce))
                        can_narrow = true;
                    if (std::holds_alternative<if_statement>(value) || std::holds_alternative<match_statement>(value)) can_narrow = true;
                    if (const auto* decl = std::get_if<variable_declaration>(&value); decl && decl->explicit_alias) expose(decl->initializer);
                    if (std::holds_alternative<while_statement>(value) || std::holds_alternative<do_while_statement>(value) ||
                        std::holds_alternative<for_statement>(value)) {
                        auto start = i;
                        while (start > first && nodes[start - 1].span.offset >= nodes[i].span.offset) --start;
                        loops.push_back({ start, { i } });
                    }
                }
                // Straight-line bodies without an unwrap never introduce a
                // presence assumption. They need no invalidation pass.
                if (!can_narrow && loops.empty()) return {};
                for (std::size_t i = first; i <= through.index; ++i) {
                    const auto& value = nodes[i].value;
                    // 'ref x' passes the slot itself. Its type is fixed even
                    // when a read of x could use the narrowed payload.
                    if (nodes[i].ref_prefix) {
                        const auto input = ungroup({ i });
                        if (std::holds_alternative<name_expression>(nodes[input.index].value)) preserve.insert(input.index);
                    }
                    if (const auto* branch = std::get_if<if_statement>(&value)) {
                        assume(branch->condition, true, branch->condition.index + 1, branch->then_branch);
                        if (branch->else_branch) assume(branch->condition, false, branch->then_branch.index + 1, *branch->else_branch);
                    } else if (const auto* block = std::get_if<block_statement>(&value)) {
                        for (const auto statement : block->statements) after_statement(statement, { i });
                    } else if (const auto* loop = std::get_if<while_statement>(&value)) {
                        assume(loop->condition, true, loop->condition.index + 1, loop->body);
                    } else if (const auto* loop = std::get_if<for_statement>(&value)) {
                        assume(loop->condition, true, loop->update.index + 1, loop->body);
                    } else if (const auto* choice = std::get_if<match_statement>(&value); choice && choice->arms.size() == 1 &&
                               choice->arms[0].tests.size() == 1 && !choice->arms[0].guard) {
                        const auto& arm = choice->arms[0];
                        const auto test = arm.tests[0];
                        assume(test, true, test.index + 1, arm.body);
                        if (choice->fallback) assume(test, false, arm.body.index + 1, *choice->fallback);
                    } else if (const auto* op = std::get_if<binary_expression>(&value)) {
                        if (op->operation == double_ampersand || op->operation == double_pipe)
                            assume(op->left, op->operation == double_ampersand, op->left.index + 1, op->right);
                        if (op->operation == coalesce) preserve.insert(ungroup(op->left).index);
                        if (op->operation == double_equals || op->operation == bang_equals) {
                            if (std::holds_alternative<null_expression>(nodes[ungroup(op->right).index].value)) preserve.insert(ungroup(op->left).index);
                            if (std::holds_alternative<null_expression>(nodes[ungroup(op->left).index].value)) preserve.insert(ungroup(op->right).index);
                        }
                    } else if (const auto* op = std::get_if<unary_expression>(&value)) {
                        if (op->operation == open_parenthesis) cast_inputs.insert(ungroup(op->operand).index);
                        if (op->operation == ampersand || op->operation == unwrap || op->operation == safe_unwrap)
                            preserve.insert(ungroup(op->operand).index);
                    } else if (const auto* a = std::get_if<assignment_expression>(&value)) {
                        preserve.insert(a->target.index);
                    }
                }
                for (auto index : cast_inputs) type_tests.erase(index);
                for (auto index : preserve) {
                    // Operators such as ?: preserve the optional result of
                    // a call. They do not invalidate a proof about the callee.
                    if (!file.indirect_calls.contains(index)) reads.erase(index);
                    type_tests.erase(index);
                }
                return std::move(reads);
            }
        };
    }

    std::set<std::size_t> present_reads(const file_semantics& target, std::span<const syntax_node> nodes, std::size_t first, node_id through, std::map<std::size_t, node_id>& type_tests) {
        return presence_analysis(target, nodes, first, type_tests).run(through);
    }
} // namespace mamba::detail
