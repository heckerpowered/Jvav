#pragma once

#include "project.h"
#include <toolchain.h>

namespace mamba {
    // The driver names its result file, so its directory must be stable across
    // invocations. Hold the workspace lock until the new result is published.
    class build_script {
    public:
        // These properties depend only on the compiled source, never on the
        // files or environment variables read when the program runs.
        struct signature {
            bool library;
            std::optional<build_edit> edit;
        };

        build_script(const std::filesystem::path& workspace, const std::filesystem::path& root, std::string_view source, build_context target);
        std::optional<signature> load_program() const;
        std::string driver(const build_context& target, bool declarations) const;
        void compile(const compilation_context& compilation, const signature& info);
        project_description evaluate(const signature& info, const language_pack& language);

    private:
        std::optional<jvav::workspace_lock> guard;
        std::optional<jvav::temporary_directory> scratch;
        std::filesystem::path root, cache_root, directory, executable, artifact_directory;
        std::string key, bytes, script_id, product;
        std::size_t source_size;
        jvav::strings files, environment;
        bool always = false;
        bool declared_inputs = false;

        void prepare_run();
        void record_program(const signature& info) const;
        std::string inputs() const;
        std::optional<project_description> cached_result(const language_pack& language);
        void record_result(const definitions& defines) const;
        project_description read_result(const language_pack& language);
        project_description run(const language_pack& language);
    };
}
