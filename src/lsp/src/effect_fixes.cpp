#include <quick_fixes.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    void analysis::quick_fixes::effect_options(const diagnostic_site& site, const binding_diagnostic::function_effect& effect) {
        using enum binding_diagnostic::function_effect::kind;
        if (effect.rule == top_level_exceptions) {
            // A file may have several throwing statements. Keep declarations
            // outside the try block so later statements can still use them.
            for (const auto id : std::get<compilation_unit>(tree[tree.root].value).members) {
                if (!remaining_previews || id.index >= tree.root.index) continue;
                const auto& node = tree[id];
                const auto* statement = std::get_if<expression_statement>(&node.value);
                if (!statement && !std::holds_alternative<throw_statement>(node.value)) continue;
                if (!node.span.length || has_comment(node.span)) continue;
                if (statement) {
                    const auto target = unit.symbol_for(statement->expression);
                    const auto* method = target ? std::get_if<function_symbol>(&project.context[*target].value) : nullptr;
                    if (method && method->is_noexcept()) continue;
                }
                const auto input = std::string(node.span.text(text));
                checked_option(site, {node.span, "try { " + input + " } catch {}", chinese ? "捕获并忽略顶层语句的异常" : "Catch and ignore exceptions from this top-level statement"});
                if (statement && !statement->discarded)
                    checked_option(site, {node.span, "discard try? (" + input + ")", chinese ? "用 try? 捕获异常并丢弃结果" : "Use try? and discard the result"});
            }
            return;
        }
        if (effect.declaration.index >= tree.root.index) return;
        const auto& node = tree[effect.declaration];
        const auto* fn = std::get_if<function_declaration>(&node.value);
        if (!fn || !fn->body() || fn->template_origin || fn->is_instruction || !fn->machine_target.empty() || (fn->naked && effect.rule != naked) ||
            fn->constructor != constructor_kind::none || fn->external() || fn->resumable()) return;
        const auto body = tree[*fn->body()].span;
        if (!body.length || end_of(body) > text.size()) return;
        const auto original = body.text(text);
        const auto& context = project.context;
        const auto id = unit.symbol_for(effect.declaration);
        const auto* symbol = id ? std::get_if<function_symbol>(&context[*id].value) : nullptr;
        if (effect.rule == exceptions || effect.rule == lambda_exceptions) {
            if (symbol && !context[*id].scalar && !fn->contracts.noreturn && fn->result_reference == borrow_kind::none) {
                const auto type = symbol->return_type;
                std::vector<std::string> values;
                if (type == type_symbol::void_type) values.emplace_back();
                else {
                    for (const auto param : symbol->parameters) {
                        const auto& input = context[param];
                        const auto& arg = std::get<parameter_symbol>(input.value);
                        if (arg.type == type && !input.scalar && !arg.reference && !input.name.empty() && input.name != "_" &&
                            input.name.find_first_not_of(identifier_characters) == text.npos) values.push_back(input.name);
                    }
                    for (auto& literal : values_for({}, type)) values.push_back(std::move(literal));
                }
                std::vector<std::string> cases;
                const auto possible = symbol->exceptions.upper_bound();
                if (!possible.complement) {
                    for (std::size_t i = 0; i < possible.boundaries.size(); i += 2) {
                        const auto first = possible.boundaries[i];
                        const auto end = possible.boundaries[i + 1].ordinal;
                        if (!is_enum_type(first.type) || first.ordinal < 0 || cases.size() + (end - first.ordinal) > 4) {
                            cases.clear();
                            break;
                        }
                        const auto& entry = context.declarations.definition(first.type);
                        if (static_cast<std::size_t>(end) > entry.members.size()) {
                            cases.clear();
                            break;
                        }
                        for (auto ordinal = first.ordinal; ordinal < end; ++ordinal)
                            cases.push_back(visible_type(entry.name) + "." + entry.members[ordinal]);
                    }
                }
                const auto indent = indent_at(body.offset);
                const std::string newline = text.contains("\r\n") ? "\r\n" : "\n";
                const auto deeper = indent + (indent.contains('\t') ? "\t" : "    ");
                for (const auto& value : values) {
                    const auto returns = value.empty() ? std::string{} : " " + value;
                    const auto fallback = value.empty() ? std::string{} : (fn->expression_body ? " " : " return ") + value + " ";
                    const auto title = value.empty() ? std::string(chinese ? "捕获并忽略异常" : "Catch and ignore exceptions") :
                        (chinese ? "捕获异常并返回 " : "Catch exceptions and return ") + value;
                    auto wrap = [&](std::string handlers, std::string label) {
                        if (fn->expression_body && original.starts_with('=') && !value.empty()) {
                            const auto start = original.find_first_not_of(" \t", 1);
                            if (start == text.npos) return;
                            const auto input = std::string(original.substr(start));
                            checked_option(site, {body, "= try { " + input + " }" + handlers, label});
                        } else if (!fn->is_lambda && original.starts_with('{') && original.ends_with('}')) {
                            const auto wrapped = "{" + newline + deeper + "try " + std::string(original) + handlers + newline + indent + "}";
                            checked_option(site, {body, wrapped, label});
                        }
                    };
                    wrap(" catch {" + fallback + "}", title);
                    if (!cases.empty()) {
                        std::string specific;
                        for (const auto& name : cases) specific += " catch (" + name + ") {" + fallback + "}";
                        const auto label = std::string(chinese ? "仅捕获推断出的异常" : "Catch only the inferred exceptions") +
                            (value.empty() ? "" : (chinese ? " 并返回" : " and return") + returns);
                        wrap(std::move(specific), label);
                    }
                }
            }
            if (effect.rule == lambda_exceptions) {
                const auto* block = std::get_if<block_statement>(&tree[*fn->body()].value);
                if (block && block->statements.size() == 1) {
                    const auto& last = tree[block->statements.front()];
                    const auto* ret = std::get_if<return_statement>(&last.value);
                    const auto* expr = std::get_if<expression_statement>(&last.value);
                    const auto input = ret && ret->expression ? *ret->expression : expr ? expr->expression : node_id{tree.root.index};
                    if (input.index >= tree.root.index) return;
                    const auto span = tree[input].span;
                    if (!span.length || has_comment(span)) return;
                    const auto* value = unit.expression_for(input);
                    if (!value || value->scalar) return;
                    if (value->type == type_symbol::void_type)
                        checked_option(site, {span, "try { " + std::string(span.text(text)) + " } catch {}", chinese ? "在闭包中捕获并忽略异常" : "Catch and ignore exceptions in this lambda"});
                    for (const auto& fallback : values_for({}, value->type)) {
                        const auto label = (chinese ? "闭包出现异常时返回 " : "Return on exception in this lambda ") + fallback;
                        checked_option(site, {span, "try { " + std::string(span.text(text)) + " } catch { " + fallback + " }", label});
                    }
                }
                return;
            }
        }
        if (fn->modifiers.override_ || fn->destructor || fn->is_lambda || fn->name.offset <= node.span.offset) return;
        for (const auto& part : tokens_in({node.span.offset, fn->name.offset - node.span.offset})) {
            const auto token = part.span.text(text);
            if (effect.rule == inlining && token == "forceinline")
                checked_option(site, {part.span, "inline", chinese ? "将强制内联改为建议内联" : "Use an inline hint instead of forced inlining"});
            if ((effect.rule == exceptions && token == "noexcept") || (effect.rule == purity && token == "pure") ||
                (effect.rule == no_return && token == "noreturn") || (effect.rule == naked && token == "naked") ||
                (effect.rule == inlining && token == "forceinline") ||
                (effect.rule == constant && (token == "consteval" || token == "constexpr")) || (effect.rule == allocation && token == "noalloc") ||
                (effect.rule == isolation && token == "isolated")) {
                const auto title = (chinese ? "修改函数契约，移除 " : "Change the function contract by removing ") + std::string(token);
                const auto end = std::min(fn->name.offset, text.find_first_not_of(" \t", end_of(part.span)));
                checked_option(site, {{part.span.offset, end - part.span.offset}, {}, title});
            }
        }
    }
} // namespace jvav
