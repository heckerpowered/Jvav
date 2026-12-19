#include "project.h"

#include <code_analysis/binding/evaluation.h>
#include <code_analysis/standard_library.h>
#include <diagnostic_printer.h>
#include <messages.h>

#include <algorithm>
#include <stdexcept>

namespace mamba {
    namespace {
        bool build_signature(const compilation_context& compilation, symbol_id id) {
            const auto& syntax = compilation.function_syntax(id);
            const auto& function = std::get<function_symbol>(compilation[id].value);
            if (id.file_index != 0 || syntax.evaluation != evaluation_policy::immediate ||
                !syntax.body() || !syntax.patterns.empty() || function.parameters.size() != 1) return false;
            const auto& parameter = std::get<parameter_symbol>(compilation[function.parameters.front()].value);
            const auto& types = compilation.declarations;
            return parameter.borrow == borrow_kind::none && !parameter.requires_constant &&
                is_struct_type(parameter.type) && is_class_type(function.return_type) &&
                types.native_definition(parameter.type).name == "std.build.build_context" &&
                types.native_definition(function.return_type).name == "std.build.project";
        }

        bool valid_name(std::string_view name) {
            return !name.empty() && !name.ends_with('.') && !name.ends_with(' ') &&
                name.find_first_of("/\\:\"<>|?*") == name.npos &&
                std::ranges::none_of(name, [](unsigned char c) { return c < 32; });
        }
    }

    std::optional<std::string> project_name(const char* path, std::string_view source,
        std::optional<managed_target> target, const language_pack& language) {
        std::vector<std::string_view> sources{ source };
        const auto library = standard_library_for(sources);
        for (const auto& file : library) sources.push_back(file.text);
        const auto compilation = analyze_sources(sources, {}, language);
        const auto& script = compilation.files.front();
        auto source_path = [&](std::size_t i) { return i ? library[i - 1].path : path; };
        bool success = true;
        for (std::size_t i = 0; i < sources.size(); ++i) {
            if (!print_diagnostics(compilation, i, sources, source_path)) success = false;
        }
        if (!success) return {};

        const auto entry = compilation.find_function("build");
        const auto span = entry ? compilation[*entry].name_span : source_span{};
        if (!entry || !build_signature(compilation, *entry)) {
            print_diagnostic(path, source, script, { span, language(msg::project_signature) });
            return {};
        }

        // Field order follows the constructors in std.build.
        auto context = std::make_shared<array_value>();
        context->elements = { target == managed_target::jvm, target == managed_target::dotnet };
        try {
            const auto result = detail::evaluate_build(compilation, *entry, context);
            const auto& fields = std::get<constant_array>(result)->elements;
            const auto& name = *std::get<constant_string>(fields.at(0));
            if (valid_name(name)) return name;
            print_diagnostic(path, source, script, { span, language(msg::project_name) });
        } catch (const std::invalid_argument& error) {
            print_diagnostic(path, source, script, { span, error.what() });
        }
        return {};
    }

    std::vector<std::string> project_sources(const std::filesystem::path& root, const language_pack& language) {
        namespace fs = std::filesystem;
        const auto directory = root / "src";
        std::vector<std::string> sources;
        if (fs::is_directory(directory) && !fs::exists(directory / "build.jvav")) {
            for (fs::recursive_directory_iterator it(directory), end; it != end; ++it) {
                const auto& path = it->path();
                if (it->is_directory()) {
                    if (fs::exists(path / "build.jvav")) it.disable_recursion_pending();
                } else if (path.extension() == ".jvav" && it->is_regular_file()) {
                    sources.push_back(path.generic_string());
                }
            }
        }
        if (sources.empty()) throw std::invalid_argument(language(msg::project_sources, directory.string()));
        std::ranges::sort(sources);
        return sources;
    }
}
