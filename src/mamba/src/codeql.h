#pragma once

#include <filesystem>
#include <span>
#include <string_view>

namespace mamba {
    struct compilation_context;
    class language_pack;

    struct codeql_source {
        std::string_view path;
        std::string_view original;
        std::string_view analyzed;
        bool expanded;
    };

    class codeql_output {
        std::filesystem::path trap_directory, archive_directory;

    public:
        // An empty directory selects the two destinations supplied by the CLI.
        codeql_output(const std::filesystem::path& directory, const language_pack& language);
        // Sources follow compilation order, excluding generated imports and the embedded library.
        void emit(const compilation_context& context, std::span<const codeql_source> sources) const;
    };
}
