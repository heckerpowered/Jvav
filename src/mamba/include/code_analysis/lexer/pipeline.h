#pragma once

#include <code_analysis/lexer/lexer.h>

#include <functional>
#include <optional>
#include <span>

namespace mamba {
    enum class pipeline_stage { lexing, parsing, binding, idle };

    enum class analysis_step {
        declarations, types, symbols, templates, closures, lifetimes, inlining, exceptions,
        allocations, loops, purity, constants, diagnostics
    };

    // Called from the working thread, outside the lexer scheduling lock.
    // A transition suspends one stage before entering another on that thread.
    struct pipeline_observer {
        // Entry from idle, with an index into the current source batch.
        virtual void begin_file(pipeline_stage stage, std::size_t) { transition(pipeline_stage::idle, stage); }
        // The input range has been delivered, even if one lookahead token
        // carries over to the next chunk. Preserve token counts for replay.
        virtual void parsed_chunk(std::size_t file, std::size_t tokens, std::size_t bytes, bool last) {
            transition(pipeline_stage::parsing, pipeline_stage::idle, tokens);
        }
        virtual void analyzing(analysis_step) {}
        virtual void transition(pipeline_stage from, pipeline_stage to, std::size_t completed = 0) = 0;
    protected:
        ~pipeline_observer() = default;
    };

    struct lexer_options {
        std::size_t worker_count = 0; // Zero selects the hardware concurrency.
        // Positive target, rounded to a line boundary outside block comments.
        std::size_t chunk_bytes = 64 * 1024;
        std::size_t chunks_per_file = 8;
        // Admission estimate for in-flight columns. An oversized chunk runs alone.
        std::size_t buffer_budget_bytes = 256 * 1024 * 1024;
        pipeline_observer* progress = nullptr;
    };

    struct lexical_result {
        // Absolute byte offsets, including zero and the start of any final empty line.
        std::vector<std::size_t> line_starts{ 0 };
        std::vector<lexical_diagnostic> diagnostics;
        std::vector<comment_span> comments;
    };

    namespace detail {
        class lexer_pipeline;
    }

    // A temporary view of the ordered input, valid only during the consumer call.
    // Tokens returned by value remain valid independently of this cursor.
    class token_cursor {
    public:
        token_cursor(const token_cursor&) = delete;
        token_cursor& operator=(const token_cursor&) = delete;

        // Look ahead zero or one token. Larger offsets throw std::out_of_range.
        // nullopt means more input is needed. EOF is stable across repeated reads.
        [[nodiscard]] std::optional<token_kind> peek(std::size_t ahead = 0) const;

        // Consume the current token. Throws std::logic_error if peek() is empty.
        token take();

        // Original columns for this delivery, independent of cursor position.
        // A lookahead token carried from a prior chunk is not included again.
        [[nodiscard]] const lexed_chunk& input_chunk() const { return chunk; }

    private:
        friend class detail::lexer_pipeline;

        token_cursor(const lexed_chunk& chunk, std::optional<token> carried_token, std::optional<std::size_t> eof_offset);
        [[nodiscard]] std::optional<token> take_pending_token();

        const lexed_chunk& chunk;
        std::span<const token_kind> kinds;
        std::optional<token> carried_token;
        std::optional<std::size_t> eof_offset;
        std::size_t position = 0;
        std::size_t integer_index = 0;
        std::size_t floating_index = 0;
    };

    // Drain until EOF or missing input. One pending token may be left for lookahead
    // on a nonfinal chunk. Calls for a file are sequential but may migrate between
    // workers. Calls for different files can overlap. The index refers to sources.
    using token_consumer = std::function<void(std::size_t, token_cursor&)>;

    // Borrow immutable source buffers until return. Results follow input order.
    // An empty consumer discards tokens after scanning. Exceptions stop scheduling
    // and propagate to the caller after all workers have joined.
    [[nodiscard]] std::vector<lexical_result> lex_sources(
        std::span<const std::string_view> sources, token_consumer consume = {}, lexer_options options = {});
} // namespace mamba
