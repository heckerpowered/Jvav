#pragma once

#include <code_generation/managed/binary.h>
#include <code_generation/managed/module.h>
#include <functional>

namespace mamba::managed::cil {
    using bytes = binary<std::endian::little>;

    // Row numbers in the MemberRef table. The instruction operand includes
    // the table tag, whereas metadata references use coded indices.
    enum class member_ref : std::uint32_t { concat = 1, equal, unequal, memory_barrier, double_to_bits, bits_to_double };

    void compressed(bytes& out, std::size_t value);
    struct metadata_tokens {
        std::function<std::uint32_t(metadata_type)> type;
        std::function<std::uint32_t(std::size_t)> signature;
    };
    bytes encode(const method& body, bytes& user_strings, const metadata_tokens& tokens);
} // namespace mamba::managed::cil
