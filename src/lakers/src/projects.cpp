#include "projects.h"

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

        const std::string kind = library ? "library" : "project";
        const auto description = "import std.build\n\nconsteval fun build(context: build_context): " + kind +
            " {\n    var app = " + kind + "(\"" + name + "\", \"0.1.0\")\n    return app\n}\n";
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
        constexpr bool windows = true;
        constexpr auto host = "amd64-win32";
#else
        constexpr bool windows = false;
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

        fs::path output_directory(const fs::path& root, const arguments& args) {
            if (args.has("--output-dir")) {
                auto directory = fs::canonical(path_from(args.get("--output-dir")));
                if (!fs::is_directory(directory) || !fs::is_empty(directory))
                    throw error(message(msg::lakers_editor_directory));
                return directory;
            }
            auto directory = build_directory(root, true) / host;
            ensure_directory(directory);
            directory /= args.has("--release") ? "release" : "debug";
            ensure_directory(directory);
            return directory;
        }

        std::string suffix(const std::string& kind) {
            if (kind == "object") return windows ? ".obj" : ".o";
            if (kind == "llvm") return ".ll";
            if (kind == "msil") return ".dll";
            if (kind == "jvm") return ".class";
            return windows ? ".exe" : "";
        }

        fs::path emit(const helicopter::project& project, strings command, const arguments& args) {
            const auto& root = project.root;
            const bool library = text(project.description.at("kind")) == "library";
            const bool mixed = project.description.at("mixed").as_bool();
            const bool editor = args.has("--launch");
            if (library && (editor || args.command == "run"))
                throw error(message(msg::lakers_library));
            const auto kind = args.has("--emit") ? args.get("--emit") : library ? "object" : "executable";
            if (mixed && kind != "executable") throw error(message(msg::lakers_mixed));
            const auto name = path_from(project.name + suffix(kind));
            if (name.empty() || name.has_parent_path() || name == "." || name == "..") throw error(message(msg::lakers_output_name));
            const bool debug = !args.has("--release") && !args.has("--no-debug");
            if (kind != "jvm" && kind != "msil") {
                command.push_back(args.has("--release") ? "-O2" : "-O0");
                if (debug) command.push_back("-g");
            }

            workspace_lock guard(state_directory(root) / "build.lock");
            const auto directory = output_directory(root, args);
            temporary_directory stage(directory);
            const auto output = stage.path() / name;
            const auto program = directory / name;
            json::object result;
            if (kind == "executable" && !mixed) {
                result = build_executable(root, output, std::move(command), debug, editor);
            } else {
                if (kind != "executable") command.push_back(output_flag(kind));
                command.insert(command.end(), {"-o", utf8(output)});
                invoke(compiler(), command, root);
            }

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
        if (!fs::exists(root / ".lakers" / "build")) return;
        workspace_lock guard(state_directory(root) / "build.lock");
        fs::remove_all(build_directory(root, false));
    }

    fs::path build(const helicopter::resolution& graph, const arguments& args) {
        const auto& root = graph.root.root;
        auto command = compiler_command({"--project", utf8(root)});
        auto plan = graph.plan();
        std::optional<temporary_directory> temporary;
        if (!graph.order.empty()) {
            temporary.emplace();
            const auto file = temporary->path() / "plan.json";
            json::object input{{"version", 1}, {"packages", plan.at("packages")}};
            create_file(file, json::serialize(input));
            command.insert(command.end(), {"--dependency-plan", utf8(file)});
        }
        if (args.command == "check") {
            invoke(compiler(), command, root);
            return {};
        }
        if (args.command == "metadata") {
            if (graph.order.empty()) {
                plan["sources"] = graph.root.description.at("sources");
            } else {
                command.insert(command.end(), {"--describe-project", "--json", "--sources-only"});
                const auto listing = compiler_report(command, root);
                plan["sources"] = listing.at("sources");
                const auto& dependencies = listing.at("dependencies").as_object();
                for (auto& item : plan.at("packages").as_array())
                    item.as_object()["sources"] = dependencies.at(text(item.at("name")));
            }
            boost::nowide::cout << json::serialize(plan) << '\n';
            return {};
        }
        return emit(graph.root, std::move(command), args);
    }
}
