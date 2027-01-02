#include "toolchain.h"
#include "shell.h"

#include <boost/nowide/args.hpp>
#include <boost/nowide/iostream.hpp>

namespace {
    using namespace jvav;

    int run_script(const arguments& args, const fs::path& source) {
        const auto cwd = fs::current_path();
        temporary_directory stage;
        auto command = compiler_command({"--script"});
        if (args.has("--progress")) command.push_back("--progress=" + args.get("--progress"));
        if (args.has("--wasm")) {
            if (!args.forwarded.empty()) throw usage_error(message(msg::kdj_unexpected_argument, args.forwarded.front()));
            const auto module = utf8(stage.path() / "script.wasm");
            command.insert(command.end(), {"--emit-wasm", utf8(source), "-o", module});
            const auto status = launch(compiler(), command, cwd);
            if (status.code) return status.code;
            const auto runner = tool_directory() / "jvav-wasm" / "run.mjs";
            return launch("node", { utf8(runner), module }, cwd).code;
        }
#ifdef _WIN32
        const auto program = stage.path() / "script.exe";
#else
        const auto program = stage.path() / "script";
#endif
        command.insert(command.end(), {"-O0", utf8(source)});
        build_executable(cwd, program, std::move(command), false, false);
        return launch(program, args.forwarded, cwd).code;
    }

    int execute(const arguments& args) {
        if (args.command == "help") {
            boost::nowide::cout << message(msg::jvav_help) << '\n';
            return 0;
        }
        if (args.command == "version") {
            const auto version = tool_directory().parent_path() / "VERSION";
            boost::nowide::cout << "Jvav " << (fs::is_regular_file(version) ? read_file(version) : "development\n");
            return 0;
        }
        if (args.command != "run") return run_shell(args, run_script);
        const auto source = fs::absolute(path_from(args.positional.front()));
        if (source.extension() != ".jvav") throw usage_error(message(msg::jvav_file));
        return run_script(args, source);
    }
} // namespace

int main(int argc, char** argv) try {
    boost::nowide::args utf8_args(argc, argv);
    return execute(jvav::parse_arguments(argc, argv, {"--progress"}, jvav::invocation::script));
} catch (const jvav::usage_error& e) {
    boost::nowide::cerr << "jvav: " << jvav::message(jvav::msg::error) << ": " << e.what() << '\n';
    return 2;
} catch (const std::exception& e) {
    boost::nowide::cerr << "jvav: " << jvav::message(jvav::msg::error) << ": " << e.what() << '\n';
    return 1;
}
