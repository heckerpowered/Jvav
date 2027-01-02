#include "file_conditions.h"

#include <code_analysis/parser/syntax_children.h>
#include <messages.h>

#include <algorithm>
#include <map>
#include <set>

namespace mamba::detail {
    file_condition_checks::file_condition_checks(const compilation_context& context) {
        constexpr std::string_view prefix = "std.io.filesystem.file$";
        for (auto it = context.functions.lower_bound(prefix); it != context.functions.end() && it->first.starts_with(prefix); ++it) {
            const auto qualified = std::string_view(context[it->second].name);
            if (!qualified.starts_with(prefix)) continue;
            const auto name = qualified.substr(prefix.size());
            const bool check = name == "exists";
            if (check || name == "read_text" || name == "read_bytes" || name == "write_text" || name == "write_bytes" ||
                name == "append_text" || name == "append_bytes" || name == "open" || name == "open_write" ||
                name == "open_random" || name == "create" || name == "overwrite" || name == "append" || name == "remove")
                operations.push_back({it->second, check});
        }
    }

    namespace {
        struct path_identity {
            std::optional<symbol_id> symbol;
            std::optional<std::string> literal;
            bool operator==(const path_identity&) const = default;
        };
        struct checked_path { path_identity path; node_id check; };

        class file_conditions {
            const compilation_context& context;
            compilation_unit_result& file;
            const syntax_tree& tree;
            std::map<std::size_t, bool> calls;
            std::set<std::size_t> reported;
            std::set<std::size_t> unreachable;
            // Deliberately bounded. Deep aliases and complex predicates lose
            // precision instead of adding work to interactive diagnostics.
            static constexpr std::size_t limit = 32;
            using checks_type = std::shared_ptr<const std::vector<checked_path>>;

            std::optional<node_id> initializer(node_id node) const {
                const auto id = file.symbol_for(node);
                if (!id) return {};
                const auto* variable = std::get_if<variable_symbol>(&context[*id].value);
                if (!variable || !variable->read_only || variable->reassigned || variable->borrowed_field) return {};
                const auto& owner = context.files[id->file_index];
                // Node IDs below always belong to this syntax tree.
                if (&owner != &file) return {};
                const auto* declaration = std::get_if<variable_declaration>(&tree[variable->declaration].value);
                if (!declaration || declaration->explicit_alias) return {};
                return declaration->initializer;
            }

            std::optional<path_identity> path(node_id node, std::size_t depth = 0) const {
                if (depth == limit) return {};
                const auto& syntax = tree[node].value;
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return path(group->expression, depth + 1);
                const auto* value = file.expression_for(node);
                if (value) {
                    if (const auto* text = std::get_if<constant_string>(&value->constant); text && *text)
                        return path_identity{{}, **text};
                }
                if (!std::holds_alternative<name_expression>(syntax)) return {};
                if (const auto input = initializer(node)) {
                    if (const auto identity = path(*input, depth + 1)) return identity;
                }
                const auto id = file.symbol_for(node);
                if (!id) return {};
                const auto& symbol = context[*id];
                if (const auto* variable = std::get_if<variable_symbol>(&symbol.value)) {
                    if (!variable->read_only || variable->reassigned || variable->alias()) return {};
                } else if (const auto* parameter = std::get_if<parameter_symbol>(&symbol.value)) {
                    if (parameter->borrow != borrow_kind::none || parameter->reference) return {};
                } else return {};
                return path_identity{*id, {}};
            }

            void facts(node_id node, bool truth, std::vector<checked_path>& result, std::size_t depth = 0) const {
                if (depth == limit || result.size() == limit) return;
                const auto& syntax = tree[node].value;
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return facts(group->expression, truth, result, depth + 1);
                if (const auto* unary = std::get_if<unary_expression>(&syntax); unary && unary->operation == token_kind::bang)
                    return facts(unary->operand, !truth, result, depth + 1);
                if (const auto* binary = std::get_if<binary_expression>(&syntax)) {
                    if (binary->operation == token_kind::double_equals || binary->operation == token_kind::bang_equals) {
                        for (const auto [value, other] : {std::pair{binary->left, binary->right}, std::pair{binary->right, binary->left}}) {
                            const auto* bound = file.expression_for(value);
                            const auto* known = bound ? std::get_if<bool>(&bound->constant) : nullptr;
                            if (!known) continue;
                            facts(other, truth == (*known != (binary->operation == token_kind::bang_equals)), result, depth + 1);
                            return;
                        }
                    }
                    if ((truth && binary->operation == token_kind::double_ampersand) || (!truth && binary->operation == token_kind::double_pipe)) {
                        facts(binary->left, truth, result, depth + 1);
                        facts(binary->right, truth, result, depth + 1);
                    }
                    // Other compound predicates may reach this branch without
                    // executing exists(), so they supply no definite fact.
                    return;
                }
                if (std::holds_alternative<name_expression>(syntax)) {
                    if (const auto input = initializer(node)) facts(*input, truth, result, depth + 1);
                    return;
                }
                const auto found = calls.find(node.index);
                if (found == calls.end() || !found->second) return;
                const auto& call = std::get<call_expression>(syntax);
                if (call.arguments.empty()) return;
                if (auto identity = path(call.arguments.front())) result.push_back({std::move(*identity), node});
            }

            bool exits(node_id node, std::size_t depth = 0) const {
                if (depth == limit) return false;
                const auto& syntax = tree[node].value;
                if (std::holds_alternative<return_statement>(syntax) || std::holds_alternative<throw_statement>(syntax) ||
                    std::holds_alternative<break_statement>(syntax) || std::holds_alternative<continue_statement>(syntax)) return true;
                if (const auto* block = std::get_if<block_statement>(&syntax))
                    return !block->statements.empty() && exits(block->statements.back(), depth + 1);
                if (const auto* branch = std::get_if<if_statement>(&syntax))
                    return branch->else_branch && exits(branch->then_branch, depth + 1) && exits(*branch->else_branch, depth + 1);
                return false;
            }

