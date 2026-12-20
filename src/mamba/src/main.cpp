#include <mamba.h>
#include <code_analysis/standard_library.h>
#include <code_generation/llvm.h>
#include <code_generation/managed.h>
#include <code_generation/machine.h>
#include <code_generation/source_error.h>
#include <messages.h>

#include <diagnostic_printer.h>
#include "progress.h"
#include "project.h"

#include <algorithm>
#include <clocale>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <fast_io.h>

namespace {
    namespace msg = mamba::msg;
    using fast_io::io::perrln;
    using fast_io::io::println;
    using fast_io::mnp::os_c_str;

    struct machine_output {
        bool object = false;
    };

    struct output_format {
        std::string_view option;
        const char* extension;
        std::variant<mamba::llvm_output, mamba::managed_target, machine_output> target;
    };

    constexpr output_format formats[] = {
        { "--emit-machine", ".bin", machine_output{} },
        { "--emit-machine-object", ".o", machine_output{ true } },
        { "--emit-llvm", ".ll",    mamba::llvm_output::ir },
        { "-c",          ".o",     mamba::llvm_output::object },
        { "--emit-jvm",  ".class", mamba::managed_target::jvm },
        { "--emit-msil", ".dll",   mamba::managed_target::dotnet }
    };

    struct optimization_option {
        std::string_view option;
        mamba::llvm_optimization level;
    };

    constexpr optimization_option optimizations[] = {
        { "-O0", mamba::llvm_optimization::O0 },
        { "-O1", mamba::llvm_optimization::O1 },
        { "-O2", mamba::llvm_optimization::O2 },
        { "-O3", mamba::llvm_optimization::O3 },
        { "-Os", mamba::llvm_optimization::Os },
        { "-Oz", mamba::llvm_optimization::Oz }
    };

    enum class analysis_mode { none, analyze, compare };

    struct options {
        analysis_mode mode = analysis_mode::none;
        std::string_view function;
        std::vector<std::string> sources;
        std::filesystem::path build_file;
        const output_format* format = nullptr;
        mamba::llvm_optimization optimization = mamba::llvm_optimization::unspecified;
        bool debug = false;
        progress_mode progress = progress_mode::off;
        std::filesystem::path output;
        std::string_view machine, entry, native_target;
        std::vector<std::string_view> cpu_features;
    };

