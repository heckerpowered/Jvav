#include <quick_fixes.h>
#include <code_analysis/binding/operators.h>
#include <messages.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    std::optional<source_span> analysis::quick_fixes::parameter_list(const function_declaration& fn) const {
        if (!fn.body() || fn.is_lambda || fn.template_origin) return {};
        const auto body = tree[*fn.body()].span;
        if (body.offset <= end_of(fn.name)) return {};
        const auto header = tokens_in({end_of(fn.name), body.offset - end_of(fn.name)});
        if (header.empty() || header.front().kind != token_kind::open_parenthesis) return {};
        const auto start = header.front().span.offset;
        std::size_t depth = 0;
        for (const auto& part : header) {
            if (part.kind == token_kind::open_parenthesis) ++depth;
            else if (part.kind == token_kind::close_parenthesis && --depth == 0)
                return source_span{start, end_of(part.span) - start};
        }
        return {};
    }

    void analysis::quick_fixes::result_annotation(const diagnostic_site& site, symbol_id function) {
        if (automatic || !remaining_previews || function.file_index != index) return;
        const auto& context = project.context;
        const auto& signature = std::get<function_symbol>(context[function].value);
        if (signature.declaration.index >= tree.root.index) return;
        const auto& fn = context.function_syntax(function);
        if (!fn.deduce_result || fn.return_type || !fn.patterns.empty() || fn.result_reference != borrow_kind::none || fn.resumable() || fn.modifiers.dispatch()) return;
        const auto parameters = parameter_list(fn);
        if (!parameters) return;
        std::set<std::string> tried;
        auto suggest = [&](type_symbol type) {
            if (!remaining_previews || type == type_symbol::error || type == type_symbol::void_type || type == type_symbol::null_pointer || is_fixed_array(type)) return;
            const auto spelling = context.declarations.spelling(type);
            if (spelling.empty() || spelling.contains('$') || !tried.insert(spelling).second) return;
            const auto title = (chinese ? "显式指定 " : "Specify the return type of ") + std::string(fn.name.text(text)) +
                               (chinese ? " 的返回类型为 " : " as ") + spelling;
            checked_option(site, {{end_of(*parameters), 0}, ": " + spelling, title});
        };
        for (const auto param : signature.parameters) {
            if (context[param].scalar || context[param].name == "this") continue;
            suggest(std::get<parameter_symbol>(context[param].value).type);
        }
        for (auto type : {type_symbol::integer, type_symbol::boolean, type_symbol::real, type_symbol::string}) suggest(type);
    }

    void analysis::quick_fixes::receiver_options(const diagnostic_site& site, diagnostic_reason reason) {
        if (automatic || !remaining_previews) return;
        const auto span = site.span;
        const auto& context = project.context;
        const auto visible = project.bindings_at(index, span.offset);
        if (reason == msg::instance_required) {
            const auto path = span.text(text);
            const auto method = short_name(path);
            if (method.empty() || method.find_first_not_of(identifier_characters) != text.npos) return;
            bool ambiguous = false;
            const auto owner = path.size() > method.size() ? context.declarations.resolve(unit.scope, path_name(path.substr(0, path.size() - method.size() - 1)), ambiguous) : type_symbol::error;
            for (const auto& [name, id] : visible.names) {
                if (!remaining_previews || name == "_") continue;
                const auto type = project.binding_type(id);
                if ((!is_struct_type(type) && !is_class_type(type)) || (!ambiguous && owner != type_symbol::error && owner != type)) continue;
                if (!context.functions.contains(method_key(context.declarations.native_definition(type).name, method))) continue;
                const auto title = (chinese ? "通过实例调用 " : "Call through instance ") + name;
                checked_option(site, {span, name + "." + std::string(method), title});
            }
            if (path.size() > method.size() && !ambiguous && (is_struct_type(owner) || is_class_type(owner))) {
                const auto before = path.substr(0, path.size() - method.size() - 1);
                checked_option(site, {{span.offset + before.size(), 0}, "()", chinese ? "创建实例后调用该方法" : "Construct an instance before calling the method"});
            }
            return;
        }
        for (std::size_t i = 0; i < tree.root.index; ++i) {
            const auto& node = tree.nodes[i];
            if (const auto* fn = std::get_if<function_declaration>(&node.value)) {
                if (fn->is_lambda || fn->template_origin || !fn->body()) continue;
                if (fn->name.offset == span.offset && fn->receiver_access == borrow_kind::view) {
                    const auto keyword = prefix_before(fn->name, "fun");
                    const auto view = keyword ? prefix_before(*keyword, "view") : std::nullopt;
                    if (!view) return;
                    checked_option(site, {*view, "mut ", chinese ? "将方法接收者改为 mut" : "Change the receiver to mut"});
                    checked_option(site, {*view, {}, chinese ? "移除 view，推断接收者权限" : "Infer receiver access by removing view"});
                    return;
                }
                continue;
            }
            const auto* call = std::get_if<call_expression>(&node.value);
            if (!call || !call->method || call->name.offset != span.offset || call->arguments.empty()) continue;
            const auto receiver = call->arguments.front();
            const auto& object = tree[receiver];
            if (!object.span.length || !std::holds_alternative<name_expression>(object.value) || object.move_prefix || object.ref_prefix) return;
            const auto id = unit.binding_for(receiver);
            if (!id) return;
            if (const auto keyword = local_val(*id))
                checked_option(site, {*keyword, "var", chinese ? "将接收者的声明改为 var" : "Declare the receiver with var"});
            for (const auto& other : values_for(visible, project.binding_type(*id), {}, false)) {
                if (other == object.span.text(text)) continue;
                const auto title = (chinese ? "通过可写的接收者调用 " : "Call through writable receiver ") + other;
                checked_option(site, {object.span, other, title});
            }
            return;
        }
    }

    void analysis::quick_fixes::output_argument(const diagnostic_site& site) {
        if (automatic || !remaining_previews) return;
        for (std::size_t i = 0; i + 1 < tree.root.index; ++i) {
            const auto& node = tree.nodes[i];
            const auto* decl = std::get_if<variable_declaration>(&node.value);
            if (!decl || !decl->argument_storage || decl->name.offset != site.span.offset) continue;
            const auto words = tokens_in(decl->name);
            if (words.size() != 2 || words.back().kind != token_kind::identifier || has_comment(node.span)) return;
            const auto name = std::string(words.back().span.text(text));
            const auto after = end_of(decl->type.value_or(decl->name));
            const source_span written{node.span.offset, after - node.span.offset};
            const node_id argument{i + 1};
            const auto* reference = std::get_if<name_expression>(&tree[argument].value);
            if (!reference || !reference->declared_argument) return;
            const auto visible = project.bindings_at(index, written.offset);
            if (visible.names.contains(name))
                checked_option(site, {written, name, (chinese ? "传入已有变量 " : "Pass the existing variable ") + name});
            auto type = required_type(argument);
            if (decl->type) {
                bool ambiguous = false;
                type = project.context.declarations.resolve(unit.scope, path_name(decl->type->text(text)), ambiguous);
                if (ambiguous) return;
            }
            if (!decl->type) {
                auto annotate = [&](std::string type_name) {
                    const auto title = (chinese ? "指定输出实参类型为 " : "Specify output argument type ") + type_name;
                    checked_option(site, {{after, 0}, ": " + type_name, title});
                };
                if (type == type_symbol::error) {
                    for (const auto* candidate : {"int", "bool", "string", "double"}) annotate(candidate);
                } else annotate(project.context.declarations.spelling(type));
            }
            if (type == type_symbol::error || type == type_symbol::void_type) return;
            auto values = values_for(visible, type, name);
            if (is_struct_type(type) || is_class_type(type)) values.push_back(project.context.declarations.spelling(type) + "()");
            const auto where = enclosing_statement(argument);
            for (const auto& value : values) {
                if (value == name) continue;
                if (visible.names.contains(value))
                    checked_option(site, {written, value, (chinese ? "传入 " : "Pass ") + value});
                if (!where || visible.names.contains(name)) continue;
                const auto start = tree[*where].span.offset;
                if (start >= written.offset || end_of(tree[*where].span) < after) continue;
                const auto declaration = "var " + name + ": " + project.context.declarations.spelling(type) + " = " + value;
                const auto gap = (text.contains("\r\n") ? "\r\n" : "\n") + indent_at(start);
                const auto input = declaration + gap + std::string(text.substr(start, written.offset - start));
                const auto title = (chinese ? "在调用前初始化 " : "Initialize before the call with ") + declaration;
                checked_option(site, {{start, after - start}, input + name, title});
                if (tree[argument].ref_prefix)
                    checked_option(site, {{start, after - start}, input + "ref " + name, title + " (ref)"});
            }
            return;
        }
    }

    void analysis::quick_fixes::argument_labels(const diagnostic_site& site) {
        for (std::size_t i = 0; i < tree.root.index; ++i) {
            const auto& node = tree.nodes[i];
            const auto* call = std::get_if<call_expression>(&node.value);
            if (!call || call->labels.empty() || call->defaults_used || call->trailing_lambda || !call->evaluation_order.empty()) continue;
            const auto it = std::ranges::find_if(call->labels, [&](source_span label) { return label.offset == site.span.offset; });
            if (it == call->labels.end()) continue;
            const auto label = static_cast<std::size_t>(it - call->labels.begin());
            const auto argument = call->positional_count() + label;
            if (argument >= call->arguments.size()) return;
            const auto value = call->arguments[argument];
            const auto input = tree[value].span;
            if (input.offset <= end_of(*it) || end_of(input) >= end_of(node.span)) return;
            if (!label && !has_comment({it->offset, input.offset - it->offset})) {
                const auto colon = text.find_first_not_of(" \t", end_of(*it));
                if (colon < input.offset && text[colon] == ':') {
                    const auto end = std::min(input.offset, text.find_first_not_of(" \t", colon + 1));
                    checked_option(site, {{it->offset, end - it->offset}, {}, chinese ? "仅将这个实参改为位置实参" : "Pass just this argument positionally"});
                }
            }
            if (call->labels.size() > 1) positional_arguments(site, call->labels, end_of(node.span));
            if (!project.effect_free(index, value)) return;
            auto begin = it->offset;
            auto end = end_of(input);
            if (argument > static_cast<std::size_t>(call->method)) {
                const auto prev = end_of(tree[call->arguments[argument - 1]].span);
                if (prev >= begin || text.substr(prev, begin - prev).find(',') == text.npos) return;
                begin = prev;
            } else if (argument + 1 < call->arguments.size()) end = call->labels[label + 1].offset;
            if (begin >= end || has_comment({begin, end - begin})) return;
            const auto title = (chinese ? "移除实参 " : "Remove argument ") + std::string(it->text(text));
            checked_option(site, {{begin, end - begin}, {}, title});
            return;
        }
    }

    void analysis::quick_fixes::overload_options(const diagnostic_site& site, const binding_diagnostic::overload_set& overloads) {
        if (automatic || !remaining_previews) return;
        const auto& context = project.context;
        for (std::size_t i = 0; i < tree.root.index; ++i) {
            const auto& node = tree.nodes[i];
            const auto* call = std::get_if<call_expression>(&node.value);
            if (!call || call->name.offset != site.span.offset || call->name.length != site.span.length || call->invoke_value ||
                call->trailing_lambda || call->defaults_used || call->delegation || !call->protocol_member.empty() ||
                !call->evaluation_order.empty() || !node.span.text(text).ends_with(')') || has_comment(node.span)) continue;
            const auto count = call->arguments.size();
            const auto first = static_cast<std::size_t>(call->method);
            if (first > count || count > 32) return;
            const auto visible = project.bindings_at(index, site.span.offset);
            for (const auto id : overloads.functions) {
                if (!remaining_previews) return;
                const auto* fn = std::get_if<function_symbol>(&context[id].value);
                if (!fn || fn->variadic || fn->c_variadic || fn->parameters.size() < first ||
                    context.files[id.file_index].syntax.tree.nodes.empty()) continue;
                const auto& decl = context.function_syntax(id);
                const auto total = fn->parameters.size();
                if (decl.parameters.size() != total || decl.has_receiver() != call->method || total > 32) continue;
                auto name = [&](std::size_t j) -> const std::string& { return context[fn->parameters[j]].name; };
                auto type = [&](std::size_t j) { return std::get<parameter_symbol>(context[fn->parameters[j]].value).type; };
                std::string signature = std::string(site.span.text(text)) + "(";
                for (auto j = first; j < total; ++j) {
                    if (j != first) signature += ", ";
                    signature += name(j) + ": " + context.declarations.spelling(type(j));
                }
                signature += ")";
                const auto title = (chinese ? "匹配重载 " : "Match overload ") + signature;
                std::vector<bool> used(total);
                std::vector<replacement> changes;
                bool valid = true;
                std::string suffix;
                for (auto j = first; j < count && valid; ++j) {
                    const auto arg = call->arguments[j];
                    const auto& syntax = tree[arg];
                    const auto* value = unit.expression_for(arg);
                    if (!value || value->type == type_symbol::error || value->scalar || syntax.unsafe_prefix || syntax.move_prefix || syntax.ref_prefix ||
                        !syntax.span.length || syntax.span.offset < end_of(call->name) || end_of(syntax.span) >= end_of(node.span)) {
                        valid = false;
                        break;
                    }
                    auto slot = j;
                    if (j >= call->positional_count()) {
                        const auto label = call->labels[j - call->positional_count()];
                        slot = first;
                        while (slot < total && name(slot) != label.text(text)) ++slot;
                        if (slot == total && j < total && !used[j]) {
                            changes.push_back({label, name(j), {}});
                            slot = j;
                        }
                    }
                    if (slot >= total || used[slot]) {
                        if (j != total || !call->labels.empty() || first == total) {
                            valid = false;
                            break;
                        }
                        const auto extras = std::span(call->arguments).subspan(j);
                        valid = std::ranges::all_of(extras, [&](auto extra) { return project.effect_free(index, extra); });
                        const auto start = end_of(tree[call->arguments[j - 1]].span);
                        if (start >= end_of(node.span) - 1) valid = false;
                        else changes.push_back({{start, end_of(node.span) - 1 - start}, {}, {}});
                        break;
                    }
                    used[slot] = true;
                    const auto& param = std::get<parameter_symbol>(context[fn->parameters[slot]].value);
                    if (context[fn->parameters[slot]].scalar || param.requires_constant || param.type == type_symbol::error) {
                        valid = false;
                        break;
                    }
                    const auto input = value->type;
                    const auto expected = param.type;
                    const auto argument = std::string(syntax.span.text(text));
                    auto numeric = [](type_symbol type) { return is_integer(type) || is_floating(type); };
                    if (param.reference && input == expected) changes.push_back({{syntax.span.offset, 0}, "ref ", {}});
                    else if (input != expected && numeric(input) && numeric(expected)) {
                        changes.push_back({syntax.span, "((" + argument + ") as " + context.declarations.spelling(expected) + ")", {}});
                    } else if (is_integer(input) && expected == type_symbol::boolean) {
                        changes.push_back({syntax.span, "((" + argument + ") != 0)", {}});
                    } else if (is_optional(input) && element_type(input) == expected) {
                        const auto values = values_for(visible, expected, name(slot));
                        if (values.empty()) valid = false;
                        else changes.push_back({syntax.span, "((" + argument + ") ?: " + values.front() + ")", {}});
                    } else if (input != expected && !mamba::detail::value_conversion(context.declarations, input, expected)) valid = false;
                }
                if (valid) {
                    for (auto j = first; j < total; ++j) {
                        if (used[j] || decl.parameters[j].default_value || fn->inherited_defaults.contains(j)) continue;
                        const auto& param = std::get<parameter_symbol>(context[fn->parameters[j]].value);
                        const auto options = values_for(visible, type(j), name(j));
                        if (param.reference || param.requires_constant || param.borrow == borrow_kind::mut || context[fn->parameters[j]].scalar ||
                            name(j).empty() || options.empty()) {
                            valid = false;
                            break;
                        }
                        if (!suffix.empty() || count > first) suffix += ", ";
                        suffix += name(j) + ": " + options.front();
                    }
                    if (!suffix.empty()) changes.push_back({{end_of(node.span) - 1, 0}, suffix, {}});
                }
                if (valid && !changes.empty()) {
                    std::string modified(node.span.text(text));
                    std::ranges::sort(changes, std::greater{}, [](const auto& change) { return change.span.offset; });
                    std::size_t limit = end_of(node.span);
                    for (const auto& change : changes) {
                        if (change.span.offset < node.span.offset || end_of(change.span) > limit) {
                            valid = false;
                            break;
                        }
                        modified.replace(change.span.offset - node.span.offset, change.span.length, change.text);
                        limit = change.span.offset;
                    }
                    if (valid) checked_option(site, {node.span, std::move(modified), title});
                }
                // Naming arguments preserves their evaluation order. It can
                // select one overload or correct a permutation of parameter types.
                if (!call->labels.empty() || count != total || count == first) continue;
                std::vector<bool> named(total);
                auto modified = std::string(node.span.text(text));
                bool reordered = false;
                valid = true;
                for (auto j = total; j-- > first;) {
                    const auto id = call->arguments[j];
                    const auto* value = unit.expression_for(id);
                    const auto& arg = tree[id];
                    if (!value || arg.ref_prefix || arg.move_prefix || arg.unsafe_prefix || arg.span.offset < end_of(call->name) ||
                        end_of(arg.span) >= end_of(node.span)) {
                        valid = false;
                        break;
                    }
                    auto slot = j;
                    if (named[slot] || value->type != type(slot)) {
                        slot = first;
                        while (slot < total && (named[slot] || value->type != type(slot))) ++slot;
                    }
                    if (slot == total || name(slot).empty()) {
                        valid = false;
                        break;
                    }
                    reordered |= slot != j;
                    named[slot] = true;
                    modified.insert(arg.span.offset - node.span.offset, name(slot) + ": ");
                }
                if (valid && (reordered || overloads.ambiguous)) {
                    const auto label = (chinese ? "使用具名实参调用 " : "Use named arguments for ") + signature;
                    checked_option(site, {node.span, std::move(modified), label});
                }
            }
            return;
        }
    }

    type_symbol analysis::quick_fixes::required_type(node_id expression) const {
        const auto& context = project.context;
        auto type_of = [&](node_id id) {
            const auto* value = unit.expression_for(id);
            return value && !value->scalar ? value->type : type_symbol::error;
        };
        const auto owner = project.caller_at(index, tree[expression].span.offset);
        auto result = [&] {
            if (!owner || context[*owner].scalar) return type_symbol::error;
            const auto& fn = context.function_syntax(*owner);
            if (fn.resumable() || fn.result_reference != borrow_kind::none) return type_symbol::error;
            return std::get<function_symbol>(context[*owner].value).return_type;
        };
        for (auto i = expression.index + 1; i < tree.root.index; ++i) {
            const auto& node = tree.nodes[i];
            const auto& value = node.value;
            if (const auto* group = std::get_if<parenthesized_expression>(&value); group && group->expression.index == expression.index) {
                expression = {i};
                continue;
            }
            if (const auto* decl = std::get_if<variable_declaration>(&value); decl && decl->initializer.index == expression.index) {
                if (!decl->type || !decl->type->length) return type_symbol::error;
                bool ambiguous = false;
                const auto type = context.declarations.resolve(unit.scope, path_name(decl->type->text(text)), ambiguous);
                return ambiguous ? type_symbol::error : type;
            }
            if (const auto* binary = std::get_if<binary_expression>(&value)) {
                if (binary->left.index == expression.index) return type_of(binary->right);
                if (binary->right.index == expression.index) return type_of(binary->left);
            }
            if (const auto* update = std::get_if<assignment_expression>(&value)) {
                if (update->value.index == expression.index) return type_of(update->target);
                if (update->target.index == expression.index) return type_of(update->value);
            }
            if (const auto* ret = std::get_if<return_statement>(&value); ret && ret->expression && ret->expression->index == expression.index) return result();
            if (const auto* fn = std::get_if<function_declaration>(&value); fn && fn->expression_body && fn->body() && fn->body()->index == expression.index) return result();
            if (const auto* condition = std::get_if<if_statement>(&value); condition && condition->condition.index == expression.index) return type_symbol::boolean;
            if (const auto* condition = std::get_if<while_statement>(&value); condition && condition->condition.index == expression.index) return type_symbol::boolean;
            if (const auto* access = std::get_if<subscript_expression>(&value); access && access->index.index == expression.index) return type_symbol::integer;
            if (const auto* statement = std::get_if<expression_statement>(&value); statement && statement->expression.index == expression.index)
                return statement->discarded ? type_symbol::error : type_symbol::void_type;
            if (const auto* call = std::get_if<call_expression>(&value)) {
                const auto arg = std::ranges::find(call->arguments, expression.index, &node_id::index);
                if (arg == call->arguments.end()) continue;
                const auto id = unit.symbol_for({i});
                const auto* fn = id ? std::get_if<function_symbol>(&context[*id].value) : nullptr;
                const auto slot = static_cast<std::size_t>(arg - call->arguments.begin());
                if (!fn || slot >= fn->parameters.size() || context[fn->parameters[slot]].scalar) return type_symbol::error;
                return std::get<parameter_symbol>(context[fn->parameters[slot]].value).type;
            }
        }
        return type_symbol::error;
    }

    void analysis::quick_fixes::declaration_options(const diagnostic_site& site, binding_diagnostic::unknown_name target) {
        using name_kind = binding_diagnostic::unknown_name;
        const auto name = std::string(site.span.text(text));
        if (name.empty() || name.starts_with("__") || name.find_first_not_of(identifier_characters) != name.npos) return;
        const auto& context = project.context;
        const auto& types = context.declarations;
        const std::string newline = text.contains("\r\n") ? "\r\n" : "\n";
        auto append = [&](std::string code, std::string title) {
            const auto gap = text.ends_with('\n') ? newline : newline + newline;
            offer(site, {{text.size(), 0}, gap + code + newline, title}, false);
        };
        if (target == name_kind::type) {
            const auto before = tokens_in({0, site.span.offset});
            const auto after = tokens_in({end_of(site.span), text.size() - end_of(site.span)});
            if ((!before.empty() && before.back().kind == token_kind::dot) || (!after.empty() && after.front().kind == token_kind::less)) return;
            for (std::size_t i = 0; i < tree.root.index; ++i) {
                const auto* decl = std::get_if<variable_declaration>(&tree.nodes[i].value);
                if (!decl || !decl->type || decl->type->offset != site.span.offset || decl->type->length != name.size()) continue;
                const auto* value = unit.expression_for(decl->initializer);
                if (value && !value->scalar && (is_integer(value->type) || is_floating(value->type) || value->type == type_symbol::boolean || is_text(value->type))) {
                    const auto type = types.spelling(value->type);
                    suggest_name(site, type);
                    declaration_type_fixes(site, decl->initializer, value->type);
                    append("using " + name + " = " + type, (chinese ? "创建类型别名 " : "Create type alias ") + name + " = " + type);
                    return;
                }
            }
            append("struct " + name + " {}", (chinese ? "创建结构体 " : "Create struct ") + name);
            append("class " + name + " {}", (chinese ? "创建类 " : "Create class ") + name);
            return;
        }
        const bool method = target == name_kind::method;
        if ((target == name_kind::member || method) && (automatic || !remaining_previews)) return;
        if (target != name_kind::value && target != name_kind::function && target != name_kind::member && !method) return;
        for (std::size_t i = 0; i < tree.root.index; ++i) {
            const auto& node = tree.nodes[i];
            const auto* call = std::get_if<call_expression>(&node.value);
            auto receiver = type_symbol::error;
            if (target == name_kind::member) {
                if (const auto* path = std::get_if<qualified_name_expression>(&node.value); path && path->member.offset == site.span.offset) {
                    if (const auto value = unit.binding_for({i})) receiver = project.binding_type(*value);
                } else if (const auto* op = std::get_if<unary_expression>(&node.value); op && op->operation == token_kind::dot && op->operator_span.offset == site.span.offset) {
                    if (const auto* value = unit.expression_for(op->operand)) receiver = value->type;
                } else continue;
                if (!node.simple_assignment_target)
                    checked_option(site, {{end_of(site.span), 0}, "()", chinese ? "将该成员作为无参方法调用" : "Call the member as a parameterless method"});
            } else if (target == name_kind::value) {
                if (!std::holds_alternative<name_expression>(node.value) || node.span.offset != site.span.offset ||
                    node.span.length != name.size() || node.simple_assignment_target) continue;
            } else if (!call || call->name.offset != site.span.offset || call->name.length != name.size() || call->method != method || call->invoke_value ||
                       call->global || call->trailing_lambda || call->defaults_used || !call->template_arguments.empty() || !call->protocol_member.empty()) continue;
            if (method) {
                if (call->arguments.empty()) return;
                const auto* object = unit.expression_for(call->arguments.front());
                if (!object || object->scalar) return;
                receiver = object->type;
                const auto end = end_of(site.span);
                if (call->arguments.size() == 1 && end < end_of(node.span) && node.span.text(text).ends_with(')') &&
                    text.find_first_not_of(" \t\r\n()", end) >= end_of(node.span))
                    checked_option(site, {{end, end_of(node.span) - end}, {}, chinese ? "将该成员作为属性读取" : "Read the member as a property"});
            }
            const auto expected = required_type({i});
            const bool known = expected != type_symbol::error && expected != type_symbol::void_type && expected != type_symbol::null_pointer;
            if (target == name_kind::member) {
                if (!known || receiver == type_symbol::error) return;
                for (const auto& value : values_for({}, expected)) {
                    const auto field = name + ": " + types.spelling(expected) + " = " + value;
                    if (!node.simple_assignment_target)
                        add_member(site, receiver, "val " + field, (chinese ? "创建只读字段 " : "Create read-only field ") + field);
                    add_member(site, receiver, "var " + field, (chinese ? "创建可写字段 " : "Create writable field ") + field);
                }
                return;
            }
            if (target == name_kind::value) {
                const auto statement = enclosing_statement({i});
                if (!statement || !known || node.unsafe_prefix || node.ref_prefix || node.move_prefix) return;
                const auto start = tree[*statement].span.offset;
                if (start > site.span.offset || siblings(*statement, false).empty()) return;
                const auto visible = project.bindings_at(index, start);
                const auto gap = newline + indent_at(start);
                for (const auto& candidate : values_for(visible, expected)) {
                    if (name == candidate) continue;
                    if (visible.names.contains(candidate)) suggest_name(site, candidate);
                    const auto decl = "val " + name + ": " + types.spelling(expected) + " = " + candidate;
                    const auto title = (chinese ? "声明 " : "Declare ") + decl;
                    offer(site, {{start, 0}, decl + gap, title}, false);
                }
                return;
            }
            std::string parameters;
            std::set<std::string> names;
            std::vector<std::string> results;
            const auto first = static_cast<std::size_t>(method);
            for (auto j = first; j < call->arguments.size(); ++j) {
                const auto arg = call->arguments[j];
                const auto& operand = tree[arg];
                const auto* value = unit.expression_for(arg);
                if (!value || value->scalar || operand.move_prefix || operand.ref_prefix || operand.unsafe_prefix) return;
                const auto type = value->type;
                if (!is_integer(type) && !is_floating(type) && !is_text(type) && type != type_symbol::boolean &&
                    !is_enum_type(type) && !is_optional(type)) return;
                const bool label = j >= call->positional_count();
                std::string param = label ? std::string(call->labels[j - call->positional_count()].text(text)) :
                    std::holds_alternative<name_expression>(operand.value) ? std::string(operand.span.text(text)) : "arg" + std::to_string(j + 1 - first);
                if (param.empty() || param.starts_with("__") || param == "this" || param.find_first_not_of(identifier_characters) != param.npos) return;
                if (!names.insert(param).second) {
                    if (label) return;
                    param = "arg" + std::to_string(j + 1 - first);
                    if (!names.insert(param).second) return;
                }
                if (!parameters.empty()) parameters += ", ";
                parameters += param + ": " + types.spelling(type);
                if (type == expected || (!known && expected != type_symbol::void_type)) results.push_back(param);
            }
            const auto signature = (method ? "fun " : "private fun ") + name + "(" + parameters + ")";
            auto create = [&](std::string body, std::string suffix) {
                if (method) add_member(site, receiver, signature + body, (chinese ? "创建方法 " : "Create method ") + name + suffix);
                else append(signature + body, (chinese ? "创建私有函数 " : "Create private function ") + name + suffix);
            };
            if (expected == type_symbol::void_type) {
                create(" {}", {});
                return;
            }
            if (known) {
                for (const auto& value : values_for({}, expected)) results.push_back(value);
            } else if (results.empty()) results = {"0", "false"};
            for (const auto& value : results) {
                const auto type = known ? ": " + types.spelling(expected) : "";
                create(type + " = " + value, (chinese ? "，返回 " : " returning ") + value);
            }
            return;
        }
    }

    void analysis::quick_fixes::deprecated_options(const diagnostic_site& site) {
        // Only use an explicit recommendation in the declaration's own docs.
        // Keep arguments, receiver, type arguments and surrounding trivia.
        auto recommendation = site.deprecation;
        if (recommendation.empty()) return;
        bool recognized = false;
        for (std::string_view prefix : {"Use ", "use ", "Replace with ", "Replaced by ", "请改用", "建议改用", "改用", "请使用", "使用", "替换为"}) {
            if (!recommendation.starts_with(prefix)) continue;
            recommendation.remove_prefix(prefix.size());
            recognized = true;
            break;
        }
        if (!recognized) return;
        recommendation.remove_prefix(std::min(recommendation.size(), recommendation.find_first_not_of(" \t")));
        constexpr char quote = '`';
        if (recommendation.starts_with(quote)) recommendation.remove_prefix(1);
        const auto count = recommendation.find_first_not_of(std::string(identifier_characters) + ".");
        auto path = recommendation.substr(0, count);
        if (path.ends_with('.')) path.remove_suffix(1);
        if (path.empty() || path.starts_with('.') || path.contains("..") || path == site.span.text(text)) return;
        auto rest = recommendation.substr(path.size());
        if (rest.starts_with("()")) rest.remove_prefix(2);
        if (!rest.empty() && rest.front() != quote && rest.front() != '.' && rest.front() != ' ' && !rest.starts_with("。")) return;
        const auto* hit = source.name_at(site.span.offset);
        if (!hit || hit->span.offset != site.span.offset || hit->span.length != site.span.length) return;
        const auto& context = project.context;
        auto recommend = [&](std::string_view name) {
            const auto title = (chinese ? "改用文档推荐的 " : "Use the documented replacement ") + std::string(name);
            offer(site, {site.span, std::string(name), title}, false);
        };
        const auto* previous = std::get_if<symbol_id>(&hit->target);
        const auto* old = previous ? std::get_if<function_symbol>(&context[*previous].value) : nullptr;
        const auto before = tokens_in({0, site.span.offset});
        const bool member = !before.empty() && before.back().kind == token_kind::dot;
        if (old && !member) {
            bool ambiguous = false;
            const auto next = context.lookup_call(unit.scope, path, ambiguous);
            if (!ambiguous && next != context.functions.end() && next->second != *previous &&
                !context.files[next->second.file_index].syntax.tree.nodes.empty()) {
                const auto& fn = std::get<function_symbol>(context[next->second].value);
                const auto& decl = context.function_syntax(next->second);
                if ((!decl.contracts.file_private || next->second.file_index == index) && !decl.unsafe_call &&
                    fn.return_type == old->return_type && fn.parameters.size() == old->parameters.size() &&
                    std::ranges::equal(fn.parameters, old->parameters, [&](symbol_id a, symbol_id b) {
                        const auto& x = std::get<parameter_symbol>(context[a].value);
                        const auto& y = std::get<parameter_symbol>(context[b].value);
                        return x.type == y.type && x.borrow == y.borrow && x.reference == y.reference && context[a].scalar == context[b].scalar;
                    })) {
                    recommend(path);
                    if (path.contains('.')) {
                        const auto local = context.lookup_call(unit.scope, short_name(path), ambiguous);
                        if (!ambiguous && local == next) recommend(short_name(path));
                    }
                    return;
                }
            }
        }
        const auto title = (chinese ? "改用文档推荐的 " : "Use the documented replacement ") + std::string(path);
        checked_option(site, {site.span, std::string(path), title});
    }
} // namespace jvav
