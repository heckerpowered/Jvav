#include <quick_fixes.h>
#include <messages.h>

#include <algorithm>
#include <exception>

namespace jvav {
    using namespace mamba;

    // Speculative repairs run only for an explicit request. Both the trial
    // compilation and its cache belong to this request, never the live editor.
    bool analysis::quick_fixes::checked_option(const diagnostic_site& site, const replacement& change) {
        const bool syntax = site.code == "syntax";
        if (automatic || source.conditional || source.index_only || (syntax ? !remaining_parses : !remaining_previews) ||
            end_of(change.span) > text.size() || text.size() > 256 * 1024 || change.span.text(text) == change.text ||
            has_comment(change.span)) return false;
        auto next = std::make_shared<std::string>(text);
        next->replace(change.span.offset, change.span.length, change.text);
        // A surviving error must still have the same location in the unedited
        // source. In particular, moving an error down a line is not a repair.
        auto unchanged = [&](source_span span) -> std::optional<source_span> {
            if (span.offset == site.span.offset && span.length == site.span.length) return {};
            if (span.offset >= end_of(change.span)) return source_span{span.offset - change.span.length + change.text.size(), span.length};
            if (end_of(span) <= change.span.offset) return span;
            return {};
        };
        if (syntax) {
            --remaining_parses;
            const std::string_view input = *next;
            std::vector<parse_result> parsed;
            try {
                parsed = parse_sources(std::span(&input, 1), lexer_options{.worker_count = 1}, unit.syntax.language);
            } catch (const std::exception&) {
                remaining_parses = 0;
                return false;
            }
            if (parsed.empty() || !parsed.front().lexical.diagnostics.empty()) return false;
            std::multiset<std::tuple<std::size_t, std::size_t, std::size_t>> allowed;
            for (const auto& old : unit.syntax.syntax_diagnostics) {
                if (old.severity != diagnostic_severity::error) continue;
                if (const auto span = unchanged(old.span)) allowed.emplace(span->offset, span->length, old.reason.offset);
            }
            for (const auto& issue : parsed.front().syntax_diagnostics) {
                if (issue.severity != diagnostic_severity::error) continue;
                const auto found = allowed.find({issue.span.offset, issue.span.length, issue.reason.offset});
                if (found == allowed.end()) return false;
                allowed.erase(found);
            }
        } else {
            if (!preview) {
                std::size_t bytes = 0;
                for (const auto& file : project.files) bytes += file.text->size();
                if (project.files.size() > 512 || bytes > 2 * 1024 * 1024) {
                    remaining_previews = 0;
                    return false;
                }
                preview = std::make_unique<incremental_compilation>(unit.syntax.language, project.context.trace_evaluation, incremental_compilation::purpose::editor);
            }
            --remaining_previews;
            const bool reusable = !preview->result().files.empty();
            std::vector<source_revision> inputs;
            inputs.reserve(project.files.size());
            for (std::size_t i = 0; i < project.files.size(); ++i) {
                const auto& file = project.files[i];
                const source_text input = i == index ? next : file.text;
                const auto previous = i != index && reusable ? std::optional{i} : std::nullopt;
                inputs.push_back({*input, previous, file.dependency, file.module, file.index_only && !file.link_imports, input, file.signatures.static_imports_only, {}, file.signatures.effects});
            }
            try {
                (void)preview->update(inputs, project.context.c_calls);
            } catch (const std::exception&) {
                // An incremental session cannot be reused after a failed update.
                preview.reset();
                remaining_previews = 0;
                return false;
            }
            const auto& trial = preview->result();
            if (preview->checks_pending() || trial.files.size() != project.context.files.size() || trial.files[index].syntax.has_errors()) return false;
            // A warning can survive a valid edit, including at a new offset.
            // Require a net reduction for the compiler warning being repaired.
            const auto target_warning = [&](const binding_diagnostic& issue) {
                return issue.severity == diagnostic_severity::warning && diagnostic_code(issue) == site.code;
            };
            const bool repairing_warning = !site.code.empty() && std::ranges::any_of(unit.binding_diagnostics, [&](const auto& issue) {
                return target_warning(issue) && issue.span.offset == site.span.offset && issue.span.length == site.span.length;
            });
            if (repairing_warning) {
                const auto previous = std::ranges::count_if(unit.binding_diagnostics, target_warning);
                if (std::ranges::count_if(trial.files[index].binding_diagnostics, target_warning) >= previous) return false;
            }
            for (std::size_t i = 0; i < trial.files.size(); ++i) {
                if (trial.files[i].binding_diagnostics.empty()) continue;
                std::multiset<std::tuple<std::size_t, std::size_t, std::string_view>> allowed;
                for (const auto& old : project.context.files[i].binding_diagnostics) {
                    if (old.severity != diagnostic_severity::error) continue;
                    const auto span = i == index ? unchanged(old.span) : std::optional{old.span};
                    if (span) allowed.emplace(span->offset, span->length, old.message);
                }
                for (const auto& issue : trial.files[i].binding_diagnostics) {
                    if (issue.severity != diagnostic_severity::error) continue;
                    const auto found = allowed.find({issue.span.offset, issue.span.length, issue.message});
                    if (found == allowed.end()) return false;
                    allowed.erase(found);
                }
            }
        }
        offer(site, change, false);
        return true;
    }

