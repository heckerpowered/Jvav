#include <mamba/mamba.h>
#include <mamba/code_generation/llvm.h>
#include <mamba/code_generation/managed.h>
#include <messages.h>

#include "diagnostic_printer.h"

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
    using fast_io::mnp::os_c_str;

    struct output_format {
        std::string_view option;
        const char* extension;
        std::variant<mamba::llvm_output, mamba::managed_target> target;
    };

    constexpr output_format formats[] = {
        { "--emit-llvm", ".ll",    mamba::llvm_output::ir },
        { "-c",          ".o",     mamba::llvm_output::object },
        { "--emit-jvm",  ".class", mamba::managed_target::jvm },
        { "--emit-msil", ".dll",   mamba::managed_target::dotnet }
    };

    struct options {
        std::vector<const char*> sources;
        const output_format* format = nullptr;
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
            } else if (const auto* format = std::ranges::find(formats, argument, &output_format::option); format != std::end(formats)) {
                if (result.format) throw std::invalid_argument(language(msg::choose_format));
                result.format = format;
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
        if (std::holds_alternative<mamba::llvm_output>(result.format->target)) {
            throw std::runtime_error(language(msg::no_backend));
        }
#endif
        if (result.output.empty()) {
            result.output = std::filesystem::path(result.sources.front()).filename();
            result.output.replace_extension(result.format->extension);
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

    void write_managed(const std::filesystem::path& output, std::string_view bytes) {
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
            const auto& input = inputs[i];
            if (input.read_error) {
                perrln(os_c_str(input.path), ": ", os_c_str(language(msg::error)), ": ", os_c_str(language(msg::read_failed)), " (", *input.read_error, ")");
                success = false;
            } else if (!print_diagnostics(input.path, sources[i], compilation.files[i])) {
                success = false;
            }
        }
        if (!success) return EXIT_FAILURE;
        if (!arguments.format) return EXIT_SUCCESS;
#ifdef MAMBA_HAS_LLVM
        if (const auto* format = std::get_if<mamba::llvm_output>(&arguments.format->target)) {
            mamba::emit_llvm(compilation, *format, arguments.output.string());
            return EXIT_SUCCESS;
        }
#endif
        const auto target = std::get<mamba::managed_target>(arguments.format->target);
        const auto name = arguments.output == "-" ? std::filesystem::path(arguments.sources.front()) : arguments.output;
        const auto image = mamba::emit_managed(compilation, target, name.stem().string());
        try {
            write_managed(arguments.output, image);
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
