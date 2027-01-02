#pragma once

#include <map>

#include <code_analysis/binding/types.h>

#include <compare>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

namespace mamba {
    // Stable within one compilation. Both indices are zero-based.
    struct symbol_id {
        std::size_t file_index;
        std::size_t index;

        // ClangCL with MSVC STL 14.52 otherwise selects an unsupported 16-byte
        // vectorized find for defaulted equality (microsoft/STL#6294).
        constexpr bool operator==(const symbol_id& other) const noexcept {
            return file_index == other.file_index && index == other.index;
        }
    };

    struct exception_value {
        type_symbol type;
        std::int32_t ordinal;
        auto operator<=>(const exception_value&) const = default;
    };

    // Membership flips at each sorted boundary. A whole enum, or the
    // complement of a caught enum, needs just two boundaries.
    struct exception_domain {
        bool complement = false;
        std::vector<exception_value> boundaries;

        static exception_domain any() { return { true, {} }; }
        static exception_domain members(type_symbol type, std::int32_t first, std::int32_t end);
        bool empty() const { return !complement && boundaries.empty(); }
        bool operator==(const exception_domain&) const = default;
        bool contains(exception_value value) const;
        bool unite(const exception_domain& other);
        exception_domain intersect(const exception_domain& other) const;
        exception_domain without(const exception_domain& other) const;
        std::optional<exception_value> single() const;
        std::vector<exception_value> expand(const struct compilation_context& context) const;
    };

    enum class exception_source { argument, invocation, completion };
    struct exception_dependency {
        std::size_t parameter;
        exception_source source;
        exception_domain possible;
        bool operator==(const exception_dependency&) const = default;
    };

    struct exception_set {
        exception_domain fixed;
        std::vector<exception_dependency> dependent;

        bool empty() const { return fixed.empty() && dependent.empty(); }
        void clear() { fixed = {}; dependent.clear(); }
        void insert(exception_value value);
        bool include(std::size_t parameter, exception_source source, const exception_domain& possible);
        bool unite(const exception_set& other);
        exception_set restricted(const exception_domain& allowed) const;
        exception_domain upper_bound() const;
        bool operator==(const exception_set&) const = default;
    };

    // Arithmetic is evaluated at the indicated width, including wraparound.
    struct linear_result {
        std::size_t parameter;
        std::int64_t coefficient;
        std::int64_t offset;
        type_symbol arithmetic_type;
        bool operator==(const linear_result&) const = default;
    };

    struct length_result {
        std::uint64_t minimum;
        // Absent when only the sequence type itself bounds the length.
        std::optional<std::uint64_t> maximum;
        // Compare lengths only. The result need not share storage with the input.
        std::optional<std::size_t> parameter;
        bool equal = false;
        bool operator==(const length_result&) const = default;
    };

    struct inferred_contracts {
        std::vector<comparison_contract> conditions;
        // Suggestions for the definition. A caller cannot assume these.
        std::vector<comparison_contract> missing;
        // Every normal exit copies one of these entry values.
        std::vector<std::size_t> returned_parameters;
        // Present only when a small set covers every normal integer return.
        std::vector<decimal_bound> returned_constants;
        std::optional<linear_result> linear;
        std::optional<length_result> length;
        // Declared bounds and audited, inferred accesses. Distinct writable ranges must be exclusive.
        std::vector<memory_requirement> memory;
        std::vector<std::size_t> owned_parameters;
        // All safety obligations were inferred. Partial inference alone cannot discharge an unsafe call.
        bool checked_call = false;
        bool operator==(const inferred_contracts&) const = default;
    };

    enum class allocation_effect { none, allocate, deallocate, construct_at, destroy_at };
    enum class resource_action { none, probe, use, close_on_zero };
    struct resource_effect {
        resource_action action = resource_action::none;
        std::size_t state = 0;
    };
    enum class result_state { complete, deferred, deducing, recursive };

    // The library chooses the entry. The operation describes its calling
    // convention and effects independently of the method and symbol names.
    struct frame_contract {
        std::string_view operation{};
        std::string_view entry{};

