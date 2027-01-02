#include "build_script.h"

#include <code_generation/llvm.h>
#include <messages.h>
#include <boost/asio/io_context.hpp>
#include <boost/json.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/process/v2/start_dir.hpp>
#include <boost/process/v2/stdio.hpp>

#include <cstdio>
#include <format>
#include <stdexcept>

namespace mamba {
    namespace fs = std::filesystem;
    namespace bp = boost::process::v2;

    std::string build_script::driver(const build_context& target) const {
        const auto result = boost::json::serialize(boost::json::value(jvav::utf8(directory / "result")));
        static constexpr char source[] =
#include <build_driver.inc>
        ;
        return std::format(source, target.flags(), result);
    }

    project_description build_script::read_result(const language_pack& language) {
        return observed.decode(bytes, product, root, language);
    }

    void build_script::compile(const compilation_context& compilation, const signature& info) {
        if (guard) {
            fs::remove(directory / "program.json");
            fs::remove(directory / "state.json");
            fs::remove(executable);
        }
#ifdef _WIN32
        constexpr auto format = llvm_output::windows_executable;
#else
        constexpr auto format = llvm_output::posix_executable;
#endif
        emit_llvm(compilation, format, executable.string(), {}, {}, llvm_optimization::O0);
        record_program(info);
    }

    project_description build_script::evaluate(const signature& info, const language_pack& language) {
        // A description cache hit must never substitute for materializing an output.
        auto project = artifact_directory.empty() ? cached_result(language) : std::optional<project_description>{};
        if (!project || !project->valid_name()) {
            prepare_run();
            project = run(language);
            if (!project->valid_name()) throw std::invalid_argument(language(msg::project_name));
            if (!observed.always || !project->defines.empty()) record_result(project->defines);
        }
        if (project->products.empty() && info.library) project->kind = "library";
        if (!project->artifacts.empty() && !observed.always && guard)
            project->artifact_key = jvav::script_digest(key + inputs());
        if (info.edit && info.edit->dependencies.size() == project->dependencies.size()) project->edit = info.edit;
        return std::move(*project);
    }

    project_description build_script::run(const language_pack& language) {
        // stdout belongs to the compiler's JSON protocol. Both script streams are diagnostics.
        boost::asio::io_context context;
        jvav::strings args;
        if (!artifact_directory.empty()) args.push_back(jvav::utf8(fs::canonical(artifact_directory)));
        bp::process child(context, executable, args, bp::process_start_dir(root), bp::process_stdio{{}, stderr, {}});
        if (const auto status = child.wait())
            throw std::invalid_argument(language(msg::project_script_failed, std::to_string(status)));
        const auto result = directory / "result";
        if (!fs::is_regular_file(fs::symlink_status(result)))
            throw std::invalid_argument(language(msg::project_script_result));
        bytes = jvav::read_file(result);
        return read_result(language);
    }
}
