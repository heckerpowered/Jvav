#include <code_analysis/lexer/pipeline.h>

#include <code_analysis/lexer/scan.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <exception>
#include <list>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace mamba::detail {
    namespace {
        source_chunk next_chunk(std::string_view file, std::size_t start, std::size_t window_bytes) {
            // Each fixed-size window gives us at most one cut. If the last cut
            // landed exactly on a window boundary, search from that boundary.
            const auto remaining = file.substr(start);
            const auto offset_in_window = start % window_bytes;
            std::size_t search_start = 0;
            if (start == 0 || offset_in_window != 0) {
                search_start = window_bytes - offset_in_window;
            }
            if (search_start >= remaining.size()) {
                return { start, remaining };
            }

            const auto line_break = search_start + find_line_break(remaining.substr(search_start));
            if (line_break == remaining.size()) {
                return { start, remaining };
            }
            const auto length = line_break + line_break_width(remaining.substr(line_break));
            return { start, remaining.substr(0, complete_comment_lines(remaining, length)) };
        }

        std::size_t estimate_buffer_bytes(std::size_t source_bytes, std::size_t budget) noexcept {
            // Allow for wide starts, lengths, one numeric value and a line offset.
            // During vector growth both the old and new capacity can be live.
            constexpr auto column_bytes = sizeof(token_kind) + 4 * sizeof(std::uint64_t) + sizeof(lexical_diagnostic);
            constexpr auto bytes_per_input_byte = 4 * column_bytes;
            constexpr auto overhead = sizeof(lexed_chunk);

            // An oversized chunk needs exclusive access to the budget.
            if (budget <= overhead || source_bytes > (budget - overhead) / bytes_per_input_byte) {
                return budget;
            }
            return overhead + source_bytes * bytes_per_input_byte;
        }

        struct chunk_request {
            std::size_t file_index;
            source_chunk source;
            std::size_t reserved_bytes;

            [[nodiscard]] std::size_t end_offset() const noexcept {
                return source.file_offset + source.bytes.size();
            }
        };

        struct chunk_slot {
            chunk_request request;
            std::optional<lexed_chunk> result;
        };

        struct file_stream {
            std::size_t next_offset = 0;

            // The list keeps each worker's slot address stable until delivery.
            std::list<chunk_slot> in_flight;
            std::optional<token> pending_token;
        };

        template<typename Offset>
        void append_file_metadata(lexical_result& file, const token_columns<Offset>& chunk) {
            for (const auto offset : chunk.line_starts) {
                file.line_starts.push_back(chunk.file_offset + offset);
            }
            file.diagnostics.insert(file.diagnostics.end(), chunk.diagnostics.begin(), chunk.diagnostics.end());
            file.comments.insert(file.comments.end(), chunk.comments.begin(), chunk.comments.end());
        }
    } // namespace

    class lexer_pipeline {
    public:
        lexer_pipeline(std::span<const std::string_view> sources, const token_consumer& consume, lexer_options options) :
            sources(sources),
            consume(consume),
            options(options),
            files(sources.size()),
            results(sources.size()),
            unfinished_files(sources.size()),
            available_bytes(options.buffer_budget_bytes) {}

        std::vector<lexical_result> run() {
            if (!options.chunk_bytes || !options.chunks_per_file || !options.buffer_budget_bytes) {
                throw std::invalid_argument("Lexer chunk size, window and memory budget must be positive");
            }
            for (std::size_t index = 0; index < sources.size(); ++index) {
                files_to_split.push_back(index);
            }

            run_workers();
            if (failure) {
                std::rethrow_exception(failure);
            }
            return std::move(results);
        }

    private:
        std::span<const std::string_view> sources;
        const token_consumer& consume;
        lexer_options options;
        std::vector<file_stream> files;
        std::vector<lexical_result> results;

        // The mutex protects scheduling and publication. Each file has at most
        // one chunk being planned or waiting for its buffer reservation.
        std::mutex mutex;
        std::condition_variable changed;
        std::deque<std::size_t> files_to_split;
        std::deque<chunk_request> waiting_for_budget;
        std::size_t unfinished_files;
        std::size_t available_bytes;
        std::exception_ptr failure;

        std::size_t worker_count() const {
            const auto limit = options.worker_count ? options.worker_count : std::max(1u, std::thread::hardware_concurrency());
            std::size_t count = 0;
            for (const auto source : sources) {
                // Even an empty source needs a delivery for EOF.
                const auto windows = source.empty() ? 1 : 1 + (source.size() - 1) / options.chunk_bytes;
                count += std::min({ limit - count, windows, options.chunks_per_file });
                if (count == limit) {
                    break;
                }
            }
            return count;
        }

        void run_workers() {
            const auto count = worker_count();
            std::vector<std::jthread> threads;
            for (std::size_t i = 1; i < count; ++i) {
                threads.emplace_back([this] { work(); });
            }
            work(); // The caller participates, then joins the other workers.
        }

        void work() noexcept {
            try {
                while (auto* slot = acquire_chunk()) {
                    if (options.progress) options.progress->begin_file(pipeline_stage::lexing, slot->request.file_index);
                    auto tokens = lex(slot->request.source);
                    if (options.progress) options.progress->transition(pipeline_stage::lexing, pipeline_stage::idle, slot->request.source.bytes.size());
                    publish(*slot, std::move(tokens));
                }
            } catch (...) {
                std::lock_guard lock(mutex);
                if (!failure) {
                    failure = std::current_exception();
                }
                changed.notify_all();
            }
        }

        chunk_slot* acquire_chunk() {
            std::unique_lock lock(mutex);
            while (!failure && unfinished_files != 0) {
                if (!waiting_for_budget.empty() && waiting_for_budget.front().reserved_bytes <= available_bytes) {
                    return &reserve_next_chunk();
                }
                if (files_to_split.empty()) {
                    changed.wait(lock);
                    continue;
                }

                const auto index = files_to_split.front();
                files_to_split.pop_front();
                const auto start = files[index].next_offset;

                // A long line can span many windows. Other workers can publish
                // their results while this worker searches for a safe cut.
                lock.unlock();
                const auto source = next_chunk(sources[index], start, options.chunk_bytes);
                const auto bytes = estimate_buffer_bytes(source.bytes.size(), options.buffer_budget_bytes);
                lock.lock();
                waiting_for_budget.push_back({ index, source, bytes });
            }
            return nullptr;
        }

        // Called under the mutex. Reserve in source order so a later chunk
        // cannot consume the budget needed by the head of its file.
        chunk_slot& reserve_next_chunk() {
            const auto request = waiting_for_budget.front();
            waiting_for_budget.pop_front();
            available_bytes -= request.reserved_bytes;

            const auto index = request.file_index;
            auto& file = files[index];
            file.in_flight.push_back({ request, std::nullopt });
            file.next_offset = request.end_offset();
            if (file.next_offset < sources[index].size() && file.in_flight.size() < options.chunks_per_file) {
                files_to_split.push_back(index);
                changed.notify_one();
            }
            return file.in_flight.back();
        }

        void publish(chunk_slot& slot, lexed_chunk tokens) {
            std::unique_lock lock(mutex);
            if (failure) {
                return;
            }

            const auto index = slot.request.file_index;
            auto& queue = files[index].in_flight;
            slot.result.emplace(std::move(tokens));
            if (&slot != &queue.front()) {
                return;
            }

            // Only the worker publishing the head delivers tokens. Leave the
            // head in place during the callback to keep later publishers out.
            while (!failure && !queue.empty() && queue.front().result) {
                auto& head = queue.front();
                std::optional<std::size_t> eof_offset;
                if (head.request.end_offset() == sources[index].size()) {
                    eof_offset = sources[index].size();
                }

                lock.unlock();
                deliver(index, *head.result, head.request.source.bytes.size(), eof_offset);
                head.result.reset();
                lock.lock();

                release_front_chunk(index, eof_offset.has_value());
            }
        }

        // Called under the mutex after the token storage has been freed.
        void release_front_chunk(std::size_t index, bool last_chunk) {
            auto& file = files[index];
            const bool window_was_full = file.in_flight.size() == options.chunks_per_file;
            available_bytes += file.in_flight.front().request.reserved_bytes;
            file.in_flight.pop_front();

            if (last_chunk) {
                --unfinished_files;
            } else if (window_was_full && file.next_offset < sources[index].size()) {
                files_to_split.push_back(index);
            }
            changed.notify_all();
        }

        void deliver(std::size_t index, const lexed_chunk& chunk, std::size_t bytes, std::optional<std::size_t> eof_offset) {
            std::visit([&](const auto& columns) { append_file_metadata(results[index], columns); }, chunk);
            if (!consume) {
                return;
            }

            auto& pending = files[index].pending_token;
            token_cursor cursor(chunk, pending, eof_offset);
            if (options.progress) options.progress->begin_file(pipeline_stage::parsing, index);
            consume(index, cursor);
            const bool carried = pending.has_value();
            pending = cursor.take_pending_token();
            if (options.progress) {
                // One lookahead token can cross several chunk boundaries.
                const auto consumed = cursor.kinds.size() + carried - pending.has_value();
                options.progress->parsed_chunk(index, consumed, bytes, eof_offset.has_value());
            }
        }
    };
} // namespace mamba::detail

namespace mamba {
    std::vector<lexical_result> lex_sources(std::span<const std::string_view> sources, token_consumer consume, lexer_options options) {
        return detail::lexer_pipeline(sources, consume, options).run();
    }
} // namespace mamba
