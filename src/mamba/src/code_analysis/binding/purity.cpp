#include <code_analysis/binding/purity.h>
#include <messages.h>

#include <algorithm>
#include <deque>

namespace mamba::detail {
    void file_effects::collect(const compilation_unit_result& file, std::span<const syntax_node> nodes, member_range member) {
        const auto function = file.symbol_for(member.root);
        if (!function) return; // Missing name during syntax recovery.
        const auto& declaration = std::get<function_declaration>(nodes[member.root.index].value);
        if (declaration.declared_pure) contracts.push_back(*function);

        auto record_global = [&](node_id name, effect_kind kind) {
            // Recovery can leave a call or another invalid target on the left of '='.
            if (!std::holds_alternative<name_expression>(nodes[name.index].value)) return;
            const auto id = file.symbol_for(name);
            if (!id) return;
            const auto* variable = std::get_if<variable_symbol>(&file.symbols[id->index].value);
            // Parameters and variables declared inside this member belong to this call.
            if (!variable || variable->declaration.index >= member.first) return;
            sites.push_back({ *function, *id, nodes[name.index].span, kind });
        };

        std::vector<node_id> pending;
        const auto& graph = file.control_flow.at(member.root.index);
        for (const auto& block : graph.blocks) {
            if (!block.reachable) continue;
            pending.insert(pending.end(), block.operations.begin(), block.operations.end());
            if (const auto* branch = std::get_if<conditional_jump>(&block.terminator)) {
                pending.push_back(branch->condition);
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
            const auto& syntax = nodes[node.index].value;
            if (const auto* variable = std::get_if<variable_declaration>(&syntax)) {
                pending.push_back(variable->initializer);
                continue;
            }
            const auto* bound = file.expression_for(node);
            if (bound && !std::holds_alternative<std::monostate>(bound->constant)) continue;

            if (std::holds_alternative<name_expression>(syntax)) {
                record_global(node, effect_kind::read_global);
            } else if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) {
                record_global(assignment->target, effect_kind::write_global);
                pending.push_back(assignment->value);
            } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                if (call->instruction == instruction_kind::fence) {
                    sites.push_back({ *function, std::nullopt, call->name, effect_kind::fence });
                } else if (const auto target = file.symbol_for(node)) {
                    sites.push_back({ *function, *target, call->name, effect_kind::call });
                }
                pending.insert(pending.end(), call->arguments.rbegin(), call->arguments.rend());
            } else if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                pending.push_back(group->expression);
            } else if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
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

        class purity_checker {
        public:
            explicit purity_checker(compilation_context& context) : context(context), summaries(context.files.size()) {}

            void check(std::span<const file_effects> files) {
                for (const auto& file : files) {
                    for (const auto& site : file.sites) {
                        if (site.kind == effect_kind::call && context.function_syntax(*site.target).body()) {
                            summary(*site.target).callers.push_back(&site);
                        } else {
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

                for (const auto& file : files) {
                    for (const auto id : file.contracts) {
                        if (const auto* cause = summary(id).cause) {
                            context.files[id.file_index].binding_diagnostics.push_back({ cause->span, explain(*cause) });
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

                if (site->kind == effect_kind::fence) return language(msg::pure_fence, path);
                const auto& global = context[*site->target];
                if (site->kind == effect_kind::write_global) {
                    return language(msg::pure_write, path, global.name);
                }
                if (std::get<variable_symbol>(global.value).read_only) {
                    return language(msg::pure_let, path, global.name);
                }
                return language(msg::pure_read, path, global.name);
            }
        };
    } // namespace

    void check_purity(compilation_context& context, std::span<const file_effects> files) {
        if (std::ranges::all_of(files, [](const auto& file) { return file.contracts.empty(); })) return;
        purity_checker(context).check(files);
    }
} // namespace mamba::detail