        explicit operator bool() const { return !entry.empty(); }
        bool starts_task() const { return operation == "start"; }
        bool joins_all() const { return operation == "join"; }
        bool races() const { return operation == "race"; }
        bool takes_pack() const { return joins_all() || races(); }
        bool creates_handle() const { return operation == "iterator" || operation == "request"; }
        bool allocates() const { return starts_task() || takes_pack() || creates_handle(); }
        bool copies_value() const { return operation == "result"; }
        bool takes_ready() const { return operation == "take_ready"; }
        bool moves_value() const { return operation == "next" || takes_ready(); }
        bool reads_value() const { return copies_value() || moves_value(); }
        bool advances_iterator() const { return operation == "has_next" || operation == "next"; }
        bool resumes() const { return operation == "resume" || advances_iterator(); }
        bool checks_status() const { return resumes() || reads_value(); }
        bool calls_user_code() const { return resumes() || operation == "close"; }
        bool observes_completion() const { return operation == "done" || copies_value(); }
        bool predicate() const { return operation == "has_next" || operation == "running" || operation == "suspended" || operation == "done"; }
    };

    struct function_symbol {
        node_id declaration;
        type_symbol return_type;
        std::vector<symbol_id> parameters; // In source order, including invalid parameters.
        exception_set exceptions{};
        bool noreturn = false;
        bool variadic = false;
        // A C ellipsis has no parameter symbol, unlike a template pack.
        bool c_variadic = false;
        bool inferred_pure = false;
        bool inferred_noalloc = false;
        bool inferred_isolated = false;
        bool inferred_noreturn = false;
        inferred_contracts inferred{};
        bool mutable_receiver = false;
        bool atomic_receiver = false;
        // For a default expression, each input is a converted argument of
        // the enclosing call. An empty capture list still denotes a default.
        std::optional<std::vector<std::size_t>> default_inputs{};
        allocation_effect allocation = allocation_effect::none;
        resource_effect resource{};
        frame_contract frame{};
        result_state result = result_state::complete;
        // Only overloaded definitions need a separate name for code generation.
        std::string overload_linkage{};
        // Distinguishes overloaded generic members and operators before
        // their parameter types have concrete instances.
        std::string member_signature{};
        // Overrides also contribute to the inferred effects of a virtual call.
        std::vector<std::pair<type_symbol, symbol_id>> dispatch_targets{};
        reference_sources references{};
        std::optional<std::size_t> virtual_slot{};
        std::vector<symbol_id> overrides{};
        std::map<std::size_t, symbol_id> inherited_defaults{};
        // A checked provider can be a terminal in the editor's effect graph.
        bool indexed_effects = false;
        [[nodiscard]] bool is_noexcept() const { return exceptions.empty(); }
    };

    // Forwarding is per value parameter, even when several parameters share T.
    enum class argument_origin { ordinary, literal, temporary, read_only, writable, adapter };

    struct parameter_symbol {
        symbol_id function;
        type_symbol type;
        bool requires_constant = false;
        borrow_kind borrow = borrow_kind::none;
        bool view_type = false;
        std::optional<symbol_id> default_function{};
        bool inline_block = false;
        bool implicit_borrow = false;
        bool reference = false;
        argument_origin origin = argument_origin::ordinary;
        // Only a template declaration needs the pattern position. An instance
        // carries the origin of this particular argument instead.
        std::optional<std::size_t> forwarding_pattern{};

        bool infers_access() const {
            return (origin == argument_origin::writable || origin == argument_origin::adapter) && borrow != borrow_kind::none;
        }

        // A mutable class argument grants access to the object. Only
        // "mut ref" can replace the handle in the caller's storage.
        bool borrowed_handle() const { return implicit_borrow && is_class_type(type); }
        bool by_address() const { return !borrowed_handle() && (borrow != borrow_kind::none || implicit_borrow); }
    };

    struct variable_symbol {
        node_id declaration;
        bool read_only;
        // Absent until the initializer is typed. An invalid annotation is error.
        std::optional<type_symbol> type;
        // Local aliases retain a source name for tooling but have no storage of their own.
        std::optional<symbol_id> borrowed_from{};
        // A field projection keeps its own type and the path into the enclosing record.
        std::optional<node_id> borrowed_field{};
        bool reassigned = false;
        bool read_only_path = false;
        bool restricted_view = false;
        // An owning local selected for named result construction.
        bool return_slot = false;

        bool alias() const { return borrowed_from || borrowed_field; }
    };

    struct symbol {
        std::string name;
        source_span name_span;
        std::variant<function_symbol, parameter_symbol, variable_symbol> value;
        // A match subject, iteration cursor or saved bound has no source name.
        [[nodiscard]] static bool implicit_local_name(std::string_view name) {
            return name.starts_with("(") || name.starts_with("[") || name == "for" || name == "catch" || name == ".." || name == "..<";
        }
        [[nodiscard]] bool is_implicit_local() const { return implicit_local_name(name); }

        // The signature carries the storage type. Keep the source identity for
        // assignment, argument and return checks before lowering.
        std::optional<std::size_t> scalar{};
    };
} // namespace mamba
