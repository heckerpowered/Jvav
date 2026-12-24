#include "projects.h"

#include <project_target.h>
#include <algorithm>
#include <boost/nowide/iostream.hpp>

namespace jvav::lakers {
    void create(const fs::path& root, bool library, bool fresh) {
        if (fresh && fs::exists(root) && (!fs::is_directory(root) || !fs::is_empty(root)))
            throw error(message(msg::lakers_not_empty, utf8(root)));
        const auto name = utf8(root.filename());
        helicopter::require_package_name(name);
        const auto script = root / "build.jvav";
        const auto src = root / "src";
        if (fs::exists(script) || fs::is_symlink(script)) throw error(message(msg::lakers_exists, utf8(script)));
        if (fs::is_symlink(src)) throw error(message(msg::lakers_init_symlink, utf8(src)));

        const std::string declaration = library ? "context.library" : "context.executable";
        const auto description = "import std.build\n\nfun build(context: build_context) {\n    " + declaration + "(\"" + name + "\") {\n        version = \"0.1.0\"\n    }\n}\n";
        fs::create_directories(src);
        if (fs::is_empty(src)) {
            if (library) {
                auto space = name;
                std::ranges::replace(space, '-', '_');
                create_file(src / (space + ".jvav"), "namespace " + space + "\n");
            } else {
                create_file(src / "main.jvav", R"(import std.io

fun main(): int {
    println("Hello, Jvav!")
    return 0
}
)");
            }
        }
        if (!fs::exists(root / ".gitignore")) create_file(root / ".gitignore", "/.lakers/\n");
        create_file(script, description);
        boost::nowide::cerr << message(library ? msg::lakers_created_library : msg::lakers_created_project, name, utf8(root)) << '\n';
    }

    namespace {
#ifdef _WIN32
        constexpr auto host = "amd64-win32";
#else
#ifdef __APPLE__
#ifdef __aarch64__
        constexpr auto host = "arm64-darwin";
#else
        constexpr auto host = "x86_64-darwin";
#endif
#else
#ifdef __aarch64__
        constexpr auto host = "aarch64-linux";
#else
        constexpr auto host = "x86_64-linux";
#endif
#endif
#endif
        fs::path build_directory(const fs::path& root, bool create) {
            const auto directory = root / ".lakers" / "build";
            const auto marker = directory / ".lakers-output";
            if (create && fs::create_directory(directory)) create_file(marker, "1\n");
            if (fs::is_symlink(directory) || fs::canonical(directory) != directory ||
                !fs::is_regular_file(marker) || fs::is_symlink(marker))
                throw error(message(msg::lakers_unmanaged, utf8(directory)));
            const auto version = read_file(marker);
            if (version != "1\n" && version != "1\r\n") throw error(message(msg::lakers_build_version));
            return directory;
        }

        fs::path output_directory(const fs::path& root, const arguments& args, const helicopter::build_options& options) {
            if (args.has("--output-dir")) {
                auto directory = fs::canonical(path_from(args.get("--output-dir")));
                if (!fs::is_directory(directory) || !fs::is_empty(directory))
                    throw error(message(msg::lakers_editor_directory));
                return directory;
            }
            auto directory = build_directory(root, true) / (options.target.empty() ? host : options.target);
            ensure_directory(directory);
            directory /= options.release ? "release" : "debug";
            ensure_directory(directory);
            return directory;
        }

        std::string suffix(const std::string& kind, std::string_view os) {
            const bool windows = os == "windows" || os == "uefi";
            if (kind == "object") return windows ? ".obj" : ".o";
            if (kind == "llvm") return ".ll";
            if (kind == "msil") return ".dll";
            if (kind == "jvm") return ".class";
            if (os == "android") return ".so";
            if (os == "ios") return ".dylib";
            if (os == "uefi") return ".efi";
            return windows ? ".exe" : "";
        }

