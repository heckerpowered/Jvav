#include <analysis.h>
#include <instructions.h>

#include <algorithm>
#include <iterator>

namespace jvav {
    using namespace mamba;

    namespace {
        std::size_t end_of(source_span span) {
            return span.offset + span.length;
        }

        bool continuation(unsigned char byte) {
            return (byte & 0xc0) == 0x80;
        }

        // Indices and bits in the semantic token legend below.
        enum token_type { function, parameter_name, variable };
        enum token_modifier { declaration = 1, read_only = 2 };

        token_type category(const symbol& item) {
            if (std::holds_alternative<function_symbol>(item.value)) return function;
            if (std::holds_alternative<parameter_symbol>(item.value)) return parameter_name;
            return variable;
        }
    } // namespace

    json::object analysis::capabilities() {
        return {
            { "positionEncoding", "utf-16" },
            { "textDocumentSync", 1 }, // Full snapshots, including unsaved changes.
            { "hoverProvider", true },
            { "definitionProvider", true },
            { "referencesProvider", true },
            { "documentSymbolProvider", true },
            { "completionProvider", json::object{ { "triggerCharacters", json::array{ ":", ".", "_" } } } },
            { "semanticTokensProvider", json::object{
                { "legend", json::object{
                    { "tokenTypes", json::array{ "function", "parameter", "variable" } },
                    { "tokenModifiers", json::array{ "declaration", "readonly" } }
                } },
                { "full", true }
            } }
        };
    }

    analysis::analysis(const mamba::language_pack& language) : compilation(language), context(compilation.result()) {}

    void analysis::update(const documents& inputs) {
        std::vector<source_revision> revisions;
        std::vector<file> next;
        next.reserve(inputs.size());
        revisions.reserve(inputs.size());
        bool changed = inputs.size() != files.size();

        // Both lists are in URI order. Editor and disk snapshots can share
        // identical bytes even when opening or closing replaces the buffer.
        std::size_t old = 0;
        for (const auto& [uri, input] : inputs) {
            const auto& text = input.editor ? input.editor->text : input.saved;
            while (old < files.size() && files[old].uri < uri) ++old;
            if (old < files.size() && files[old].uri == uri) {
                const auto index = old++;
                auto& prior = files[index];
                if (prior.text == text || *prior.text == *text) {
                    prior.text = text;
                    revisions.push_back({ *text, index });
                    next.push_back(std::move(prior));
                    continue;
                }
            }

            changed = true;
            revisions.push_back({ *text, std::nullopt });
            auto& source = next.emplace_back(file{ uri, text, {}, {} });
            // A four-byte UTF-8 sequence contributes two UTF-16 units.
            for (std::size_t i = 1; i < text->size(); ++i) {
                if (continuation((*text)[i]) && static_cast<unsigned char>((*text)[i - 1]) < 0xf0) {
                    source.extra_bytes.push_back(i);
                }
            }
        }
        files = std::move(next);
        if (!changed) return;
        for (const auto i : compilation.update(revisions)) index_names(i);
    }

    void analysis::index_names(std::size_t i) {
        auto& names = files[i].names;
        names.clear();
        const auto& unit = context.files[i];
        // Parameters have symbols but no declaration nodes.
        for (std::size_t j = 0; j < unit.symbols.size(); ++j) {
            const auto span = unit.symbols[j].name_span;
            if (span.length) names.push_back({ span, { i, j }, true });
        }
        for (const auto& [node, target] : unit.bindings) {
            const auto& syntax = unit.syntax.tree.nodes[node];
            if (const auto* call = std::get_if<call_expression>(&syntax.value)) {
                names.push_back({ call->name, target, false });
            } else if (std::holds_alternative<name_expression>(syntax.value)) {
                names.push_back({ syntax.span, target, false });
            }
        }
        std::ranges::sort(names, {}, [](const auto& name) { return name.span.offset; });
    }

