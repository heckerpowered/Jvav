#include <code_analysis/lexer/pipeline.h>

#include <stdexcept>

namespace mamba {
    namespace {
        token_kind parser_kind(token_kind stored) noexcept {
            return stored == token_kind::escaped_string ? token_kind::string_literal : stored;
        }
    } // namespace

    token_cursor::token_cursor(const lexed_chunk& chunk, std::optional<token> carried_token, std::optional<std::size_t> eof_offset) :
        chunk(chunk),
        kinds(std::visit([](const auto& columns) { return std::span<const token_kind>(columns.kinds); }, chunk)),
        carried_token(carried_token),
        eof_offset(eof_offset) {}

    std::optional<token_kind> token_cursor::peek(std::size_t ahead) const {
        if (ahead > 1) {
            throw std::out_of_range("Only one token of lookahead is supported");
        }

        // A token kept for lookahead precedes the first token of this chunk.
        if (carried_token) {
            if (ahead == 0) {
                return carried_token->kind;
            }
            --ahead;
        }

        if (ahead < kinds.size() - position) {
            return parser_kind(kinds[position + ahead]);
        }
        if (eof_offset) {
            return token_kind::end_of_file;
        }
        return std::nullopt;
    }

    token token_cursor::take() {
        if (carried_token) {
            const auto result = *carried_token;
            carried_token.reset();
            return result;
        }
        if (position == kinds.size()) {
            if (!eof_offset) {
                throw std::logic_error("Token not yet available");
            }
            return { token_kind::end_of_file, *eof_offset, 0 };
        }

        const auto index = position++;
        const auto read_token = [&](const auto& columns) {
            const auto offset = columns.file_offset + columns.starts[index];
            const auto stored = kinds[index];
            token result{ parser_kind(stored), offset, columns.lengths[index] };
            if (stored == token_kind::number) {
                result.integer_value = columns.integer_values[integer_index++];
            } else if (stored == token_kind::floating_number) {
                result.floating_value = columns.floating_values[floating_index++];
            }
            result.has_escapes = stored == token_kind::escaped_string;
            return result;
        };
        return std::visit(read_token, chunk);
    }

    std::optional<token> token_cursor::take_pending_token() {
        const auto unread = kinds.size() - position + carried_token.has_value();
        if (unread == 0) {
            return std::nullopt;
        }
        // Only a missing lookahead can justify leaving a token unread.
        if (unread > 1 || eof_offset) {
            throw std::logic_error("Token consumer returned with unread input");
        }
        return take();
    }
} // namespace mamba
