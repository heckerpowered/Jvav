#pragma once

#include <code_analysis/assembly.h>
#include <code_analysis/parser/parser.h>

namespace mamba::detail {
    [[nodiscard]] bool instruction_operands(instruction_set target, std::span<const token> tokens, std::string_view source, std::vector<std::string>& operands);
    [[nodiscard]] bool direct_instruction(const assembly_opcode& op, std::span<const token> tokens, std::string_view source, std::span<const std::string_view> locals);
    [[nodiscard]] bool ends_sequence(instruction_set target, std::string_view mnemonic);
    void check_instruction_labels(const assembly_expression& code, parse_result& output);
} // namespace mamba::detail
