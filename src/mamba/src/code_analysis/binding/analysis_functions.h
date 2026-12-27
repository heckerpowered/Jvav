#pragma once

#include <code_analysis/assembly.h>
#include <code_analysis/compilation.h>

#include <unordered_set>

namespace mamba::detail {
    // Keep publication order for diagnostics and call graphs. Only stable
    // symbol IDs may survive replacement of a consumer's syntax tree.
    struct analysis_functions {
        std::vector<symbol_id> definitions;
        std::vector<symbol_id> batches;
        std::vector<symbol_id> flows;
        std::vector<symbol_id> resumable;
        std::vector<symbol_id> unsafe_functions;
        std::vector<symbol_id> allocations;

        explicit analysis_functions(compilation_context& context) {
            for (const auto& [name, id] : context.functions) {
                auto& file = context.files[id.file_index];
                auto& fn = std::get<function_symbol>(file.symbols[id.index].value);
                const auto& syntax = context.function_syntax(id);
                if (syntax.body()) {
                    definitions.push_back(id);
                    if (syntax.unsafe_call) unsafe_functions.push_back(id);
                }
                if (syntax.contracts.batch) batches.push_back(id);
                if (syntax.resumable()) resumable.push_back(id);
                const bool has_flow = file.flow_for(fn.declaration) != nullptr;
                if (has_flow) {
                    flows.push_back(id);
                } else if (!fn.indexed_effects) {
                    // A cached function can lose its body on a new revision.
                    fn.inferred_noreturn = false;
                    fn.inferred_pure = fn.inferred_isolated = fn.inferred_noalloc = false;
                }
                if ((has_flow && (is_pointer(fn.return_type) || fn.return_type == type_symbol::void_type)) ||
                    fn.allocation == allocation_effect::allocate || fn.allocation == allocation_effect::deallocate)
                    allocations.push_back(id);
            }
        }

        // With fixed signatures an ordinary consumer can still lose or gain
        // a lowered body during error recovery. It has no top-level statements.
        bool matches_flows(const compilation_context& context, std::size_t consumer) const {
            const auto& file = context.files[consumer];
            std::size_t count = 0;
            for (const auto id : flows) {
                if (id.file_index != consumer) continue;
                const auto& fn = std::get<function_symbol>(file.symbols[id.index].value);
                if (!file.flow_for(fn.declaration)) return false;
                ++count;
            }
            return count == file.control_flow.size();
        }
    };

    void check_instruction(compilation_unit_result& file, const syntax_node& node, const std::unordered_set<const assembly_expression*>& unsafe_bodies);
}