            checks_type guarded(node_id condition, bool truth, const checks_type& checks) const {
                if (checks->size() == limit) return checks;
                std::vector<checked_path> added;
                facts(condition, truth, added);
                if (added.empty()) return checks;
                auto next = std::make_shared<std::vector<checked_path>>(*checks);
                const auto count = std::min(added.size(), limit - checks->size());
                for (std::size_t i = 0; i < count; ++i) next->push_back(std::move(added[i]));
                return next;
            }

        public:
            file_conditions(const compilation_context& context, compilation_unit_result& file, const std::vector<file_condition_checks::operation>& operations)
                : context(context), file(file), tree(file.syntax.tree) {
                for (const auto& [node, function] : file.bindings) {
                    if (!std::holds_alternative<call_expression>(tree.nodes[node].value)) continue;
                    const auto found = std::ranges::find(operations, function, &file_condition_checks::operation::function);
                    if (found != operations.end()) calls.emplace(node, found->check);
                }
            }

            void run() {
                if (std::ranges::none_of(calls, [](const auto& call) { return call.second; }) ||
                    std::ranges::none_of(calls, [](const auto& call) { return !call.second; })) return;
                struct work { node_id node; checks_type checks; };
                std::vector<work> pending;
                const auto empty = std::make_shared<const std::vector<checked_path>>();
                for (const auto& [owner, graph] : file.control_flow) {
                    const auto* resolved = function_body(file).flow_for({owner});
                    if (resolved) for (const auto& boundary : resolved->boundaries)
                        if (!resolved->blocks[boundary.current.index].reachable) unreachable.insert(boundary.statement.index);
                    const auto* declaration = std::get_if<function_declaration>(&tree.nodes[owner].value);
                    if (declaration && declaration->body()) pending.push_back({*declaration->body(), empty});
                }
                while (!pending.empty()) {
                    auto [node, checks] = std::move(pending.back());
                    pending.pop_back();
                    const auto& syntax = tree[node].value;
                    if (unreachable.contains(node.index)) continue;
                    if (std::holds_alternative<lambda_expression>(syntax) || std::holds_alternative<function_declaration>(syntax)) continue;
                    if (const auto* block = std::get_if<block_statement>(&syntax)) {
                        for (const auto statement : block->statements) {
                            pending.push_back({statement, checks});
                            // A returning guard makes the opposite outcome a
                            // prerequisite of every subsequent statement.
                            const auto* branch = std::get_if<if_statement>(&tree[statement].value);
                            if (!branch) continue;
                            const bool yes = exits(branch->then_branch);
                            const bool no = branch->else_branch && exits(*branch->else_branch);
                            if (yes != no) checks = guarded(branch->condition, no, checks);
                        }
                        continue;
                    }
                    if (const auto* branch = std::get_if<if_statement>(&syntax)) {
                        auto yes = guarded(branch->condition, true, checks);
                        auto no = guarded(branch->condition, false, checks);
                        if (branch->else_branch) pending.push_back({*branch->else_branch, std::move(no)});
                        pending.push_back({branch->then_branch, std::move(yes)});
                        pending.push_back({branch->condition, std::move(checks)});
                        continue;
                    }
                    if (const auto* loop = std::get_if<while_statement>(&syntax)) {
                        auto body = guarded(loop->condition, true, checks);
                        pending.push_back({loop->body, std::move(body)});
                        pending.push_back({loop->condition, std::move(checks)});
                        continue;
                    }
                    if (const auto* loop = std::get_if<for_statement>(&syntax)) {
                        auto body = guarded(loop->condition, true, checks);
                        pending.push_back({loop->body, body});
                        pending.push_back({loop->update, std::move(body)});
                        pending.push_back({loop->condition, checks});
                        pending.push_back({loop->initializer, std::move(checks)});
                        continue;
                    }
                    if (const auto* binary = std::get_if<binary_expression>(&syntax); binary &&
                        (binary->operation == token_kind::double_ampersand || binary->operation == token_kind::double_pipe)) {
                        auto right = guarded(binary->left, binary->operation == token_kind::double_ampersand, checks);
                        pending.push_back({binary->right, std::move(right)});
                        pending.push_back({binary->left, std::move(checks)});
                        continue;
                    }
                    if (const auto found = calls.find(node.index); found != calls.end() && !found->second && !checks->empty()) {
                        const auto& call = std::get<call_expression>(syntax);
                        const auto identity = call.arguments.empty() ? std::nullopt : path(call.arguments.front());
                        if (identity) {
                            const auto checked = std::ranges::find(*checks, *identity, &checked_path::path);
                            if (checked != checks->end() && reported.insert(call.name.offset).second) {
                                auto issue = binding_diagnostic::at(call.name, file.syntax.language, msg::file_check_then_act);
                                issue.severity = diagnostic_severity::warning;
                                issue.notes.push_back({tree[checked->check].span, file.syntax.language(msg::file_check_snapshot)});
                                file.binding_diagnostics.push_back(std::move(issue));
                            }
                        }
                    }
                    visit_children(syntax, [&](node_id child) { pending.push_back({child, checks}); });
                }
            }
        };
    }

    void file_condition_checks::operator()(const compilation_context& context, compilation_unit_result& file) const {
        if (operations.empty() || file.control_flow.empty() || file.syntax.has_errors() ||
            std::ranges::any_of(file.binding_diagnostics, [](const auto& issue) { return issue.severity == diagnostic_severity::error; })) return;
        file_conditions(context, file, operations).run();
    }
}
