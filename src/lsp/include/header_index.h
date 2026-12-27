#pragma once

#include <code_analysis/binding/types.h>

#include <condition_variable>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace jvav {
    // A prefix supplied by Jvav lets the editor show a usable list even
    // before the first header matches. Narrowing an incomplete list retries.
    struct header_completion {
        bool has_prefix = false;
        bool incomplete = false;
    };

    // Discovery is separate from the compiler's bindings. Only a real import
    // makes a declaration visible or causes Clang to process a file.
    class header_index {
    public:
        struct match {
            std::string name, literal, detail;
            int kind;
            bool cpp;
            bool unsafe = false;
        };

        // Only the first argument is known while typing a dot call. Keep
        // aliases and dependent C++ parameters open until Clang sees the call.
        struct parameter {
            enum class kind { concrete, alias, record, pointer, callback, cpp_value, arithmetic, integral, unsigned_integer, algorithm };
            kind category;
            mamba::type_symbol type = mamba::type_symbol::error;
            bool unsafe = false;
            auto operator<=>(const parameter&) const = default;
        };
        using accepts_receiver = std::function<bool(const parameter&, bool cpp)>;

        header_index(std::span<const std::string> includes, std::string project, std::set<std::filesystem::path> directories, std::set<std::filesystem::path> nested);
        void invalidate(const std::filesystem::path& path);
        bool pending();
        bool supersedes_preview();
        // Scheduling hint independent of workspace discovery. Only find()
        // determines which headers are actually available to the caller.
        static std::size_t standard_prefix_count(char initial);
        bool standard_cpp_import(std::string_view literal) const;
        std::vector<match> find(const std::filesystem::path& directory, std::string_view qualifier, std::string_view prefix, bool types_only, const accepts_receiver& accepts = {}, header_completion* completion = nullptr);

    private:
        header_index();
        enum class origin { standard, include, local };
        struct header {
            std::string name;
            origin source;
            std::filesystem::path include_path{};
        };
        struct symbol {
            std::string name, owner;
            std::size_t file;
            int kind;
            bool cpp;
            std::optional<parameter> first{};

            bool same_export(const symbol& other) const {
                return file == other.file && name == other.name && owner == other.owner;
            }
        };

        std::vector<std::string> includes;
        std::filesystem::path project;
        std::set<std::filesystem::path> directories, nested;
        std::mutex access;
        bool dirty = false;
        std::vector<header> headers;
        std::vector<symbol> symbols;
        std::map<std::pair<parameter, bool>, std::vector<std::size_t>> receiver_groups;
        // Each completed file is published as a unit. The append-only view
        // closes before sorting, or on failure of the discovery task.
        std::mutex progress;
        std::condition_variable published;
        bool closed = false;
        // Destroyed before its inputs. Only the initial pass runs in parallel
        // with the first compilation, without touching the compiler snapshot.
        std::future<void> initial_scan;
        void close_discovery();
        void build();
        void sort_symbols(std::vector<symbol>& entries) const;
        std::vector<match> find_discovered(const std::filesystem::path& directory, std::string_view prefix, bool types_only);
        void index_file(const std::filesystem::path& path, std::string_view text, std::size_t file);
        void index_standard(std::string_view name, std::string_view group, bool cpp, std::size_t file);
        std::vector<match> lookup(std::span<const symbol> entries, const std::filesystem::path& directory, std::string_view qualifier, std::string_view prefix, bool types_only, const accepts_receiver& accepts, std::span<const std::string> pending_includes = {}) const;
    };
} // namespace jvav
