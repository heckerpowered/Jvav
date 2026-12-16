#include <mamba/mamba.h>
#include <mamba/code_generation/llvm.h>
#include <messages.h>

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <fast_io.h>

namespace {
    namespace msg = mamba::msg;
    using fast_io::io::perrln;
    using fast_io::mnp::os_c_str;
    using fast_io::mnp::strvw;

    struct options {
        std::vector<const char*> sources;
        std::optional<mamba::llvm_output> format;
        std::filesystem::path output;
    };

    options parse_options(int argc, char* argv[], mamba::language_pack& language) {
        options result;
        bool positional = false;
        for (int i = 1; i < argc; ++i) {
            const std::string_view argument = argv[i];
            if (positional || !argument.starts_with('-')) {
                result.sources.push_back(argv[i]);
            } else if (argument == "--") {
                positional = true;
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
            } else if (argument == "--emit-llvm" || argument == "-c") {
                if (result.format) throw std::invalid_argument(language(msg::choose_format));
                result.format = argument == "-c" ? mamba::llvm_output::object : mamba::llvm_output::ir;
            } else if (argument == "-o") {
                if (!result.output.empty()) throw std::invalid_argument(language(msg::multiple_outputs));
                if (++i == argc || !*argv[i]) throw std::invalid_argument(language(msg::missing_output));
                result.output = argv[i];
            } else {
                throw std::invalid_argument(language(msg::unknown_option, argument));
            }
        }

        if (result.sources.empty()) throw std::invalid_argument(language(msg::no_inputs));
        if (!result.format) {
            if (!result.output.empty()) throw std::invalid_argument(language(msg::output_format));
            return result;
        }
#ifndef MAMBA_HAS_LLVM
        throw std::runtime_error(language(msg::no_backend));
#endif
        if (result.output.empty()) {
            result.output = std::filesystem::path(result.sources.front()).filename();
            result.output.replace_extension(*result.format == mamba::llvm_output::ir ? ".ll" : ".o");
        }
        if (result.output != "-" && std::filesystem::exists(result.output)) {
            for (const auto* source : result.sources) {
                if (std::filesystem::equivalent(source, result.output)) {
                    throw std::invalid_argument(language(msg::overwrite_input));
                }
            }
        }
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
    };

    bool report(const input_file& input, const mamba::compilation_unit_result& result) {
        const auto& language = result.syntax.language;
        if (input.read_error) {
            perrln(os_c_str(input.path), ": ", os_c_str(language(msg::error)), ": ", os_c_str(language(msg::read_failed)), " (", *input.read_error, ")");
            return false;
        }

        const auto diagnostics = mamba::diagnostics_for(result);
        const auto& starts = result.syntax.lexical.line_starts;
        bool success = true;
        for (const auto& [span, description, severity] : diagnostics) {
            const auto next = std::upper_bound(starts.begin(), starts.end(), span.offset);
            const auto line = next - starts.begin();
            const auto column = span.offset - *(next - 1) + 1;
            const bool error = severity == mamba::diagnostic_severity::error;
            if (error) success = false;
            const auto label = language(error ? msg::error : msg::warning);
            perrln(os_c_str(input.path), ":", line, ":", column, ": ", os_c_str(label), ": ", strvw(description));
        }
        return success;
    }

    int compile(const options& arguments, const mamba::language_pack& language) {
        std::vector<input_file> inputs(arguments.sources.size());
        std::vector<std::string_view> sources;
        sources.reserve(inputs.size());
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            inputs[i].path = arguments.sources[i];
            sources.push_back(inputs[i].open());
        }

        const auto compilation = mamba::analyze_sources(sources, {}, language);
        bool success = true;
        for (std::size_t i = 0; i < compilation.files.size(); ++i) {
            if (!report(inputs[i], compilation.files[i])) success = false;
        }
        if (!success) return EXIT_FAILURE;
#ifdef MAMBA_HAS_LLVM
        if (arguments.format) {
            mamba::emit_llvm(compilation, *arguments.format, arguments.output.string());
        }
#endif
        return EXIT_SUCCESS;
    }
} // namespace

int main(int argc, char* argv[]) try {
    auto language = mamba::language_pack::from_environment();
    try {
        const auto arguments = parse_options(argc, argv, language);
        return compile(arguments, language);
    } catch (const std::exception& error) {
        perrln("mamba: ", os_c_str(language(msg::error)), ": ", os_c_str(error.what()));
        return EXIT_FAILURE;
    }
} catch (fast_io::error) {
    // No further diagnostic can be written if stderr itself has failed.
    return EXIT_FAILURE;
}
