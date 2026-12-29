#include "cpp.h"
#include "clang_tools.h"
#include <code_generation/native_libraries.h>
#include <messages.h>
#include <boost/json.hpp>

#include <llvm/ADT/SmallString.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <stdexcept>

namespace mamba::cpp {
    namespace fs = std::filesystem;

    namespace {
        std::string driver(const language_pack& language) {
            if (const auto* path = std::getenv("MAMBA_CLANGXX"); path && *path) return path;
#ifdef MAMBA_CLANGXX
            if (fs::is_regular_file(MAMBA_CLANGXX)) return MAMBA_CLANGXX;
#endif
            if (auto found = llvm::sys::findProgramByName("clang++")) return *found;
            throw std::runtime_error(language(msg::cpp_driver));
        }

        std::string host_triple(std::vector<std::string> command, const language_pack& language) {
            // The driver may select a deployment target older than the host
            // (notably when an older macOS SDK is active). Query an empty TU
            // with the same flags without parsing localized driver diagnostics.
            command.insert(command.end(), {"-x", "c++"});
            const auto ir = run_clang(std::move(command), clang_query::host_ir, "<import cpp>", language);
            constexpr std::string_view prefix = "target triple = \"";
            const auto line = ir.find(prefix);
            if (line == ir.npos) throw std::runtime_error(language(msg::cpp_failed, "<import cpp>"));
            const auto start = line + prefix.size();
            const auto end = ir.find('"', start);
            if (end == ir.npos) throw std::runtime_error(language(msg::cpp_failed, "<import cpp>"));
            return ir.substr(start, end - start);
        }

        void write(const fs::path& path, const std::string& text) {
            std::ofstream stream;
            stream.exceptions(std::ios::failbit | std::ios::badbit);
            stream.open(path, std::ios::binary);
            stream << text;
            stream.close();
        }

        void run(const std::vector<std::string>& command, const std::string& input, const language_pack& language) {
            std::vector<llvm::StringRef> args(command.begin(), command.end());
            if (llvm::sys::ExecuteAndWait(args.front(), args) != 0)
                throw std::runtime_error(language(msg::cpp_failed, input));
        }
    }

    project::project(const language_pack& language, std::span<const std::string> paths,
        std::span<const std::string> flags, const fs::path& output, bool gcc, std::string_view target) :
        language(language), link_command{ paths.empty() ? clang_driver(language, true) : driver(language) }, use_gcc(gcc || !target.empty()),
        windows_x64(target == "x86_64_windows") {
        for (const auto& path : paths) {
            auto absolute = fs::absolute(path).generic_string();
            if (absolute.find_first_of("\"\r\n") != absolute.npos)
                throw std::invalid_argument(language(msg::cpp_path, path));
            units.push_back({ std::move(absolute) });
        }
#ifdef MAMBA_MACOS_SDK
        if (!windows_x64 && !std::getenv("SDKROOT") && fs::is_directory(MAMBA_MACOS_SDK))
            link_command.insert(link_command.end(), { "-isysroot", MAMBA_MACOS_SDK });
#endif
        command = link_command;
#ifdef MAMBA_CLANG_VERSION
        const auto resources = fs::path(command.front()).parent_path().parent_path() / "lib/clang" / MAMBA_CLANG_VERSION;
        if (!paths.empty() && fs::is_directory(resources)) command.insert(command.end(), { "-resource-dir", resources.string() });
#endif
        std::vector<std::string> common{ use_gcc ? "-std=gnu++26" : "-std=gnu++20" };
        std::vector<std::string> includes;
        int gcc_version = 0;
        if (windows_x64) {
#ifdef MAMBA_MINGW_CXX
            if (!fs::is_regular_file(MAMBA_MINGW_CXX)) throw std::runtime_error(language(msg::mingw_driver));
            link_command = { MAMBA_MINGW_CXX };
            gcc_version = MAMBA_MINGW_CXX_VERSION;
            command.insert(command.end(), { "--target=x86_64-w64-windows-gnu", "-nostdlibinc" });
            includes = {
#include "mingw_includes.inc"
            };
#else
            throw std::runtime_error(language(msg::mingw_driver));
#endif
        } else if (use_gcc) {
#ifdef MAMBA_GNU_CXX
            if (!fs::is_regular_file(MAMBA_GNU_CXX)) throw std::runtime_error(language(msg::gcc_driver));
            link_command.front() = MAMBA_GNU_CXX;
            gcc_version = MAMBA_GNU_CXX_VERSION;
            includes = {
#include "gcc_includes.inc"
            };
#else
            throw std::runtime_error(language(msg::gcc_driver));
#endif
        }
#ifdef MAMBA_GCC16_FORMAT_DIR
        if (gcc_version == 16) {
            // GCC 16 lacks the two internal switches used by the GCC 17 header.
            common.insert(common.end(), { "-isystem", MAMBA_GCC16_FORMAT_DIR,
                "-D_GLIBCXX_NO_SPECIALIZATIONS=", "-D__glibcxx_constexpr_format=202511L" });
        }
#endif
        common.insert(common.end(), flags.begin(), flags.end());
        command.insert(command.end(), common.begin(), common.end());
        compile_command = use_gcc ? link_command : command;
        if (use_gcc) {
            compile_command.insert(compile_command.end(), common.begin(), common.end());
            command.push_back("-nostdinc++");
            command.insert(command.end(), includes.begin(), includes.end());
        }
        if (windows_x64) link_command.push_back("-static");
        // Use the destination filesystem so a successful link can be published
        // with one rename, even when the system temporary directory is remote.
        const auto parent = output.empty() ? fs::temp_directory_path() : fs::absolute(output).parent_path();
        llvm::SmallString<256> path;
        if (auto error = llvm::sys::fs::createUniqueDirectory((parent / ".mamba-cpp").string(), path))
            throw std::system_error(error);
        directory = path.str().str();
    }

