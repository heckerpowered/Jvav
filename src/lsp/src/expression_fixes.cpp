#include <quick_fixes.h>
#include <code_analysis/binding/operators.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    void analysis::quick_fixes::operator_options(const diagnostic_site& site, const binding_diagnostic::invalid_operator& problem) {
        const auto token = site.span.text(text);
        const auto left = problem.left;
        if (left == type_symbol::error || left == type_symbol::void_type || has_comment(site.span)) return;
        const auto replace = [&](std::string op) {
            if (token == op) return;
            const auto title = (chinese ? "将运算符 " : "Change operator ") + std::string(token) + (chinese ? " 改为 " : " to ") + op;
            offer(site, {site.span, std::move(op), title}, false);
        };
        if (!problem.right) {
            if (token != "!" && token != "~" && token != "+" && token != "-") return;
            if (mamba::detail::bind_unary(token_kind::bang, left)) replace("!");
            if (mamba::detail::bind_unary(token_kind::tilde, left)) replace("~");
            offer(site, {site.span, {}, chinese ? "移除不适用的一元运算符" : "Remove unsupported unary operator"}, false);
            return;
        }
        const auto right = *problem.right;
        if (right == type_symbol::error || right == type_symbol::void_type || token.empty()) return;
        const auto tokens = tokens_in(site.span);
        if (tokens.size() != 1 || tokens.front().span.length != token.size()) return;
        const auto original = tokens.front().kind;
        const auto compound = mamba::detail::compound_operation(original);
        if (compound != token_kind::bad_token) {
            if (mamba::detail::value_conversion(project.context.declarations, right, left)) replace("=");
            if (is_text(left) && is_text(right) && mamba::detail::bind_binary(token_kind::plus, left, right)) replace("+=");
            return;
        }
        if (token.find_first_not_of("+-*/%&|^=!<>") != token.npos || original == token_kind::equals) return;
        if (is_distinct_type(left) || is_distinct_type(right)) {
            if (left == right) {
                replace("==");
                replace("!=");
            }
            return;
        }
        static constexpr std::pair<token_kind, std::string_view> choices[]{
            {token_kind::double_ampersand, "&&"}, {token_kind::double_pipe, "||"}, {token_kind::plus, "+"},
            {token_kind::double_equals, "=="}, {token_kind::bang_equals, "!="}, {token_kind::minus, "-"},
            {token_kind::star, "*"}, {token_kind::ampersand, "&"}, {token_kind::pipe, "|"}
        };
        for (const auto& [kind, op] : choices) {
            if (kind == token_kind::ampersand && token != "&&") continue;
            if (kind == token_kind::pipe && token != "||") continue;
            if ((kind == token_kind::minus || kind == token_kind::star) && !is_floating(left) && !is_floating(right)) continue;
            if (mamba::detail::bind_binary(kind, left, right)) replace(std::string(op));
        }
        auto numeric = [](type_symbol type) { return is_integer(type) || is_floating(type); };
        if (!numeric(left) || !numeric(right) || left == right) return;
        for (std::size_t i = 0; i < tree.root.index; ++i) {
            const auto* binary = std::get_if<binary_expression>(&tree.nodes[i].value);
            if (!binary || binary->operator_span.offset != site.span.offset || binary->operation != original || binary->match_label) continue;
            const auto convert = [&](node_id id, type_symbol to) {
                const auto& node = tree[id];
                const auto* value = unit.expression_for(id);
                if (!value || value->scalar || node.move_prefix || node.ref_prefix || node.unsafe_prefix || !node.span.length ||
                    has_comment(node.span) || !mamba::detail::bind_binary(original, to, to)) return;
                const auto type = project.context.declarations.spelling(to);
                const auto operand = std::string(node.span.text(text));
                const auto title = (chinese ? "将 " : "Convert ") + operand + (chinese ? " 转换为 " : " to ") + type;
                offer(site, {node.span, "((" + operand + ") as " + type + ")", title}, false);
            };
            convert(binary->left, right);
            convert(binary->right, left);
            return;
        }
    }

    void analysis::quick_fixes::index_options(const diagnostic_site& site, const binding_diagnostic::index_range& problem) {
        if (!problem.length || problem.index.index >= tree.root.index || has_comment(site.span)) return;
        const auto& node = tree[problem.index];
        if (node.span.offset != site.span.offset || node.span.length != site.span.length || node.move_prefix || node.ref_prefix ||
            node.unsafe_prefix || (!std::holds_alternative<literal_expression>(node.value) && !project.effect_free(index, problem.index))) return;
        const auto last_index = std::to_string(problem.length - 1);
        offer(site, {site.span, "0", chinese ? "使用首个下标 0" : "Use the first index (0)"}, false);
        if (problem.length > 1) {
            const auto title = (chinese ? "使用末尾下标 " : "Use the last index ") + last_index;
            offer(site, {site.span, last_index, title}, false);
        }
        if (problem.length > 2 && site.span.text(text) == std::to_string(problem.length)) {
            const auto before = tokens_in({0, site.span.offset});
            if (before.size() < 2 || before.back().kind != token_kind::open_bracket) return;
            const auto& name = before[before.size() - 2];
            if (name.kind != token_kind::identifier) return;
            for (std::size_t i = problem.index.index + 1; i < tree.root.index; ++i) {
                const auto* item = std::get_if<subscript_expression>(&tree.nodes[i].value);
                if (!item || item->index.index != problem.index.index) continue;
                const auto* array = unit.expression_for(item->array);
                if (array && is_array_type(array->type) && std::holds_alternative<name_expression>(tree[item->array].value))
                    offer(site, {site.span, std::string(name.span.text(text)) + ".length - 1", chinese ? "按数组长度计算末尾下标" : "Compute the last index from the array length"}, false);
                return;
            }
        }
    }

    void analysis::quick_fixes::array_options(const diagnostic_site& site, const binding_diagnostic::array_size& problem) {
        if (problem.literal.index >= tree.root.index) return;
        const auto& node = tree[problem.literal];
        const auto* array = std::get_if<array_expression>(&node.value);
        const auto literal = node.span.text(text);
        if (!array || !literal.starts_with('{') || !literal.ends_with('}')) return;
        const auto count = array->elements.size();
        const auto close = end_of(node.span) - 1;
        if (!count) {
            for (const auto* value : {"0", "false", "\"\""}) {
                const auto title = (chinese ? "添加第一个数组元素 " : "Add first array element ") + std::string(value);
                offer(site, {{close, 0}, value, title}, false);
            }
            return;
        }
        if (!is_fixed_array(problem.type)) return;
        const auto length = fixed_length(problem.type);
        if (length > count && length - count <= 32) {
            const auto last = end_of(tree[array->elements.back()].span);
            if (last > close) return;
            const auto tail = tokens_in({last, close - last});
            auto options = values_for(project.bindings_at(index, close), fixed_element(problem.type));
            const auto& previous = tree[array->elements.back()];
            if (std::holds_alternative<literal_expression>(previous.value) && !has_comment(previous.span))
                options.emplace_back(previous.span.text(text));
            for (const auto& value : options) {
                std::string addition;
                for (auto i = count; i < length; ++i) {
                    addition += i == count && !tail.empty() && tail.back().kind == token_kind::comma ? " " : ", ";
                    addition += value;
                }
                const auto title = (chinese ? "用 " : "Fill missing elements with ") + value + (chinese ? " 补齐缺少的元素" : "");
                offer(site, {{close, 0}, std::move(addition), title}, false);
            }
        } else if (length && count > length) {
            const auto begin = end_of(tree[array->elements[length - 1]].span);
            const auto extra = std::span(array->elements).subspan(length);
            if (begin < close && !has_comment({begin, close - begin}) &&
                std::ranges::all_of(extra, [&](auto id) { return project.effect_free(index, id); }))
                offer(site, {{begin, close - begin}, {}, chinese ? "移除多余的数组元素" : "Remove excess array elements"}, false);
        }
        for (auto i = problem.literal.index + 1; i < tree.root.index; ++i) {
            const auto* decl = std::get_if<variable_declaration>(&tree.nodes[i].value);
            if (!decl || decl->initializer.index != problem.literal.index || !decl->type) continue;
            const auto parts = tokens_in(*decl->type);
            if (parts.size() < 4 || parts.back().kind != token_kind::close_bracket ||
                parts[parts.size() - 3].kind != token_kind::open_bracket || parts[parts.size() - 2].kind != token_kind::number) return;
            const auto extent = parts[parts.size() - 2].span;
            const auto title = (chinese ? "将数组长度改为 " : "Change array length to ") + std::to_string(count);
            offer(site, {extent, std::to_string(count), title}, false);
            return;
        }
    }

    void analysis::quick_fixes::control_options(const diagnostic_site& site, const binding_diagnostic::source_problem& problem) {
        using enum binding_diagnostic::source_problem::kind;
        const auto& node = tree[problem.node];
        const auto span = node.span;
        const auto written = span.text(text);
        if (problem.reason == integer_range) {
            offer(site, {span, "uint64.max_value", chinese ? "使用 uint64 的最大值" : "Use the maximum uint64 value"}, false);
            offer(site, {span, "int64.max_value", chinese ? "使用 int64 的最大值" : "Use the maximum int64 value"}, false);
            if (written.size() < 65536 && written.find_first_not_of("0123456789abcdefABCDEFxXoObB_") == text.npos)
                offer(site, {span, "\"" + std::string(written) + "\"", chinese ? "将全部数字保留为文本" : "Keep all digits as text"}, false);
            return;
        }
        if (problem.reason == invalid_optional) {
            if (!written.starts_with("try?")) return;
            offer(site, {{span.offset, 4}, "try ", chinese ? "改为直接传播异常" : "Propagate exceptions from this expression"}, false);
            offer(site, {{span.offset, 4}, "try!", chinese ? "改用 try!，异常时终止" : "Use try! and terminate on exception"}, false);
            return;
        }
        if (problem.reason == non_integer_index) {
            if (has_comment(span) || node.move_prefix || node.ref_prefix || node.unsafe_prefix) return;
            const auto* value = unit.expression_for(problem.node);
            if (value && !value->scalar && (is_floating(value->type) || value->type == type_symbol::boolean)) {
                for (const auto* type : {"int32", "usize"}) {
                    const auto title = (chinese ? "将下标转换为 " : "Cast the index to ") + std::string(type);
                    offer(site, {span, "((" + std::string(written) + ") as " + type + ")", title}, false);
                }
            }
            if (project.effect_free(index, problem.node)) {
                for (const auto& option : values_for(project.bindings_at(index, span.offset), type_symbol::integer))
                    offer(site, {span, option, (chinese ? "使用整数下标 " : "Use integer index ") + option}, false);
            }
            return;
        }
        if (problem.reason == exception_type) {
            if (has_comment(span) || node.ref_prefix || node.move_prefix || node.unsafe_prefix) return;
            const bool binding = std::holds_alternative<caught_value>(node.value);
            if (!binding && !std::holds_alternative<name_expression>(node.value) && !std::holds_alternative<literal_expression>(node.value) &&
                !std::holds_alternative<qualified_name_expression>(node.value)) return;
            const auto& types = project.context.declarations;
            std::size_t offered = 0;
            for (const auto& entry : types.enums) {
                if (entry.members.empty() || project.files[entry.file_index].index_only) continue;
                const auto name = visible_type(entry.name);
                if (entry.file_index != index && name == entry.name && name.contains('.')) continue;
                if (binding) {
                    offer(site, {span, name, (chinese ? "捕获枚举类型 " : "Catch enum type ") + name}, false);
                    if (++offered >= 5) return;
                } else {
                    for (const auto& member : entry.members) {
                        const auto option = name + "." + member;
                        if (written == option) continue;
                        offer(site, {span, option, (chinese ? "使用异常值 " : "Use exception value ") + option}, false);
                        if (++offered >= 5) return;
                    }
                }
            }
            return;
        }
        if (problem.reason == outside_function) {
            const auto* ret = std::get_if<return_statement>(&node.value);
            if (!ret || !written.starts_with("return") || has_comment(span) || siblings(problem.node).empty()) return;
            if (ret->expression) {
                offer(site, {{span.offset, 6}, "discard", chinese ? "求值并显式丢弃结果" : "Evaluate and discard the return value"}, false);
                const auto name = fresh_name("result");
                const auto title = (chinese ? "将结果保存到 " : "Store the result in ") + name;
                offer(site, {{span.offset, 6}, "val " + name + " =", title}, false);
            }
            const auto name = fresh_name("run");
            const auto title = (chinese ? "将 return 放入函数 " : "Move return into function ") + name;
            const auto body = ret->expression ? " = " + std::string(tree[*ret->expression].span.text(text)) : " { return }";
            const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
            if (std::ranges::contains(members, problem.node.index, &node_id::index))
                offer(site, {span, "private fun " + name + "()" + body, title}, false);
            return;
        }
        if (problem.reason != outside_loop || (!written.starts_with("break") && !written.starts_with("continue"))) return;
        const auto* jump = std::get_if<break_statement>(&node.value);
        const auto caller = project.caller_at(index, span.offset);
        if (caller) {
            const auto& fn = project.context.function_syntax(*caller);
            const auto type = std::get<function_symbol>(project.context[*caller].value).return_type;
            if (fn.result_reference == borrow_kind::none && !fn.resumable()) {
                if (jump && jump->expression) {
                    const auto* value = unit.expression_for(*jump->expression);
                    if (value && value->type == type)
                        offer(site, {{span.offset, 5}, "return", chinese ? "从函数返回此值" : "Return this value from the function"}, false);
                } else if (type == type_symbol::void_type) {
                    offer(site, {span, "return", chinese ? "提前从函数返回" : "Return from the function"}, false);
                } else if (!project.context[*caller].scalar) {
                    for (const auto& value : values_for(project.bindings_at(index, span.offset), type))
                        offer(site, {span, "return " + value, (chinese ? "提前返回 " : "Return early with ") + value}, false);
                }
            }
        }
        if ((jump && jump->expression) || has_comment(span)) return;
        if (const auto statement = enclosing_statement(problem.node); statement && statement->index != problem.node.index) {
            const auto& parent = tree[*statement];
            if (std::holds_alternative<if_statement>(parent.value) || std::holds_alternative<match_statement>(parent.value))
                offer(site, {parent.span, "do { " + std::string(parent.span.text(text)) + " } while false",
                      chinese ? "将外层分支放入只执行一次的循环" : "Wrap the enclosing branch in a single-iteration loop"}, false);
        }
    }

    void analysis::quick_fixes::constant_branch(const diagnostic_site& site, const binding_diagnostic::constant_condition& condition) {
        const auto id = condition.expression;
        if (id.index >= tree.root.index || !project.effect_free(index, id) || has_comment(site.span)) return;
        const auto& expression = tree[id];
        if (expression.span.offset != site.span.offset || expression.span.length != site.span.length) return;
        const auto literal = condition.result ? "true" : "false";
        const auto title = (chinese ? "将恒定条件简化为 " : "Simplify the constant condition to ") + std::string(literal);
        offer(site, {site.span, literal, title}, false);
        for (auto i = id.index + 1; i < tree.root.index; ++i) {
            const auto& node = tree.nodes[i];
            const auto* branch = std::get_if<if_statement>(&node.value);
            if (!branch || branch->constant_begin || siblings({i}).empty()) continue;
            auto test = branch->condition;
            while (const auto* group = std::get_if<parenthesized_expression>(&tree[test].value)) test = group->expression;
            if (test.index != id.index || has_comment(node.span)) continue;
            if (!condition.result && !branch->else_branch) {
                offer(site, {node.span, {}, chinese ? "移除不会执行的 if 分支" : "Remove the unreachable if branch"}, false);
                return;
            }
            const auto chosen = condition.result ? branch->then_branch : *branch->else_branch;
            const auto kept = tree[chosen].span;
            if (!kept.length || kept.offset <= node.span.offset || end_of(kept) > end_of(node.span)) return;
            const auto code = std::string(kept.text(text));
            const auto replacement = code.starts_with('{') ? code : "{ " + code + " }";
            offer(site, {node.span, replacement, chinese ? "只保留会执行的分支" : "Keep only the reachable branch"}, false);
            return;
        }
    }
} // namespace jvav