    std::size_t analysis::file::utf16_offset(std::size_t byte) const {
        const auto next = std::ranges::lower_bound(extra_bytes, byte);
        return byte - (next - extra_bytes.begin());
    }

    std::size_t analysis::byte_offset(std::size_t index, const json::value& position) const {
        const auto& text = *files[index].text;
        const auto& starts = context.files[index].syntax.lexical.line_starts;
        const auto line = position.at("line").to_number<std::size_t>();
        const auto column = position.at("character").to_number<std::size_t>();
        if (line >= starts.size()) return text.size();
        auto byte = starts[line];
        const auto end = line + 1 < starts.size() ? starts[line + 1] : text.size();
        auto remaining = column;
        while (byte < end && remaining && text[byte] != '\r' && text[byte] != '\n') {
            const auto units = static_cast<unsigned char>(text[byte]) >= 0xf0 ? 2u : 1u;
            if (remaining < units) break;
            remaining -= units;
            do {
                ++byte;
            } while (byte < end && continuation(text[byte]));
        }
        return byte;
    }

    json::object analysis::range(std::size_t index, source_span span) const {
        const auto& source = files[index];
        const auto& starts = context.files[index].syntax.lexical.line_starts;
        auto position = [&](std::size_t byte) {
            const auto row = std::ranges::upper_bound(starts, byte) - starts.begin() - 1;
            return json::object{
                { "line", row }, { "character", source.utf16_offset(byte) - source.utf16_offset(starts[row]) }
            };
        };
        return { { "start", position(span.offset) }, { "end", position(end_of(span)) } };
    }

    json::object analysis::location(std::size_t index, source_span span) const {
        return { { "uri", files[index].uri }, { "range", range(index, span) } };
    }

    json::array analysis::diagnostics(std::size_t index) const {
        json::array result;
        const std::string_view text = *files[index].text;
        for (auto [span, message, severity] : diagnostics_for(context.files[index])) {
            // The compiler reports each invalid byte. Underline each Unicode
            // character just once, including both halves of a surrogate pair.
            if (span.offset < text.size() && continuation(text[span.offset])) continue;
            while (end_of(span) < text.size() && continuation(text[end_of(span)])) {
                ++span.length;
            }
            const int lsp_severity = severity == diagnostic_severity::error ? 1 : 2;
            result.push_back(json::object{
                { "range", range(index, span) }, { "message", message }, { "source", "Jvav" }, { "severity", lsp_severity }
            });
        }
        return result;
    }

    const analysis::occurrence* analysis::file::name_at(std::size_t byte) const {
        const auto next = std::ranges::upper_bound(names, byte, {}, [](const auto& name) { return name.span.offset; });
        if (next == names.begin()) return nullptr;
        const auto& name = *std::prev(next);
        return byte <= end_of(name.span) ? &name : nullptr;
    }

    std::string analysis::signature(symbol_id id) const {
        const auto& item = context[id];
        auto display_type = [&](type_symbol type) { return std::string(context.declarations.spelling(type)); };
        if (const auto* fun = std::get_if<function_symbol>(&item.value)) {
            std::string result;
            const auto& declaration = context.function_syntax(id);
            if (const auto* external = declaration.external()) {
                result = "extern ";
                result += external->abi_name.text(*files[id.file_index].text);
                result += ' ';
            } else if (declaration.declared_pure) {
                result = "pure ";
            }
            if (declaration.inlining == inline_policy::preferred) result += "inline ";
            if (declaration.inlining == inline_policy::required) result += "forceinline ";
            result += "fun " + item.name + "(";
            for (const auto parameter : fun->parameters) {
                if (parameter != fun->parameters.front()) result += ", ";
                result += signature(parameter);
            }
            return result + "): " + display_type(fun->return_type);
        }
        if (const auto* param = std::get_if<parameter_symbol>(&item.value)) {
            return item.name + ": " + display_type(param->type);
        }
        const auto& var = std::get<variable_symbol>(item.value);
        auto result = (var.read_only ? "let " : "var ") + item.name;
        if (var.type) result += ": " + display_type(*var.type);
        return result;
    }

