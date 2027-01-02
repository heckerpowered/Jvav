#include "session.h"
#include <code_analysis/flow/lowering.h>
#include <code_generation/native_libraries.h>
#include <algorithm>
#include <cstdio>
#include <regex>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace jvav {
    namespace {
        // Previous declarations are still needed for binding. Only the new
        // portion of the top-level control flow belongs to this image.
        bool lower_cell(mamba::compilation_unit_result& file, std::size_t first_byte) {
            auto& tree = file.syntax.tree;
            auto& members = std::get<mamba::compilation_unit>(tree.nodes[tree.root.index].value).members;
            auto original = members;
            std::erase_if(members, [&](auto id) { return tree[id].span.offset < first_byte; });
            file.control_flow.erase(tree.root.index);
            file.evaluated.flows.erase(tree.root.index);
            mamba::detail::lower_top_level(file);
            members = std::move(original);
            return file.flow_for(tree.root) != nullptr;
        }

        void link_cell(const mamba::compilation_context& compilation, const fs::path& object, const fs::path& image) {
            strings flags{utf8(object), "-o", utf8(image)};
#ifdef _WIN32
            const auto driver = "clang.exe";
            flags.emplace_back("-shared");
#elif defined(__APPLE__)
            const auto driver = "/usr/bin/clang";
            flags.emplace_back("-dynamiclib");
            for (const auto& library : compilation.native_libraries) {
                const auto name = mamba::codegen::macho_framework_name(library);
                if (name.empty()) continue;
                if (!std::regex_match(std::string(name), std::regex("[a-zA-Z0-9_]+"))) throw error(message(msg::lakers_link_option, library));
                flags.emplace_back("-Wl,-needed_framework," + std::string(name));
            }
#else
            const auto driver = "cc";
            flags.insert(flags.end(), {"-shared", "-Wl,-Bsymbolic", "-lm", "-ldl"});
            for (const auto& library : compilation.native_libraries) {
                if (!std::regex_match(library, std::regex("-l:?[a-zA-Z0-9_][a-zA-Z0-9_.+-]*"))) throw error(message(msg::lakers_link_option, library));
                flags.push_back(library);
            }
#endif
            const auto linker = environment("JVAV_LINKER");
            invoke(path_from(linker.empty() ? driver : linker), flags, fs::current_path());
        }

        void* load(const fs::path& image) {
#ifdef _WIN32
            auto* handle = LoadLibraryW(image.c_str());
            if (!handle) throw std::system_error(GetLastError(), std::system_category());
#else
            auto* handle = dlopen(image.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (!handle) throw error(dlerror());
#endif
            return handle;
        }

        void* symbol(void* image, const std::string& name) {
#ifdef _WIN32
            return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(image), name.c_str()));
#else
            return dlsym(image, name.c_str());
#endif
        }
    }

    shell_session::~shell_session() {
        // A newer cell may own objects whose destructors live in older cells.
        for (auto it = images.rbegin(); it != images.rend(); ++it) {
#ifdef _WIN32
            FreeLibrary(static_cast<HMODULE>(*it));
#else
            dlclose(*it);
#endif
        }
    }

    void shell_session::execute(mamba::compilation_context& compilation, std::size_t first_byte) {
        // Imports and type/function declarations need no runtime image.
        if (!lower_cell(compilation.files.front(), first_byte)) return;
        const auto object = stage.path() / "cell.o";
#ifdef _WIN32
        constexpr auto extension = ".dll";
#elif defined(__APPLE__)
        constexpr auto extension = ".dylib";
#else
        constexpr auto extension = ".so";
#endif
        const auto image = stage.path() / ("cell" + std::to_string(images.size()) + extension);
        auto next = globals;
        mamba::llvm_runtime_options options;
        options.shell_globals = &next;
        mamba::emit_llvm(compilation, mamba::llvm_output::object, utf8(object), {}, {}, mamba::llvm_optimization::O0, {}, nullptr, options);
        link_cell(compilation, object, image);
        images.push_back(load(image));
        const auto run = reinterpret_cast<int(*)()>(symbol(images.back(), "jvav_shell_execute"));
        if (!run) throw error(message(msg::jvav_shell_unavailable));
        for (auto i = globals.size(); i < next.size(); ++i) {
            next[i].address = symbol(images.back(), "jvav_shell_global_" + std::to_string(i));
            if (!next[i].address) throw error(message(msg::jvav_changed_binding, next[i].name));
        }
        // Never run user statements while the platform loader holds its lock.
        run();
        std::fflush(stdout);
        globals = std::move(next);
    }
}
