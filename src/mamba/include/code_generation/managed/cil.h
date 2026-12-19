#pragma once

#include <code_generation/managed/binary.h>
#include <code_generation/managed/module.h>

namespace mamba::managed::cil {
    using bytes = binary<std::endian::little>;

    // Row numbers in the MemberRef table. The instruction operand includes
    // the table tag, whereas metadata references use coded indices.
    enum class member_ref : std::uint32_t { concat = 1, equal, unequal, memory_barrier };

    void compressed(bytes& out, std::size_t value);
    bytes encode(const method& body, bytes& user_strings);
} // namespace mamba::managed::cil
