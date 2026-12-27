#include <code_generation/machine/liveness.h>
#include <code_analysis/binding/match.h>

namespace mamba::machine {
    namespace {
        struct block_access {
            const compilation_context& context;
            const function_body& file;
            std::set<std::size_t>& incoming;
            std::set<std::size_t>& written;
            std::set<std::size_t>& addressed;

            void address_of(node_id node) {
                while (const auto* group = std::get_if<parenthesized_expression>(&file.syntax.tree[node].value)) node = group->expression;
                const auto& access = file.expression_for(node)->operation;
                if (access && access->operation == token_kind::dot && is_struct_type(access->operand_type)) {
                    if (const auto* member = std::get_if<unary_expression>(&file.syntax.tree[node].value))
                        return address_of(member->operand);
                    addressed.insert(file.symbol_for(node)->index);
                } else if (std::holds_alternative<name_expression>(file.syntax.tree[node].value)) {
                    addressed.insert(file.symbol_for(node)->index);
                }
                visit(node);
            }

            void visit(node_id node) {
                const auto* bound = file.expression_for(node);
                if (bound && (bound->evaluated_void || !std::holds_alternative<std::monostate>(bound->constant))) return;
                if (file.source.function_addresses.contains(node.index)) return;
                const auto& syntax = file.syntax.tree[node].value;
                if (const auto* var = std::get_if<variable_declaration>(&syntax)) {
                    const auto id = file.symbol_for(node).value();
                    if (std::get<variable_symbol>(context[id].value).borrowed_field) address_of(var->initializer);
                    else visit(var->initializer);
                    written.insert(id.index);
                } else if (std::holds_alternative<name_expression>(syntax) || std::holds_alternative<qualified_name_expression>(syntax)) {
                    // An immutable array already has a stable home for its entire scope.
                    if (bound && (is_array_type(bound->type) || is_fixed_array(bound->type))) return;
                    // A qualified enum case does not read a local variable.
                    const auto id = file.symbol_for(node);
                    if (id && !written.contains(id->index)) incoming.insert(id->index);
                } else if (const auto* selection = std::get_if<match_statement>(&syntax)) {
                    auto scan = [&](auto& definitions, node_id child) {
                        block_access{ context, file, incoming, definitions, addressed }.visit(child);
                    };
                    mamba::detail::analyze_match(*selection, written, scan, [](auto&, node_id, bool) {},
                        [](auto& into, const auto& from) {
                            std::erase_if(into, [&](auto id) { return !from.contains(id); });
                        }, scan);
                } else if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                    visit(group->expression);
                } else if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                    if (unary->operation == token_kind::ampersand ||
                        (unary->operation == token_kind::dot && bound && bound->operation &&
                         is_struct_type(bound->operation->operand_type) && bound->category == value_category::lvalue))
                        address_of(unary->operand);
                    else visit(unary->operand);
                } else if (const auto* binary = std::get_if<binary_expression>(&syntax)) {
                    visit(binary->left);
                    visit(binary->right);
                } else if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) {
                    const auto id = file.symbol_for(assignment->target);
                    const auto& access = file.expression_for(assignment->target)->operation;
                    const bool field = access && access->operation == token_kind::dot;
                    visit(assignment->value);
                    if (field) address_of(assignment->target);
                    else if (!id || assignment->operation != token_kind::equals) visit(assignment->target);
                    if (id && !field) written.insert(id->index);
                } else if (const auto it = file.source.instruction_calls.find(node.index); it != file.source.instruction_calls.end()) {
                    const auto& call = it->second;
                    const auto& operands = context.instruction_syntax(call.form).operands;
                    for (std::size_t i = 0; i < operands.size(); ++i) {
                        if (call.arguments[i] && operands[i].direction != access::output) visit(*call.arguments[i]);
                    }
                    for (std::size_t i = 0; i < operands.size(); ++i) {
                        if (!call.arguments[i] || operands[i].direction == access::input) continue;
                        written.insert(file.symbol_for(*call.arguments[i]).value().index);
                    }
                } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                    if (const auto it = file.source.indirect_calls.find(node.index); it != file.source.indirect_calls.end()) {
                        const auto binding = it->second.binding;
                        if (binding && !file.constant_argument(*binding) && !written.contains(binding->index)) incoming.insert(binding->index);
                    }
                    const auto callee = file.symbol_for(node);
                    const auto* signature = callee ? std::get_if<function_symbol>(&context[*callee].value) : nullptr;
                    for (std::size_t i = 0; i < call->arguments.size(); ++i) {
                        if (call->instruction == instruction_kind::span_array ||
                            (signature && i < signature->parameters.size() &&
                             std::get<parameter_symbol>(context[signature->parameters[i]].value).by_address())) {
                            address_of(call->arguments[i]);
                        } else {
                            visit(call->arguments[i]);
                        }
                    }
                } else if (const auto* array = std::get_if<array_expression>(&syntax)) {
                    for (const auto element : array->elements) visit(element);
                } else if (const auto* subscript = std::get_if<subscript_expression>(&syntax)) {
                    visit(subscript->array);
                    visit(subscript->index);
                }
            }
        };
    }

    function_access live_variables(const compilation_context& context, const function_body& file, const control_flow_graph& graph) {
        function_access result;
        auto& live = result.blocks;
        live.resize(graph.blocks.size());
        std::vector<std::set<std::size_t>> written(graph.blocks.size());
        std::vector<std::size_t> pending;
        for (std::size_t i = 0; i < graph.blocks.size(); ++i) {
            const auto& block = graph.blocks[i];
            if (!block.reachable) continue;
            block_access scan{ context, file, live[i].incoming, written[i], result.addressed };
            for (const auto node : block.operations) scan.visit(node);
            if (const auto* jump = std::get_if<conditional_jump>(&block.terminator)) scan.visit(jump->condition);
            if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) {
                const auto& result = std::get<return_statement>(file.syntax.tree[exit->statement].value).expression;
                if (result) scan.visit(*result);
            }
            if (!live[i].incoming.empty()) pending.push_back(i);
        }

        // Each newly live variable propagates backwards until a definition
        // stops it. Loop back edges participate in the same fixed point.
        while (!pending.empty()) {
            const auto next = pending.back();
            pending.pop_back();
            for (const auto [index] : graph.blocks[next].predecessors) {
                if (!graph.blocks[index].reachable) continue;
                auto& block = live[index];
                const auto before = block.incoming.size();
                for (const auto variable : live[next].incoming) {
                    if (block.outgoing.insert(variable).second && !written[index].contains(variable)) block.incoming.insert(variable);
                }
                if (block.incoming.size() != before) pending.push_back(index);
            }
        }
        return result;
    }
}