    json::object analysis::semantic_tokens(std::size_t index) const {
        json::array data;
        const auto& source = files[index];
        const auto& starts = context.files[index].syntax.lexical.line_starts;
        std::size_t line = 0;
        std::size_t previous = 0;
        for (const auto& name : source.names) {
            const auto& item = context[name.target];
            const auto* var = std::get_if<variable_symbol>(&item.value);
            const auto modifiers = (name.declaration ? declaration : 0) | (var && var->read_only ? read_only : 0);
            const auto last_line = line;
            while (line + 1 < starts.size() && starts[line + 1] <= name.span.offset) {
                ++line;
                previous = starts[line];
            }
            // Jvav identifiers are ASCII, so the length is already in UTF-16 units.
            data.push_back(line - last_line);
            data.push_back(source.utf16_offset(name.span.offset) - source.utf16_offset(previous));
            data.push_back(name.span.length);
            data.push_back(static_cast<int>(category(item)));
            data.push_back(modifiers);
            previous = name.span.offset;
        }
        return { { "data", std::move(data) } };
    }

    json::array analysis::symbols(std::size_t index) const {
        const auto& unit = context.files[index];
        json::array result;
        for (const auto node : std::get<compilation_unit>(unit.syntax.tree[unit.syntax.tree.root].value).members) {
            if (const auto* decl = std::get_if<enum_declaration>(&unit.syntax.tree[node].value)) {
                result.push_back(json::object{
                    { "name", decl->name.text(*files[index].text) }, { "kind", 10 },
                    { "range", range(index, unit.syntax.tree[node].span) },
                    { "selectionRange", range(index, decl->name) }
                });
                continue;
            }
            const auto id = unit.symbol_for(node);
            if (!id) continue;
            const auto& item = context[*id];
            const auto* var = std::get_if<variable_symbol>(&item.value);
            const int kind = var ? (var->read_only ? 14 : 13) : 12; // Constant, Variable, Function
            result.push_back(json::object{
                { "name", item.name }, { "detail", signature(*id) }, { "kind", kind },
                { "range", range(index, unit.syntax.tree[node].span) },
                { "selectionRange", range(index, item.name_span) }
            });
        }
        return result;
    }