    options parse_options(int argc, char* argv[], mamba::language_pack& language) {
        options result;
        bool positional = false;
        for (int i = 1; i < argc; ++i) {
            const std::string_view argument = argv[i];
            if (positional || !argument.starts_with('-')) {
                result.sources.emplace_back(argv[i]);
            } else if (argument == "--") {
                positional = true;
            } else if (argument == "--progress" || argument == "--progress=replay") {
                result.progress = argument == "--progress" ? progress_mode::live : progress_mode::replay;
            } else if (argument == "--analyze" || argument == "--compare") {
                if (result.mode != analysis_mode::none || ++i == argc || !*argv[i] || argv[i][0] == '-')
                    throw std::invalid_argument(language(msg::proof_usage));
                result.mode = argument == "--compare" ? analysis_mode::compare : analysis_mode::analyze;
                result.function = argv[i];
            } else if (argument == "--locale" || argument == "--language-pack") {
                if (++i == argc || !*argv[i]) throw std::invalid_argument(language(msg::missing_language, argument));
                if (argument == "--language-pack") {
                    language = language.load(argv[i]);
                } else if (std::string_view(argv[i]) == "auto") {
                    language = mamba::language_pack::from_environment();
                } else {
                    const auto selected = mamba::language_pack::for_locale(argv[i]);
                    if (!selected) throw std::invalid_argument(language(msg::unknown_locale, argv[i]));
                    language = *selected;
                }
            } else if (const auto* format = std::ranges::find(formats, argument, &output_format::option); format != std::end(formats)) {
                if (result.format) throw std::invalid_argument(language(msg::choose_format));
                result.format = format;
                if (std::holds_alternative<machine_output>(format->target)) {
                    if (++i == argc || !*argv[i] || argv[i][0] == '-') throw std::invalid_argument(language(msg::missing_language, argument));
                    result.machine = argv[i];
                }
            } else if (const auto* level = std::ranges::find(optimizations, argument, &optimization_option::option); level != std::end(optimizations)) {
                result.optimization = level->level;
            } else if (argument == "-g") {
                result.debug = true;
            } else if (argument == "--project") {
                if (!result.build_file.empty() || ++i == argc || !*argv[i] || argv[i][0] == '-')
                    throw std::invalid_argument(language(msg::project_path));
                result.build_file = argv[i];
                if (result.build_file.filename() != "build.jvav") result.build_file /= "build.jvav";
            } else if (argument == "--target") {
                if (!result.native_target.empty()) throw std::invalid_argument(language(msg::native_target_option));
                if (++i == argc || !*argv[i] || argv[i][0] == '-') throw std::invalid_argument(language(msg::missing_language, argument));
                result.native_target = argv[i];
            } else if (argument == "--cpu-feature") {
                if (++i == argc || !*argv[i] || argv[i][0] == '-') throw std::invalid_argument(language(msg::missing_language, argument));
                result.cpu_features.emplace_back(argv[i]);
            } else if (argument == "--entry") {
                if (++i == argc || !*argv[i] || argv[i][0] == '-') throw std::invalid_argument(language(msg::missing_language, argument));
                result.entry = argv[i];
            } else if (argument == "-o") {
                if (!result.output.empty()) throw std::invalid_argument(language(msg::multiple_outputs));
                if (++i == argc || !*argv[i]) throw std::invalid_argument(language(msg::missing_output));
                result.output = argv[i];
            } else {
                throw std::invalid_argument(language(msg::unknown_option, argument));
            }
        }

        if ((result.mode != analysis_mode::none && result.format) ||
            (result.mode == analysis_mode::compare && result.sources.size() < 2))
            throw std::invalid_argument(language(msg::proof_usage));
        if (result.build_file.empty() && result.sources.empty()) throw std::invalid_argument(language(msg::no_inputs));
        if (!result.build_file.empty() && !result.sources.empty()) throw std::invalid_argument(language(msg::project_inputs));
        if (!result.entry.empty() && result.machine.empty()) throw std::invalid_argument(language(msg::machine_option));
        const bool llvm = result.format && std::holds_alternative<mamba::llvm_output>(result.format->target);
        if (result.debug && !llvm) throw std::invalid_argument(language(msg::debug_option));
        if (result.optimization != mamba::llvm_optimization::unspecified && !llvm)
            throw std::invalid_argument(language(msg::optimization_option));
        if (!result.native_target.empty() && !llvm) throw std::invalid_argument(language(msg::native_target_option));
        if (!result.cpu_features.empty() && result.machine.empty() && !llvm) throw std::invalid_argument(language(msg::machine_feature_option));
        if (!result.format) {
            if (!result.output.empty()) throw std::invalid_argument(language(msg::output_format));
            return result;
        }
#ifndef MAMBA_HAS_LLVM
        if (std::holds_alternative<mamba::llvm_output>(result.format->target)) {
            throw std::runtime_error(language(msg::no_backend));
        }
#endif
        return result;
    }

    struct input_file {
        const char* path;
        fast_io::native_file_loader mapping;
        std::optional<fast_io::error> read_error;

        std::string_view open() {
            try {
                mapping = fast_io::native_file_loader(os_c_str(path));
                if (mapping.empty()) return {};
                return { mapping.data(), mapping.size() };
            } catch (fast_io::error error) {
                read_error = error;
                return {};
            }
        }

        void report_read_error(const mamba::language_pack& language) const {
            perrln(os_c_str(path), ": ", os_c_str(language(msg::error)), ": ", os_c_str(language(msg::read_failed)), " (", *read_error, ")");
        }
    };

    void check_output(const options& arguments, const mamba::language_pack& language) {
        if (arguments.output == "-" || !std::filesystem::exists(arguments.output)) return;
        if (!arguments.build_file.empty() && std::filesystem::equivalent(arguments.build_file, arguments.output))
            throw std::invalid_argument(language(msg::overwrite_input));
        for (const auto& source : arguments.sources) {
            if (std::filesystem::equivalent(source, arguments.output))
                throw std::invalid_argument(language(msg::overwrite_input));
        }
    }