        fs::path emit(const helicopter::resolution& graph, strings command, const arguments& args) {
            const auto& project = graph.root;
            const auto& options = graph.build;
            const auto& root = project.root;
            const bool library = text(project.description.at("kind")) == "library";
            const bool mixed = project.description.at("mixed").as_bool();
            const bool editor = args.has("--launch");
            if (library && (editor || args.command == "run"))
                throw error(message(msg::lakers_library));
            const auto kind = !options.emit.empty() ? options.emit : library ? "object" : "executable";
            if (mixed && kind != "executable") throw error(message(msg::lakers_mixed));
            const auto os = mamba::native_project_target(options.target).os;
            const auto name = path_from(project.name + suffix(kind, os));
            if (name.empty() || name.has_parent_path() || name == "." || name == "..") throw error(message(msg::lakers_output_name));
            const bool direct = !options.target.empty() && kind == "executable" && !mixed;
            const bool debug = !options.release && !args.has("--no-debug") && !(direct && (os == "windows" || os == "uefi"));
            if (kind != "jvm" && kind != "msil") {
                command.push_back(options.release ? "-O2" : "-O0");
                if (debug) command.push_back("-g");
            }

            workspace_lock guard(state_directory(root) / "build.lock");
            const auto directory = output_directory(root, args, options);
            temporary_directory stage(directory);
            const auto output = stage.path() / name;
            const auto program = directory / name;
            json::object result;
            if (kind == "executable" && !mixed && !direct) {
                result = build_executable(root, output, std::move(command), debug, editor);
            } else {
                if (kind != "executable") command.push_back(output_flag(kind));
                command.insert(command.end(), {"-o", utf8(output)});
                invoke(compiler(), command, root);
            }

            graph.stage_runtimes(stage.path());
            auto pdb = output;
            pdb.replace_extension(".pdb");
            for (const auto& symbols : {path_from(utf8(output) + ".dSYM"), pdb}) {
                if (symbols == output || !fs::exists(symbols)) continue;
                const auto destination = directory / symbols.filename();
                if (!fs::is_directory(destination) || fs::is_symlink(destination)) {
                    fs::rename(symbols, destination);
                    continue;
                }
                // A nonempty macOS dSYM bundle cannot be replaced in one rename.
                temporary_directory previous(stage.path());
                const auto backup = previous.path() / symbols.filename();
                fs::rename(destination, backup);
                try {
                    fs::rename(symbols, destination);
                } catch (...) {
                    fs::rename(backup, destination);
                    throw;
                }
            }
            for (const auto& [library, file] : graph.runtimes)
                fs::rename(stage.path() / library, directory / library);
            fs::rename(output, program);
            if (editor) {
                const auto* files = result.if_contains("jvavDebugOptimizations");
                json::object response{{"program", utf8(program)}, {"optimizations", files ? *files : json::value(json::object{})}};
                boost::nowide::cout << json::serialize(response) << '\n';
            } else if (args.command == "build") boost::nowide::cout << utf8(program) << '\n';
            return program;
        }
    }

    void clean(const fs::path& root) {
        if (fs::exists(root / ".lakers" / "build")) {
            workspace_lock guard(state_directory(root) / "build.lock");
            fs::remove_all(build_directory(root, false));
        }
        clean_script_cache(root);
    }

    namespace {
        strings source_command(const fs::path& root, const json::object& plan, std::optional<temporary_directory>& temporary) {
            const auto* directory = plan.if_contains("sourceRoot");
            auto command = compiler_command({"--project", directory ? text(*directory) : utf8(root), "--sources-only"});
            if (!plan.at("packages").as_array().empty() || plan.contains("defines")) {
                const auto file = temporary.emplace().path() / "plan.json";
                create_file(file, json::serialize(plan));
                command.insert(command.end(), {"--dependency-plan", utf8(file)});
            }
            return command;
        }
    }

    void list_sources(const fs::path& root, json::object plan) {
        std::optional<temporary_directory> temporary;
        auto& packages = plan.at("packages").as_array();
        auto command = source_command(root, plan, temporary);
        command.insert(command.end(), {"--describe-project", "--json"});
        const auto listing = compiler_report(command, root);
        const auto& dependencies = listing.at("dependencies").as_object();
        for (auto& item : packages) item.as_object()["sources"] = dependencies.at(text(item.at("name")));
        plan["sources"] = listing.at("sources");
        boost::nowide::cout << json::serialize(plan) << '\n';
    }

    int test(const helicopter::resolution& graph, const arguments& args) {
        const auto& root = graph.root.root;
        // Keep the manifest and its binary together across concurrent runs.
        // A test build never replaces the application or a library object.
        temporary_directory work(state_directory(root));
        const auto manifest = work.path() / "tests.json";
        const auto program = work.path() / ("tests" + suffix("executable", mamba::host_project_target.os));
        std::optional<temporary_directory> temporary;
        auto command = source_command(root, graph.plan(), temporary);
        graph.build.append_to(command);
        command.insert(command.end(), {"--test-manifest", utf8(manifest)});
        if (args.has("--list")) {
            invoke(compiler(), command, root);
        } else {
            const bool debug = !graph.build.release;
            command.push_back(debug ? "-O0" : "-O2");
            if (debug) command.push_back("-g");
            if (graph.root.description.at("mixed").as_bool()) {
                command.insert(command.end(), {"-o", utf8(program)});
                invoke(compiler(), command, root);
            } else {
                build_executable(root, program, std::move(command), debug, false);
            }
        }
        boost::system::error_code ec;
        auto suite = json::parse(read_file(manifest), ec);
        if (ec || !suite.is_array()) throw error(message(msg::lakers_test_manifest));
        return run_tests(program, root, suite.as_array(), args);
    }

    fs::path build(const helicopter::resolution& graph, const arguments& args) {
        const auto& root = graph.root.root;
        auto plan = graph.plan();
        if (args.command == "metadata") {
            if (!graph.order.empty()) list_sources(root, std::move(plan));
            else {
                plan["sources"] = graph.root.description.at("sources");
                boost::nowide::cout << json::serialize(plan) << '\n';
            }
            return {};
        }
        // Helicopter already ran the root script while resolving this graph.
        std::optional<temporary_directory> temporary;
        auto command = source_command(root, plan, temporary);
        graph.build.append_to(command);
        if (args.command == "check") {
            invoke(compiler(), command, root);
            return {};
        }
        return emit(graph, std::move(command), args);
    }
}
