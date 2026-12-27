#include "build_script.h"

#include <code_generation/llvm.h>
#include <messages.h>
#include <boost/asio/io_context.hpp>
#include <boost/json.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/process/v2/start_dir.hpp>
#include <boost/process/v2/stdio.hpp>

#include <charconv>
#include <cstdio>
#include <format>
#include <stdexcept>

namespace mamba {
    namespace fs = std::filesystem;
    namespace bp = boost::process::v2;

    std::string build_script::driver(const build_context& target, bool declarations) const {
        const auto result = boost::json::serialize(boost::json::value(jvav::utf8(directory / "result")));
        return std::format(R"(import std.build
import std.io
import std.io.file

fun main(): int {{
    try {{
        val context = build_context({})
        {}
        val output = file.create({})
        val written = output.print({}, ".")
        val status = output.close()
        if (!written || status != 0) return 1
        return 0
    }} catch {{
        return 1
    }}
}}
)", target.flags(), declarations ? "build(context)" : "val app = build(context)", result, declarations ? "context.declarations()" : R"(app.name.size(), ":", app.name, app.version.size(), ":", app.version, app.build_data())");
    }

    // Parse lengths against bytes already read, never allocate from an unchecked length.
    project_description build_script::read_result(const language_pack& language) {
        auto invalid = [&] { return std::invalid_argument(language(msg::project_script_result)); };
        if (!bytes.ends_with('.')) throw invalid();
        std::string_view remaining(bytes);
        remaining.remove_suffix(1);
        auto field = [&] {
            std::size_t length;
            const auto end = remaining.data() + remaining.size();
            const auto [next, error] = std::from_chars(remaining.data(), end, length);
            if (error != std::errc{} || next == end || *next != ':') throw invalid();
            remaining.remove_prefix(next + 1 - remaining.data());
            if (length > remaining.size()) throw invalid();
            const auto value = remaining.substr(0, length);
            if (value.contains('\0')) throw invalid();
            remaining.remove_prefix(length);
            return std::string(value);
        };
        project_description result;
        std::string records;
        if (remaining.starts_with('!')) {
            remaining.remove_prefix(1);
            while (!remaining.empty()) {
                const char kind = remaining.front();
                remaining.remove_prefix(1);
                if (kind != 'P' && kind != 'L' && kind != 'W') throw invalid();
                const auto product_kind = kind == 'L' ? "library" : kind == 'W' ? "driver" : "application";
                auto name = field();
                auto version = field();
                auto data = field();
                auto description = kind == 'L' ? field() : std::string{};
                auto license = kind == 'L' ? field() : std::string{};
                if (name.empty() || name == "." || name == ".." || name.find_first_of("/\\:") != name.npos ||
                    !result.products.emplace(name, product_kind).second) throw invalid();
                if (product.empty() ? !result.name.empty() : name != product) continue;
                result.name = std::move(name);
                result.version = std::move(version);
                result.kind = product_kind;
                result.description = std::move(description);
                result.license = std::move(license);
                records = std::move(data);
            }
            if (result.products.empty()) throw std::invalid_argument(language(msg::project_no_product));
            if (result.name.empty()) throw std::invalid_argument(language(msg::project_product, product));
            remaining = records;
        } else {
            result.name = field();
            result.version = field();
        }
        while (!remaining.empty()) {
            const auto kind = remaining.front();
            remaining.remove_prefix(1);
            if (kind == 'A') {
                always = true;
                continue;
            }
            if (kind == 'K') {
                result.test_sign = true;
                continue;
            }
            if (kind == 'D' || kind == 'R' || kind == 'V') {
                auto value = field();
                if (kind == 'V') throw std::invalid_argument(language(msg::link_layout, value));
                if (value.empty() || result.native.custom_layout())
                    throw std::invalid_argument(language(msg::native_setting, "layout / linker_script"));
                if (kind == 'D') result.native.layout = std::move(value);
                else {
                    files.push_back(value);
                    result.native.linker_script = jvav::utf8(fs::absolute(root / jvav::path_from(value)));
                }
                continue;
            }
            if (kind == 'M') {
                if (!result.native.allocation_failure.empty()) throw invalid();
                result.native.allocation_failure = field();
                if (result.native.allocation_failure.empty()) throw invalid();
                continue;
            }
            if (kind == 'U') {
                if (!result.native.subsystem.empty()) throw invalid();
                result.native.subsystem = field();
                if (result.native.subsystem.empty()) throw invalid();
                continue;
            }
            if (kind == 'H') {
                result.target = field();
                result.environment = field();
                result.native.code_model = field();
                if (remaining.size() < 2 || remaining.substr(0, 2).find_first_not_of("01") != remaining.npos) throw invalid();
                result.native.red_zone = remaining[0] == '1';
                result.native.simd = remaining[1] == '1';
                remaining.remove_prefix(2);
                continue;
            }
            if (kind == 'X') {
                auto name = field();
                auto target = field();
                if (name.empty() || target.empty()) throw invalid();
                // The same executable can feed several entries in a recipe.
                const auto [it, added] = result.artifacts.emplace(name, target);
                if (!added && it->value() != boost::json::value(target)) throw invalid();
                continue;
            }
            if (kind == 'O') {
                auto name = field();
                if (name.empty() || !result.artifacts.emplace(name, nullptr).second) throw invalid();
                continue;
            }
            if (kind == 'F' || kind == 'E') {
                auto input = field();
                if (input.empty() || (kind == 'E' && input.contains('='))) throw invalid();
                declared_inputs = true;
                (kind == 'F' ? files : environment).push_back(std::move(input));
                continue;
            }
            if (kind == 'T' || kind == 'B' || kind == 'I' || kind == 'S') {
                const auto name = field();
                if (!condition_name(name)) throw std::invalid_argument(language(msg::condition_name));
                condition_value value = kind == 'T';
                if (kind == 'S') value = field();
                if (kind == 'I') {
                    const auto text = field();
                    std::int64_t number;
                    const auto end = text.data() + text.size();
                    const auto [next, error] = std::from_chars(text.data(), end, number);
                    if (error != std::errc{} || next != end) throw invalid();
                    value = number;
                }
                if (!result.defines.emplace(name, std::move(value)).second)
                    throw std::invalid_argument(language(msg::condition_duplicate, name));
                continue;
            }
            if (kind == 'L') {
                const auto name = field();
                const auto* target = result.products.if_contains(name);
                if (!target || *target != "library") throw std::invalid_argument(language(msg::project_product, name));
                result.dependencies.emplace_back(detail::product_dependency{std::make_shared<const std::string>(name)});
                continue;
            }
            if (kind != 'P' && kind != 'G' && kind != 'N') throw invalid();
            auto source = std::make_shared<const std::string>(field());
            if (kind == 'P') {
                result.dependencies.emplace_back(detail::local_dependency{std::move(source)});
                continue;
            }
            auto revision = std::make_shared<const std::string>(field());
            if (kind == 'N') result.dependencies.emplace_back(detail::named_dependency{std::move(source), std::move(revision)});
            else result.dependencies.emplace_back(detail::git_dependency{std::move(source), std::move(revision)});
        }
        return result;
    }

