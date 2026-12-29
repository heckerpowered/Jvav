#include <quick_fixes.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    namespace {
        std::string failed_condition(const std::string& condition) {
            if (condition.contains(" || ") || condition.contains(" && ")) return "!(" + condition + ")";
            static constexpr std::pair<std::string_view, std::string_view> comparisons[]{
                {" != ", " == "}, {" == ", " != "}, {" >= ", " < "}, {" <= ", " > "}, {" > ", " <= "}, {" < ", " >= "}
            };
            for (const auto& [test, inverse] : comparisons) {
                const auto position = condition.find(test);
                if (position != condition.npos) return std::string(condition).replace(position, test.size(), inverse);
            }
            return "!(" + condition + ")";
        }

        std::optional<source_span> accepts_all_literal(std::string_view text, source_span header) {
            const auto signature = header.text(text);
            return std::visit([&](const auto& tokens) -> std::optional<source_span> {
                for (auto i = tokens.kinds.size(); i > 1; --i) {
                    if (tokens.kinds[i - 1] == token_kind::true_keyword && tokens.kinds[i - 2] == token_kind::identifier &&
                        signature.substr(tokens.starts[i - 2], tokens.lengths[i - 2]) == "requires")
                        return source_span{header.offset + tokens.starts[i - 1], tokens.lengths[i - 1]};
                }
                return {};
            }, lex({0, signature}));
        }
    }

    void analysis::quick_fixes::integer_literals(const diagnostic_site& site, const binding_diagnostic::integer_operand& choices) {
        if (choices.operand.index >= tree.root.index) return;
        const auto& operand = tree[choices.operand];
        const auto span = operand.span;
        if (span.offset < site.span.offset || end_of(span) > end_of(site.span) || !span.length ||
            operand.unsafe_prefix || operand.move_prefix || operand.ref_prefix || has_comment(span)) return;
        const auto spelling = span.text(text);
        if (spelling.find_first_not_of("0123456789_-") != text.npos) return;
        for (const auto& choice : choices.values) {
            auto number = (choice.negative ? "-" : "") + std::to_string(choice.magnitude);
            if (number == spelling) continue;
            if (choice.negative && span.offset && text[span.offset - 1] == '-') number = "(" + number + ")";
            auto title = (chinese ? "将 " : "Change ") + std::string(spelling) + (chinese ? " 改为 " : " to ") + number;
            if (!choices.parameter.empty() && !choices.parameter.contains('$')) title += " (" + choices.parameter + ")";
            offer(site, {span, number, title}, false);
        }
    }

    void analysis::quick_fixes::contract_fixes(const diagnostic_site& site, const binding_diagnostic::input_requirement& requirement) {
        const auto id = project.caller_at(index, site.span.offset);
        if (!id || requirement.operation.index >= tree.root.index) return;
        const auto& fn = project.context.function_syntax(*id);
        const auto& fn_symbol = std::get<function_symbol>(project.context[*id].value);
        if (!fn.body() || fn.is_lambda || fn.template_origin || fn.is_instruction || !fn.machine_target.empty() ||
            fn.constructor != constructor_kind::none || fn.destructor || fn.resumable() || fn.naked || fn.contracts.constant_time) return;
        const auto body = tree[*fn.body()].span;
        const auto& condition = requirement.condition;
        if (!body.length || body.offset < end_of(fn.name) || end_of(body) > text.size() || site.span.offset < body.offset ||
            end_of(site.span) > end_of(body) || condition.empty() || condition.contains('$')) return;
        const auto& operation = tree[requirement.operation];
        if (requirement.runtime_checkable && !fn.declared_noexcept && !operation.checked_prefix && operation.span.length) {
            offer(site, {{operation.span.offset, 0}, "try ", chinese ? "用 try 在运行时检查条件" : "Check the condition at run time with try"}, false);
        }
        const auto marker = fn.expression_body ? '=' : '{';
        if (text[body.offset] != marker) return;
        // Inherited and synthesized predicates can name values that are not
        // part of this written signature.
        const auto in_scope = std::visit([&](const auto& tokens) {
            for (std::size_t i = 0; i < tokens.kinds.size(); ++i) {
                if (tokens.kinds[i] != token_kind::identifier) continue;
                const auto name = std::string_view(condition).substr(tokens.starts[i], tokens.lengths[i]);
                if (requirement.local && name == project.context[*requirement.local].name) continue;
                if (std::ranges::none_of(fn.parameters, [&](const auto& param) { return param.name.text(text) == name; })) return false;
            }
            return true;
        }, lex({0, condition}));
        if (!in_scope) return;

        if (!requirement.local && fn_symbol.overrides.empty() && !fn.modifiers.dispatch() && !fn.interface_default) {
            const auto clause = "requires " + condition;
            if (fn.contracts.accepts_all) {
                const auto literal = accepts_all_literal(text, {fn.name.offset, body.offset - fn.name.offset});
                if (literal) {
                    const auto title = (chinese ? "将 requires true 收紧为 " : "Narrow requires true to ") + clause;
                    offer(site, {*literal, condition, title}, false);
                }
            } else if (std::ranges::none_of(fn.contracts.conditions, [&](const auto& test) {
                return !test.postcondition && !test.safety && describe_condition(project.context, *id, test) == condition;
            })) {
                const auto title = (chinese ? "添加前置条件 " : "Add precondition ") + clause;
                const auto separator = text.find_last_not_of(" \t", body.offset - 1);
                const bool own_line = separator != text.npos && text[separator] == '\n';
                const auto gap = own_line ? (text.contains("\r\n") ? "\r\n" : "\n") + indent_at(body.offset) : " ";
                const auto space = body.offset && !std::string_view(" \t\r\n").contains(text[body.offset - 1]) ? " " : "";
                offer(site, {{body.offset, 0}, space + clause + gap, title}, false);
            }
        }

        const auto* block = std::get_if<block_statement>(&tree[*fn.body()].value);
        if (!block || block->statements.empty()) return;
        auto before = block->statements.front();
        if (requirement.local) {
            const auto statement = enclosing_statement(requirement.operation);
            if (!statement || fn.expression_body) return;
            before = *statement;
        }
        const auto& statement = tree[before];
        const auto at = statement.span.offset;
        if (at < body.offset || at > site.span.offset || end_of(statement.span) > end_of(body)) return;
        const auto visible = project.bindings_at(index, fn.expression_body ? site.span.offset : at);
        if (requirement.local) {
            const auto it = visible.names.find(project.context[*requirement.local].name);
            if (it == visible.names.end() || it->second != *requirement.local) return;
        }
        if (!fn.expression_body && std::holds_alternative<expression_statement>(statement.value) && end_of(statement.span) >= end_of(site.span) &&
            !has_comment(statement.span) && !statement.span.text(text).contains('\n')) {
            const auto title = (chinese ? "仅在条件成立时执行语句 " : "Run this statement only if ") + condition;
            offer(site, {statement.span, "if (" + condition + ") { " + std::string(statement.span.text(text)) + " }", title}, false);
        }
        if (fn.contracts.noreturn || fn.result_reference != borrow_kind::none || project.context[*id].scalar || !fn.contracts.ownership.empty()) return;
        if (requirement.fallbacks.empty() && (!fn_symbol.overrides.empty() ||
            std::ranges::any_of(fn.contracts.conditions, &comparison_contract::postcondition))) return;
        const auto result_type = fn_symbol.return_type;
        if (result_type == type_symbol::error || (!is_integer(result_type) && !is_floating(result_type) && !is_text(result_type) &&
            result_type != type_symbol::boolean && result_type != type_symbol::void_type && !is_optional(result_type))) return;
        std::vector<std::string> returns;
        if (!requirement.fallbacks.empty()) {
            for (const auto& number : requirement.fallbacks)
                returns.push_back((number.negative ? "-" : "") + std::to_string(number.magnitude));
        } else if (result_type == type_symbol::void_type) returns.emplace_back();
        else returns = values_for(visible, result_type);
        const auto test = failed_condition(condition);
        const std::string newline = text.contains("\r\n") ? "\r\n" : "\n";
        const auto indent = indent_at(at);
        for (const auto& value : returns) {
            const auto fallback = value.empty() ? std::string("return") : "return " + value;
            const auto guard = "if (" + test + ") { " + fallback + " }";
            const auto title = (chinese ? "添加检查 " : "Guard with ") + guard;
            if (fn.expression_body) {
                const auto* jump = std::get_if<return_statement>(&statement.value);
                if (!jump || !jump->expression || has_comment(body) || result_type == type_symbol::void_type) continue;
                const auto input = body.text(text).substr(1);
                const auto start = input.find_first_not_of(" \t");
                if (start == input.npos || input.contains('\n')) continue;
                const auto deeper = indent + (indent.contains('\t') ? "\t" : "    ");
                const auto change = "{" + newline + deeper + guard + newline + deeper + "return " + std::string(input.substr(start)) + newline + indent + "}";
                offer(site, {body, change, title}, false);
            } else {
                const auto previous = text.substr(0, at).find_last_not_of(" \t");
                const auto gap = previous != text.npos && text[previous] == '\n' ? newline + indent : " ";
                offer(site, {{at, 0}, guard + gap, title}, false);
            }
        }
    }
} // namespace jvav
