#include "project.h"
#include "progress.h"
#ifdef MAMBA_HAS_LLVM
#include "build_script.h"
#endif

#include <code_analysis/binding/operations.h>
#include <code_analysis/binding/evaluation.h>
#include <code_analysis/parser/parser.h>
#include <code_analysis/standard_library.h>
#include <diagnostic_printer.h>
#include <messages.h>

#include <algorithm>
#include <charconv>
#include <boost/json.hpp>
#include <fstream>
#include <set>
#include <stdexcept>

namespace mamba {
    std::uint16_t build_context::flags() const {
        struct flag { std::string_view name; std::uint16_t mask; };
        static constexpr flag fields[] = {
#include <build_flags.inc>
        };
        std::uint16_t result = 0;
        for (const auto& [name, mask] : fields) {
            const bool target = managed ? name == target_name(*managed) : name == native.os || name == native.arch;
            if (target || (release && name == "release")) result |= mask;
        }
        return result;
    }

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
                detail::model(compilation, types.native_definition(parameter.type)) != "build_context") return false;
            if (function.return_type == type_symbol::void_type) return syntax.evaluation != evaluation_policy::immediate;
            if (!is_class_type(function.return_type)) return false;
            const auto result = detail::model(compilation, types.native_definition(function.return_type));
            library = result == "build_library";
            return library || result == "build_project";
        }

        // Use the same constructors and product encoding as an executable
        // script. The host only supplies flags and consumes the wire format.
        project_description constant_project(const compilation_context& compilation, symbol_id entry, const build_context& target, const std::filesystem::path& root, const language_pack& language) {
            const auto& function = std::get<function_symbol>(compilation[entry].value);
            const auto context_type = std::get<parameter_symbol>(compilation[function.parameters.front()].value).type;
            auto adapter = [&](type_symbol owner, std::string_view operation, type_symbol input, type_symbol output) {
                const auto index = compilation.declarations.native_definition(owner).file_index;
                const auto& file = compilation.files[index];
                for (std::size_t i = 0; i < file.symbols.size(); ++i) {
                    const auto* method = std::get_if<function_symbol>(&file.symbols[i].value);
                    if (!method || method->return_type != output || method->parameters.size() != 1 ||
                        std::get<parameter_symbol>(compilation[method->parameters.front()].value).type != input) continue;
                    const symbol_id id{index, i};
                    if (detail::operation(compilation, id, "build_operation") == operation) return id;
                }
                throw std::invalid_argument(language(msg::project_script_result));
            };
            const auto create = adapter(context_type, "context", integer_type(16, true), context_type);
            const auto encode = adapter(function.return_type, "descriptor", function.return_type, type_symbol::string);
            const constant_value flags = sized_integer{ integer_type(16, true), std::to_string(target.flags()) };
            const auto context = detail::evaluate_function(compilation, create, { &flags, 1 });
            const auto result = detail::evaluate_function(compilation, entry, { &context, 1 });
            const auto encoded = detail::evaluate_function(compilation, encode, { &result, 1 });
            return build_inputs{}.decode(*std::get<constant_string>(encoded), target.product, root, language);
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
            auto constructs_product = [&](node_id node) {
                if (!std::holds_alternative<call_expression>(tree[node].value)) return false;
                const auto id = script.symbol_for(node);
                if (!id) return true;
                const auto* callee = std::get_if<function_symbol>(&compilation[*id].value);
                return callee && callee->return_type == function.return_type &&
                    compilation.function_syntax(*id).constructor != constructor_kind::none;
            };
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
                if (statements.size() == 1 && constructs_product(*result->expression))
                    return build_edit{last.span, {}, {}};
                if (!returned) return {};
            }

            // Track actual bindings, including sibling library arguments, so an edit
            // cannot attach a dependency to a different product with similar text.
            std::vector<symbol_id> handles;
            std::optional<node_id> selected;
            bool selected_library = false;
            build_edit edit{insertion, {}, {}};
            auto record_call = [&](node_id node, source_span span, auto binding) {
                const auto id = script.symbol_for(node);
                if (!id) return false;
                const auto operation = detail::operation(compilation, *id, "build_operation");
                if (operation == "setting") return true;
                if (operation != "product" && operation != "local" && operation != "git" && operation != "package") return false;
                const auto& call = std::get<call_expression>(tree[node].value);
                if (call.arguments.size() < 2) return false;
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
                const auto* target = script.expression_for(assignment->target);
                if (!target || !target->operation || !is_class_type(target->operation->operand_type)) return false;
                const auto& record = compilation.declarations.native_definition(target->operation->operand_type);
                return detail::field_operation(compilation, record, target->operation->field_index, "build_operation") == "metadata";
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
                const auto receiver = call->arguments.empty() ? std::optional<symbol_id>{} : script.symbol_for(call->arguments.front());
                if (declarations && receiver == function.parameters.front()) {
                    const auto id = script.symbol_for(node);
                    if (!id) return {};
                    const auto method = detail::operation(compilation, *id, "build_operation");
                    if (method != "library" && method != "target") return {};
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
                            script.symbol_for(action->arguments.front()) != inner_receiver || !record_call(effect->expression, tree[child].span, original)) return {};
                    }
                    continue;
                }
                if (local) {
                    if (declarations || i || !constructs_product(node) || script.symbol_for(statements[i]) != returned) return {};
                    selected = statements[i];
                    handles.push_back(*returned);
                    edit.receiver = local->name.text(source);
                    continue;
                }
                if (!call->method || !receiver || !std::ranges::contains(handles, *receiver)) return {};
                if (selected && receiver == script.symbol_for(*selected)) {
                    if (!record_call(node, statement.span, [&](node_id argument) { return script.symbol_for(argument); })) return {};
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

    // Parse lengths against bytes already read, never allocate from an unchecked length.
    project_description build_inputs::decode(std::string_view bytes, const std::string& product, const std::filesystem::path& root, const language_pack& language) {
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
                    const auto path = std::filesystem::absolute(root / std::u8string(value.begin(), value.end())).generic_u8string();
                    result.native.linker_script.assign(reinterpret_cast<const char*>(path.data()), path.size());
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

    std::optional<project_description> describe_project(const char* path, std::string_view source, const std::filesystem::path& root, const std::filesystem::path& workspace, build_context target, const language_pack& language, build_progress& progress, sarif_report* report) {
        // The build script runs on the host even when its build_context describes a foreign target.
        const auto original = source;
        const auto selected = select_branches(source, target_conditions({}, false), language);
        progress.pause();
        if (!print_conditions(path, source, selected, language, report)) return {};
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
                    print_diagnostic(path, source, file, {function->name, error.what()}, report);
                    return {};
                }
            }
            driver = script.driver(target);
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
        bool success = print_diagnostics(compilation, 0, sources, source_path, report);
        for (std::size_t i = first_library; i < sources.size(); ++i) {
            // Only errors in the bundled implementation are actionable for a script author.
            const auto diagnostics = diagnostics_for(compilation.files[i]);
            if (std::ranges::none_of(diagnostics, [](const auto& issue) { return issue.severity == diagnostic_severity::error; })) continue;
            if (!print_diagnostics(compilation, i, sources, source_path, report)) success = false;
        }
        if (!success) return {};

        const auto entry = compilation.find_function("build");
        const auto span = entry ? compilation[*entry].name_span : source_span{};
        bool is_library = false;
        if (!entry || !build_signature(compilation, *entry, is_library)) {
            print_diagnostic(path, source, script, { span, language(msg::project_signature) }, report);
            return {};
        }

        try {
            auto edit = editable_build(compilation, *entry, source, target.product);
            if (compilation.function_syntax(*entry).evaluation != evaluation_policy::immediate) {
#ifdef MAMBA_HAS_LLVM
                if (!print_diagnostics(compilation, 1, sources, source_path, report)) return {};
                build_script::signature info{is_library, std::move(edit)};
                progress.phase(2, "CONFIGURING", "Compiling build.jvav");
                program.value().compile(compilation, info);
                progress.external(2, "CONFIGURING", "Running build script");
                return program->evaluate(info, language);
#else
                throw std::invalid_argument(language(msg::project_script_backend));
#endif
            }
            auto project = constant_project(compilation, *entry, target, root, language);
            if (is_library) project.kind = "library";
            if (edit && edit->dependencies.size() == project.dependencies.size()) project.edit = std::move(edit);
            if (project.valid_name()) return project;
            print_diagnostic(path, source, script, { span, language(msg::project_name) }, report);
        } catch (const std::invalid_argument& error) {
            progress.pause();
            print_diagnostic(path, source, script, { span, error.what() }, report);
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