    void build_script::compile(const compilation_context& compilation, const signature& info) {
        if (guard) {
            fs::remove(directory / "program.json");
            fs::remove(directory / "state.json");
            fs::remove(executable);
        }
#ifdef _WIN32
        constexpr auto format = llvm_output::windows_executable;
#else
        constexpr auto format = llvm_output::posix_executable;
#endif
        emit_llvm(compilation, format, executable.string(), {}, {}, llvm_optimization::O0);
        record_program(info);
    }

    project_description build_script::evaluate(const signature& info, const language_pack& language) {
        // A description cache hit must never substitute for materializing an output.
        auto project = artifact_directory.empty() ? cached_result(language) : std::optional<project_description>{};
        if (!project || !project->valid_name()) {
            prepare_run();
            project = run(language);
            if (!project->valid_name()) throw std::invalid_argument(language(msg::project_name));
            if (!always || !project->defines.empty()) record_result(project->defines);
        }
        if (project->products.empty() && info.library) project->kind = "library";
        if (!project->artifacts.empty() && !always && guard)
            project->artifact_key = jvav::script_digest(key + inputs());
        if (info.edit && info.edit->dependencies.size() == project->dependencies.size()) project->edit = info.edit;
        return std::move(*project);
    }

    project_description build_script::run(const language_pack& language) {
        // stdout belongs to the compiler's JSON protocol. Both script streams are diagnostics.
        boost::asio::io_context context;
        jvav::strings args;
        if (!artifact_directory.empty()) args.push_back(jvav::utf8(fs::canonical(artifact_directory)));
        bp::process child(context, executable, args, bp::process_start_dir(root), bp::process_stdio{{}, stderr, {}});
        if (const auto status = child.wait())
            throw std::invalid_argument(language(msg::project_script_failed, std::to_string(status)));
        const auto result = directory / "result";
        if (!fs::is_regular_file(fs::symlink_status(result)))
            throw std::invalid_argument(language(msg::project_script_result));
        bytes = jvav::read_file(result);
        return read_result(language);
    }
}