    project::~project() {
        std::error_code ignored;
        fs::remove_all(directory, ignored);
    }

    void project::write_header() const {
        write(directory / "jvav.h", "#pragma once\n" + header);
    }

    std::string project::editor_index(std::span<const source> imports, bool exports_available) const {
        namespace json = boost::json;
        json::array files, bindings;
        if (exports_available) {
            for (const auto& unit : units)
                files.emplace_back(json::object{ { "file", unit.path }, { "globalInclude", unit.global_include },
                    { "header", "#pragma once\n" + header + unit.declarations } });
        }
        for (const auto& item : imports) bindings.emplace_back(item.text);
        return json::serialize(json::object{ { "arguments", json::value_from(command) },
            { "files", std::move(files) }, { "imports", std::move(bindings) } });
    }

    void project::compile_unit(const translation_unit& unit, const std::string& stem, bool check_only) const {
        auto args = compile_command;
        if (unit.module_name.empty()) {
            args.insert(args.end(), { "-include", (directory / "jvav.h").string() });
            write(stem + ".cpp", unit.declarations + "#include \"" + unit.path + "\"\n" + unit.definitions);
        } else {
            // Compile the interface itself. Keep its global module fragment
            // and the original file/line locations of user declarations.
            const auto source = std::string_view(unit.module_source);
            const auto prefix = source.substr(0, unit.module_declaration_end);
            const auto line = 1 + std::ranges::count(prefix, '\n');
            const auto directive = " \"" + unit.path + "\"\n";
            write(stem + ".cpp", "#line 1" + directive + std::string(prefix) + "\n" +
                header + unit.declarations + "#line " + std::to_string(line) + directive +
                std::string(source.substr(prefix.size())) + "\n" + unit.definitions);
            args.insert(args.end(), { "-iquote", fs::path(unit.path).parent_path().string() });
            if (use_gcc) {
                // Keep the compiled module interface out of the user's gcm.cache.
                write(stem + ".map", unit.module_name + " " + stem + ".gcm\n");
                args.insert(args.end(), { "-fmodules", "-fmodule-mapper=" + stem + ".map" });
            }
        }
        if (check_only) {
            args.push_back("-fsyntax-only");
        } else {
            args.insert(args.end(), { "-c", "-o", stem + ".o" });
        }
        args.push_back(stem + ".cpp");
        run(args, unit.path, language);
    }

