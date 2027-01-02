#include <quick_fixes.h>
#include <code_analysis/binding/access.h>
#include <messages.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    void analysis::quick_fixes::access_options(const diagnostic_site& site, const binding_diagnostic::restricted_member& member) {
        if (automatic || !remaining_previews || end_of(member.declaration) > text.size()) return;
        const auto before = tokens_in({0, member.declaration.offset});
        const auto current = visibility_spelling(member.visibility);
        const auto name = std::string(member.declaration.text(text));
        for (auto i = before.size(); i > 0 && before.size() - i < 12; --i) {
            const auto part = before[i - 1].span;
            const auto token = part.text(text);
            if (token == "{" || token == "}" || token == ";" || token == "=" || token == "," || token == ")") return;
            if (token != current.substr(0, current.find(' '))) continue;
            auto span = part;
            if (current.contains(' ')) {
                if (i == before.size() || before[i].span.text(text) != current.substr(current.find(' ') + 1)) return;
                span.length = end_of(before[i].span) - span.offset;
            }
            for (const auto* access : {"internal", "protected", "public"}) {
                if (access == current) continue;
                const auto title = (chinese ? "将成员 " : "Change visibility of ") + name + (chinese ? " 的可见性改为 " : " to ") + access;
                checked_option(site, {span, access, title});
            }
            return;
        }
    }

    void analysis::quick_fixes::add_member(const diagnostic_site& site, type_symbol receiver, std::string member, std::string_view title) {
        if (automatic || !remaining_previews) return;
        if (is_struct_pointer(receiver)) receiver = pointee(receiver);
        if (!is_struct_type(receiver) && !is_class_type(receiver)) return;
        const auto& record = project.context.declarations.native_definition(receiver);
        if (record.file_index != index || record.node_index >= tree.root.index || record.cpp_object) return;
        const auto& node = tree.nodes[record.node_index];
        const auto* owner = std::get_if<native_type_declaration>(&node.value);
        if (!owner || !owner->fields || owner->is_interface || owner->is_union || !owner->patterns.empty() || owner->enum_owner.length) return;
        const auto written = node.span.text(text);
        const bool braced = written.ends_with('}');
        if (!braced && (!written.ends_with(')') || written.contains('{'))) return;
        const auto indent = indent_at(node.span.offset);
        const auto deeper = indent + (indent.contains('\t') ? "\t" : "    ");
        const std::string newline = text.contains("\r\n") ? "\r\n" : "\n";
        auto at = end_of(node.span) - braced;
        std::string prefix = braced ? "" : " {";
        if (braced && at && text[at - 1] != '{') {
            const auto start = text.substr(0, at).find_last_of("\r\n") + 1;
            if (text.substr(start, at - start).find_first_not_of(" \t") == text.npos) {
                checked_option(site, {{start, 0}, deeper + member + newline, title});
                return;
            }
        }
        checked_option(site, {{at, 0}, prefix + newline + deeper + member + newline + indent + (braced ? "" : "}"), title});
    }

    void analysis::quick_fixes::annotation_options(const diagnostic_site& site, diagnostic_reason reason) {
        const auto span = site.span;
        const auto& types = project.context.declarations;
        const std::string newline = text.contains("\r\n") ? "\r\n" : "\n";
        for (const auto& use : tree.annotations) {
            if (use.invocation.index >= tree.root.index) continue;
            const auto& node = tree[use.invocation];
            const auto* call = std::get_if<call_expression>(&node.value);
            if (!call || node.span.offset > span.offset || end_of(node.span) < end_of(span) || end_of(node.span) > text.size()) continue;
            const auto name = std::string(call->name.text(text));
            if (reason == msg::annotation_constant) {
                for (const auto arg : call->arguments) {
                    if (tree[arg].span.offset != span.offset || tree[arg].span.length != span.length) continue;
                    const auto* value = unit.expression_for(arg);
                    if (!value || value->scalar) return;
                    for (const auto& constant : values_for({}, value->converted_type())) {
                        const auto title = (chinese ? "使用编译期常量 " : "Use compile-time constant ") + constant;
                        checked_option(site, {span, constant, title});
                    }
                }
                return;
            }
            if (reason == msg::native_attr_argument || reason == msg::native_attr_conflict) {
                if (name == "keep" || name == "export")
                    checked_option(site, {node.span, name, (chinese ? "使用无参属性 " : "Use the attribute without arguments ") + name});
                if (name == "export" && use.subject.length) {
                    const auto symbol = std::string(use.subject.text(text));
                    for (const auto& export_name : {symbol, symbol + "_export"}) {
                        const auto title = (chinese ? "导出为 " : "Export as ") + export_name;
                        checked_option(site, {node.span, "export(\"" + export_name + "\")", title});
                    }
                }
            }
            if (reason == msg::annotation_duplicate || reason == msg::annotation_type) {
                bool ambiguous = false;
                const auto type = types.resolve(unit.scope, path_name(name), ambiguous);
                if (!ambiguous && is_struct_type(type)) {
                    const auto& record = types.native_definition(type);
                    if (record.file_index == index && record.node_index < tree.root.index) {
                        const auto* decl = std::get_if<native_type_declaration>(&tree.nodes[record.node_index].value);
                        if (!decl) return;
                        const auto parts = tokens_in({0, decl->name.offset});
                        if (parts.size() >= 2 && decl->is_annotation && !decl->repeatable && parts[parts.size() - 2].span.text(text) == "annotation") {
                            const auto start = parts[parts.size() - 2].span.offset;
                            const auto title = (chinese ? "允许重复使用注解 " : "Allow repeated uses of annotation ") + name;
                            checked_option(site, {{start, 0}, "[repeatable]" + newline + indent_at(start), title});
                        } else if (!decl->is_annotation && !parts.empty() && parts.back().span.text(text) == "struct") {
                            const auto title = (chinese ? "将结构体声明为注解 " : "Declare struct as an annotation ") + name;
                            checked_option(site, {{parts.back().span.offset, 0}, "annotation ", title});
                        }
                    }
                } else if (!ambiguous && type == type_symbol::error && name.find_first_not_of(identifier_characters) == name.npos) {
                    std::string fields;
                    bool known = true;
                    for (std::size_t i = 0; i < call->arguments.size(); ++i) {
                        const auto* literal = std::get_if<literal_expression>(&tree[call->arguments[i]].value);
                        if (!literal) { known = false; break; }
                        std::string_view field_type;
                        if (std::holds_alternative<bool>(literal->value)) field_type = "bool";
                        else if (std::holds_alternative<std::uint64_t>(literal->value)) field_type = "int";
                        else if (std::holds_alternative<double>(literal->value)) field_type = "double";
                        else if (std::holds_alternative<float>(literal->value)) field_type = "float";
                        else if (std::holds_alternative<source_span>(literal->value) || std::holds_alternative<std::string>(literal->value)) field_type = "string";
                        else { known = false; break; }
                        if (i) fields += ", ";
                        auto field = call->arguments.size() == 1 ? std::string("value") : "value" + std::to_string(i + 1);
                        if (i >= call->positional_count()) field = call->labels[i - call->positional_count()].text(text);
                        fields += "val " + field + ": ";
                        fields += field_type;
                    }
                    if (known) {
                        const auto declaration = "annotation struct " + name + "(" + fields + ")";
                        checked_option(site, {{text.size(), 0}, newline + newline + declaration + newline, (chinese ? "创建 " : "Create ") + declaration});
                    }
                }
            }
            // Only consume a bracket pair when this is its sole annotation.
            const auto before = tokens_in({0, node.span.offset});
            const auto after = tokens_in({end_of(node.span), text.size() - end_of(node.span)});
            if (before.empty() || after.empty()) return;
            const auto left = before.back();
            const auto right = after.front();
            auto start = node.span.offset;
            auto end = end_of(node.span);
            if (left.kind == token_kind::open_bracket && right.kind == token_kind::close_bracket) {
                start = left.span.offset;
                end = end_of(right.span);
            } else if (left.kind == token_kind::comma) start = left.span.offset;
            else if (right.kind == token_kind::comma) end = end_of(right.span);
            else return;
            const source_span removal{start, end - start};
            if (has_comment(removal)) return;
            if (site.code == "duplicate-annotation") offer(site, {removal, {}, chinese ? "移除重复的注解" : "Remove duplicate annotation"}, false);
            else checked_option(site, {removal, {}, (chinese ? "移除无效的注解 " : "Remove invalid annotation ") + name});
            return;
        }
    }

    void analysis::quick_fixes::base_options(const diagnostic_site& site, diagnostic_reason reason) {
        const auto span = site.span;
        const auto word = span.text(text);
        const auto before = tokens_in({0, span.offset});
        const auto after = tokens_in({end_of(span), text.size() - end_of(span)});
        if (reason == msg::integer_width_limit) {
            const auto parts = tokens_in(span);
            for (std::size_t i = 0; i + 3 < parts.size(); ++i) {
                const auto name = parts[i].span.text(text);
                if ((name != "bitint" && name != "ubitint") || parts[i + 1].kind != token_kind::open_parenthesis ||
                    parts[i + 2].kind != token_kind::number || parts[i + 3].kind != token_kind::close_parenthesis) continue;
                for (const auto* width : {"8", "16", "32", "64", "128"}) {
                    const auto title = (chinese ? "使用整数位宽 " : "Use integer width ") + std::string(width);
                    offer(site, {parts[i + 2].span, width, title}, false);
                }
                return;
            }
            return;
        }
        if (reason == msg::void_parameter) {
            if (word != "void") return;
            for (const auto* type : {"int32", "bool", "string"}) suggest_name(site, type);
            return;
        }
        const auto& context = project.context;
        for (std::size_t i = 0; i < tree.root.index; ++i) {
            const auto& node = tree.nodes[i];
            const auto* record = std::get_if<native_type_declaration>(&node.value);
            if (!record || !record->patterns.empty()) continue;
            const auto& bases = record->interfaces;
            if (reason == msg::missing_base_constructor && record->name.offset == span.offset) {
                for (const auto base : bases) {
                    bool ambiguous = false;
                    const auto type = context.declarations.resolve(unit.scope, path_name(base.text(text)), ambiguous);
                    if (!is_native_type(type) || ambiguous || context.declarations.native_definition(type).is_interface) continue;
                    const auto& parent = context.declarations.native_definition(type);
                    const auto at = end_of(base);
                    checked_option(site, {{at, 0}, "()", chinese ? "调用无参基类构造器" : "Invoke the parameterless base constructor"});
                    if (parent.fields.empty()) return;
                    std::string args;
                    for (const auto& [name, field] : parent.fields) {
                        const auto values = values_for({}, field);
                        if (values.empty()) return;
                        if (!args.empty()) args += ", ";
                        args += name + ": " + values.front();
                    }
                    const auto title = (chinese ? "使用具名实参初始化基类 " : "Initialize base with named arguments ") + args;
                    checked_option(site, {{at, 0}, "(" + args + ")", title});
                    return;
                }
            }
            auto base = std::ranges::find(bases, span.offset, &source_span::offset);
            if (base == bases.end() || base->length != span.length || before.empty()) continue;
            if (!after.empty() && after.front().kind == token_kind::open_parenthesis) return;
            auto start = before.back().span.offset;
            auto end = end_of(span);
            if (base == bases.begin() && bases.size() > 1) {
                start = span.offset;
                end = bases[1].offset;
            } else if (before.back().kind != token_kind::comma && before.back().kind != token_kind::colon) return;
            if (end < start || has_comment({start, end - start})) return;
            const auto title = (chinese ? "从继承列表中移除 " : "Remove from base list ") + std::string(word);
            offer(site, {{start, end - start}, {}, title}, false);
            if (reason == msg::final_base || reason == msg::mixed_inheritance) {
                bool ambiguous = false;
                const auto type = context.declarations.resolve(unit.scope, path_name(word), ambiguous);
                if (ambiguous || !is_native_type(type)) return;
                const auto& parent = context.declarations.native_definition(type);
                if (reason == msg::final_base && parent.file_index == index && parent.node_index < tree.root.index) {
                    const auto& base_node = tree.nodes[parent.node_index];
                    for (const auto& part : tokens_in(base_node.span)) {
                        if (part.span.text(text) == "final") {
                            const auto end = std::min(text.size(), text.find_first_not_of(" \t", end_of(part.span)));
                            offer(site, {{part.span.offset, end - part.span.offset}, {}, chinese ? "移除基类的 final，允许继承" : "Remove final from the base to allow inheritance"}, false);
                            break;
                        }
                        if (part.span.text(text) == "class" || part.span.text(text) == "struct") break;
                    }
                } else if (reason == msg::mixed_inheritance && record->name.offset > node.span.offset) {
                    for (const auto& part : tokens_in({node.span.offset, record->name.offset - node.span.offset})) {
                        if (part.span.text(text) == "class" || part.span.text(text) == "struct") {
                            const auto kind = is_class_type(type) ? "class" : "struct";
                            const auto label = (chinese ? "将派生类型改为 " : "Change the derived type to ") + std::string(kind);
                            checked_option(site, {part.span, kind, label});
                            break;
                        }
                    }
                }
            }
            return;
        }
        if (reason == msg::duplicate_declaration || reason == msg::hidden_field || reason == msg::hidden_method)
            return syntax_names(site, {msg::duplicate_declaration.first});
        if (reason == msg::missing_base_constructor && !after.empty() && after.front().kind == token_kind::open_parenthesis) {
            std::size_t depth = 0;
            for (const auto& part : after) {
                if (part.kind == token_kind::open_parenthesis) ++depth;
                if (part.kind != token_kind::close_parenthesis || !depth || --depth) continue;
                checked_option(site, {{end_of(part.span), 0}, " : super()", chinese ? "在构造器中调用 super()" : "Delegate to super() in this constructor"});
                break;
            }
            return;
        }
        if (reason == msg::incompatible_override || reason == msg::final_override) {
            for (const auto& node : tree.nodes) {
                const auto* fn = std::get_if<function_declaration>(&node.value);
                if (!fn || fn->name.offset != span.offset) continue;
                for (const auto& param : fn->parameters) {
                    if (!param.default_value) continue;
                    const auto value = tree[*param.default_value].span;
                    const auto start = end_of(param.type);
                    if (start >= value.offset || has_comment({start, end_of(value) - start}) || !text.substr(start, value.offset - start).contains('=')) continue;
                    offer(site, {{start, end_of(value) - start}, {}, chinese ? "移除重写方法的默认值，继承基类默认值" : "Inherit the default argument from the base method"}, false);
                }
                break;
            }
            for (std::size_t i = before.size(); i > 0; --i) {
                const auto part = before[i - 1].span;
                const auto modifier = part.text(text);
                if (modifier == "{" || modifier == "}" || modifier == ";") break;
                if (modifier == "private" || modifier == "protected" || modifier == "internal")
                    checked_option(site, {part, "public", chinese ? "将重写方法的可见性改为 public" : "Make this override public"});
                if (modifier == "mut") checked_option(site, {part, "view", chinese ? "改用只读接收者 view" : "Use a view receiver"});
                if (modifier == "override") {
                    const auto name = fresh_name(std::string(word));
                    const auto start = text.find_first_not_of(" \t", end_of(part));
                    if (start >= span.offset) break;
                    const auto title = (chinese ? "移除 override 并重命名为 " : "Remove override and rename this method to ") + name;
                    action(site, title, workspace({edit({{part.offset, start - part.offset}, {}, {}}), edit({span, name, {}})}), false);
                    break;
                }
            }
        }
    }

    void analysis::quick_fixes::implement_requirement(const diagnostic_site& site, const std::string& header) {
        if (automatic || header.empty()) return;
        const std::string newline = text.contains("\r\n") ? "\r\n" : "\n";
        auto insert = [&](std::size_t end, bool braced, bool extension) {
            const auto indent = indent_at(site.span.offset);
            const auto deeper = indent + (indent.contains('\t') ? "\t" : "    ");
            const auto body = newline + deeper + (extension ? "override " : "") + header + " {" + newline + deeper + "}" + newline + indent;
            const auto title = (chinese ? "实现 " : "Implement ") + header;
            offer(site, {{end, 0}, braced ? body : " {" + body + "}", title}, false);
        };
        for (const auto& block : tree.extensions) {
            if (std::ranges::contains(block.interfaces, site.span.offset, &source_span::offset))
                return insert(block.closing_brace.offset, true, true);
        }
        for (const auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
            const auto& node = tree[member];
            const auto* type = std::get_if<native_type_declaration>(&node.value);
            if (!type || type->is_interface || type->is_union || end_of(node.span) > text.size()) continue;
            if (!std::ranges::contains(type->interfaces, site.span.offset, &source_span::offset)) continue;
            const bool braced = node.span.text(text).ends_with('}');
            return insert(end_of(node.span) - braced, braced, false);
        }
    }

    void analysis::quick_fixes::implement_method(const diagnostic_site& site, symbol_id method) {
        const auto& context = project.context;
        const auto& types = context.declarations;
        const auto& signature = std::get<function_symbol>(context[method].value);
        const auto& decl = context.function_syntax(method);
        const auto name = std::string(decl.name.text(*project.files[method.file_index].text));
        if (name.empty() || name.find_first_not_of(identifier_characters) != name.npos || !decl.has_receiver() || decl.method_template() ||
            decl.result_reference != borrow_kind::none || decl.resumable() || decl.unsafe_call || context[method].scalar ||
            signature.return_type == type_symbol::error || decl.parameters.size() != signature.parameters.size()) return;
        for (std::size_t i = 0; i < tree.root.index; ++i) {
            const auto& node = tree.nodes[i];
            const auto* owner = std::get_if<native_type_declaration>(&node.value);
            if (!owner || owner->name.offset != site.span.offset || owner->is_interface || owner->is_union || !owner->patterns.empty()) continue;
            const auto written = node.span.text(text);
            if (!owner->final_ && !owner->abstract && (written.starts_with("class ") || written.starts_with("struct ")))
                offer(site, {{node.span.offset, 0}, "abstract ", chinese ? "将此类型声明为抽象类型" : "Declare the type abstract"}, false);
            std::string header = "override ";
            if (decl.declared_pure) header += "pure ";
            if (decl.declared_noexcept) header += "noexcept ";
            if (decl.contracts.noalloc) header += "noalloc ";
            if (decl.contracts.isolated) header += "isolated ";
            if (decl.receiver_access == borrow_kind::mut) header += "mut ";
            if (decl.receiver_access == borrow_kind::view) header += "view ";
            header += "fun " + name + "(";
            std::vector<std::string> bodies;
            for (std::size_t j = 1; j < signature.parameters.size(); ++j) {
                const auto& arg = context[signature.parameters[j]];
                const auto& param = std::get<parameter_symbol>(arg.value);
                if (arg.scalar || param.requires_constant || param.inline_block || param.type == type_symbol::error || param.view_type ||
                    param.reference || param.borrow != borrow_kind::none || decl.parameters[j].pack || decl.parameters[j].move_parameter) return;
                if (j > 1) header += ", ";
                if (arg.name.empty() || arg.name.find_first_not_of(identifier_characters) != arg.name.npos) return;
                header += arg.name + ": " + types.spelling(param.type);
                if (param.type == signature.return_type) bodies.push_back(arg.name);
            }
            header += ")";
            if (signature.return_type == type_symbol::void_type) bodies.emplace_back();
            else {
                header += ": " + types.spelling(signature.return_type);
                if (owner->fields) {
                    for (const auto& field : *owner->fields) {
                        bool ambiguous = false;
                        if (!field.type.length || !field.name.length) continue;
                        const auto type = types.resolve(unit.scope, path_name(field.type.text(text)), ambiguous);
                        if (!ambiguous && type == signature.return_type) bodies.push_back("this." + std::string(field.name.text(text)));
                    }
                }
                for (auto& value : values_for({}, signature.return_type)) bodies.push_back(std::move(value));
            }
            const std::string newline = text.contains("\r\n") ? "\r\n" : "\n";
            const auto indent = indent_at(node.span.offset);
            const auto deeper = indent + (indent.contains('\t') ? "\t" : "    ");
            const bool braced = written.ends_with('}');
            auto end = end_of(node.span) - braced;
            if (!braced && (!owner->is_class || written.contains('{'))) return;
            for (const auto& body : bodies) {
                const auto method = header + (body.empty() ? " {}" : " = " + body);
                const auto insertion = braced ? newline + deeper + method + newline + indent : " {" + newline + deeper + method + newline + indent + "}";
                const auto title = (chinese ? "实现 " : "Implement ") + method;
                offer(site, {{end, 0}, insertion, title}, false);
            }
            return;
        }
    }

    void analysis::quick_fixes::field_options(const diagnostic_site& site, const binding_diagnostic::field_initialization& problem, diagnostic_reason reason) {
        const auto& context = project.context;
        const auto& record = context.declarations.native_definition(problem.owner);
        if (record.file_index != index || record.node_index >= tree.root.index || problem.field >= record.fields.size()) return;
        const auto& node = tree.nodes[record.node_index];
        const auto* owner = std::get_if<native_type_declaration>(&node.value);
        if (!owner || !owner->fields || problem.field >= owner->fields->size() || !owner->patterns.empty()) return;
        const auto& field = owner->fields->at(problem.field);
        const auto& [name, type] = record.fields[problem.field];
        if (name.empty() || field.name.text(text) != name || reference_field(field.access) || is_fixed_array(type)) return;
        if (reason == msg::field_reinitialized) {
            if (field.access != field_access::val) return;
            if (const auto val = prefix_before(field.name, "val")) {
                const auto title = (chinese ? "允许重新赋值，将字段改为 var " : "Allow reassignment by changing the field to var ") + name;
                offer(site, {{val->offset, 3}, "var", title}, false);
            }
            if (field.initializer && field.type.length && project.effect_free(index, *field.initializer)) {
                const auto value = tree[*field.initializer].span;
                const auto start = end_of(field.type);
                if (start < value.offset && text.substr(start, value.offset - start).contains('='))
                    checked_option(site, {{start, end_of(value) - start}, {}, chinese ? "移除字段默认值，改由构造器初始化" : "Remove the field default and initialize it in the constructor"});
            }
            return;
        }
        if (field.initializer || !field.type.length) return;
        const auto defaults = values_for({}, type);
        for (const auto& value : defaults) {
            const auto title = (chinese ? "为字段设置默认值 " : "Set the field default ") + name + " = " + value;
            checked_option(site, {{end_of(field.type), 0}, " = " + value, title});
        }
        // Constructor bodies also contain generated base and field writes.
        // Locate the written braces, not the enclosing synthetic block span.
        const bool primary = owner->name.offset == problem.constructor.offset;
        auto insertion = end_of(field.type);
        if (!primary) {
            if (insertion > text.size() || end_of(problem.constructor) > end_of(node.span)) return;
            auto parts = tokens_in({end_of(problem.constructor), end_of(node.span) - end_of(problem.constructor)});
            if (parts.empty() || parts.front().kind != token_kind::open_parenthesis) return;
            unsigned depth = 0;
            insertion = 0;
            for (const auto& token : parts) {
                if (token.kind == token_kind::open_parenthesis) ++depth;
                if (token.kind == token_kind::close_parenthesis && depth) --depth;
                if (depth) continue;
                if (token.kind == token_kind::semicolon || token.kind == token_kind::close_brace) break;
                if (token.kind == token_kind::open_brace) {
                    insertion = end_of(token.span);
                    break;
                }
            }
            if (!insertion) return;
        }
        std::vector<std::string> values;
        for (std::size_t i = 0; i < tree.root.index; ++i) {
            const auto* fn = std::get_if<function_declaration>(&tree.nodes[i].value);
            if (!fn || fn->constructor == constructor_kind::none || fn->name.offset != problem.constructor.offset ||
                fn->owner.offset != owner->name.offset) continue;
            const auto id = unit.symbol_for({i});
            if (!id) continue;
            const auto& signature = std::get<function_symbol>(context[*id].value);
            for (const auto parameter : signature.parameters) {
                const auto& symbol = context[parameter];
                const auto& input = std::get<parameter_symbol>(symbol.value);
                if (input.type != type || symbol.scalar || input.reference || symbol.name.empty() ||
                    symbol.name.find_first_not_of(identifier_characters) != text.npos) continue;
                if (symbol.name == name) values.insert(values.begin(), name);
                else if (values.size() < 3) values.push_back(symbol.name);
            }
        }
        values.insert(values.end(), defaults.begin(), defaults.end());
        bool already_written = false;
        const auto parts = tokens_in(node.span);
        for (std::size_t i = 1; i < parts.size(); ++i) {
            if (parts[i].kind == token_kind::equals && parts[i - 1].span.text(text) == name) already_written = true;
        }
        const std::string newline = text.contains("\r\n") ? "\r\n" : "\n";
        const auto indent = indent_at(insertion);
        const auto deeper = indent + (indent.contains('\t') ? "\t" : "    ");
        for (const auto& value : values) {
            const auto assign = "this." + name + " = " + value;
            const auto title = (chinese ? "在构造器中初始化 " : "Initialize in the constructor ") + assign;
            const auto line = text.find_first_not_of(" \t", insertion);
            const bool multiline = line < text.size() && (text[line] == '\r' || text[line] == '\n');
            const auto code = primary ? (multiline ? newline + indent : "; ") + "init { " + assign + " }" :
                              multiline ? newline + deeper + assign : " " + assign + "; ";
            const replacement choice{{insertion, 0}, code, title};
            if (already_written || primary || reason == msg::field_read_before_init) checked_option(site, choice);
            else offer(site, choice, false);
        }
    }

    void analysis::quick_fixes::lambda_type(const diagnostic_site& site, const binding_diagnostic::lambda_parameter& parameter) {
        if (!parameter.name.length || end_of(parameter.name) > text.size() || has_comment(site.span)) return;
        if (parameter.required == type_symbol::error) {
            if (site.span.offset != parameter.name.offset) return;
            for (const auto* type : {"int32", "bool", "string", "double"}) {
                const auto title = (chinese ? "将闭包参数类型标注为 " : "Annotate the lambda parameter as ") + std::string(type);
                checked_option(site, {{end_of(parameter.name), 0}, ": " + std::string(type), title});
            }
            return;
        }
        const auto type = project.context.declarations.spelling(parameter.required);
        const auto title = (chinese ? "将参数类型改为 " : "Change parameter type to ") + type;
        offer(site, {site.span, type, title}, false);
        const auto start = end_of(parameter.name);
        if (start >= site.span.offset) return;
        const auto gap = tokens_in({start, site.span.offset - start});
        if (gap.size() == 1 && gap.front().kind == token_kind::colon && !has_comment({start, end_of(site.span) - start}))
            offer(site, {{start, end_of(site.span) - start}, {}, chinese ? "从目标签名推断闭包参数类型" : "Infer the lambda parameter type from its target"}, false);
    }

    void analysis::quick_fixes::lambda_parameters(const diagnostic_site& site, const binding_diagnostic::lambda_arity& arity) {
        if (arity.declaration.index >= tree.root.index || arity.required > 32) return;
        const auto* fn = std::get_if<function_declaration>(&tree[arity.declaration].value);
        if (!fn || !fn->is_lambda || !fn->body()) return;
        const auto count = fn->parameters.size();
        const auto arrow = fn->name;
        const bool implicit = arrow.text(text) == "{";
        if (!implicit && arrow.text(text) != "->") return;
        if (arity.required > count) {
            auto at = implicit ? end_of(arrow) : arrow.offset;
            if (!implicit && count) {
                const auto& last = fn->parameters.back();
                at = end_of(last.type.length ? last.type : last.name);
                if (at > arrow.offset) return;
            }
            for (bool ignore : {false, true}) {
                std::string params = implicit ? (count ? " it" : " ") : "";
                for (auto i = count; i < arity.required; ++i) {
                    if (i) params += ", ";
                    if (ignore) params += "_";
                    else params += fresh_name("arg" + std::to_string(i + 1));
                }
                if (implicit) params += " -> ";
                else if (!count) params += ' ';
                const auto title = ignore ? (chinese ? "补上未使用的闭包参数 _" : "Add ignored lambda parameters") :
                                            (chinese ? "按目标签名补齐闭包参数" : "Complete lambda parameters from the target signature");
                checked_option(site, {{at, 0}, std::move(params), title});
            }
        } else if (!implicit && count > arity.required) {
            auto begin = fn->parameters.front().name.offset;
            if (arity.required) {
                const auto& last = fn->parameters[arity.required - 1];
                begin = end_of(last.type.length ? last.type : last.name);
            }
            if (begin >= arrow.offset || has_comment({begin, arrow.offset - begin})) return;
            const auto body = tokens_in(tree[*fn->body()].span);
            for (auto i = arity.required; i < count; ++i) {
                const auto name = fn->parameters[i].name.text(text);
                if (name.empty() || name.find_first_not_of(identifier_characters) != text.npos ||
                    std::ranges::any_of(body, [&](const auto& part) { return part.span.text(text) == name; })) return;
            }
            offer(site, {{begin, arrow.offset - begin}, arity.required ? " " : "", chinese ? "移除多余且未使用的闭包参数" : "Remove extra unused lambda parameters"}, false);
        }
    }
} // namespace jvav
