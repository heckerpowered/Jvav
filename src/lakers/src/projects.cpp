#include "projects.h"

#include <project_target.h>
#include <build_display.h>
#include <algorithm>
#include <future>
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
            auto directory = build_directory(root, true) / (options.emit == "wasm" ? "wasm" : options.target.empty() ? host : options.target);
            ensure_directory(directory);
            directory /= options.release ? "release" : "debug";
            ensure_directory(directory);
            return directory;
        }

        std::string suffix(const std::string& kind, std::string_view os) {
            const bool windows = os == "windows" || os == "uefi";
            if (kind == "driver") return ".sys";
            if (kind == "object") return windows ? ".obj" : ".o";
            if (kind == "llvm") return ".ll";
            if (kind == "msil") return ".dll";
            if (kind == "jvm") return ".class";
            if (kind == "wasm") return ".wasm";
            if (os == "android") return ".so";
            if (os == "ios") return ".dylib";
            if (os == "uefi") return ".efi";
            return windows ? ".exe" : "";
        }

        void append_instance_limits(strings& command, const arguments& args) {
            for (const auto option : {"--max-template-instances", "--max-instances-per-template"})
                if (args.has(option)) command.insert(command.end(), {option, args.get(option)});
        }

        void append_cpu_features(strings& command, const arguments& args) {
            if (args.has("--cpu-features")) {
                const auto selected = args.get("--cpu-features");
                std::string_view features = selected;
                for (;;) {
                    const auto comma = features.find(',');
                    const auto name = features.substr(0, comma);
                    if (name.empty() || name.starts_with('-')) throw usage_error(message(msg::machine_feature_option));
                    command.insert(command.end(), {"--cpu-feature", std::string(name)});
                    if (comma == features.npos) break;
                    features.remove_prefix(comma + 1);
                }
            }
        }

        std::string application_subsystem(const helicopter::project& project, const arguments& args) {
            if (args.has("--subsystem")) return args.get("--subsystem");
            if (const auto* native = project.description.if_contains("native"))
                if (const auto* value = native->as_object().if_contains("subsystem")) return text(*value);
            return {};
        }

        void publish_debug_symbols(const fs::path& output, const fs::path& staging, const fs::path& directory) {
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
                temporary_directory previous(staging);
                const auto backup = previous.path() / symbols.filename();
                fs::rename(destination, backup);
                try {
                    fs::rename(symbols, destination);
                } catch (...) {
                    fs::rename(backup, destination);
                    throw;
                }
            }
        }

        fs::path emit(const helicopter::resolution& graph, strings command, const arguments& args) {
            const auto& project = graph.root;
            const auto& options = graph.build;
            const auto& root = project.root;
            const auto product = text(project.description.at("kind"));
            const bool library = product == "library";
            const bool mixed = project.description.at("mixed").as_bool();
            const bool editor = args.has("--launch");
            const bool launch = editor || args.command == "run";
            if (launch) {
                if (managed_output(options.emit) || (!options.target.empty() && options.target != mamba::host_project_target.name()))
                    throw error(message(msg::lakers_target_launch));
                if (library) throw error(message(msg::lakers_library));
            }

            const auto default_kind = library ? "object" : product == "driver" ? "driver" : "executable";
            const auto kind = options.emit.empty() ? default_kind : options.emit;
            const auto* signing = project.description.if_contains("testSign");
            const bool project_test_sign = signing && signing->as_bool();
            if (project_test_sign && product != "driver" && kind != "driver") throw error(message(msg::lakers_sign_driver));
            const bool sign = kind == "driver" && (args.has("--test-sign") || project_test_sign);
            if (mixed && kind != "executable") throw error(message(msg::lakers_mixed));

            const auto os = mamba::native_project_target(options.target).os;
            const auto subsystem = kind == "executable" ? application_subsystem(project, args) : std::string{};
            if (!subsystem.empty() && (os != "windows" || mixed || !mamba::valid_windows_subsystem(subsystem)))
                throw usage_error(message(msg::windows_subsystem));
            if (kind == "driver" && (os != "windows" || editor)) throw error(message(msg::driver_options));
            append_cpu_features(command, args);
            const auto name = path_from(project.name + suffix(kind, os));
            if (name.empty() || name.has_parent_path() || name == "." || name == "..") throw error(message(msg::lakers_output_name));
            const bool direct = !options.target.empty() && kind == "executable" && !mixed;
            const bool debug = kind != "driver" && !options.release && !args.has("--no-debug") &&
                !(direct && (os == "windows" || os == "uefi"));
            if (!managed_output(kind)) {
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
                result = build_executable(root, output, std::move(command), debug, editor, subsystem);
            } else {
                if (!subsystem.empty()) command.insert(command.end(), {"--subsystem", subsystem});
                if (kind != "executable") command.push_back(output_flag(kind));
                command.insert(command.end(), {"-o", utf8(output)});
                invoke(compiler(), command, root);
            }

            if (sign) test_sign_driver(root, output);
            graph.stage_runtimes(stage.path());
            publish_debug_symbols(output, stage.path(), directory);

            for (const auto& [library, file] : graph.runtimes)
                fs::rename(stage.path() / library, directory / library);

            if (kind == "driver") publish_driver(output, program, sign);
            else fs::rename(output, program);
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
            auto scratch = [&]() {
                if (!temporary) temporary.emplace();
                return temporary->path();
            };
            if (const auto* native = plan.if_contains("native")) {
                if (const auto* layout = native->as_object().if_contains("layout")) {
                    const auto script = scratch() / "layout.ld";
                    create_file(script, text(*layout));
                    command.insert(command.end(), {"--linker-script", utf8(script)});
                } else if (const auto* path = native->as_object().if_contains("linkerScript")) {
                    command.insert(command.end(), {"--linker-script", text(*path)});
                }
                if (!native->at("redZone").as_bool()) command.push_back("--no-red-zone");
                if (!native->at("simd").as_bool()) command.push_back("--no-simd");
                if (const auto* policy = native->as_object().if_contains("allocationFailure"))
                    command.insert(command.end(), {"--allocation-failure", text(*policy)});
                const auto model = text(native->at("codeModel"));
                if (!model.empty()) command.insert(command.end(), {"--code-model", model});
            }
            if (!plan.at("packages").as_array().empty() || plan.contains("defines")) {
                const auto file = scratch() / "plan.json";
                create_file(file, json::serialize(plan));
                command.insert(command.end(), {"--dependency-plan", utf8(file)});
            }
            return command;
        }

        // Target resolution can select different imports, sources and package versions.
        // Keep the dependency plan alive until the corresponding compiler exits.
        struct executable_input {
            std::string name;
            helicopter::resolution graph;
            std::string key;
            bool cached = false;
        };

        struct artifact_plan {
            std::vector<executable_input> inputs;
            std::string output;
        };

        std::string compilation_key(const helicopter::resolution& graph, const arguments& args) {
            const auto tool = compiler();
            const auto modified = std::chrono::duration_cast<std::chrono::nanoseconds>(fs::last_write_time(tool).time_since_epoch());
            std::string key = json::serialize(graph.plan()) + script_digest(utf8(tool)) +
                std::to_string(modified.count()) + ":" + args.get("--cpu-features");
            // A cached image must not bypass a newly requested lower budget.
            key += script_digest(args.has("--max-template-instances") ? args.get("--max-template-instances") : environment("MAMBA_MAX_TEMPLATE_INSTANCES"));
            key += script_digest(args.has("--max-instances-per-template") ? args.get("--max-instances-per-template") : environment("MAMBA_MAX_INSTANCES_PER_TEMPLATE"));
            const auto add = [&](const helicopter::project& package) {
                for (const auto& source : package.description.at("sources").as_array()) {
                    const auto path = path_from(text(source));
                    key += script_digest(utf8(path)) + file_digest(path);
                }
            };
            if (const auto* native = graph.root.description.if_contains("native")) {
                if (const auto* file = native->as_object().if_contains("linkerScript")) {
                    const auto path = path_from(text(*file));
                    const auto script = read_file(path);
                    // External scripts may pull in inputs unknown to the source graph.
                    if (script.contains("INCLUDE") || script.contains("INPUT") || script.contains("GROUP")) return {};
                    key += script_digest(script);
                }
            }
            add(graph.root);
            for (const auto& [_, package] : graph.packages) add(package);
            return script_digest(key);
        }

        bool reusable(const json::object& state, const fs::path& path, const std::string& key) {
            if (key.empty() || !fs::is_regular_file(fs::symlink_status(path))) return false;
            const auto* value = state.if_contains(utf8(path.filename()));
            return value && value->is_string() && value->as_string() == key + file_digest(path);
        }

        artifact_plan resolve_artifacts(const helicopter::resolution& graph, const arguments& args) {
            const auto& root = graph.root.root;
            const auto& artifacts = graph.root.description.at("artifacts").as_object();
            std::set<std::string> names;
            artifact_plan plan;
            for (const auto& [field, target] : artifacts) {
                const std::string name(field);
                auto folded = name;
                for (auto& c : folded) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                if (name.empty() || name.front() == '.' || name.back() == '.' ||
                    name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != name.npos ||
                    !names.insert(folded).second) throw error(message(msg::lakers_output_name));
                if (target.is_null()) {
                    if (!plan.output.empty()) throw error(message(msg::lakers_output_name));
                    plan.output = name;
                    continue;
                }
                helicopter::request request;
                request.locked = args.has("--locked");
                request.offline = args.has("--offline");
                request.build = graph.build;
                request.build.target = text(target);
                const auto native = mamba::native_project_target(request.build.target);
                if (native.os.empty()) throw error(message(msg::llvm_target, request.build.target));
                request.build.target = native.name();
                auto selected = helicopter::restore(root, request);
                if (selected.root.script != graph.root.script) throw error(message(msg::heli_script_changed, utf8(root / "build.jvav")));
                if (selected.root.description.at("mixed").as_bool()) throw error(message(msg::lakers_mixed));
                auto key = args.command == "check" ? std::string{} : compilation_key(selected, args);
                plan.inputs.push_back({name, std::move(selected), std::move(key)});
            }
            if (plan.output.empty()) throw error(message(msg::lakers_output_name));
            return plan;
        }

        void compile_inputs(std::vector<executable_input>& inputs, const arguments& args,
                            const fs::path& stage, const json::object& previous, build_display* display) {
            const bool check = args.command == "check";
            std::vector<std::future<void>> jobs;
            std::vector<std::string> names;
            std::size_t finished = 0;
            auto join = [&] {
                if (jobs.empty()) return;
                // One batch owns the terminal. Child diagnostics can arrive
                // at any time, so never move the cursor over their output.
                if (display) {
                    const auto deadline = display->plain ? build_display::clock::now() :
                        display->start + build_display::delay;
                    std::string active;
                    for (std::size_t i = 0; i < jobs.size(); ++i) {
                        if (jobs[i].wait_until(deadline) != std::future_status::ready)
                            active += "> " + names[i] + '\n';
                    }
                    if (!active.empty())
                        boost::nowide::cerr << display->header(static_cast<int>(90 * finished / inputs.size()), "COMPILING") + "\n" + active;
                }
                for (auto& job : jobs) job.get();
                finished += jobs.size();
                jobs.clear();
                names.clear();
            };
            for (auto& input : inputs) {
                input.cached = !check && reusable(previous, stage.parent_path() / input.name, input.key);
                if (input.cached) {
                    ++finished;
                    continue;
                }
                names.push_back(input.name);
                jobs.push_back(std::async(std::launch::async, [&, item = &input] {
                    std::optional<temporary_directory> temporary;
                    auto command = source_command(item->graph.root.root, item->graph.plan(), temporary);
                    item->graph.build.append_to(command);
                    append_instance_limits(command, args);
                    // Up to four independent compilers share stderr in this recipe.
                    if (display || args.has("--progress")) command.push_back("--progress=off");
                    if (!check) {
                        append_cpu_features(command, args);
                        const auto subsystem = application_subsystem(item->graph.root, args);
                        if (!subsystem.empty()) command.insert(command.end(), {"--subsystem", subsystem});
                        command.insert(command.end(), {item->graph.build.release ? "-O2" : "-O0", "-o", utf8(stage / item->name)});
                    }
                    invoke(compiler(), command, item->graph.root.root);
                }));
                if (jobs.size() == 4) join();
            }
            join();
        }

        fs::path build_artifacts(const helicopter::resolution& graph, const arguments& args) {
            const auto& root = graph.root.root;
            const auto& description = graph.root.description;
            const auto& artifacts = description.at("artifacts").as_object();
            const bool check = args.command == "check";
            if ((!check && args.command != "build") || args.has("--launch"))
                throw usage_error(message(msg::lakers_artifact_launch));

            auto [inputs, output] = resolve_artifacts(graph, args);
            workspace_lock guard(state_directory(root) / "build.lock");
            const auto directory = check ? state_directory(root) : output_directory(root, args, graph.build);
            temporary_directory stage(directory);
            const auto state_file = directory / ".artifacts.json";
            json::object previous, next;
            if (!check && fs::is_regular_file(fs::symlink_status(state_file))) {
                boost::system::error_code ec;
                auto data = json::parse(read_file(state_file), ec);
                if (!ec && data.is_object()) previous = std::move(data.as_object());
            }

            build_display display;
            display.plain = args.get("--progress") == "plain";
            const bool show = display.plain || (args.get("--progress") != "off" && display.resize());
            compile_inputs(inputs, args, stage.path(), previous, show ? &display : nullptr);
            if (check) {
                if (show) display.report(100, "CHECKED");
                return {};
            }
            if (show) display.report(90, "PACKAGING");

            std::string key = json::serialize(artifacts);
            for (const auto& input : inputs) {
                const auto digest = file_digest((input.cached ? directory : stage.path()) / input.name);
                next[input.name] = input.key + digest;
                key += digest;
            }
            const auto* watched = description.if_contains("artifactKey");
            key = watched ? script_digest(key + text(*watched)) : std::string{};
            const auto installed = directory / output;
            const auto generated = stage.path() / output;
            if (!reusable(previous, installed, key)) {
                for (const auto& input : inputs) {
                    if (input.cached) fs::copy_file(directory / input.name, stage.path() / input.name);
                }
                auto command = compiler_command({"--describe-project", "--json", "--project", utf8(root),
                                                 "--materialize-artifacts", utf8(stage.path())});
                graph.build.append_to(command);
                if (!graph.build.product.empty()) command.insert(command.end(), {"--product", graph.build.product});
                const auto result = compiler_report(command, root);
                if (result.at("artifacts") != artifacts || read_file(root / "build.jvav") != graph.root.script)
                    throw error(message(msg::heli_script_changed, utf8(root / "build.jvav")));
                if (!fs::is_regular_file(fs::symlink_status(generated))) throw error(message(msg::project_script_result));
                next[output] = key + file_digest(generated);
            } else next[output] = previous.at(output);

            // Publish only after all compilation and packaging steps succeed.
            for (const auto& input : inputs) {
                if (!input.cached) fs::rename(stage.path() / input.name, directory / input.name);
            }
            if (fs::exists(generated)) fs::rename(generated, installed);
            if (previous != next && !args.has("--output-dir")) replace_file(state_file, json::serialize(next));
            if (show) display.report(100, "BUILT");
            boost::nowide::cout << utf8(installed) << '\n';
            return installed;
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
        append_instance_limits(command, args);
        if (args.has("--progress")) command.push_back("--progress=" + args.get("--progress"));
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
        const auto* artifacts = graph.root.description.if_contains("artifacts");
        if (args.command == "metadata") {
            if (artifacts) plan["artifacts"] = *artifacts;
            if (!graph.order.empty()) list_sources(root, std::move(plan));
            else {
                plan["sources"] = graph.root.description.at("sources");
                boost::nowide::cout << json::serialize(plan) << '\n';
            }
            return {};
        }
        if (artifacts && graph.build.target.empty() && graph.build.emit.empty()) {
            if (args.has("--subsystem")) throw usage_error(message(msg::windows_subsystem));
            if (graph.root.description.contains("testSign") || graph.root.description.at("kind") == "driver")
                throw usage_error(message(msg::lakers_sign_driver));
            return build_artifacts(graph, args);
        }
        // Helicopter already ran the root script while resolving this graph.
        std::optional<temporary_directory> temporary;
        auto command = source_command(root, plan, temporary);
        graph.build.append_to(command);
        append_instance_limits(command, args);
        if (args.has("--progress")) command.push_back("--progress=" + args.get("--progress"));
        if (args.command == "check") {
            invoke(compiler(), command, root);
            return {};
        }
        return emit(graph, std::move(command), args);
    }
}
