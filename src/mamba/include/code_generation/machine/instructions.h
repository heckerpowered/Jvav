#pragma once

#include <code_generation/machine/program.h>

namespace mamba::machine {
    std::string encode_body(const program& code, const target& machine, symbol_id function, const assembly_expression& body);
    void append_instructions(program& code, const target& machine, std::size_t file_index, const assembly_expression& sequence);
} // namespace mamba::machine
