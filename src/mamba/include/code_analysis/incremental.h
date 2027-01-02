#pragma once

#include <code_analysis/compilation.h>

#include <functional>
#include <memory>
#include <optional>
#include <set>

namespace mamba {
    // Type IDs are local to a compilation. An empty name denotes a
    // built-in exception, otherwise use the declaring enum's qualified name.
    struct indexed_exception {
        std::string_view enumeration;
        std::int32_t ordinal;
    };

    struct indexed_effects {
        std::size_t offset;
        std::string_view name;
        std::span<const indexed_exception> exceptions;
        bool pure, noalloc, isolated;
    };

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
        // An immutable editor buffer can be retained instead of copied.
        std::shared_ptr<const std::string> storage{};
        // Supplied only for matching library sources certified to contain
        // exclusively static imports, data declarations and constants.
        bool static_imports_only = false;
        // Only for completion probes. Reparse when the cursor byte offset
        // changes, even for identical text. Other sessions ignore this hint.
        std::optional<std::size_t> completion_offset{};
        // Editor-only facts for ordinary, declaration-only dependencies. A
        // change to this table requires a fresh revision, like a role change.
        std::span<const indexed_effects> effects{};
    };

    class incremental_compilation {
    public:
        // Completion sessions stop after binding. Their results are only for
        // name lookup, never for diagnostics, proofs or code generation.
        // Editor sessions may keep a checked alternative at a template call.
        // Only full sessions provide the exact graph for code generation.
        // They resolve used defaults, without enumerating completion candidates.
        enum class purpose { full, completion, editor };
        explicit incremental_compilation(language_pack language = {}, bool trace_evaluation = false, purpose target = purpose::full);
        ~incremental_compilation();

        // Called synchronously for a single rebound consumer when other files
        // keep their bindings. Name and type bindings are ready for inspection
        // through result(), but diagnostics and constant evaluation are not.
        using binding_observer = std::function<void(std::size_t)>;

        // Supply the complete input order. Text must remain valid until return.
        // Returns the indices whose symbol occurrences need to be reindexed.
        // Discard the session if an update throws.
        // On a project rebuild, before_checks runs once after specialization,
        // before transitive checks. Throwing here also discards the session.
        // An editor can defer checks for a superseded rebuild. While checks
        // are pending, only the bindings are available. Update again with
        // the current sources before publishing diagnostics.
        [[nodiscard]] std::vector<std::size_t> update(std::span<const source_revision> sources, const c_header_calls& c_calls = {}, const binding_observer& on_bound = {}, const std::function<void()>& before_checks = {}, const std::function<bool()>& defer_checks = {});
        [[nodiscard]] bool checks_pending() const;

        // Contents and symbol identities are valid until the next update.
        [[nodiscard]] const compilation_context& result() const noexcept { return context; }

    private:
        std::vector<std::size_t> bind(std::span<const source_revision> sources, const c_header_calls& c_calls, std::set<std::string, std::less<>> namespaces, const std::function<void()>& before_checks = {}, const std::function<bool()>& defer_checks = {});
        struct cache;
        std::unique_ptr<cache> previous;
        compilation_context context;
        language_pack language;
    };
} // namespace mamba
