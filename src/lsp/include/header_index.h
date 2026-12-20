#pragma once

#include <filesystem>
#include <future>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace jvav {
    // Discovery is separate from the compiler's bindings. Only a real import
    // makes a declaration visible or causes Clang to process a file.
    class header_index {
    public:
        struct match {
            std::string name, literal, detail;
            int kind;
            bool cpp;
        };

        header_index(std::span<const std::string> includes, std::string project, std::set<std::filesystem::path> directories, std::set<std::filesystem::path> nested);
        void invalidate(const std::filesystem::path& path);
        std::vector<match> find(const std::filesystem::path& directory, std::string_view qualifier, std::string_view prefix, bool types_only);

    private:
        enum class origin { standard, include, local };
        struct header {
            std::string name;
            origin source;
        };
        struct symbol {
            std::string name, owner;
            std::size_t file;
            int kind;
            bool cpp;
        };

        std::vector<std::string> includes;
        std::filesystem::path project;
        std::set<std::filesystem::path> directories, nested;
        bool dirty = false;
        std::vector<header> headers;
        std::vector<symbol> symbols;
        // Destroyed before its inputs. Only the initial pass runs in parallel
        // with the first compilation, without touching the compiler snapshot.
        std::future<void> initial_scan;
        void build();
        void index_file(const std::filesystem::path& path, std::string_view text, std::size_t file);
        void index_standard(std::string_view name, std::string_view group, bool cpp, std::size_t file);
    };
} // namespace jvav