    json::value analysis::completions(std::size_t index, std::size_t byte) const {
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        const std::string_view text = *files[index].text;
        json::array result;

        // Reuse the lexer for the current line so escaped quotes behave the
        // same while typing as they do in a complete source file.
        const auto prefix = text.substr(0, byte);
        const auto start = prefix.find_last_of("\r\n") + 1;
        const auto tokens = lex({ start, prefix.substr(start) });
        if (std::visit([](const auto& columns) {
            return !columns.kinds.empty() && columns.kinds.back() == token_kind::unterminated_string;
        }, tokens)) return result;

        const auto& declarations = context.declarations;
        const auto line = prefix.substr(start);
        const auto word = line.substr(line.find_last_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") + 1);
        if (word.starts_with("__")) return instruction_completions(word);
        const auto first = line.find_first_not_of(" \t");
        if (first != line.npos && line.substr(first).starts_with("import ")) {
            const auto begin = line.find_first_not_of(" \t", first + 6);
            const auto offset = begin == line.npos ? byte : start + begin;
            for (const auto& space : declarations.namespaces) {
                if (space == unit.scope.name || std::ranges::contains(unit.scope.imports, space)) continue;
                json::object edit{ { "range", range(index, { offset, byte - offset }) }, { "newText", space } };
                result.push_back(json::object{ { "label", space }, { "kind", 9 }, { "textEdit", std::move(edit) } });
            }
            return result;
        }

        std::size_t insertion = 0;
        for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
            if (!std::holds_alternative<namespace_directive>(tree[node].value)) break;
            insertion = end_of(tree[node].span);
            if (insertion < text.size() && text[insertion] == ';') ++insertion;
        }
        const auto newline = text.contains("\r\n") ? "\r\n" : "\n";
        auto suggest = [&](const auto& entries, std::string_view path, int kind, std::string_view detail) {
            const auto name = short_name(path);
            bool ambiguous = false;
            const auto found = unit.scope.lookup(entries, name, ambiguous);
            json::object item{ { "label", name }, { "kind", kind }, { "detail", detail } };
            if (ambiguous || (found != entries.end() && found->first != path)) return;
            if (found == entries.end() && !std::ranges::contains(unit.scope.imports, path.substr(0, path.rfind('.')))) {
                if (!path.contains('.')) return;
                const auto space = path.substr(0, path.rfind('.'));
                auto directive = "import " + std::string(space);
                item["labelDetails"] = json::object{ { "description", space } };
                if (insertion == 0) directive += newline;
                else directive.insert(0, newline);
                item["additionalTextEdits"] = json::array{ json::object{
                    { "range", range(index, { insertion, 0 }) }, { "newText", directive }
                } };
            }
            result.push_back(std::move(item));
        };

        for (const auto& type : builtin_types) {
            result.push_back(json::object{ { "label", type.name }, { "kind", 7 } });
        }
        for (const auto& entry : declarations.enums) suggest(declarations.types, entry.name, 13, entry.name);
        for (const auto& syntax : tree.nodes) {
            if (const auto* name = std::get_if<qualified_name_expression>(&syntax.value)) {
                if (byte <= name->dot_offset || byte > end_of(name->member)) continue;
                result.clear();
                const auto qualifier = path_name(name->qualifier.text(text));
                bool ambiguous = false;
                const auto type = declarations.resolve(unit.scope, qualifier, ambiguous);
                if (is_enum_type(type)) {
                    const auto& entry = declarations.definition(type);
                    for (const auto& member : entry.members) {
                        result.push_back(json::object{ { "label", member }, { "kind", 20 }, { "detail", entry.name } });
                    }
                } else if (declarations.namespaces.contains(qualifier)) {
                    auto add = [&](std::string_view path, int kind) {
                        if (path.starts_with(qualifier + ".") && path.size() == qualifier.size() + 1 + short_name(path).size()) {
                            result.push_back(json::object{ { "label", short_name(path) }, { "kind", kind }, { "detail", path } });
                        }
                    };
                    for (const auto& entry : declarations.enums) add(entry.name, 13);
                    for (const auto& [path, id] : context.functions) add(path, 3);
                }
                return result;
            }
            auto in_type = [&](source_span span) { return span.offset <= byte && byte <= end_of(span); };
            if (const auto* fun = std::get_if<function_declaration>(&syntax.value)) {
                if (fun->return_type && in_type(*fun->return_type)) return result;
                for (const auto& param : fun->parameters) {
                    if (in_type(param.type)) return result;
                }
            } else if (const auto* var = std::get_if<variable_declaration>(&syntax.value)) {
                if (var->type && in_type(*var->type)) return result;
            }
        }

        for (const auto keyword : { "namespace", "import", "enum", "fun", "pure", "inline", "forceinline", "extern", "let", "var", "if", "else", "while", "do", "for", "break",
                                    "continue", "return", "true", "false" }) {
            result.push_back(json::object{ { "label", keyword }, { "kind", 14 } });
        }

        // Follow just the scopes enclosing the cursor. A declaration becomes
        // visible after its initializer, and an unbraced body has its own scope.
        std::map<std::string, symbol_id, std::less<>> visible;
        auto add_variable = [&](node_id node) {
            const auto& syntax = tree[node];
            if (!std::holds_alternative<variable_declaration>(syntax.value) || end_of(syntax.span) >= byte) return;
            if (const auto id = unit.symbol_for(node)) {
                visible.insert_or_assign(context[*id].name, *id);
            }
        };
        auto visit = [&](auto&& self, node_id node) -> void {
            const auto& syntax = tree[node];
            if (syntax.span.offset > byte) return;
            const auto end = end_of(syntax.span);
            if (end && byte >= end && text[end - 1] == '}') return;
            if (end < byte) {
                // During typing a missing '}' leaves whitespace beyond the
                // last consumed token outside the parser's recovered span.
                if (!end || prefix.find_first_not_of(" \r\n\t", end) != std::string_view::npos) return;
                if (const auto* loop = std::get_if<for_statement>(&syntax.value)) {
                    if (!std::holds_alternative<block_statement>(tree[loop->body].value)) return;
                }
            }
            const auto& value = syntax.value;
            if (const auto* fun = std::get_if<function_declaration>(&value)) {
                const auto* body = fun->body();
                if (!body || byte < tree[*body].span.offset) return;
                if (const auto id = unit.symbol_for(node)) {
                    for (const auto param : std::get<function_symbol>(context[*id].value).parameters) {
                        if (!context[param].name.empty()) visible.insert_or_assign(context[param].name, param);
                    }
                }
                self(self, *body);
            } else if (const auto* block = std::get_if<block_statement>(&value)) {
                for (const auto child : block->statements) {
                    add_variable(child);
                    self(self, child);
                }
            } else if (const auto* loop = std::get_if<for_statement>(&value)) {
                add_variable(loop->initializer);
                self(self, loop->body);
            } else if (const auto* loop = std::get_if<while_statement>(&value)) {
                self(self, loop->body);
            } else if (const auto* loop = std::get_if<do_while_statement>(&value)) {
                self(self, loop->body);
            } else if (const auto* branch = std::get_if<if_statement>(&value)) {
                self(self, branch->then_branch);
                if (branch->else_branch) self(self, *branch->else_branch);
            }
        };
        for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
            add_variable(node);
            visit(visit, node);
        }

