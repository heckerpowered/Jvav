#include <mamba/mamba.h>
#include <mamba/code_generation/llvm.h>

#include <boost/iostreams/device/mapped_file.hpp>

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
    struct options {
        std::vector<const char*> sources;
        std::optional<mamba::llvm_output> format;
        std::filesystem::path output;
    };

    options parse_options(int argc, char* argv[]) {
        options result;
        bool positional = false;
        for (int i = 1; i < argc; ++i) {
            const std::string_view argument = argv[i];
            if (positional || !argument.starts_with('-')) {
                result.sources.push_back(argv[i]);
            } else if (argument == "--") {
                positional = true;
            } else if (argument == "--emit-llvm" || argument == "-c") {
                if (result.format) throw std::invalid_argument("choose one output format");
                result.format = argument == "-c" ? mamba::llvm_output::object : mamba::llvm_output::ir;
            } else if (argument == "-o") {
                if (!result.output.empty()) throw std::invalid_argument("multiple output paths");
                if (++i == argc || !*argv[i]) throw std::invalid_argument("missing path after -o");
                result.output = argv[i];
            } else {
                throw std::invalid_argument("unknown option " + std::string(argument));
            }
        }

        if (result.sources.empty()) throw std::invalid_argument("no input files");
        if (!result.format) {
            if (!result.output.empty()) throw std::invalid_argument("-o requires --emit-llvm or -c");
            return result;
        }
#ifndef MAMBA_HAS_LLVM
        throw std::runtime_error("LLVM backend unavailable in this build");
#endif
        if (result.output.empty()) {
            result.output = std::filesystem::path(result.sources.front()).filename();
            result.output.replace_extension(*result.format == mamba::llvm_output::ir ? ".ll" : ".o");
        }
        if (result.output != "-" && std::filesystem::exists(result.output)) {
            for (const auto* source : result.sources) {
                if (std::filesystem::equivalent(source, result.output)) {
                    throw std::invalid_argument("output would overwrite an input file");
                }
            }
        }
        return result;
    }

    struct input_file {
        const char* path;
        boost::iostreams::mapped_file_source mapping;
        std::optional<std::string> error_message;

        std::string_view open() {
            try {
                // A zero-length file cannot be mapped. Still check read access.
                if (std::filesystem::file_size(path) == 0) {
                    std::ifstream empty;
                    empty.exceptions(std::ios::failbit | std::ios::badbit);
                    empty.open(path, std::ios::binary);
                    return {};
                }
                mapping.open(path);
                return { mapping.data(), mapping.size() };
            } catch (const std::exception& error) {
                error_message = error.what();
                return {};
            }
        }
    };

    bool report(const input_file& input, const mamba::compilation_unit_result& result) {
        if (input.error_message) {
            std::cerr << input.path << ": error: " << *input.error_message << '\n';
            return false;
        }

        const auto diagnostics = mamba::diagnostics_for(result);
        const auto& starts = result.syntax.lexical.line_starts;
        bool success = true;
        for (const auto& [span, description, severity] : diagnostics) {
            const auto offset = span.offset;
            const auto next = std::upper_bound(starts.begin(), starts.end(), offset);
            const auto line = next - starts.begin();
            const auto column = offset - *(next - 1) + 1;
            const bool error = severity == mamba::diagnostic_severity::error;
            if (error) success = false;
            std::cerr << input.path << ':' << line << ':' << column
                      << (error ? ": error: " : ": warning: ") << description << '\n';
        }
        return success;
    }
} // namespace

int main(int argc, char* argv[]) try {
    const auto arguments = parse_options(argc, argv);
    std::vector<input_file> inputs(arguments.sources.size());
    std::vector<std::string_view> sources;
    sources.reserve(inputs.size());
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        inputs[i].path = arguments.sources[i];
        sources.push_back(inputs[i].open());
    }

    const auto compilation = mamba::analyze_sources(sources);
    bool success = true;
    for (std::size_t i = 0; i < compilation.files.size(); ++i) {
        if (!report(inputs[i], compilation.files[i])) {
            success = false;
        }
    }
    if (!success) return EXIT_FAILURE;
#ifdef MAMBA_HAS_LLVM
    if (arguments.format) {
        mamba::emit_llvm(compilation, *arguments.format, arguments.output.string());
    }
#endif
    return EXIT_SUCCESS;
} catch (const std::exception& error) {
    std::cerr << "mamba: error: " << error.what() << '\n';
    return EXIT_FAILURE;
}
