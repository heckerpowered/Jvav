#pragma once

#include <code_generation/llvm.h>
#include "objc_headers.h"

#include <filesystem>
#include <map>
#include <set>

namespace mamba::cpp {
    // Names use Jvav's dotted spelling. Only flat, scalar records cross by value.
    struct field {
        std::string name;
        std::string type;
        bool operator==(const field&) const = default;
    };

    struct function {
        std::string name;
        std::string result;
        std::vector<std::string> parameters;
    };

    struct translation_unit {
        std::string path;
        std::string target_triple;
        std::string module_name;
        std::string module_source;
        std::size_t module_declaration_end = 0;
        std::string global_include;
        std::set<std::string> records;
        std::set<std::string> forwarded;
        std::vector<function> functions;
        std::string declarations;
        std::string definitions;
        bool has_main = false;
    };

    using records = std::map<std::string, std::vector<field>>;

    bool cpp_identifier_path(std::string_view path);
    void read_declarations(const std::vector<std::string>& command, translation_unit& unit,
        records& types, const language_pack& language);

    struct source {
        std::string path, text;
    };

    class project {
        language_pack language;
        std::filesystem::path directory;
        std::vector<std::string> link_command;
        std::vector<std::string> compile_command;
        std::vector<std::string> command;
        std::vector<translation_unit> units;
        records types;
        std::set<std::string> jvav_records;
        std::size_t user_files = 0;
        std::string header;
        bool use_gcc;
        bool windows_x64;

        void write_header() const;
        void compile_unit(const translation_unit& unit, const std::string& stem, bool check_only) const;
        std::vector<std::string> constant_texts(const translation_unit& unit, std::size_t count) const;

    public:
        project(const language_pack& language, std::span<const std::string> paths,
            std::span<const std::string> flags, const std::filesystem::path& output, bool gcc, std::string_view target);
        ~project();
        project(const project&) = delete;
        project& operator=(const project&) = delete;

        // Keep the returned source buffers alive through binding and emission.
        std::vector<source> imports(std::span<const std::string_view> sources);
        std::vector<source> exports(const compilation_context& compilation);
        std::string editor_index(std::span<const source> imports, bool exports_available) const;
        void finish(const compilation_context& compilation, const std::filesystem::path& output,
            llvm_optimization optimization, std::span<const std::string> debug_paths, llvm_runtime_options runtime,
            const std::string& adapter, const objc_bindings& objc);
    };
}
