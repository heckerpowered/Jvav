#include "project.h"
#include "progress.h"
#ifdef MAMBA_HAS_LLVM
#include "build_script.h"
#endif

#include <code_analysis/parser/parser.h>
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
#ifdef MAMBA_HAS_LLVM
        const function_declaration* runtime_entry(const parse_result& script, std::string_view source) {
            for (const auto& node : script.tree.nodes) {
                const auto* function = std::get_if<function_declaration>(&node.value);
                if (function && !function->has_receiver() && function->name.text(source) == "build" &&
                    function->evaluation != evaluation_policy::immediate) return function;
            }
            return {};
        }
#endif

        bool build_signature(const compilation_context& compilation, symbol_id id, bool& library) {
            const auto& syntax = compilation.function_syntax(id);
            const auto& function = std::get<function_symbol>(compilation[id].value);
            if (id.file_index != 0 || !syntax.body() || !syntax.patterns.empty() || function.parameters.size() != 1) return false;
            const auto& parameter = std::get<parameter_symbol>(compilation[function.parameters.front()].value);
            const auto& types = compilation.declarations;
            if (parameter.borrow != borrow_kind::none || parameter.requires_constant || !is_struct_type(parameter.type) ||
                types.native_definition(parameter.type).name != "std.build.build_context") return false;
            if (function.return_type == type_symbol::void_type) return syntax.evaluation != evaluation_policy::immediate;
            if (!is_class_type(function.return_type)) return false;
            const auto& result = types.native_definition(function.return_type).name;
            library = result == "std.build.library";
            return library || result == "std.build.project";
        }

        std::optional<build_edit> editable_build(const compilation_context& compilation, symbol_id entry, std::string_view source, std::string_view product) {
            const auto& script = compilation.files.front();
            const auto& tree = script.syntax.tree;
            const auto& body = tree[*compilation.function_syntax(entry).body()];
            const auto* block = std::get_if<block_statement>(&body.value);
            if (!block || block->statements.empty()) return {};
            const auto& statements = block->statements;
            const auto& function = std::get<function_symbol>(compilation[entry].value);
            const bool declarations = function.return_type == type_symbol::void_type;
            const auto& last = tree[statements.back()];
            source_span insertion = last.span;
            std::optional<symbol_id> returned;
            if (declarations) {
                const auto close = body.span.text(source).rfind('}');
                if (close == std::string_view::npos) return {};
                insertion = {body.span.offset + close, 1};
            } else {
                const auto* result = std::get_if<return_statement>(&last.value);
                if (!result || !result->expression) return {};
                const auto spelling = last.span.text(source);
                if (!spelling.starts_with("return") && !spelling.starts_with('=')) return {};
                returned = script.symbol_for(*result->expression);
                if (!returned && statements.size() == 1 && std::holds_alternative<call_expression>(tree[*result->expression].value))
                    return build_edit{last.span, {}, {}};
                if (!returned) return {};
            }

            // Track actual bindings, including sibling library arguments, so an edit
            // cannot attach a dependency to a different product with similar text.
            std::vector<symbol_id> handles;
            std::optional<node_id> selected;
            bool selected_library = false;
            build_edit edit{insertion, {}, {}};
            auto record_call = [&](const call_expression& call, source_span span, auto binding) {
                const auto method = call.name.text(source);
                if (method == "define" || method == "rerun_if_changed" || method == "rerun_if_env_changed" || method == "rerun_always" || method == "test_sign") return true;
                if ((method != "dependency" && method != "package") || call.arguments.size() < 2) return false;
                for (std::size_t j = 1; j < call.supplied_count(); ++j) {
                    if (std::holds_alternative<literal_expression>(tree[call.arguments[j]].value)) continue;
                    const auto sibling = binding(call.arguments[j]);
                    if (!sibling || !std::ranges::contains(handles, *sibling)) return false;
                }
                edit.dependencies.push_back(span);
                return true;
            };
            auto metadata = [&](node_id node) {
                const auto* assignment = std::get_if<assignment_expression>(&tree[node].value);
                if (!assignment) return false;
                const auto& input = tree[assignment->value].value;
                if (!std::holds_alternative<literal_expression>(input) && !std::holds_alternative<name_expression>(input)) return false;
                const auto field = tree[assignment->target].span.text(source);
                const auto member = field.substr(field.rfind('.') + 1);
                return member == "version" || member == "description" || member == "license" ||
                    member == "target" || member == "environment" || member == "red_zone" || member == "simd" || member == "code_model" || member == "allocation_failure" || member == "linker_script";
            };
            const auto end = declarations ? statements.size() : statements.size() - 1;
            for (std::size_t i = 0; i < end; ++i) {
                const auto& statement = tree[statements[i]];
                const auto* local = std::get_if<variable_declaration>(&statement.value);
                const auto* expression = std::get_if<expression_statement>(&statement.value);
                if (!local && !expression) return {};
                auto node = local ? local->initializer : expression->expression;
                const auto* call = std::get_if<call_expression>(&tree[node].value);
                if (!call) {
                    if (!metadata(node)) return {};
                    continue;
                }
                const auto method = call->name.text(source);
                const auto receiver = call->arguments.empty() ? std::optional<symbol_id>{} : script.symbol_for(call->arguments.front());
                if (declarations && receiver == function.parameters.front()) {
                    if (method != "library" && method != "executable" && method != "application" && method != "driver") return {};
                    if (call->arguments.size() < 2) return {};
                    if (local) {
                        const auto handle = script.symbol_for(statements[i]);
                        if (!handle) return {};
                        handles.push_back(*handle);
                    }
                    const auto* name = script.expression_for(call->arguments[1]);
                    const auto* value = name ? std::get_if<constant_string>(&name->constant) : nullptr;
                    if (!product.empty() && (!value || !*value || **value != product)) continue;
                    if (selected && (!selected_library || method == "library")) continue;
                    selected = statements[i];
                    selected_library = method == "library";
                    const auto configuration = call->arguments.back();
                    const auto* lambda = std::get_if<lambda_expression>(&tree[configuration].value);
                    if (!lambda) {
                        if (call->trailing_lambda) return {};
                        if (local) edit = {insertion, std::string(local->name.text(source)), {}};
                        else edit = {statement.span, {}, {}};
                        continue;
                    }
                    const auto closure = script.closures.find(configuration.index);
                    if (closure == script.closures.end() || !closure->second.receiver) return {};
                    const auto inner_receiver = closure->second.receiver;
                    const auto& config = tree[lambda->body];
                    if (!config.span.text(source).ends_with('}')) return {};
                    edit = {{config.span.offset + config.span.length - 1, 1}, {}, {}};
                    auto original = [&](node_id argument) {
                        const auto id = script.symbol_for(argument);
                        for (const auto& capture : closure->second.captures)
                            if (id == capture.parameter) return std::optional{capture.source};
                        return id;
                    };
                    for (const auto child : std::get<block_statement>(config.value).statements) {
                        const auto* effect = std::get_if<expression_statement>(&tree[child].value);
                        if (!effect) return {};
                        if (metadata(effect->expression)) continue;
                        const auto* action = std::get_if<call_expression>(&tree[effect->expression].value);
                        if (!action || !action->method || action->arguments.empty() ||
                            script.symbol_for(action->arguments.front()) != inner_receiver || !record_call(*action, tree[child].span, original)) return {};
                    }
                    continue;
                }
                if (local) {
                    if (declarations || i || script.symbol_for(node) || script.symbol_for(statements[i]) != returned) return {};
                    selected = statements[i];
                    handles.push_back(*returned);
                    edit.receiver = local->name.text(source);
                    continue;
                }
                if (!call->method || !receiver || !std::ranges::contains(handles, *receiver)) return {};
                if (selected && receiver == script.symbol_for(*selected)) {
                    if (!record_call(*call, statement.span, [&](node_id argument) { return script.symbol_for(argument); })) return {};
                    // An explicit call after a block must precede the new dependency.
                    if (declarations && edit.receiver.empty()) {
                        const auto* handle = std::get_if<variable_declaration>(&tree[*selected].value);
                        if (!handle) return {};
                        edit.result = insertion;
                        edit.receiver = handle->name.text(source);
                    }
                }
            }
            if (!selected) return {};
            return edit;
        }
    }

    bool project_description::valid_name() const {
        return !name.empty() && !name.ends_with('.') && !name.ends_with(' ') &&
            name.find_first_of("/\\:\"<>|?*") == name.npos &&
            std::ranges::none_of(name, [](unsigned char c) { return c < 32; });
    }

    boost::json::object build_edit::to_json() const {
        namespace json = boost::json;
        auto range = [](source_span span) { return json::array{span.offset, span.offset + span.length}; };
        json::array statements;
        for (const auto span : dependencies) statements.push_back(range(span));
        return {{"return", range(result)}, {"receiver", receiver}, {"statements", std::move(statements)}};
    }

    std::optional<project_description> describe_project(const char* path, std::string_view source, const std::filesystem::path& root, const std::filesystem::path& workspace, build_context target, const language_pack& language, build_progress& progress) {
        // The build script runs on the host even when its build_context describes a foreign target.
        const auto original = source;
        const auto selected = select_branches(source, target_conditions({}, false), language);
        progress.pause();
        if (!print_conditions(path, source, selected, language)) return {};
        progress.phase(2, "CONFIGURING", "Analyzing build.jvav");
        if (selected.masked) source = *selected.masked;
        std::vector<std::string_view> sources{ source };
#ifdef MAMBA_HAS_LLVM
        std::optional<build_script> program;
        std::string driver;
        auto parsed = parse_sources({ &source, 1 }, {}, language);
        if (const auto* function = runtime_entry(parsed.front(), source)) {
            auto& script = program.emplace(workspace, root, original, target);
            if (auto info = script.load_program()) {
                try {
                    progress.external(2, "CONFIGURING", "Running cached build script");
                    return script.evaluate(*info, language);
                } catch (const std::invalid_argument& error) {
                    compilation_unit_result file;
                    file.syntax = std::move(parsed.front());
                    print_diagnostic(path, source, file, {function->name, error.what()});
                    return {};
                }
            }
            driver = script.driver(target, !function->deduce_result && (!function->return_type || function->return_type->text(source) == "void"));
            sources.push_back(driver);
        }
#endif
        const auto first_library = sources.size();
        const auto library = standard_library_for(sources);
        for (const auto& file : library) sources.push_back(file.text);
        const auto compilation = analyze_sources(sources, {}, language);
        const auto& script = compilation.files.front();
        auto source_path = [&](std::size_t i) {
            if (i == 0) return path;
            return i < first_library ? "<build driver>" : library[i - first_library].path;
        };
        progress.pause();
        bool success = print_diagnostics(compilation, 0, sources, source_path);
        for (std::size_t i = first_library; i < sources.size(); ++i) {
            // Only errors in the bundled implementation are actionable for a script author.
            const auto diagnostics = diagnostics_for(compilation.files[i]);
            if (std::ranges::none_of(diagnostics, [](const auto& issue) { return issue.severity == diagnostic_severity::error; })) continue;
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

        try {
            auto edit = editable_build(compilation, *entry, source, target.product);
            if (compilation.function_syntax(*entry).evaluation != evaluation_policy::immediate) {
#ifdef MAMBA_HAS_LLVM
                if (!print_diagnostics(compilation, 1, sources, source_path)) return {};
                build_script::signature info{is_library, std::move(edit)};
                progress.phase(2, "CONFIGURING", "Compiling build.jvav");
                program.value().compile(compilation, info);
                progress.external(2, "CONFIGURING", "Running build script");
                return program->evaluate(info, language);
#else
                throw std::invalid_argument(language(msg::project_script_backend));
#endif
            }
            auto context = std::make_shared<array_value>();
            context->elements.emplace_back(sized_integer{ integer_type(16, true), std::to_string(target.flags()) });
            auto result = detail::evaluate_build(compilation, *entry, context);
            const auto& fields = result.fields->elements;
            project_description project;
            project.name = *std::get<constant_string>(fields.at(0));
            project.version = *std::get<constant_string>(fields.at(1));
            project.dependencies = std::move(result.dependencies);
            if (is_library) project.kind = "library";
            // The product-specific metadata precedes the common native fields.
            const std::size_t base = is_library ? 5 : 3;
            project.target = *std::get<constant_string>(fields.at(base));
            project.environment = *std::get<constant_string>(fields.at(base + 1));
            project.native.red_zone = std::get<bool>(fields.at(base + 2));
            project.native.simd = std::get<bool>(fields.at(base + 3));
            project.native.code_model = *std::get<constant_string>(fields.at(base + 4));
            project.native.allocation_failure = *std::get<constant_string>(fields.at(base + 5));
            if (!is_library) {
                const auto& script_path = *std::get<constant_string>(fields.at(base + 6));
                if (!script_path.empty()) project.native.linker_script = std::filesystem::absolute(root / script_path).string();
                project.native.subsystem = *std::get<constant_string>(fields.at(base + 7));
            }
            if (edit && edit->dependencies.size() == project.dependencies.size()) project.edit = std::move(edit);
            if (project.valid_name()) return project;
            print_diagnostic(path, source, script, { span, language(msg::project_name) });
        } catch (const std::invalid_argument& error) {
            progress.pause();
            print_diagnostic(path, source, script, { span, error.what() });
        }
        return {};
    }

    std::vector<package_sources> read_dependency_plan(const std::filesystem::path& path, const language_pack& language, bool allow_empty, definitions& root_defines, std::vector<std::string>& runtime_libraries) {
        namespace json = boost::json;
        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::invalid_argument(language(msg::project_plan, path.string()));
        const auto plan = json::parse(input);
        std::set<std::string> names;
        std::vector<package_sources> packages;
        if (plan.at("version").as_int64() != 1)
            throw std::invalid_argument(language(msg::project_plan, path.string()));
        auto read_defines = [&](const json::value& owner) {
            definitions result;
            const auto* data = owner.as_object().if_contains("defines");
            if (!data) return result;
            for (const auto& [key, value] : data->as_object()) {
                const std::string name(key);
                if (!condition_name(name)) throw std::invalid_argument(language(msg::condition_name));
                if (value.is_bool()) result[name] = value.as_bool();
                else if (value.is_int64()) result[name] = value.as_int64();
                else if (value.is_string()) result[name] = std::string(value.as_string());
                else throw std::invalid_argument(language(msg::condition_argument, name));
            }
            return result;
        };
        root_defines = read_defines(plan);
        if (const auto* libraries = plan.as_object().if_contains("runtimeLibraries"))
            runtime_libraries = json::value_to<std::vector<std::string>>(*libraries);
        for (const auto& item : plan.at("packages").as_array()) {
            const auto name = json::value_to<std::string>(item.at("name"));
            const auto root = json::value_to<std::string>(item.at("root"));
            for (const auto& dependency : item.at("dependencies").as_array()) {
                if (!names.contains(json::value_to<std::string>(dependency)))
                    throw std::invalid_argument(language(msg::project_plan, path.string()));
            }
            if (name.empty() || !names.insert(name).second || !std::filesystem::path(root).is_absolute())
                throw std::invalid_argument(language(msg::project_plan, path.string()));
            auto files = project_sources(root, language, allow_empty);
            for (const auto& file : files) {
                if (cpp_source(file)) throw std::invalid_argument(language(msg::package_cpp, file));
            }
            packages.push_back({ name, std::move(files), read_defines(item) });
        }
        return packages;
    }

    std::vector<std::string> project_sources(const std::filesystem::path& root, const language_pack& language, bool allow_empty) {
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
        if (sources.empty() && !allow_empty) throw std::invalid_argument(language(msg::project_sources, directory.string()));
        std::ranges::sort(sources);
        return sources;
    }
}