    void write_image(const std::filesystem::path& output, std::string_view bytes) {
        if (output == "-") {
            fast_io::operations::write_all(fast_io::out(), bytes.data(), bytes.data() + bytes.size());
            return;
        }

        // Publish only a complete image. A failed write or close leaves any
        // earlier output in place.
        auto temporary = output;
        temporary += ".tmp." + std::to_string(std::random_device{}());
        bool created = false;
        try {
            fast_io::native_file file(os_c_str(temporary.c_str()), fast_io::open_mode::out | fast_io::open_mode::excl);
            created = true;
            fast_io::operations::write_all(file, bytes.data(), bytes.data() + bytes.size());
            file.close();
            std::filesystem::rename(temporary, output);
        } catch (...) {
            std::error_code ignored;
            if (created) std::filesystem::remove(temporary, ignored);
            throw;
        }
    }

    std::optional<std::string> load_project(options& arguments, const mamba::language_pack& language) {
        const auto path = arguments.build_file.string();
        input_file script;
        script.path = path.c_str();
        const auto text = script.open();
        if (script.read_error) {
            script.report_read_error(language);
            return {};
        }
        std::optional<mamba::managed_target> target;
        if (arguments.format && std::holds_alternative<mamba::managed_target>(arguments.format->target))
            target = std::get<mamba::managed_target>(arguments.format->target);
        auto name = mamba::project_name(script.path, text, target, language);
        if (!name) return {};
        arguments.sources = mamba::project_sources(arguments.build_file.parent_path(), language);
        return name;
    }

    int compare_versions(const mamba::compilation_context& before, mamba::symbol_id previous,
                         const mamba::compilation_context& after, mamba::symbol_id current, const mamba::language_pack& language) {
        using enum mamba::proof::verdict;
        const auto result = mamba::proof::compare(before, previous, after, current);
        const auto status = result.status == equivalent ? msg::proof_equivalent :
                            result.status == different ? msg::proof_different : msg::proof_unknown;
        println(os_c_str(language(status)), "  ", os_c_str(result.explanation));
        if (const auto& example = result.example) {
            println(os_c_str(language(msg::proof_example, mamba::proof::function_name(after, current), mamba::proof::format_arguments(example->inputs))));
            println(os_c_str(language(msg::proof_before_after, example->before, example->after)));
        }
        return result.status == equivalent ? EXIT_SUCCESS : result.status == different ? 2 : 3;
    }

    int analyze_function(const mamba::compilation_context& context, mamba::symbol_id id, const mamba::language_pack& language) {
        const auto report = mamba::proof::analyze(context, id);
        println(os_c_str(language(msg::proof_report, mamba::proof::function_name(context, id))));
        for (const auto& test : context.function_syntax(id).contracts.conditions)
            println("    ", os_c_str(describe_contract(context, id, test)));
        for (const auto& test : report.conditions)
            println("    ", os_c_str(describe_contract(context, id, test)));
        for (const auto& fact : report.ensures) println("    ensures ", os_c_str(fact));
        for (const auto& fact : report.properties) println("    ", os_c_str(fact));
        for (const auto& item : report.observations) println("    ", os_c_str(item));
        if (!report.limitation.empty()) println("    ", os_c_str(report.limitation));
        return !report.limitation.empty() && report.properties.empty() && report.ensures.empty() ? 3 : EXIT_SUCCESS;
    }

    int compile(options arguments, const mamba::language_pack& language) {
        std::optional<std::string> project_name;
        if (!arguments.build_file.empty()) {
            project_name = load_project(arguments, language);
            if (!project_name) return EXIT_FAILURE;
        }
        if (arguments.mode != analysis_mode::none && arguments.sources.empty())
            throw std::invalid_argument(language(msg::no_inputs));
        std::filesystem::path default_output;
        if (arguments.format) {
            if (project_name) {
                default_output = *project_name + arguments.format->extension;
            } else {
                default_output = std::filesystem::path(arguments.sources.front()).filename();
                default_output.replace_extension(arguments.format->extension);
            }
            if (arguments.output.empty()) arguments.output = default_output;
            check_output(arguments, language);
        }

        std::vector<input_file> inputs(arguments.sources.size());
        std::vector<std::string_view> sources;
        sources.reserve(inputs.size());
        const auto target = mamba::source_target_for(arguments.native_target.empty() ? arguments.machine : arguments.native_target);
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            inputs[i].path = arguments.sources[i].c_str();
            const auto text = inputs[i].open();
            // Keep source indices stable for read errors and diagnostics.
            sources.push_back(mamba::source_enabled(text, target) ? text : std::string_view{});
        }

