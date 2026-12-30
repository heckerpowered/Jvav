#include <quick_fixes.h>
#include <messages.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    void analysis::quick_fixes::syntax_names(const diagnostic_site& site, diagnostic_reason reason) {
        const auto span = site.span;
        const auto word = span.text(text);
        if (reason == msg::reserved_identifier) {
            const auto* name = source.name_at(span.offset);
            if (!name || name->span.offset != span.offset || name->span.length != span.length) return;
            if (!project.references_are_local(index, *name)) {
                if (automatic || !diagnostics || !diagnostics->is_array()) return;
                const auto range = project.range(index, span);
                if (std::ranges::none_of(diagnostics->as_array(), [&](const auto& item) {
                    const auto code = item.try_at_pointer("/code");
                    const auto location = item.try_at_pointer("/range");
                    return code && *code == "reserved-identifier" && location && *location == range;
                })) return;
                project.ensure_project_occurrences(name);
            }
            auto start = word.find_first_not_of('_');
            auto base = start == word.npos ? std::string("value") : std::string(word.substr(start));
            if (base.front() >= '0' && base.front() <= '9') base.insert(0, "value");
            for (auto next : {base, "_" + base}) {
                next = fresh_name(next);
                const json::value replacement(next);
                auto changes = project.rename(index, *name, &replacement);
                if (!changes.is_null()) action(site, (chinese ? "重命名为 " : "Rename to ") + next, std::move(changes), false);
            }
            return;
        }
        if (reason == msg::duplicate_template_parameter || reason == msg::binding_duplicate_name || reason == msg::duplicate_declaration) {
            if (word.empty() || word.find_first_not_of(identifier_characters) != word.npos) return;
            for (auto next : {fresh_name(std::string(word)), fresh_name(std::string(word) + "Value")}) {
                const auto title = (chinese ? "将此声明重命名为 " : "Rename this declaration to ") + next;
                offer(site, {span, next, title}, false);
            }
            return;
        }
        auto insert = [&](std::string name) {
            const auto title = (chinese ? "补上 " : "Insert ") + name;
            if (span.offset && identifier_characters.contains(text[span.offset - 1])) name.insert(0, " ");
            if (!word.empty() && identifier_characters.contains(word.front())) name += ' ';
            offer(site, {{span.offset, 0}, std::move(name), title}, false);
        };
        if (reason == msg::expected_member || reason == msg::unknown_member) {
            for (const auto& path : unit.syntax.integer_bound_names) {
                if (path.member.offset != span.offset || !is_integer(lookup_type(path.qualifier.text(text)))) continue;
                const auto where = path.member;
                for (const auto* member : {"min_value", "max_value"})
                    offer(site, {where, member, (chinese ? "使用 " : "Use ") + std::string(member)}, false);
                return;
            }
            if (automatic) return;
            const auto options = project.completions(index, span.offset, ".");
            if (options.is_null()) return;
            const auto& items = options.is_array() ? options.as_array() : options.at("items").as_array();
            std::set<std::string_view> seen;
            for (const auto& entry : items) {
                const auto& item = entry.as_object();
                const auto* kind = item.if_contains("kind");
                if (!kind || (*kind != 5 && *kind != 10 && *kind != 20 && !(*kind == 2 && word == "("))) continue;
                const std::string_view label = item.at("label").as_string();
                if (item.contains("additionalTextEdits") || label.empty() || label.find_first_not_of(identifier_characters) != label.npos) continue;
                if (seen.insert(label).second) insert(std::string(label));
                if (seen.size() == 5) break;
            }
            return;
        }
        if (reason == msg::expected_parameter_type || reason == msg::expected_result_type || reason == msg::expected_variable_type) {
            if (word == "=" && reason != msg::expected_parameter_type) {
                const auto before = tokens_in({0, span.offset});
                if (!before.empty() && before.back().kind == token_kind::colon)
                    offer(site, {before.back().span, {}, chinese ? "省略类型标注，使用类型推导" : "Remove the type annotation and infer the type"}, false);
            }
            const auto after = tokens_in({end_of(span), text.size() - end_of(span)});
            if (word == "=" && !after.empty()) {
                switch (after.front().kind) {
                    case token_kind::string_literal: return insert("string");
                    case token_kind::true_keyword: case token_kind::false_keyword: return insert("bool");
                    case token_kind::floating_number: return insert(after.front().span.text(text).ends_with('f') ? "float" : "double");
                    case token_kind::number: case token_kind::wide_number: insert("int32"); return insert("int64");
                    default: break;
                }
            }
            if (reason == msg::expected_result_type && word == "{") insert("void");
            for (const auto* type : {"int32", "bool", "string"}) insert(type);
            return;
        }
        if (reason == msg::expected_template_parameter) {
            insert(fresh_name("T"));
            insert(fresh_name("U"));
            return;
        }
        if (reason == msg::expected_namespace) return insert("main");
        if (reason == msg::annotation_name) return insert(fresh_name("Annotation"));
        if (reason == msg::expected_function_name) {
            insert(fresh_name("run"));
            insert(fresh_name("compute"));
            return;
        }
        if (reason == msg::expected_enum_name || reason == msg::expected_native_name || reason == msg::expected_enumerator) {
            insert(fresh_name(reason == msg::expected_enumerator ? "Value" : "Data"));
            insert(fresh_name("State"));
            return;
        }
        if (reason == msg::expected_variable_name || reason == msg::expected_parameter_name || reason == msg::binding_name ||
            reason == msg::variant_field_name || reason == msg::binding_pattern) {
            insert(fresh_name("value"));
            insert(fresh_name(reason == msg::expected_parameter_name ? "input" : "item"));
            if (reason == msg::binding_name || reason == msg::binding_pattern) insert("_");
        }
    }

    void analysis::quick_fixes::escape_options(const diagnostic_site& site) {
        const auto word = site.span.text(text);
        const auto quote = word.find('"');
        if (quote == word.npos || !word.ends_with('"') || word.size() <= quote + 1) return;
        auto valid = [](std::string_view literal) {
            const auto single = std::visit([&](const auto& tokens) {
                return tokens.kinds.size() == 1 && (tokens.kinds[0] == token_kind::string_literal || tokens.kinds[0] == token_kind::escaped_string) &&
                    tokens.lengths[0] == literal.size();
            }, lex({0, literal}));
            if (!single) return false;
            token item{token_kind::string_literal, 0, literal.size()};
            item.has_escapes = true;
            std::string scratch;
            const auto value = item.try_string_value(literal, scratch);
            return value && (!literal.starts_with('c') || !value->contains('\0'));
        };
        auto replace = [&](std::string literal, std::string_view title) {
            if (literal != word && valid(literal)) offer(site, {site.span, std::move(literal), title}, false);
        };
        if (word.starts_with('c')) replace(std::string(word.substr(1)), chinese ? "移除 C 字符串前缀，保留内嵌空字符" : "Use a regular string to preserve the embedded null");
        if (!quote) replace("r" + std::string(word), chinese ? "使用原始字符串保留所有反斜杠" : "Keep all backslashes in a raw string");
        std::string escaped, plain;
        for (std::size_t i = 0; i < word.size(); ++i) {
            if (word[i] == '\\' && i + 1 < word.size()) {
                const auto size = word[i + 1] == 'u' ? 6u : word[i + 1] == 'U' ? 10u : word[i + 1] == 'x' ? 4u : 2u;
                const auto part = word.substr(i, size);
                const auto decoded = mamba::detail::decode_character(part);
                if (i + size < word.size() && decoded && (!word.starts_with('c') || *decoded)) {
                    escaped += part;
                    plain += part;
                    i += size - 1;
                    continue;
                }
                escaped += "\\\\";
                continue;
            }
            escaped += word[i];
            plain += word[i];
        }
        replace(std::move(escaped), chinese ? "转义无效转义序列中的反斜杠" : "Escape the backslashes in invalid sequences");
        replace(std::move(plain), chinese ? "移除无效转义序列中的反斜杠" : "Remove the backslashes in invalid sequences");
    }

    void analysis::quick_fixes::syntax_structure(const diagnostic_site& site, diagnostic_reason reason) {
        const auto span = site.span;
        const std::string newline = text.contains("\r\n") ? "\r\n" : "\n";
        if (reason == msg::binding_braces) {
            unsigned depth = 0;
            for (const auto& token : tokens_in({span.offset, text.size() - span.offset})) {
                if (token.kind == token_kind::open_brace) ++depth;
                if (token.kind != token_kind::close_brace || !depth || --depth) continue;
                action(site, chinese ? "将具名解构改用方括号" : "Use square brackets for named bindings",
                       workspace(json::array{edit({span, "[", {}}), edit({token.span, "]", {}})}), false);
                break;
            }
            return;
        }
        if (reason == msg::misplaced_directive) {
            if (tree.nodes.empty()) return;
            const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
            bool has_namespace = false;
            for (const auto id : members) {
                const auto& node = tree[id];
                const auto* directive = std::get_if<namespace_directive>(&node.value);
                if (!directive) continue;
                if (node.span.offset != span.offset) {
                    if (!directive->is_import) has_namespace = true;
                    continue;
                }
                if (!directive->name.length || has_comment(node.span) || directive->primitive) return;
                auto end = end_of(node.span);
                if (end < text.size() && text[end] == ';') ++end;
                const auto tail = std::min(text.size(), text.find_first_not_of(" \t", end));
                if (tail < text.size() && (text.substr(tail).starts_with("//") || text.substr(tail).starts_with("/*"))) return;
                const auto remove = edit({{span.offset, end - span.offset}, {}, {}});
                if (directive->is_import) {
                    const auto path = text.substr(directive->name.offset, end_of(node.span) - directive->name.offset);
                    action(site, chinese ? "将导入移到文件开头的导入区" : "Move import to the import list",
                           workspace(json::array{remove, project.import_point(index).text_edit(path)}), false);
                } else if (!has_namespace && !members.empty()) {
                    const auto at = tree[members.front()].span.offset;
                    if (at >= span.offset) return;
                    action(site, chinese ? "将命名空间声明移到导入之前" : "Move namespace before imports",
                           workspace(json::array{remove, edit({{at, 0}, std::string(node.span.text(text)) + newline, {}})}), false);
                }
                return;
            }
            return;
        }
        for (std::size_t i = 0; i < tree.root.index; ++i) {
            const auto& node = tree[{i}];
            if (node.span.offset > span.offset) continue;
            if (reason == msg::constructor_return) {
                const auto* ret = std::get_if<return_statement>(&node.value);
                if (!ret || !ret->expression) continue;
                const auto value = tree[*ret->expression].span;
                if (!value.length || value.offset != span.offset || has_comment(value)) continue;
                offer(site, {value, "this", chinese ? "返回当前对象 this" : "Return the current object (this)"}, false);
                offer(site, {value, {}, chinese ? "改为空 return" : "Use a bare return"}, false);
                if (std::holds_alternative<call_expression>(tree[*ret->expression].value) && !has_comment(node.span))
                    offer(site, {node.span, "discard " + std::string(value.text(text)) + "; return", chinese ? "保留调用并提前返回" : "Preserve the call and return early"}, false);
                return;
            }
            if (reason == msg::expected_catch) {
                const auto* attempt = std::get_if<try_expression>(&node.value);
                if (!attempt || !attempt->handlers.empty() || (attempt->kind != try_kind::statement && attempt->kind != try_kind::value)) continue;
                const auto end = end_of(node.span);
                if (end > span.offset || !tokens_in({end, span.offset - end}).empty() || !node.span.text(text).starts_with("try")) continue;
                if (attempt->kind == try_kind::statement) {
                    offer(site, {{node.span.offset, 3}, {}, chinese ? "移除 try，允许异常传播" : "Remove try and propagate exceptions"}, false);
                    offer(site, {{end, 0}, " catch {}", chinese ? "添加捕获并忽略所有异常的分支" : "Add a catch block that ignores all exceptions"}, false);
                } else {
                    for (const auto* value : {"0", "false", "\"\""}) {
                        const auto title = (chinese ? "异常时使用 " : "On exception use ") + std::string(value);
                        offer(site, {{end, 0}, " catch { " + std::string(value) + " }", title}, false);
                    }
                }
                return;
            }
            if (end_of(node.span) <= span.offset) continue;
            const bool match = reason == msg::match_else_last;
            source_span body{};
            std::size_t at;
            if (match) {
                const auto* selection = std::get_if<match_statement>(&node.value);
                if (!selection || !selection->fallback || !node.span.text(text).ends_with('}')) continue;
                body = tree[*selection->fallback].span;
                at = end_of(node.span) - 1;
            } else {
                const auto* attempt = std::get_if<try_expression>(&node.value);
                if (!attempt || attempt->handlers.size() < 2) continue;
                const auto first = std::ranges::find_if(attempt->handlers, [](const auto& handler) { return !handler.pattern && !handler.guard; });
                if (first == attempt->handlers.end() || !attempt->handlers.back().pattern) continue;
                body = tree[first->body].span;
                at = end_of(node.span);
            }
            if (!body.length || end_of(body) > span.offset || body.offset <= node.span.offset || end_of(body) >= at || at > text.size()) continue;
            const auto before = tokens_in({node.span.offset, body.offset - node.span.offset});
            const auto start = std::ranges::find_if(before.rbegin(), before.rend(), [&](const auto& token) {
                return token.kind == (match ? token_kind::else_keyword : token_kind::catch_keyword);
            });
            if (start == before.rend()) continue;
            const auto begin = start->span.offset;
            // Each following arm may have its own diagnostic. Move just the
            // fallback, even when the user invokes the fix on the last arm.
            const auto next = text.find_first_not_of(" \t\r\n;", end_of(body));
            if (next > span.offset || next >= at || has_comment({begin, at - begin})) continue;
            const auto last = text.find_last_not_of(" \t\r\n", at - 1);
            if (last == text.npos || last < next) continue;
            const source_span move{begin, next - begin};
            const auto clause = text.substr(begin, end_of(body) - begin);
            if (match && !clause.contains("->")) continue;
            const auto gap = node.span.text(text).contains('\n') ? newline + indent_at(begin) : match && text[last] != ';' ? "; " : " ";
            const auto insertion = gap + std::string(clause);
            const auto title = match ? (chinese ? "将 else 分支移到最后" : "Move else arm to the end") :
                                       (chinese ? "将捕获所有异常的分支移到最后" : "Move catch-all handler to the end");
            action(site, title, workspace(json::array{edit({move, {}, {}}), edit({{last + 1, 0}, insertion, {}})}), false);
            return;
        }
    }

    void analysis::quick_fixes::syntax_options(const syntax_diagnostic& issue) {
        const auto reason = issue.reason;
        const auto span = issue.span;
        const auto word = span.text(text);
        const diagnostic_site site{span, issue.severity == diagnostic_severity::warning ? "reserved-identifier" : "syntax", {}};
        const auto* expected = std::get_if<syntax_diagnostic::expected_token>(&issue.fix);
        if (reason == msg::reserved_identifier) return syntax_names(site, reason);
        if (reason == msg::string_escape || reason == msg::c_string_literal) return escape_options(site);
        if (reason == msg::misplaced_directive || reason == msg::binding_braces || reason == msg::constructor_return ||
            reason == msg::expected_catch || reason == msg::catch_after_all || reason == msg::match_else_last)
            return syntax_structure(site, reason);
        auto use = [&](source_span where, std::string value) {
            if (value == where.text(text) || (where.length && has_comment(where))) return;
            auto title = std::string(where.length ? (chinese ? "改为 " : "Change to ") : (chinese ? "插入 " : "Insert ")) + value;
            if (!where.length && where.offset && identifier_characters.contains(text[where.offset - 1]) && identifier_characters.contains(value.front())) value.insert(0, " ");
            if (!where.length && where.offset < text.size() && identifier_characters.contains(text[where.offset]) && identifier_characters.contains(value.back())) value += " ";
            offer(site, {where, std::move(value), title}, false);
        };
        const source_span here{span.offset, 0};
        if (reason == msg::class_field || reason == msg::mut_field || reason == msg::union_fields) {
            if (reason == msg::union_fields && word != "val" && (word.empty() || !identifier_characters.contains(word.front()) || word == "fun")) return;
            const auto where = word == "val" ? span : here;
            if (reason == msg::class_field) use(where, "val");
            use(where, "var");
            if (reason == msg::mut_field) {
                const auto before = tokens_in({0, span.offset});
                if (!before.empty() && before.back().kind == token_kind::mut_keyword && !has_comment({before.back().span.offset, span.offset - before.back().span.offset})) {
                    const auto at = before.back().span.offset;
                    use({at, (word == "val" ? end_of(span) : span.offset) - at}, word == "val" ? "val" : "val ");
                }
            }
            return;
        }
        if (reason == msg::expected_constructor_target) {
            auto where = here;
            const auto before = tokens_in({0, span.offset});
            if (word == "(" && !before.empty() && before.back().kind == token_kind::identifier) where = before.back().span;
            use(where, "this");
            use(where, "super");
            return;
        }
        if (reason == msg::expected_abi || reason == msg::unsupported_abi) {
            const auto where = word == "fun" || word == "{" || word == "import" ? here : span;
            use(where, "\"C\"");
            use(where, "\"system\"");
            return;
        }
        if (reason == msg::expected_constant_statement) {
            use(here, "val");
            if (word == "var") use(span, "val");
            return;
        }
        if (reason == msg::expected_parameters && (word == "{" || word == "=" || word == ":" || word.empty())) {
            const auto where = expected ? expected->edit : here;
            use(where, "()");
            use(where, "(" + fresh_name("value") + ": int32)");
            return;
        }
        if (reason == msg::expected_block && (word.empty() || word == "}" || word == ";" || word == "else"))
            use(expected ? expected->edit : here, " {}");
        if (reason == msg::expected_target || reason == msg::contract_comparison) {
            if (word == "=" || word == "!" || word == "===") {
                use(span, "==");
                use(span, "!=");
            } else if (reason == msg::contract_comparison && !word.empty() && identifier_characters.contains(word.front())) {
                for (const auto* op : {"== ", "!= ", ">= ", "<= "}) use(here, op);
            } else if (word.size() == 2 && word.ends_with('=')) use(span, std::string(word.substr(0, 1)));
            return;
        }
        if (reason == msg::match_empty && std::holds_alternative<syntax_diagnostic::correction>(issue.fix)) return;
        if (reason == msg::expected_value_else || reason == msg::match_empty || (reason == msg::expected_expression && !expected)) {
            const auto before = tokens_in({0, span.offset});
            const auto previous = before.empty() ? source_span{0, 0} : before.back().span;
            const auto prev = previous.text(text);
            if (reason == msg::expected_expression && (word == ")" || word == "]" || word == "}") && prev == ",")
                offer(site, {previous, {}, chinese ? "移除末尾的逗号" : "Remove trailing comma"}, false);
            const auto where = reason == msg::expected_value_else ? source_span{end_of(previous), 0} : here;
            const std::string prefix = reason == msg::expected_value_else ? " else " : reason == msg::match_empty ? "else -> " : "";
            const auto suffix = reason == msg::match_empty ? " " : "";
            const bool condition = prev == "!" || prev == "||" || prev == "&&" || (prev == "(" && before.size() > 1 &&
                (before[before.size() - 2].kind == token_kind::if_keyword || before[before.size() - 2].kind == token_kind::while_keyword));
            const auto type = prev == "=" && before.size() > 1 ? lookup_type(before[before.size() - 2].span.text(text)) : type_symbol::error;
            if (condition || type == type_symbol::boolean) {
                use(where, prefix + "true" + suffix);
                use(where, prefix + "false" + suffix);
            } else if (is_integer(type) || prev == "/" || prev == "%") {
                if (prev == "=") use(where, "0");
                use(where, "1");
            } else if (type == type_symbol::string || type == type_symbol::string_view) use(where, "\"\"");
            else {
                for (const auto* value : {"0", "false", "\"\""}) use(where, prefix + value + suffix);
            }
            return;
        }
        if (reason == msg::native_alignment || reason == msg::native_packing) {
            if (word != ")") return;
            const auto before = tokens_in({0, span.offset});
            if (before.size() < 2 || before.back().kind != token_kind::number) return;
            auto begin = before.back().span.offset;
            if (before[before.size() - 2].kind == token_kind::minus) begin = before[before.size() - 2].span.offset;
            for (unsigned size = 1; size <= (reason == msg::native_packing ? 8u : 64u); size *= 2)
                use({begin, end_of(before.back().span) - begin}, std::to_string(size));
            return;
        }
        if (reason == msg::machine_width || reason == msg::machine_data_width || reason == msg::machine_integer_width || reason == msg::integer_width) {
            const bool type = reason == msg::machine_width || reason == msg::machine_data_width;
            auto where = span;
            if (word == ">" && type) {
                const auto before = tokens_in({0, span.offset});
                where = !before.empty() && before.back().kind == token_kind::identifier ? before.back().span : here;
            } else if (word == ")" || word == "," || word == "]") where = here;
            for (unsigned width : {8u, 16u, 32u, 64u}) {
                if (width == 64 && reason == msg::machine_width) break;
                use(where, (type ? "uint" : "") + std::to_string(width));
            }
            return;
        }
        if (expected && expected->kind == token_kind::number) {
            if (reason != msg::fixed_length) use(here, "0");
            use(here, "1");
            if (reason == msg::fixed_length) use(here, "4");
            return;
        }
        syntax_names(site, reason);
    }
} // namespace jvav
