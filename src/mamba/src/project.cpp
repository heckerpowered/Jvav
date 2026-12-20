#include "project.h"

#include <code_analysis/binding/evaluation.h>
#include <code_analysis/standard_library.h>
#include <diagnostic_printer.h>
#include <messages.h>

#include <algorithm>
#include <boost/json.hpp>
#include <fstream>
#include <set>
#include <stdexcept>

namespace mamba {
    namespace {
        bool build_signature(const compilation_context& compilation, symbol_id id, bool& library) {
            const auto& syntax = compilation.function_syntax(id);
            const auto& function = std::get<function_symbol>(compilation[id].value);
            if (id.file_index != 0 || syntax.evaluation != evaluation_policy::immediate ||
                !syntax.body() || !syntax.patterns.empty() || function.parameters.size() != 1) return false;
            const auto& parameter = std::get<parameter_symbol>(compilation[function.parameters.front()].value);
            const auto& types = compilation.declarations;
            if (!is_class_type(function.return_type)) return false;
            const auto& result = types.native_definition(function.return_type).name;
            library = result == "std.build.library";
            return parameter.borrow == borrow_kind::none && !parameter.requires_constant &&
                is_struct_type(parameter.type) &&
                types.native_definition(parameter.type).name == "std.build.build_context" &&
                (library || result == "std.build.project");
        }

        std::optional<build_edit> editable_build(const compilation_context& compilation, symbol_id entry,
            std::string_view source, std::size_t dependency_count) {
            const auto& script = compilation.files.front();
            const auto& tree = script.syntax.tree;
            const auto& body = tree[*compilation.function_syntax(entry).body()];
            const auto* block = std::get_if<block_statement>(&body.value);
            if (!block || block->statements.empty()) return {};
            const auto& statements = block->statements;
            const auto& last = tree[statements.back()];
            const auto* result = std::get_if<return_statement>(&last.value);
            if (!result || !result->expression) return {};
            const auto spelling = last.span.text(source);
            if (!spelling.starts_with("return") && !spelling.starts_with('=')) return {};

            auto constructor = [&](node_id node) {
                return std::holds_alternative<call_expression>(tree[node].value) && !script.symbol_for(node);
            };
            build_edit edit{ last.span, {}, {} };
            if (statements.size() == 1 && !dependency_count && constructor(*result->expression)) return edit;
            if (statements.size() != dependency_count + 2) return {};
            const auto* local = std::get_if<variable_declaration>(&tree[statements.front()].value);
            const auto receiver = script.symbol_for(statements.front());
            if (!local || !constructor(local->initializer) || !receiver ||
                script.symbol_for(*result->expression) != receiver) return {};
            edit.receiver = local->name.text(source);
            for (std::size_t i = 1; i + 1 < statements.size(); ++i) {
                const auto& statement = tree[statements[i]];
                const auto* expression = std::get_if<expression_statement>(&statement.value);
                if (!expression) return {};
                const auto* call = std::get_if<call_expression>(&tree[expression->expression].value);
                if (!call || !call->method || call->name.text(source) != "dependency" ||
                    call->arguments.size() != 2 || script.symbol_for(call->arguments.front()) != receiver ||
                    !std::holds_alternative<literal_expression>(tree[call->arguments.back()].value)) return {};
                edit.dependencies.push_back(statement.span);
            }
            return edit;
        }

        bool valid_name(std::string_view name) {
            return !name.empty() && !name.ends_with('.') && !name.ends_with(' ') &&
                name.find_first_of("/\\:\"<>|?*") == name.npos &&
                std::ranges::none_of(name, [](unsigned char c) { return c < 32; });
        }
    }

    std::optional<project_description> describe_project(const char* path, std::string_view source,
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
        bool is_library = false;
        if (!entry || !build_signature(compilation, *entry, is_library)) {
            print_diagnostic(path, source, script, { span, language(msg::project_signature) });
            return {};
        }

        // Field order follows the constructors in std.build.
        auto context = std::make_shared<array_value>();
        context->elements = { target == managed_target::jvm, target == managed_target::dotnet };
        try {
            const auto result = detail::evaluate_build(compilation, *entry, context);
            const auto& fields = result.fields->elements;
            const auto& name = *std::get<constant_string>(fields.at(0));
            if (valid_name(name)) {
                project_description project{ name, is_library, *std::get<constant_string>(fields.at(1)), {}, {} };
                for (const auto& dependency : result.paths) project.paths.push_back(*dependency);
                project.edit = editable_build(compilation, *entry, source, project.paths.size());
                return project;
            }
            print_diagnostic(path, source, script, { span, language(msg::project_name) });
        } catch (const std::invalid_argument& error) {
            print_diagnostic(path, source, script, { span, error.what() });
        }
        return {};
    }

    std::vector<package_sources> read_dependency_plan(const std::filesystem::path& path, const language_pack& language) {
        namespace json = boost::json;
        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::invalid_argument(language(msg::project_plan, path.string()));
        const auto plan = json::parse(input);
        std::set<std::string> names;
        std::vector<package_sources> packages;
        if (plan.at("version").as_int64() != 1)
            throw std::invalid_argument(language(msg::project_plan, path.string()));
        for (const auto& item : plan.at("packages").as_array()) {
            const auto name = json::value_to<std::string>(item.at("name"));
            const auto root = json::value_to<std::string>(item.at("root"));
            for (const auto& dependency : item.at("dependencies").as_array()) {
                if (!names.contains(json::value_to<std::string>(dependency)))
                    throw std::invalid_argument(language(msg::project_plan, path.string()));
            }
            if (name.empty() || !names.insert(name).second || !std::filesystem::path(root).is_absolute())
                throw std::invalid_argument(language(msg::project_plan, path.string()));
            auto files = project_sources(root, language);
            for (const auto& file : files) {
                if (cpp_source(file)) throw std::invalid_argument(language(msg::package_cpp, file));
            }
            packages.push_back({ name, std::move(files) });
        }
        return packages;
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
                } else if ((path.extension() == ".jvav" || cpp_source(path)) && it->is_regular_file()) {
                    sources.push_back(path.generic_string());
                }
            }
        }
        if (sources.empty()) throw std::invalid_argument(language(msg::project_sources, directory.string()));
        std::ranges::sort(sources);
        return sources;
    }
}
