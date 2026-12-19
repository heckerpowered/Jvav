#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if (defined(__GNUC__) || defined(__clang__)) && defined(__SSE2__)
    #include <emmintrin.h>
    #define MAMBA_LEXER_SIMD
#elif (defined(__GNUC__) || defined(__clang__)) && defined(__aarch64__) && defined(__AARCH64EL__)
    #include <arm_neon.h>
    #define MAMBA_LEXER_SIMD
#endif

namespace mamba::detail {
    // Bitwise operations let these predicates classify one byte or a whole
    // vector. In a vector each matching lane has all its bits set.
    inline constexpr auto is_letter = [](auto c) {
        return ((c >= 'a') & (c <= 'z')) | ((c >= 'A') & (c <= 'Z'));
    };

    inline constexpr auto is_decimal_digit = [](auto c) { return (c >= '0') & (c <= '9'); };

    inline constexpr auto is_hexadecimal_digit = [](auto c) {
        return is_decimal_digit(c) | ((c >= 'a') & (c <= 'f')) | ((c >= 'A') & (c <= 'F'));
    };

    inline constexpr auto is_identifier_byte = [](auto c) { return is_letter(c) | is_decimal_digit(c) | (c == '_'); };
    inline constexpr auto is_horizontal_space = [](auto c) { return (c == ' ') | (c == '\t'); };
    inline constexpr auto is_line_break = [](auto c) { return (c == '\r') | (c == '\n'); };

    inline constexpr auto is_plain_string_byte = [](auto c) {
        return (c != '"') & (c != '\\') & (is_line_break(c) == 0);
    };

    // Both the splitter and the lexer consume CRLF as a single line break.
    [[nodiscard]] inline std::size_t line_break_width(std::string_view input) noexcept {
        return input.starts_with("\r\n") ? 2 : 1;
    }

#ifdef MAMBA_LEXER_SIMD
    using byte_block = unsigned char __attribute__((vector_size(16)));

    // Return the first set lane, or the block width when no lanes are set.
    [[nodiscard]] inline std::size_t first_set_lane(auto mask) noexcept {
    #if defined(__SSE2__)
        const auto bits = static_cast<unsigned>(_mm_movemask_epi8(std::bit_cast<__m128i>(mask)));
        return bits == 0 ? sizeof(byte_block) : std::countr_zero(bits);
    #else
        // Narrow each pair to two nibbles, keeping four bits per input byte.
        const auto nibbles = vshrn_n_u16(std::bit_cast<uint16x8_t>(mask), 4);
        const auto bits = std::bit_cast<std::uint64_t>(nibbles);
        return std::countr_zero(bits) / 4;
    #endif
    }
#endif

    // Count consecutive matches without loading past the end of the mapping.
    template<typename Predicate>
    [[nodiscard]] inline std::size_t scan_prefix(std::string_view bytes, Predicate matches) noexcept {
        std::size_t position = 0;
#ifdef MAMBA_LEXER_SIMD
        while (bytes.size() - position >= sizeof(byte_block)) {
            byte_block block;
            std::memcpy(&block, bytes.data() + position, sizeof(block));
            const auto count = first_set_lane(~matches(block));
            position += count;
            if (count < sizeof(block)) {
                return position;
            }
        }
#endif
        while (position < bytes.size() && matches(static_cast<unsigned char>(bytes[position]))) {
            ++position;
        }
        return position;
    }

    [[nodiscard]] inline std::size_t find_line_break(std::string_view bytes) noexcept {
        return scan_prefix(bytes, [](auto c) { return is_line_break(c) == 0; });
    }

    // Extend a proposed line boundary past any block comment crossing it.
    std::size_t complete_comment_lines(std::string_view bytes, std::size_t end) noexcept;
} // namespace mamba::detail

#undef MAMBA_LEXER_SIMD
