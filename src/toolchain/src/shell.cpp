#include "shell.h"

#include <code_analysis/binding/operations.h>
#include <code_analysis/standard_library.h>
#include <library_roles.h>
#include <diagnostic_printer.h>
#include <boost/nowide/iostream.hpp>
#include <algorithm>
#include <memory>

#ifdef JVAV_SHELL_NATIVE
#include "session.h"
#endif
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace jvav {
    namespace {
        using namespace mamba;
        using imports = std::set<std::string>;
        using catalog = std::map<std::string, imports, std::less<>>;

        // Index declarations, not references in bodies, comments or strings.
        // The index only proposes namespaces. Mamba still resolves every call.
        catalog library_names() {
            catalog names;
            std::vector<std::string_view> sources;
            for (const auto& file : standard_library()) {
                const auto space = source_namespace(file.text);
                if (!space.starts_with("std.") || (space + ".").contains(".detail.")) continue;
                sources.push_back(file.text);
            }
            const auto parsed = parse_sources(sources);
            for (std::size_t i = 0; i < sources.size(); ++i) {
                const auto text = sources[i];
                const auto space = source_namespace(text);
                const auto& tree = parsed[i].tree;
                for (const auto id : std::get<compilation_unit>(tree[tree.root].value).members) {
                    const auto& node = tree[id].value;
                    source_span name{};
                    if (const auto* fn = std::get_if<function_declaration>(&node)) {
                        if (fn->contracts.file_private || fn->is_lambda || (fn->owner.length && !fn->extension)) continue;
                        name = fn->name;
                    } else if (const auto* record = std::get_if<native_type_declaration>(&node)) name = record->name;
                    else if (const auto* enumeration = std::get_if<enum_declaration>(&node)) name = enumeration->name;
                    else if (const auto* scalar = std::get_if<scalar_declaration>(&node)) name = scalar->name;
                    if (name.length) names[std::string(name.text(text))].insert(space);
                }
            }
            return names;
        }

        struct cell {
            std::string text;
            std::size_t first_byte;
            std::vector<std::string_view> sources;
            std::vector<const char*> paths{"<shell>"};
            compilation_context compilation;

            cell(const imports& spaces, std::string_view history, std::string_view input) {
                for (const auto& space : spaces) text += "import " + space + "\n";
                text += history;
                first_byte = text.size();
                text += input;
                sources.push_back(text);
                for (const auto& file : standard_library_for(sources)) {
                    sources.push_back(file.text);
                    paths.push_back(file.path);
                }
                std::vector<std::string> modules(sources.size(), "$std");
                modules.front().clear();
                compilation = analyze_sources(sources, {}, command_language(), {}, modules);
            }

            bool valid() const {
                for (const auto& file : compilation.files)
                    for (const auto& issue : diagnostics_for(file))
                        if (issue.severity == diagnostic_severity::error) return false;
                return true;
            }

            void diagnose() const {
                for (std::size_t i = 0; i < sources.size(); ++i)
                    print_diagnostics(compilation, i, sources, [&](std::size_t n) { return paths[n]; });
            }

            std::optional<source_span> result() const {
                const auto& file = compilation.files.front();
                const auto& tree = file.syntax.tree;
                const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
                for (auto it = members.rbegin(); it != members.rend(); ++it) {
                    if (it->index >= tree.root.index) continue;
                    const auto& node = tree[*it];
                    if (node.span.offset < first_byte) break;
                    const auto* statement = std::get_if<expression_statement>(&node.value);
                    if (!statement || statement->discarded || statement->requires_constant) break;
                    const auto id = statement->expression;
                    const auto* value = file.expression_for(id);
                    // Elvis in statement position is initially bound as void.
                    // Give it a value context before deciding whether to display it.
                    const auto* binary = std::get_if<binary_expression>(&tree[id].value);
                    if (!value || (value->type == type_symbol::void_type && !(binary && binary->operation == token_kind::coalesce)) || value->noreturn ||
                        std::holds_alternative<assignment_expression>(tree[id].value)) break;
                    if (std::holds_alternative<call_expression>(tree[id].value)) {
                        const auto target = file.symbol_for(id);
                        if (target && !mamba::detail::operation(compilation, *target, "shell_output").empty()) break;
                    }
                    return node.span;
                }
                return {};
            }
        };

        struct resolver {
            std::string_view history;
            std::string_view input;
            unsigned trials = 0;

            std::unique_ptr<cell> resolve(imports& spaces) {
                // Bound the search even for pathological sets of overloaded extensions.
                if (++trials > 64) throw error(message(msg::jvav_import_limit));
                auto candidate = std::make_unique<cell>(spaces, history, input);
                if (candidate->valid()) return candidate;
                const auto& file = candidate->compilation.files.front();
                if (file.syntax.has_errors()) return candidate;
                for (const auto& issue : file.binding_diagnostics) {
                    if (issue.severity != diagnostic_severity::error || issue.span.offset < candidate->first_byte) continue;
                    const auto spelling = issue.span.text(candidate->text);
                    if (!std::holds_alternative<binding_diagnostic::unknown_name>(issue.detail) &&
                        issue.reason != msg::unknown_type && issue.message != message(msg::unknown_type, spelling) &&
                        issue.message != message(msg::undeclared_name, spelling) && issue.message != message(msg::undeclared_function, spelling)) continue;
                    // An unresolved static call may span both the type and method.
                    const auto name = spelling.substr(0, spelling.find_first_of(".< ?["));
                    static const auto names = library_names();
                    const auto found = names.find(name);
                    if (found == names.end()) continue;
                    imports choices;
                    for (const auto& space : found->second)
                        if (!spaces.contains(space) && !std::ranges::contains(file.scope.imports, space)) choices.insert(space);
                    if (choices.empty()) continue;
                    if (choices.size() == 1) {
                        spaces.insert(*choices.begin());
                        candidate.reset();
                        return resolve(spaces);
                    }
                    std::unique_ptr<cell> winner;
                    imports selected;
                    std::string first;
                    for (const auto& space : choices) {
                        auto trial = spaces;
                        trial.insert(space);
                        auto bound = resolve(trial);
                        if (!bound->valid()) continue;
                        if (winner) throw error(message(msg::jvav_ambiguous_import, name, first + ", " + space));
                        first = space;
                        selected = std::move(trial);
                        winner = std::move(bound);
                    }
                    if (!winner) return candidate;
                    spaces = std::move(selected);
                    return winner;
                }
                return candidate;
            }
        };

        std::unique_ptr<cell> prepare(imports& spaces, std::string_view history, std::string_view input) {
            auto bound = resolver{history, input}.resolve(spaces);
            if (!bound->valid()) {
                bound->diagnose();
                return {};
            }
            if (const auto span = bound->result()) {
                const auto& file = bound->compilation.files.front();
                std::string displayed(input);
                const auto [space, name] = library_roles::shell_display;
                // The generated call must bypass user declarations with the same name.
                const auto printer = "::" + qualify(space, name);
                displayed.replace(span->offset - bound->first_byte, span->length, printer + "(" + std::string(span->text(bound->text)) + ")");
                auto output = spaces;
                if (!std::ranges::contains(file.scope.imports, space)) output.insert(space);
                auto printing = std::make_unique<cell>(output, history, displayed);
                if (printing->valid()) return printing;
            }
            return bound;
        }

        bool terminal() {
#ifdef _WIN32
            return _isatty(_fileno(stdin));
#else
            return isatty(STDIN_FILENO);
#endif
        }

#ifdef JVAV_SHELL_NATIVE
        bool incomplete(std::string_view input) {
            using enum token_kind;
            return std::visit([](const auto& tokens) {
                int depth = 0;
                for (const auto kind : tokens.kinds) {
                    if (kind == open_parenthesis || kind == open_bracket || kind == open_brace) ++depth;
                    if (kind == close_parenthesis || kind == close_bracket || kind == close_brace) --depth;
                    if (depth < 0) return false;
                }
                return depth > 0 || std::ranges::any_of(tokens.diagnostics, [](const auto& d) { return d.error == lexical_error::unterminated_comment; });
            }, lex({0, input}));
        }

        // Imports entered after a declaration belong to the next cell's preamble.
        void collect_imports(std::string& input, imports& spaces) {
            const auto scope = source_scope(input);
            if (scope.imports.empty()) return;
            std::string_view source = input;
            const auto parsed = parse_sources(std::span(&source, 1));
            if (parsed.front().has_errors()) return;
            const auto& tree = parsed.front().tree;
            for (const auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto& node = tree[member];
                const auto* directive = std::get_if<namespace_directive>(&node.value);
                if (!directive || !directive->is_import || directive->primitive) continue;
                spaces.emplace(directive->name.text(input));
                input.replace(node.span.offset, node.span.length, node.span.length, ' ');
            }
        }

        int interact(bool prompts) {
            shell_session session;
            std::string history, input, line;
            imports spaces;
            for (;;) {
                if (prompts) boost::nowide::cerr << (input.empty() ? "> " : "... ") << std::flush;
                if (!std::getline(boost::nowide::cin, line)) {
                    if (input.empty()) return 0;
                    prepare(spaces, history, input);
                    return 1;
                }
                if (input.empty() && (line == ":quit" || line == ":exit")) return 0;
                if (input.empty() && line == ":imports") {
                    for (const auto& space : spaces) boost::nowide::cout << "import " << space << '\n';
                    boost::nowide::cout.flush();
                    continue;
                }
                if (input.empty() && line.find_first_not_of(" \r\t") == line.npos) continue;
                input += line + "\n";
                if (incomplete(input)) continue;
                try {
                    auto next = spaces;
                    collect_imports(input, next);
                    if (const auto bound = prepare(next, history, input)) {
                        session.execute(bound->compilation, bound->first_byte);
                        spaces = std::move(next);
                        history += input;
                    }
                } catch (const std::exception& e) {
                    boost::nowide::cerr << "jvav: " << e.what() << '\n';
                }
                input.clear();
            }
        }
#endif
    }

    int run_shell(const arguments& args, script_runner run) {
        if (args.command == "shell" && (terminal() || args.has("-i"))) {
#ifdef JVAV_SHELL_NATIVE
            return interact(terminal());
#else
            throw error(message(msg::jvav_shell_unavailable));
#endif
        }
        const auto input = args.command == "eval" ? args.positional.front() :
            std::string(std::istreambuf_iterator<char>(boost::nowide::cin), {});
        if (input.empty()) return 0;
        imports spaces;
        const auto bound = prepare(spaces, {}, input);
        if (!bound) return 1;
        temporary_directory stage;
        const auto source = stage.path() / "shell.jvav";
        create_file(source, bound->text);
        return run(args, source);
    }
}