        for (const auto& [path, id] : context.functions) {
            if (!visible.contains(short_name(path))) suggest(context.functions, path, 3, signature(id));
        }
        for (const auto& [name, id] : visible) {
            const auto& item = context[id];
            const auto* var = std::get_if<variable_symbol>(&item.value);
            const int kind = category(item) == function ? 3 : (var && var->read_only ? 21 : 6);
            result.push_back(json::object{ { "label", name }, { "kind", kind }, { "detail", signature(id) } });
        }
        return result;
    }

    json::value analysis::request(std::string_view method, const json::value& params) const {
        const std::string_view uri = params.at("textDocument").at("uri").as_string();
        const auto found = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (found == files.end() || found->uri != uri) return nullptr;
        const std::size_t index = found - files.begin();
        if (method == "textDocument/documentSymbol") return symbols(index);
        if (method == "textDocument/semanticTokens/full") return semantic_tokens(index);

        const auto byte = byte_offset(index, params.at("position"));
        if (method == "textDocument/completion") return completions(index, byte);
        const auto* name = found->name_at(byte);
        if (!name) return nullptr;
        const auto id = name->target;
        if (method == "textDocument/definition") return location(id.file_index, context[id].name_span);
        if (method == "textDocument/hover") {
            return json::object{
                { "contents", json::object{ { "language", "jvav" }, { "value", signature(id) } } },
                { "range", range(index, name->span) }
            };
        }

        const bool declarations = params.at("context").at("includeDeclaration").as_bool();
        json::array result;
        for (std::size_t i = 0; i < files.size(); ++i) {
            for (const auto& hit : files[i].names) {
                if (hit.target == id && (declarations || !hit.declaration)) {
                    result.push_back(location(i, hit.span));
                }
            }
        }
        return result;
    }
} // namespace jvav