    // Read the target's bytes directly. Indexing must never execute user code,
    // and the object may belong to a different OS and CPU.
    std::vector<std::string> project::constant_texts(const translation_unit& unit, std::size_t count) const {
        const auto stem = (directory / "constants").string();
        compile_unit(unit, stem, false);
        auto object = llvm::object::ObjectFile::createObjectFile(stem + ".o");
        if (!object) throw std::runtime_error(llvm::toString(object.takeError()));
        std::map<std::string, std::string> sections;
        for (const auto& section : object->getBinary()->sections()) {
            auto name = section.getName();
            if (!name) throw std::runtime_error(llvm::toString(name.takeError()));
            if (!name->starts_with("jvtxt")) continue;
            auto bytes = section.getContents();
            if (!bytes) throw std::runtime_error(llvm::toString(bytes.takeError()));
            // A nonzero end marker separates trailing NULs from section padding.
            const auto data = bytes->rtrim(llvm::StringRef("\0", 1));
            if (data.empty() || data.back() != 1) continue;
            sections.emplace(name->str(), data.drop_back().str());
        }
        std::vector<std::string> values;
        for (std::size_t i = 0; i < count; ++i) {
            auto section = sections.find("jvtxt" + std::to_string(i));
            if (section == sections.end()) throw std::runtime_error(language(msg::cpp_failed, unit.path));
            values.push_back(std::move(section->second));
        }
        return values;
    }

    void project::finish(const compilation_context& compilation, const fs::path& output,
        llvm_optimization optimization, std::span<const std::string> debug_paths, llvm_runtime_options runtime,
        const std::string& adapter, const objc_bindings& objc) {
        auto link = link_command;
        auto compile_adapter = [&](const std::string& body, bool objective_c) {
            if (body.empty()) return;
            const auto stem = (directory / (objective_c ? "objc_headers" : "headers")).string();
            const auto path = stem + (objective_c ? ".m" : ".cpp");
            write(path, body);
            auto args = compile_command;
            if (objective_c) {
                std::erase_if(args, [](const auto& arg) { return arg.starts_with("-std="); });
                args.insert(args.end(), {"-x", "objective-c", "-std=gnu17", "-fblocks", "-fobjc-arc", "-fobjc-arc-exceptions"});
                link.push_back("-lobjc");
                for (const auto& framework : objc.frameworks) {
                    if (!std::ranges::contains(compilation.native_libraries, framework + ".framework"))
                        link.insert(link.end(), {"-framework", framework});
                }
            }
            if (output.empty()) args.push_back("-fsyntax-only");
            else {
                args.insert(args.end(), { "-c", "-o", stem + ".o" });
                link.push_back(stem + ".o");
            }
            args.push_back(path);
            run(args, objective_c ? "<import objc>" : "<import cpp>", language);
        };
        compile_adapter(adapter, false);
        compile_adapter(objc.adapter, true);
        if (!output.empty()) {
            const auto object = (directory / "jvav.o").string();
            // Clang selects the deployment version from the SDK and build
            // environment. LLVM's default triple can reflect a newer host.
            const auto triple = units.empty() ? host_triple(compile_command, language) : units.front().target_triple;
            emit_host_object(compilation, object, triple, optimization, debug_paths, runtime);
            link.push_back(object);
        }
        if (!units.empty() && runtime.progress) runtime.progress->generating(llvm_stage::foreign);
        for (std::size_t i = 0; i < units.size(); ++i) {
            const auto& unit = units[i];
            const auto stem = (directory / std::to_string(i)).string();
            compile_unit(unit, stem, output.empty());
            if (!output.empty()) link.push_back(stem + ".o");
        }
        if (output.empty()) return;
#ifdef __linux__
        if (!windows_x64) {
            for (const auto& library : compilation.native_libraries)
                link.push_back(codegen::elf_library_option(library));
            if (compilation.has_dynamic_imports) link.push_back("-ldl");
        }
#elif defined(__APPLE__)
        if (!windows_x64) {
            for (const auto& library : compilation.native_libraries) {
                if (const auto framework = codegen::macho_framework_name(library); !framework.empty())
                    link.push_back("-Wl,-needed_framework," + std::string(framework));
            }
        }
#endif
        const auto executable = directory / "program.exe";
        link.insert(link.end(), { "-o", executable.string() });
        if (runtime.progress) runtime.progress->generating(llvm_stage::foreign_link);
        run(link, output.string(), language);
        fs::rename(executable, output);
    }
}
