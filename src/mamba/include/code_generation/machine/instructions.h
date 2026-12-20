#pragma once

#include <code_generation/machine/program.h>

namespace mamba::machine {
    std::string encode_instructions(const program& code, const target& machine, std::size_t file_index, const assembly_expression& sequence);
} // namespace mamba::machine