    void analysis::quick_fixes::syntax_recovery(const syntax_diagnostic& issue) {
        const auto span = issue.span;
        const diagnostic_site site{span, "syntax", {}};
        const auto word = span.text(text);
        const auto before = tokens_in({0, span.offset});
        const auto after = tokens_in({span.offset, text.size() - span.offset});
        auto replace = [&](source_span where, std::string value) {
            const auto original = where.text(text);
            const auto title = value.empty() ? (chinese ? "移除 " : "Remove ") + std::string(original) :
                               original.empty() ? (chinese ? "插入 " : "Insert ") + value :
                               (chinese ? "将 " : "Replace ") + std::string(original) + (chinese ? " 改为 " : " with ") + value;
            return checked_option(site, {where, std::move(value), title});
        };
        const auto reason = issue.reason;
        if (reason == msg::annotation_duplicate || reason == msg::primitive_annotation || reason == msg::annotation_subject) {
            if (!before.empty() && before.back().kind == token_kind::open_bracket && after.size() >= 2 && after[1].kind == token_kind::close_bracket) {
                const auto start = before.back().span.offset;
                replace({start, end_of(after[1].span) - start}, {});
            }
        }
        if (reason == msg::expected_handler && word == ")" && !before.empty() && before.back().kind == token_kind::open_parenthesis)
            checked_option(site, {{before.back().span.offset, end_of(span) - before.back().span.offset}, {}, chinese ? "改用无参数的 catch" : "Use catch without a parameter list"});
        if (reason == msg::invalid_default_parameter && word == "=") {
            for (const auto& node : tree.nodes) {
                const auto* fn = std::get_if<function_declaration>(&node.value);
                if (!fn) continue;
                for (const auto& param : fn->parameters) {
                    if (!param.default_value || end_of(param.type) > span.offset) continue;
                    const auto value = tree[*param.default_value].span;
                    if (value.offset < end_of(span) || !tokens_in({end_of(span), value.offset - end_of(span)}).empty()) continue;
                    checked_option(site, {{span.offset, end_of(value) - span.offset}, {}, chinese ? "移除此参数的默认值" : "Remove this parameter's default value"});
                }
            }
        }
        if (reason == msg::expected_separator || reason == msg::machine_syntax || reason == msg::expected_expression) {
            if (word == "=>" || text.substr(span.offset).starts_with("=>")) replace({span.offset, 2}, "->");
            if (word == "->" || text.substr(span.offset).starts_with("->")) replace({span.offset, 2}, ":");
            for (const auto* keyword : {"fun", "val", "var", "if", "else", "while", "return", "throw", "import", "struct", "class", "enum", "namespace"}) {
                if (word.size() > 2 && word != keyword && one_edit(word, keyword)) replace(span, keyword);
                if (before.empty()) continue;
                const auto prev = before.back().span;
                if (prev.length > 2 && prev.text(text) != keyword && one_edit(prev.text(text), keyword)) replace(prev, keyword);
            }
        }
        const auto modifier = [](std::string_view token) {
            static constexpr std::string_view names[]{
                "static", "abstract", "override", "final", "virtual", "inline", "forceinline", "private", "public", "protected",
                "internal", "mut", "view", "ref", "move", "async", "explicit", "extern", "operator", "constexpr", "consteval", "nodiscard"
            };
            return std::ranges::contains(names, token);
        };
        auto remove = [&](source_span part) {
            const auto end = std::min(text.size(), text.find_first_not_of(" \t", end_of(part)));
            const auto title = (chinese ? "移除修饰符 " : "Remove modifier ") + std::string(part.text(text));
            checked_option(site, {{part.offset, end - part.offset}, {}, title});
        };
        if (modifier(word)) remove(span);
        for (std::size_t i = 0; i < std::min<std::size_t>(before.size(), 10) && remaining_parses; ++i) {
            const auto part = before[before.size() - i - 1].span;
            const auto token = part.text(text);
            if (token == "}" || token == "{" || token == ";") break;
            if (token == "forceinline") replace(part, "inline");
            if (modifier(token)) remove(part);
        }
        auto punctuation = [](std::string_view token) {
            return token.size() == 1 && std::string_view(".,:;)]}").contains(token);
        };
        if (punctuation(word)) replace(span, {});
        if (!before.empty()) {
            const auto part = before.back().span;
            const auto prev = part.text(text);
            if (punctuation(prev) || (prev == word && prev.size() == 1)) replace(part, {});
        }
        if (reason == msg::invalid_range && word == "]") {
            replace({span.offset, 0}, "0");
            replace({span.offset, 0}, "1");
        }
        for (const auto* separator : {", ", ": ", " = ", " -> ", "; ", ")", "]", "}"}) {
            if (!remaining_parses) break;
            replace({span.offset, 0}, separator);
        }
    }

