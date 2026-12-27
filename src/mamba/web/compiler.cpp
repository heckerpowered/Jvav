#include <code_analysis/conditional.h>
#include <code_analysis/standard_library.h>
#include <code_generation/managed.h>
#include <code_generation/source_error.h>
#include <emscripten/emscripten.h>
#include <messages.h>
#include "language.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace {
    // One compiler per worker. JS copies the output before the next request.
    std::string input, output, messages;

    void report(std::string_view path, std::string_view source, std::size_t offset, std::string_view description) {
        const auto prefix = source.substr(0, offset);
        const auto line = 1 + std::ranges::count(prefix, '\n');
        const auto tail = prefix.substr(prefix.rfind('\n') + 1);
        const auto column = 1 + std::ranges::count_if(tail, [](unsigned char byte) { return (byte & 0xc0) != 0x80; });
        messages.append(path).append(":").append(std::to_string(line)).append(":").append(std::to_string(column));
        messages.append(": ").append(description).append("\n");
    }

    bool compile(const mamba::language_pack& language, bool release) {
        const auto source = mamba::source_enabled(input, mamba::source_target::wasm) ? std::string_view(input) : std::string_view{};
        const auto filtered = mamba::select_branches(source, mamba::target_conditions("wasm", release), language);
        bool failed = false;
        for (const auto& issue : filtered.issues) {
            report("main.jvav", input, issue.offset, issue.message);
            failed |= !issue.warning;
        }
        if (failed) return false;
        std::vector<std::string_view> sources, paths;
        for (auto part : jvav::split_sources(filtered.masked ? std::string_view(*filtered.masked) : source)) {
            paths.push_back(part.name);
            sources.push_back(part.text);
        }
        std::vector<std::string> modules(sources.size());
        for (const auto& library : mamba::standard_library_for(sources, {}, mamba::source_target::wasm)) {
            paths.emplace_back(library.path);
            sources.push_back(library.text);
            modules.emplace_back("$std");
        }
        const auto program = mamba::analyze_sources(sources, { .worker_count = 1 }, language, {}, modules);
        for (std::size_t i = 0; i < program.files.size(); ++i) {
            for (const auto& issue : mamba::diagnostics_for(program.files[i])) {
                report(paths.at(i), sources.at(i), issue.span.offset, issue.description);
                failed |= issue.severity == mamba::diagnostic_severity::error;
            }
        }
        if (failed) return false;
        try {
            for (std::size_t i = 0; i < program.files.size(); ++i) {
                const auto& attributes = program.files[i].native_symbols;
                if (!attributes.empty()) throw mamba::source_error(i, attributes.begin()->second.site, language(mamba::msg::native_attr_backend));
            }
            output = mamba::emit_managed(program, mamba::managed_target::wasm, "main");
            return true;
        } catch (const mamba::source_error& error) {
            report(paths.at(error.file_index), sources.at(error.file_index), error.span.offset, error.what());
            return false;
        }
    }

    // The Emscripten link lowers memory to wasm32. Use fixed-width offsets at
    // the JS boundary so callers don't need to know the compiler's pointer ABI.
    std::uint32_t address(const std::string& text) {
        return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(text.data()));
    }
}

extern "C" {
    EMSCRIPTEN_KEEPALIVE std::uint32_t mamba_input(std::uint32_t length) {
        input.resize(length);
        return address(input);
    }

    EMSCRIPTEN_KEEPALIVE int mamba_compile(int chinese, int release) {
        output.clear();
        messages.clear();
        try {
            return compile(*mamba::language_pack::for_locale(chinese ? "zh" : "en"), release);
        } catch (const std::exception& error) {
            messages.append(error.what()).append("\n");
            return 0;
        }
    }

    EMSCRIPTEN_KEEPALIVE int mamba_language() {
        output.clear();
        messages.clear();
        try {
            output = jvav::language_request(input);
            return 1;
        } catch (const std::exception& error) {
            messages = error.what();
            return 0;
        }
    }

    EMSCRIPTEN_KEEPALIVE std::uint32_t mamba_output() { return address(output); }
    EMSCRIPTEN_KEEPALIVE std::uint32_t mamba_output_size() { return output.size(); }
    EMSCRIPTEN_KEEPALIVE std::uint32_t mamba_messages() { return address(messages); }
    EMSCRIPTEN_KEEPALIVE std::uint32_t mamba_messages_size() { return messages.size(); }
}
