#include "toolchain.h"

#include <algorithm>

namespace jvav {
    namespace {
        struct language_selection {
            mamba::language_pack pack = mamba::language_pack::from_environment();
            strings compiler_options;

            void select(const std::string& option, std::string value) {
                try {
                    if (option == "--language-pack") {
                        // Mamba runs in the project or dependency directory.
                        value = utf8(fs::absolute(path_from(value)));
                        pack = pack.load(value.c_str());
                    } else {
                        pack = pack.select_locale(value);
                    }
                } catch (const std::invalid_argument& e) {
                    throw usage_error(e.what());
                }
                compiler_options = {option, value};
            }
        };

        thread_local language_selection selected;
    }

    const mamba::language_pack& command_language() { return selected.pack; }

    strings compiler_command(std::initializer_list<std::string> arguments) {
        auto command = selected.compiler_options;
        command.insert(command.end(), arguments);
        return command;
    }

    arguments parse_arguments(int argc, char** argv, std::initializer_list<std::string_view> values, invocation mode) {
        selected = {};
        arguments result;
        bool help = false;
        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            if (mode == invocation::script && (arg == "-e" || arg.starts_with("-e="))) {
                if (arg == "-e" && ++i == argc) throw usage_error(message(msg::missing_language, "-e"));
                result.command = "eval";
                result.positional.emplace_back(arg == "-e" ? argv[i] : arg.substr(3));
                ++i;
                if (i < argc && std::string_view(argv[i]) == "--") ++i;
                result.forwarded.assign(argv + i, argv + argc);
                break;
            }
            if (mode == invocation::script && (!arg.starts_with('-') || arg == "--")) {
                if (arg == "--") ++i;
                if (i == argc) throw usage_error(message(msg::jvav_file));
                result.command = "run";
                result.positional.emplace_back(argv[i]);
                ++i;
                if (i < argc && std::string_view(argv[i]) == "--") ++i;
                result.forwarded.assign(argv + i, argv + argc);
                break;
            }
            if (arg == "--") {
                if (result.command != "run" && i + 1 < argc) throw usage_error(message(msg::kdj_forwarded_args));
                result.forwarded.assign(argv + i + 1, argv + argc);
                break;
            }
            if (arg == "-h" || arg == "--help") {
                help = true;
                continue;
            }
            if (!arg.starts_with('-')) {
                if (result.command.empty()) result.command = arg;
                else result.positional.push_back(arg);
                continue;
            }
            const auto equal = arg.find('=');
            const auto key = arg.substr(0, equal);
            std::string value;
            const bool language_option = key == "--locale" || key == "--language-pack";
            if (mode == invocation::script && !language_option && key != "--progress" && arg != "--wasm" && arg != "-i") {
                if (arg != "--version") throw usage_error(message(msg::unknown_option, key));
                result.command = "version";
                return result;
            }
            if (language_option || key == "--project" || std::ranges::find(values, key) != values.end()) {
                if (equal != arg.npos) value = arg.substr(equal + 1);
                else if (++i < argc && !std::string_view(argv[i]).starts_with("--")) value = argv[i];
                if (value.empty()) throw usage_error(message(msg::missing_language, key));
                if (key == "--progress" && value != "compact" && value != "plain" && value != "full" &&
                    value != "replay" && value != "off")
                    throw usage_error(message(msg::unknown_option, "--progress=" + value));
                if (language_option) {
                    selected.select(key, std::move(value));
                    continue;
                }
            } else if (equal != arg.npos) throw usage_error(message(msg::kdj_unexpected_value, key));
            result.options[key] = std::move(value);
        }
        if (help) result.command = "help";
        if (mode == invocation::script && !help) {
            if (result.command.empty()) result.command = "shell";
            if (result.has("-i") && result.command != "shell") throw usage_error(message(msg::kdj_unexpected_argument, "-i"));
            if (result.has("--wasm") && result.command != "run") throw usage_error(message(msg::jvav_file));
        }
        if (result.command.empty()) throw usage_error(message(msg::kdj_missing_command));
        return result;
    }

    std::string arguments::get(std::string_view key) const {
        auto it = options.find(key);
        return it == options.end() ? std::string{} : it->second;
    }

    void arguments::require_options(std::initializer_list<std::string_view> allowed, std::size_t max_args) const {
        for (const auto& [option, value] : options) {
            if (option != "--project" && std::ranges::find(allowed, option) == allowed.end())
                throw usage_error(message(msg::kdj_unknown_option, command, option));
        }
        if (positional.size() > max_args) throw usage_error(message(msg::kdj_unexpected_argument, positional[max_args]));
    }

    fs::path arguments::root() const {
        auto directory = has("--project") ? fs::canonical(path_from(get("--project"))) : fs::canonical(".");
        if (directory.filename() == "build.jvav" && fs::is_regular_file(directory)) directory = directory.parent_path();
        for (;;) {
            if (fs::is_regular_file(directory / "build.jvav")) return directory;
            if (has("--project") || directory == directory.root_path()) break;
            directory = directory.parent_path();
        }
        throw error(message(msg::kdj_no_project));
    }
}
