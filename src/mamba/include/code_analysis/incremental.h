#pragma once

#include <code_analysis/compilation.h>

#include <memory>

namespace mamba {
    struct source_revision {
        std::string_view text;
        // Set only for identical bytes in the preceding result. Each previous
        // index may occur once. A file may move when the input order changes.
        std::optional<std::size_t> previous_index;
    };

    class incremental_compilation {
    public:
        explicit incremental_compilation(language_pack language = {}, bool trace_evaluation = false);
        ~incremental_compilation();

        // Supply the complete input order. Text is borrowed until return.
        // Returns the indices whose symbol occurrences need to be reindexed.
        // Discard the session if an update throws.
        [[nodiscard]] std::vector<std::size_t> update(std::span<const source_revision> sources, const c_header_calls& c_calls = {});

        // Contents and symbol identities are valid until the next update.
        [[nodiscard]] const compilation_context& result() const noexcept { return context; }

    private:
        struct cache;
        std::unique_ptr<cache> previous;
        compilation_context context;
        language_pack language;
    };
} // namespace mamba