        auto check = [&]() -> std::optional<mamba::compilation_context> {
            for (const auto& file : mamba::standard_library_for(sources, arguments.machine, target)) {
                inputs.emplace_back().path = file.path;
                sources.push_back(file.text);
            }
            auto compilation = analyze_with_progress(sources, language, arguments.progress);
            bool success = true;
            for (std::size_t i = 0; i < compilation.files.size(); ++i) {
                const auto& input = inputs[i];
                if (input.read_error) {
                    input.report_read_error(language);
                    success = false;
                } else if (!print_diagnostics(compilation, i, sources, [&](std::size_t j) { return inputs[j].path; })) {
                    success = false;
                }
            }
            if (!success) return {};
            return compilation;
        };

        // The two versions are never in the same namespace. Keep the shared
        // files mapped once, but resolve each version's library independently.
        // Both compilations may contain views into the original source text.
        input_file alternate;
        std::optional<mamba::compilation_context> baseline;
        if (arguments.mode == analysis_mode::compare) {
            alternate = std::move(inputs[1]);
            const auto text = sources[1];
            inputs.erase(inputs.begin() + 1);
            sources.erase(sources.begin() + 1);
            const auto count = inputs.size();
            baseline = check();
            if (!baseline) return EXIT_FAILURE;
            inputs.resize(count);
            sources.resize(count);
            std::swap(inputs.front(), alternate);
            sources.front() = text;
        }
        const auto checked = check();
        if (!checked) return EXIT_FAILURE;
        const auto& compilation = *checked;
        if (arguments.mode != analysis_mode::none) {
            auto select = [&](const mamba::compilation_context& version, std::string_view path) {
                bool ambiguous = false;
                const auto found = version.lookup_call(version.files.front().scope, arguments.function, ambiguous);
                if (ambiguous || found == version.functions.end() || (baseline && found->second.file_index != 0))
                    throw std::invalid_argument(language(msg::proof_missing, arguments.function, path));
                return found->second;
            };
            const auto current = select(compilation, inputs.front().path);
            if (!baseline) return analyze_function(compilation, current, language);
            const auto previous = select(*baseline, arguments.sources.front());
            return compare_versions(*baseline, previous, compilation, current, language);
        }
        if (!arguments.format) return EXIT_SUCCESS;
        try {
#ifdef MAMBA_HAS_LLVM
            if (const auto* format = std::get_if<mamba::llvm_output>(&arguments.format->target)) {
                const auto paths = arguments.debug ? std::span<const std::string>(arguments.sources) : std::span<const std::string>{};
                mamba::emit_llvm(compilation, *format, arguments.output.string(), arguments.native_target, arguments.cpu_features, arguments.optimization, paths);
                return EXIT_SUCCESS;
            }
#endif
            std::string image;
            if (!arguments.machine.empty()) {
                const auto format = std::get<machine_output>(arguments.format->target);
                const auto emit = format.object ? mamba::emit_machine_object : mamba::emit_machine;
                image = emit(compilation, arguments.machine, arguments.entry.empty() ? "main" : arguments.entry, arguments.cpu_features);
            } else {
                const auto managed = std::get<mamba::managed_target>(arguments.format->target);
                const auto& name = arguments.output == "-" ? default_output : arguments.output;
                image = mamba::emit_managed(compilation, managed, name.stem().string());
            }
            write_image(arguments.output, image);
        } catch (const mamba::source_error& error) {
            const auto index = error.file_index;
            if (index >= inputs.size()) throw;
            print_diagnostic(inputs[index].path, sources[index], compilation.files[index], { error.span, error.what() });
            return EXIT_FAILURE;
        } catch (fast_io::error error) {
            perrln("mamba: ", os_c_str(language(msg::error)), ": ", os_c_str(language(msg::write_failed, arguments.output.string())), " (", error, ")");
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    }
} // namespace

int main(int argc, char* argv[]) try {
    std::setlocale(LC_CTYPE, "");
    auto language = mamba::language_pack::from_environment();
    try {
        return compile(parse_options(argc, argv, language), language);
    } catch (const std::exception& error) {
        perrln("mamba: ", os_c_str(language(msg::error)), ": ", os_c_str(error.what()));
        return EXIT_FAILURE;
    }
} catch (fast_io::error) {
    // No further diagnostic can be written if stderr itself has failed.
    return EXIT_FAILURE;
}