    void analysis::quick_fixes::semantic_recovery(const binding_diagnostic& issue) {
        if (!remaining_previews || issue.severity != diagnostic_severity::error || !issue.span.length || end_of(issue.span) > text.size() ||
            issue.instance || issue.argument || issue.selected || issue.custom_assertion || !issue.requirements.empty()) return;
        const diagnostic_site site{issue.span, diagnostic_code(issue), {}};
        const auto span = issue.span;
        const auto word = span.text(text);
        if (word.empty() || word.size() > 512 || has_comment(span)) return;
        const auto before = tokens_in({0, span.offset});
        const auto after = tokens_in({end_of(span), text.size() - end_of(span)});
        const auto own = tokens_in(span);
        const auto previous = before.empty() ? std::string_view{} : before.back().span.text(text);
        const auto next = after.empty() ? std::string_view{} : after.front().span.text(text);
        const bool identifier = own.size() == 1 && own.front().kind == token_kind::identifier;
        if (identifier && (previous == ":" || previous == "as" || previous == "<" || next == "[")) {
            static constexpr std::pair<std::string_view, std::string_view> aliases[]{
                {"long", "int64"}, {"short", "int16"}, {"boolean", "bool"}, {"String", "string"}, {"int", "int32"},
                {"uint", "uint32"}, {"char", "char8"}, {"float32", "float"}, {"float64", "double"}, {"void", "int32"}
            };
            for (const auto& [old, type] : aliases) {
                if (word != old) continue;
                const auto title = (chinese ? "将类型改为 " : "Change the type to ") + std::string(type);
                checked_option(site, {span, std::string(type), title});
            }
            if (previous == ":" && next == "=") {
                const auto start = before.back().span.offset;
                checked_option(site, {{start, end_of(span) - start}, {}, chinese ? "推断初始化表达式的类型" : "Infer the type from the initializer"});
            }
        }
        if (identifier && (word == "val" || word == "var")) return;
        if (identifier && !word.starts_with("__")) {
            if (previous == "ref" || previous == "move" || previous == "mut" || previous == "view") {
                const auto at = before.back().span.offset;
                const auto title = (chinese ? "移除 " : "Remove ") + std::string(previous);
                checked_option(site, {{at, span.offset - at}, {}, title});
            }
            if (const auto* name = source.name_at(span.offset); name && name->span.offset == span.offset) {
                if (const auto* id = std::get_if<symbol_id>(&name->target); id && id->file_index == index && std::holds_alternative<variable_symbol>(project.context[*id].value)) {
                    if (const auto val = local_val(*id))
                        checked_option(site, {*val, "var", chinese ? "将局部声明改为 var" : "Make the local variable mutable"});
                    if (next == "," || next == ")") {
                        if (previous != "move" && previous != "ref") {
                            checked_option(site, {{span.offset, 0}, "ref ", chinese ? "将此实参按引用传递" : "Pass this argument by reference"});
                            checked_option(site, {{span.offset, 0}, "move ", chinese ? "转移此实参的所有权" : "Move this argument"});
                        }
                    }
                }
            }
        }
        for (std::size_t i = 0; i < tree.root.index && remaining_previews; ++i) {
            const auto& node = tree.nodes[i];
            if (node.span.offset > span.offset || end_of(node.span) < end_of(span)) continue;
            // Even when the originating pass has no specialized repair, a
            // use of a plain value may have a known type at its destination.
            if (node.span.offset == span.offset && node.span.length == span.length && !node.simple_assignment_target &&
                !node.move_prefix && !node.ref_prefix && !node.unsafe_prefix && !word.starts_with("__") &&
                (std::holds_alternative<name_expression>(node.value) || std::holds_alternative<literal_expression>(node.value)) &&
                project.effect_free(index, {i})) {
                const auto type = required_type({i});
                if (type != type_symbol::error && type != type_symbol::void_type && type != type_symbol::null_pointer) {
                    const bool literal = std::holds_alternative<literal_expression>(node.value);
                    const auto choices = values_for(project.bindings_at(index, span.offset), type, {}, literal);
                    for (const auto& choice : choices) {
                        if (!remaining_previews) break;
                        if (choice == word) continue;
                        const auto title = (chinese ? "将 " : "Replace ") + std::string(word) + (chinese ? " 换为 " : " with ") + choice;
                        checked_option(site, {span, choice, title});
                    }
                }
            }
            if (const auto* decl = std::get_if<variable_declaration>(&node.value)) {
                if (decl->requires_constant || decl->argument_storage || decl->iteration_parameter || decl->explicit_alias || decl->match_subject) continue;
                if (decl->type && end_of(*decl->type) < tree[decl->initializer].span.offset) {
                    const auto colon = text.find_first_not_of(" \t", end_of(decl->name));
                    if (colon < decl->type->offset && text[colon] == ':')
                        checked_option(site, {{colon, end_of(*decl->type) - colon}, {}, chinese ? "使用初始化表达式推断声明类型" : "Infer the declaration type from its initializer"});
                }
                if (node.span.text(text).starts_with("var ") && decl->name.offset == span.offset)
                    checked_option(site, {{node.span.offset, 3}, "val", chinese ? "改为只读声明 val" : "Make the declaration read-only with val"});
                continue;
            }
            if (const auto* call = std::get_if<call_expression>(&node.value)) {
                if (call->instruction != instruction_kind::none || call->invoke_value || call->defaults_used || call->trailing_lambda ||
                    call->name.offset != span.offset || !call->protocol_member.empty() || call->contract) continue;
                const auto first = static_cast<std::size_t>(call->method);
                for (auto j = first; j < call->arguments.size() && remaining_previews; ++j) {
                    const auto arg = call->arguments[j];
                    const auto& operand = tree[arg];
                    const auto written = operand.span.text(text);
                    if (!std::holds_alternative<name_expression>(operand.value) || operand.unsafe_prefix || written.empty() || written.starts_with("__")) continue;
                    if (operand.ref_prefix || operand.move_prefix) {
                        const auto prefix = operand.ref_prefix ? "ref" : "move";
                        if (const auto part = prefix_before(operand.span, prefix)) {
                            const auto title = (chinese ? "移除实参修饰符 " : "Remove argument modifier ") + std::string(prefix) + " " + std::string(written);
                            checked_option(site, {*part, {}, title});
                        }
                    } else if (const auto id = unit.binding_for(arg); id && id->file_index == index) {
                        for (const auto* prefix : {"ref ", "move "}) {
                            const auto title = (chinese ? "使用 " : "Use ") + std::string(prefix) + std::string(written);
                            checked_option(site, {{operand.span.offset, 0}, prefix, title});
                        }
                    }
                }
                continue;
            }
            if (const auto* unary = std::get_if<unary_expression>(&node.value)) {
                if (unary->operator_span.offset != span.offset || node.ref_prefix || node.move_prefix || node.unsafe_prefix) continue;
                if (const auto cast = prefix_before(span, "as")) {
                    const auto original = tree[unary->operand].span;
                    if (original.offset == node.span.offset && end_of(original) <= cast->offset && end_of(span) == end_of(node.span))
                        checked_option(site, {{end_of(original), end_of(span) - end_of(original)}, {}, chinese ? "保留原值并移除转换" : "Remove the cast and keep the original value"});
                }
            }
        }
    }
} // namespace jvav
