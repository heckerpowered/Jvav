#pragma once

#include <code_analysis/compilation.h>

#include <functional>
#include <memory>
#include <set>

namespace mamba {
    struct source_revision {
        std::string_view text;
        // Set only for identical bytes in the preceding result. Each previous
        // index may occur once. A file may move when the input order changes.
        std::optional<std::size_t> previous_index;
        // Bind signatures for completion dependencies and preindexed providers.
        // A change of role invalidates the previous binding, even for identical text.
        bool dependency = false;
        // Module identity is independent of the namespace and import graph.
        std::string_view module{};
        // A provider indexed only for auto-imports contributes no linker symbols.
        bool index_only = false;
    };

    class incremental_compilation {
    public:
        // Completion sessions stop after binding. Their results are only for
        // name lookup, never for diagnostics, proofs or code generation.
        enum class purpose { full, completion };
        explicit incremental_compilation(language_pack language = {}, bool trace_evaluation = false, purpose target = purpose::full);
        ~incremental_compilation();

        // Called synchronously for a single rebound consumer when other files
        // keep their bindings. Name and type bindings are ready for inspection
        // through result(), but diagnostics and constant evaluation are not.
        using binding_observer = std::function<void(std::size_t)>;

        // Supply the complete input order. Text is borrowed until return.
        // Returns the indices whose symbol occurrences need to be reindexed.
        // Discard the session if an update throws.
        [[nodiscard]] std::vector<std::size_t> update(std::span<const source_revision> sources, const c_header_calls& c_calls = {}, const binding_observer& on_bound = {});

        // Contents and symbol identities are valid until the next update.
        [[nodiscard]] const compilation_context& result() const noexcept { return context; }

    private:
        std::vector<std::size_t> bind(std::span<const source_revision> sources, const c_header_calls& c_calls, std::set<std::string, std::less<>> namespaces);
        struct cache;
        std::unique_ptr<cache> previous;
        compilation_context context;
        language_pack language;
    };
} // namespace mamba
