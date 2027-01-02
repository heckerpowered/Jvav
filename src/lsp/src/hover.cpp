#include <analysis.h>
#include <code_analysis/binding/exceptions.h>
#include <messages.h>

#include <algorithm>
#include <iterator>

namespace jvav {
    using namespace mamba;

    namespace {
        std::string number(decimal_bound n) {
            return (n.negative ? "-" : "") + std::to_string(n.magnitude);
        }

        std::string builtin_description(type_symbol type, bool chinese) {
            if (is_text(type)) {
                const auto encoding = "UTF-" + std::to_string(integer_width(text_unit(type)));
                if (chinese) {
                    if (is_string_view(type)) return "只读的 " + encoding + " 文本视图。使用期间，源文本必须保持有效且内容不变。";
                    return "不可变的 " + encoding + " 文本。索引读取单个码元，相等性比较要求编码内容完全一致。";
                }
                if (is_string_view(type)) return "A read-only " + encoding + " slice. The source must stay alive and unchanged while the view is in use.";
                return "Immutable " + encoding + " text. Indexing reads one code unit. Equality compares the exact encoded contents.";
            }
            if (type == type_symbol::byte_type) {
                return chinese ? "表示二进制数据的 8 位无符号整数，取值范围为 `0` 至 `255`。重载和泛型可以区分 `byte`、`uint8` 和 `char8`。" :
                    "An unsigned 8-bit integer for binary data. Values range from `0` through `255`. Overloads and generics distinguish `byte`, `uint8` and `char8`.";
            }
            if (is_character(type)) {
                if (chinese) {
                    auto result = "一个无符号的 UTF-" + std::to_string(integer_width(type)) + " 码元。";
                    if (type == type_symbol::char8) result += "`char` 和 `char8` 表示同一类型。";
                    return result;
                }
                auto result = "One unsigned UTF-" + std::to_string(integer_width(type)) + " code unit.";
                if (type == type_symbol::char8) result += " The names `char` and `char8` denote the same type.";
                return result;
            }
            if (is_integer(type)) {
                const auto width = integer_width(type);
                const bool unsigned_value = is_unsigned_integer(type);
                if (chinese) {
                    auto result = std::to_string(width) + (unsigned_value ? " 位无符号整数。" : " 位有符号整数，使用补码表示。");
                    if (const auto bounds = integer_type_bounds(type); bounds.lower && bounds.upper) {
                        result += "\n\n取值范围为 `" + number(*bounds.lower) + "` 至 `" + number(*bounds.upper) + "`，包含两端。";
                    } else {
                        result += unsigned_value ? "\n\n所有位均用于表示数值。" : "\n\n位宽包含符号位。";
                    }
                    if (type == type_symbol::integer) result += "`int` 和 `int32` 表示同一类型。";
                    return result;
                }
                std::string result = unsigned_value ? "An unsigned " : "A signed ";
                result += std::to_string(width) + "-bit integer";
                result += unsigned_value ? "." : " in two's complement representation.";
                if (const auto bounds = integer_type_bounds(type); bounds.lower && bounds.upper) {
                    result += "\n\nValues range from `" + number(*bounds.lower) + "` through `" + number(*bounds.upper) + "`, inclusive.";
                } else {
                    result += unsigned_value ? "\n\nAll bits contribute to the value." : "\n\nThe width includes the sign bit.";
                }
                if (type == type_symbol::integer) result += " The names `int` and `int32` denote the same type.";
                return result;
            }
            switch (type) {
                case type_symbol::exception_type:
                    return chinese ? "保留原异常成员及可选的错误码。结合 `domain` 和 `code` 判断原因，读取 `message` 获取说明。" :
                        "Keeps the original exception member and an optional cause. Branch on `domain` and `code` and read `message` for a description on demand.";
                case type_symbol::single:
                    return chinese ? "IEEE 754 binary32 单精度浮点数，有效精度为 24 个二进制位。可无损转换为 `double`。" :
                        "An IEEE 754 binary32 number with 24 bits of precision. Conversion to `double` is exact.";
                case type_symbol::real:
                    return chinese ? "IEEE 754 binary64 双精度浮点数，有效精度为 53 个二进制位。转换为 `float` 需要显式使用 `as`。" :
                        "An IEEE 754 binary64 number with 53 bits of precision. Use `as` to convert to `float`.";
                case type_symbol::boolean:
                    if (chinese) return "布尔值，取值为 `true` 或 `false`。\n\n条件必须是布尔表达式。例如，用 `count != 0` 判断整数是否非零。";
                    return "A Boolean value, either `true` or `false`.\n\n"
                           "Conditions require a Boolean expression. For an integer count, write `count != 0` to test whether it is nonzero.";
                case type_symbol::void_type:
                    if (chinese) return "省略返回类型的函数返回 `void`，不产生返回值。\n\n函数可执行到末尾，也可单独使用 `return`。变量和参数不能使用 `void` 类型。";
                    return "A function that omits its result type has type `void` as its result and returns no value.\n\n"
                           "Such a function may reach the end of its body or use `return` without an expression. Variables and parameters cannot have type `void`.";
                case type_symbol::machine_operand:
                    if (chinese) return "选择指令时使用的编译期操作数描述。将它传给寄存器参数会从对应数组请求寄存器，分配后才能取得物理编码。";
                    return "A compile-time description of a value used to select instructions. Passing it to a register parameter requests a register from the matching array. Its physical encoding becomes available after allocation.";
                default: return {};
            }
        }

        bool standard_library_source(std::string_view uri) {
            return uri.starts_with("jvav-stdlib:/stdlib/");
        }

        void keep_summary(std::string& text) {
            const auto end = text.find("\n\n");
            if (end != text.npos) text.resize(end);
        }

        void set_documentation(json::object& item, std::string text) {
            if (!text.empty()) item["documentation"] = json::object{ { "kind", "markdown" }, { "value", std::move(text) } };
        }

        std::string comment_text(std::string_view body) {
            std::string result;
            bool paragraph = false;
            while (!body.empty()) {
                const auto end = body.find_first_of("\r\n");
                auto line = body.substr(0, end);
                body.remove_prefix(line.size());
                if (body.starts_with('\r')) body.remove_prefix(1);
                if (body.starts_with('\n')) body.remove_prefix(1);

                line.remove_prefix(std::min(line.size(), line.find_first_not_of(" \t")));
                if (line == "*" || line.starts_with("* ") || line.starts_with("*\t")) line.remove_prefix(1);
                line.remove_prefix(std::min(line.size(), line.find_first_not_of(" \t")));
                line = line.substr(0, line.find_last_not_of(" \t") + 1);
                if (line.empty()) {
                    paragraph = true;
                    continue;
                }
                if (!result.empty()) result += paragraph ? "\n\n" : "\n";
                paragraph = false;
                result += line;
            }
            return result;
        }

        void append_integer_flow(std::string& code, const symbol& item, const integer_flow& flow) {
            if (const auto* value = std::get_if<decimal_bound>(&flow.values)) {
                // Keep a known parameter value distinct from a declared default.
                code += std::holds_alternative<variable_symbol>(item.value) ? " = " : "\n    " + item.name + " == ";
                code += number(*value);
                return;
            }
            const auto* choices = std::get_if<std::vector<decimal_bound>>(&flow.values);
            std::string_view separator = "\n    ";
            auto append = [&](std::string_view op, std::string_view value) {
                code += separator;
                code += item.name;
                code += op;
                code += value;
                separator = choices ? " || " : " && ";
            };
            if (choices) {
                for (auto n : *choices) append(" == ", number(n));
                return;
            }
            const auto& bounds = std::get<integer_flow::bounds>(flow.values);
            auto range_type = bounds.widened_from;
            // A pair of guards can establish a full-width range without a cast.
            if (bounds.lower && bounds.upper && range_type == type_symbol::error) {
                for (const auto width : { 8u, 16u, 32u }) {
                    const auto candidate = integer_type(width, !bounds.lower->negative);
                    const auto limits = integer_type_bounds(candidate);
                    if (bounds.lower == limits.lower && bounds.upper == limits.upper) {
                        range_type = candidate;
                        break;
                    }
                }
            }
            // Only a type name can qualify a limit in an expression.
            const auto builtin = std::ranges::find(builtin_types, range_type, &builtin_type::type);
            auto endpoint = [&](decimal_bound value, std::string_view member) {
                if (builtin == std::end(builtin_types) || integer_limit(range_type, member) != value) return number(value);
                // Spell out the width even when the source used the alias int.
                const auto type = range_type == type_symbol::integer ? "int32" : builtin->name;
                return std::string(type) + "." + std::string(member);
            };
            if (bounds.lower) append(" >= ", endpoint(*bounds.lower, "min_value"));
            if (bounds.upper) append(" <= ", endpoint(*bounds.upper, "max_value"));
            if (bounds.excluded) append(" != ", number(*bounds.excluded));
        }

        std::string source_label(std::string_view uri, std::size_t line) {
            const auto name = uri.substr(uri.rfind('/') + 1);
            auto label = "`" + std::string(name) + ":" + std::to_string(line) + "`";
            if (!uri.starts_with("file:///") || uri.find_first_of("<>\\`\r\n#?") != uri.npos) return label;
            return "[" + label + "](<" + std::string(uri) + "#L" + std::to_string(line) + ">)";
        }
    } // namespace

    std::string analysis::integer_member_signature(type_symbol type, std::string_view name) const {
        const auto value = integer_limit(type, name);
        if (!value) return {};
        const auto spelling = context.declarations.spelling(type);
        return "constexpr val " + spelling + "." + std::string(name) + ": " + spelling + " = " + number(*value);
    }

    std::string_view analysis::instruction_catalog::localized(std::string_view english) const {
        if (!chinese) return english;
        using namespace std::string_view_literals;
        struct translation {
            std::string_view english;
            std::string_view chinese;
        };
        static constexpr translation catalog[] = {
#include "documentation.inc"
        };
        const auto entry = std::ranges::lower_bound(catalog, english, {}, &translation::english);
        return entry != std::end(catalog) && entry->english == english ? entry->chinese : english;
    }

    std::string_view analysis::documentation_body(std::size_t index, source_span declaration) const {
        const auto& comments = context.files[index].syntax.lexical.comments;
        const auto next = std::ranges::lower_bound(comments, declaration.offset, {}, &comment_span::offset);
        if (next == comments.begin()) return {};

        const auto& previous = *std::prev(next);
        const std::string_view source = *files[index].text;
        const auto comment = source.substr(previous.offset, previous.length);
        if (comment.size() < 5 || !comment.starts_with("/**") || !comment.ends_with("*/")) return {};
        const auto end = previous.offset + previous.length;
        auto prefix = source.substr(end, declaration.offset - end);
        prefix.remove_prefix(std::min(prefix.size(), prefix.find_first_not_of(" \t\r\n")));
        prefix = prefix.substr(0, prefix.find_last_not_of(" \t\r\n") + 1);
        // Native fields retain the name span, without the access specifier.
        if (!prefix.empty() && prefix != "val" && prefix != "var" && prefix != "mut var") return {};
        return comment.substr(3, comment.size() - 5);
    }

    std::string analysis::documentation(std::size_t index, source_span declaration) const {
        const auto original = comment_text(documentation_body(index, declaration));
        if (original.empty()) return {};
        std::string_view text = original;
        if (instructions.chinese && standard_library_source(files[index].uri)) {
            // Ignore soft line breaks in the lookup key, but retain paragraph boundaries.
            auto key = original;
            for (std::size_t i = 0; i < key.size(); ++i) {
                if (key[i] != '\n') continue;
                if (key[i + 1] == '\n') ++i;
                else key[i] = ' ';
            }
            const auto translated = instructions.localized(key);
            if (translated != key) text = translated;
        }

        // Keep inline code and emphasis. Neither source comments nor translations
        // may introduce links, remote images or HTML into the tooltip.
        std::string result;
        for (const char c : text) {
            if (c == '\\' || c == '[' || c == ']' || c == '<' || c == '>') result += '\\';
            result += c;
        }
        return result;
    }

    void analysis::attach_signature_documentation(json::object& item, template_source source, bool needs_import) const {
        auto docs = system_documentation(source, std::ref(item.at("parameters").as_array()));
        if (docs.empty()) docs = documentation(source.file_index, definition(source).span);
        if (needs_import) {
            std::string hint = instructions.chinese ? "需要导入" : "Requires";
            hint += " `import " + context.files[source.file_index].scope.name + "`";
            docs = docs.empty() ? std::move(hint) : hint + "\n\n" + docs;
        }
        set_documentation(item, std::move(docs));
    }

    void analysis::attach_completion_documentation(json::object& item, std::size_t index, source_span declaration) const {
        auto docs = documentation(index, declaration);
        if (standard_library_source(files[index].uri)) keep_summary(docs);
        set_documentation(item, std::move(docs));
    }

    void analysis::attach_function_documentation(json::object& item, symbol_id id) const {
        const auto& fn = std::get<function_symbol>(context[id].value);
        auto docs = system_documentation(template_source{ id.file_index, fn.declaration.index }, std::ref(item));
        if (auto* data = item.if_contains("data")) {
            // A DLL/export pair can belong to a user library. Preserve its
            // own comment if resolution finds no matching system article.
            if (data->try_at_pointer("/microsoft/dll"))
                attach_completion_documentation(item, id.file_index, context.files[id.file_index].syntax.tree[fn.declaration].span);
            return;
        }
        if (!docs.empty()) set_documentation(item, std::move(docs));
        else attach_completion_documentation(item, id.file_index, context.files[id.file_index].syntax.tree[fn.declaration].span);
    }

    json::value analysis::hover_at(std::size_t index, std::size_t byte, bool expand_exceptions) const {
        const auto& file = files[index];
        const auto* name = file.name_at(byte);
        auto result = name ? hover(index, *name, expand_exceptions || name->declaration) : json::value(nullptr);
        const auto& tree = context.files[index].syntax.tree;
        const auto contains = [byte](source_span span) {
            return span.length && span.offset <= byte && byte < span.offset + span.length;
        };
        for (const auto& decl : tree.error_sets) {
            if (!contains(decl.name)) continue;
            const auto alias = context.error_sets.find(qualify(context.files[index].scope.name, decl.spelling));
            if (alias == context.error_sets.end()) break;
            std::string message = "```jvav\nerror_set " + decl.spelling + " =";
            bool first = true;
            for (const auto value : alias->second.expand(context)) {
                message += first ? "\n    " : "\n    | ";
                first = false;
                message += exception_name(context, value);
            }
            message += "\n```";
            return json::object{{"contents", json::object{{"kind", "markdown"}, {"value", std::move(message)}}}, {"range", range(index, decl.name)}};
        }

        // Use the identifier for calls, including qualified calls. Hovering an argument
        // must not show the result or template arguments of the enclosing call.
        std::optional<node_id> initializer;
        if (name && name->declaration) {
            if (const auto* id = std::get_if<symbol_id>(&name->target); id && id->file_index == index) {
                if (const auto* var = std::get_if<variable_symbol>(&context[*id].value)) {
                    const auto* decl = std::get_if<variable_declaration>(&tree[var->declaration].value);
                    if (decl && decl->requires_constant) initializer = decl->initializer;
                }
            }
        }

        source_span target = name ? name->span : source_span{ byte, 0 };
        std::string summary;
        std::string steps;
        for (const auto& site : file.hint_sites) {
            const auto& expr = tree[site.expression];
            const bool at_declaration = initializer && initializer->index == site.expression.index;
            const bool at_name = name && name->span.offset == site.anchor.offset;
            if (!at_declaration && !at_name && !contains(site.anchor)) {
                if (name || !contains(expr.span) || std::holds_alternative<call_expression>(expr.value)) continue;
            }
            auto info = hint_at(index, site);
            if (!info) continue;
            if (info->kind == hint_kind::arguments) {
                if (name) {
                    const auto original = template_origin(name->target);
                    if (original && abbreviated_template(*original)) continue;
                }
                info->text = hover_type_names(std::move(info->text));
            }
            if (!name) target = contains(site.anchor) ? site.anchor : expr.span;
            if (!summary.empty()) summary += " · ";
            const auto title = info->kind == hint_kind::arguments ? "Inferred template arguments" :
                               info->kind == hint_kind::constraint ? "Constraint result" : "Compile-time result";
            summary += "**";
            summary += instructions.localized(title);
            // A constant string can contain backticks. Keep its contents inside a code span.
            std::size_t run = 0, longest = 0;
            for (char c : info->text) {
                run = c == '`' ? run + 1 : 0;
                longest = std::max(longest, run);
            }
            const std::string delimiter(longest + 1, '`');
            summary += "** " + delimiter + " " + info->text + " " + delimiter;
            if (!info->trace.empty()) {
                steps += "\n\n**";
                steps += instructions.localized("Compile-time evaluation (return order)");
                steps += "**\n\n```text\n" + info->trace + "```";
            }
        }
        if (summary.empty()) return result;
        if (!result.is_null()) {
            summary += "\n\n---\n\n";
            summary += std::string_view(result.at("contents").at("value").as_string());
        }
        return json::object{
            { "contents", json::object{ { "kind", "markdown" }, { "value", summary + steps } } },
            { "range", range(index, target) }
        };
    }

    json::value analysis::hover(std::size_t index, const occurrence& name, bool expand_exceptions) const {
        const auto& declarations = context.declarations;
        std::string code;
        std::string description;
        std::string origin;
        std::string message;
        auto add_detail = [&](std::string detail) {
            if (!description.empty()) description += "\n\n";
            description += detail;
        };
        auto append_signature = [&] {
            if (!message.empty()) message += "\n\n---\n\n";
            message += "```jvav\n" + hover_type_names(std::move(code)) + "\n```";
            if (!description.empty()) message += "\n\n---\n\n" + description;
            if (!origin.empty()) message += "\n\n---\n\n" + origin;
            code.clear();
            description.clear();
            origin.clear();
        };
        auto describe = [&](std::size_t file, source_span declaration, source_span id, std::string_view owner = {}) {
            const auto& unit = context.files[file];
            description = documentation(file, declaration);
            if (owner.empty()) owner = unit.scope.name;
            if (!owner.empty()) origin = "`" + std::string(owner) + "` · ";
            if (const auto* c = header_at(file, id)) {
                if (!c->spelling.empty()) {
                    const auto fence = files[file].uri == objc_header_uri ? "```objective-c\n" : files[file].uri == cpp_header_uri ? "```cpp\n" : "```c\n";
                    description = fence + c->spelling + "\n```";
                }
                origin = source_label(c->uri, c->line + 1);
                return;
            }
            const auto& starts = unit.syntax.lexical.line_starts;
            const auto line = std::ranges::upper_bound(starts, id.offset) - starts.begin();
            origin += source_label(files[file].uri, line);
        };

        auto use_reference = [&](std::string docs) {
            if (docs.empty()) return;
            if (description.starts_with("```objective-c\n") || description.starts_with("```c\n") || description.starts_with("```cpp\n")) description += "\n\n" + docs;
            else description = std::move(docs);
        };

        if (!name.selections.empty()) {
            for (const auto& selection : name.selections) {
                auto entry = hover(index, { name.span, selection, false }, expand_exceptions);
                if (entry.is_null()) continue;
                if (!message.empty()) message += "\n\n---\n\n";
                message += std::string_view(entry.at("contents").at("value").as_string());
            }
            return json::object{
                { "contents", json::object{ { "kind", "markdown" }, { "value", std::move(message) } } },
                { "range", range(index, name.span) }
            };
        }
        if (const auto* id = std::get_if<symbol_id>(&name.target)) {
            const auto selected = template_origin(name.target);
            const bool cpp = files[id->file_index].uri == cpp_header_uri;
            const bool instantiated = selected && context.files[id->file_index].function_arguments.contains(id->index);
            const bool abbreviated = selected && abbreviated_template(*selected);
            std::optional<call_signature> restricted;
            if (const auto* fn = std::get_if<function_symbol>(&context[*id].value)) {
                const auto kind = context.function_syntax(*id).constructor;
                if (kind == constructor_kind::field_defaults || kind == constructor_kind::inherited_fields) {
                    const auto access = access_scope(index, caller_at(index, name.span.offset));
                    auto fields = field_signature(context.function_source(*id), fn->return_type, access);
                    if (!fields) return nullptr;
                    if (fields->parameters.size() < fn->parameters.size()) restricted = std::move(fields);
                }
            }
            if (selected && !abbreviated && !cpp && !restricted) {
                const auto& defs = context.files[selected->file_index].template_definitions;
                if (const auto it = defs.find(selected->node_index); it != defs.end()) {
                    const auto primary = it->second.primary;
                    const bool specialized = primary != *selected;
                    if (specialized) {
                        code = template_header(primary);
                        describe(primary.file_index, definition(primary).span, definition(primary).span);
                        origin = std::string(instructions.localized("Primary template")) + " · " + origin;
                        append_signature();
                    }
                    if (instantiated) {
                        code = template_header(*selected);
                        describe(selected->file_index, definition(*selected).span, context[*id].name_span);
                        const auto kind = specialized ? "Selected specialization" :
                            it->second.constrained ? "Selected constrained overload" : "Primary template";
                        origin = std::string(instructions.localized(kind)) + " · " + origin;
                        append_signature();
                    }
                }
            }
            const auto& item = context[*id];
            const auto& tree = context.files[id->file_index].syntax.tree;
            auto declaration = item.name_span;
            std::optional<proof::report> facts;
            const library_signature* summary = nullptr;
            const library_signature* proof_summary = nullptr;
            if (const auto* fun = std::get_if<function_symbol>(&item.value)) {
                declaration = tree[fun->declaration].span;
                const auto& syntax = context.function_syntax(*id);
                if (!cpp && syntax.patterns.empty() && !syntax.external() && syntax.body() && context.files[id->file_index].flow_for(fun->declaration))
                    facts = proof::analyze(context, *id, proof::detail_level::hover);
                else if (!cpp && !restricted && !syntax.external() && syntax.body()) {
                    // In targetless mode all eligible variants must agree.
                    const auto* entry = indexed_signature(*id);
                    const auto& signatures = files[id->file_index].signatures;
                    if (entry && !entry->hover.empty() && (entry->targets & signatures.target) == signatures.target) {
                        summary = proof_summary = entry;
                    } else if (entry && fun->indexed_effects && (!entry->mathematics.empty() || !entry->complexity.empty())) {
                        // Exception lists may vary even when all targets
                        // prove the same bounds. Keep only shared facts.
                        unsigned covered = 0;
                        for (const auto& variant : std::ranges::equal_range(signatures.entries, entry->offset, {}, &library_signature::offset)) {
                            if (variant.name == entry->name && variant.mathematics == entry->mathematics && variant.complexity == entry->complexity)
                                covered |= variant.targets;
                        }
                        if ((covered & signatures.target) == signatures.target) proof_summary = entry;
                    }
                }
            }
            if (summary && !expand_exceptions) code = summary->hover;
            else code = restricted ? restricted->label : signature(*id, signature_format::hover, facts ? &*facts : nullptr, expand_exceptions);
            if (abbreviated && !instantiated) {
                // The declaration has no single parameter or result type.
                // Show only the concrete signatures used by this workspace.
                std::set<std::string> instances;
                for (const auto& [index, arguments] : context.files[id->file_index].function_arguments) {
                    const symbol_id instance{ id->file_index, index };
                    const auto& fn = context.function_syntax(instance);
                    if (fn.template_origin && fn.template_origin->index == selected->node_index)
                        instances.insert(signature(instance, signature_format::hover, nullptr, expand_exceptions));
                }
                if (!instances.empty()) {
                    code.clear();
                    for (const auto& entry : instances) {
                        if (!code.empty()) code += "\n";
                        code += entry;
                    }
                }
            }
            if (const auto* var = std::get_if<variable_symbol>(&item.value)) declaration = tree[var->declaration].span;
            if (instantiated && !abbreviated && !cpp) origin = instructions.localized("Instantiated signature");
            else {
                describe(id->file_index, declaration, item.name_span);
                if (const auto* fn = std::get_if<function_symbol>(&item.value)) {
                    auto docs = system_documentation(template_source{ id->file_index, fn->declaration.index }, documentation_view::hover);
                    use_reference(std::move(docs));
                } else if (const auto* var = std::get_if<variable_symbol>(&item.value)) {
                    auto docs = system_documentation(template_source{ id->file_index, var->declaration.index }, documentation_view::hover);
                    use_reference(std::move(docs));
                } else if (const auto* param = std::get_if<parameter_symbol>(&item.value)) {
                    auto docs = system_documentation(context.function_source(param->function), item.name_span.text(*files[id->file_index].text));
                    use_reference(std::move(docs));
                }
            }
            const auto& values = context.files[index].integer_values;
            if (const auto it = values.find(name.span.offset); it != values.end() && it->second.symbol == *id) {
                append_integer_flow(code, item, it->second);
                if (it->second.unreachable) add_detail(context.files[index].syntax.language(msg::unreachable_value));
            }
            // Keep advisory conditions out of callable signatures. At a use
            // of a parameter, show only the suggestion for that operation.
            auto suggest = [&](symbol_id owner, const comparison_contract& condition) {
                const auto contract = "`" + describe_contract(context, owner, condition) + "`";
                add_detail(context.files[index].syntax.language(msg::suggested_precondition, contract));
            };
            if (const auto* fn = std::get_if<function_symbol>(&item.value)) {
                for (const auto& condition : fn->inferred.missing) suggest(*id, condition);
                if (facts && !facts->mathematics.empty()) add_detail("```text\n" + facts->mathematics + "\n```");
                if (facts && facts->complexity) {
                    const auto bounds = proof::format_complexity(*facts->complexity, proof::detail_level::hover);
                    if (!bounds.empty()) add_detail("```text\n" + bounds + "\n```");
                }
                if (proof_summary) {
                    for (auto detail : {proof_summary->mathematics, proof_summary->complexity})
                        if (!detail.empty()) add_detail("```text\n" + std::string(detail) + "\n```");
                }
            } else if (const auto* param = std::get_if<parameter_symbol>(&item.value); param && param->function.file_index == index) {
                const auto& owner = std::get<function_symbol>(context[param->function].value);
                for (const auto& condition : owner.inferred.missing) {
                    if (name.span.offset >= condition.span.offset && name.span.offset < condition.span.offset + condition.span.length)
                        suggest(param->function, condition);
                }
            }
            const auto type = binding_type(*id);
            if (is_function_pointer(optional_base(type)) && !code.contains("->"))
                add_detail("`" + hover_type_names(declarations.spelling(type)) + "`");
        } else if (const auto* closure = std::get_if<closure_site>(&name.target)) {
            code = closure_signature(index, closure->node);
            origin = instructions.localized("Jvav · Closure");
        } else if (const auto* query = std::get_if<layout_site>(&name.target)) {
            code = query->operation->signature;
            description = instructions.localized(query->operation->description);
            origin = query->operation->name == "typeof" ? (instructions.chinese ? "Jvav · 编译期反射" : "Jvav · Compile-time reflection") :
                instructions.localized("Jvav · Native layout");
            if (query->node) {
                const auto& unit = context.files[index];
                const auto* value = unit.expression_for({ *query->node });
                if (value && value->operation && value->operation->bit_projection()) {
                    origin = instructions.chinese ? "Jvav · 整数位选择" : "Jvav · Integer bit selection";
                    code = std::string(unit.syntax.tree.nodes[*query->node].span.text(*files[index].text)) + ": " + declarations.spelling(value->type);
                    if (!std::holds_alternative<std::monostate>(value->constant)) code += "  // " + constant_text(value->type, value->constant);
                } else if (value && value->type != type_symbol::error && !std::holds_alternative<std::monostate>(value->constant)) {
                    code = unit.syntax.tree.nodes[*query->node].span.text(*files[index].text);
                    code += "  // " + constant_text(value->type, value->constant);
                }
            }
        } else if (const auto* local = std::get_if<binding_name>(&name.target)) {
            const auto& binding = files[local->file_index].locals.at(local->offset);
            code = binding.detail;
            describe(local->file_index, binding.name, binding.name);
            switch (binding.kind) {
                case binding_kind::type: description = instructions.localized(binding.pack ? "Template type parameter pack" : "Template type parameter"); break;
                case binding_kind::value: description = instructions.localized(binding.pack ? "Compile-time value pack" : "Compile-time value parameter"); break;
                case binding_kind::pack_item: description = instructions.localized("Each iteration preserves the static type of the current pack element."); break;
                case binding_kind::concept_name: description = instructions.localized("Concept · compile-time constraint"); break;
                case binding_kind::interface_name:
                case binding_kind::alias: break;
                case binding_kind::closure_parameter: description = instructions.localized("Closure parameter"); break;
                case binding_kind::local: break;
            }
        } else if (const auto* source = std::get_if<template_source>(&name.target)) {
            const auto& node = definition(*source);
            code = template_header(*source);
            describe(source->file_index, node.span, std::get<native_type_declaration>(node.value).name);
        } else if (const auto* field = std::get_if<field_name>(&name.target)) {
            const auto& node = definition(field->owner);
            const auto& record = std::get<native_type_declaration>(node.value);
            const auto& decl = field->declaration(record);
            const auto owner = field->owner.file_index;
            const std::string_view text = *files[owner].text;
            if (decl.visibility != member_visibility::public_) code = std::string(visibility_spelling(decl.visibility)) + " ";
            code += field_specifier(decl.access);
            code += " ";
            code += decl.name.length ? std::string(decl.name.text(text)) + ": " : "it: ";
            if (field->property) {
                const auto& property = record.properties.at(field->ordinal);
                const auto type = binding_type(*field);
                if (type != type_symbol::error) code += declarations.spelling(type);
                else if (decl.type.length) code += decl.type.text(text);
                else code.resize(code.size() - 2);
                code += "\n    get";
                if (decl.access != field_access::val) {
                    code += "\n    ";
                    if (property.setter_visibility != decl.visibility) code += std::string(visibility_spelling(property.setter_visibility)) + " ";
                    code += "set";
                }
                describe(owner, decl.name, decl.name, record.name.text(text));
            } else if (field->mapped) {
                const auto& mapping = record.mapped_fields.at(field->ordinal);
                const auto type = binding_type(*field);
                if (type != type_symbol::error) code += declarations.spelling(type);
                else if (decl.type.length) code += decl.type.text(text);
                else code.resize(code.size() - 2);
                code += " at " + std::string(mapping.path.text(text));
                describe(owner, decl.name, decl.name, record.name.text(text));
                if (type != type_symbol::error) {
                    const auto& entries = declarations.native_definition(field->receiver).mapped_fields;
                    const auto found = std::ranges::find(entries, field->ordinal, &mapped_field::declaration);
                    if (found != entries.end() && found->bit_storage != type_symbol::error) {
                        const auto offset = std::to_string(found->bit_offset);
                        const auto width = std::to_string(type == type_symbol::boolean ? 1u : integer_width(type));
                        add_detail(instructions.chinese ? "位偏移 " + offset + "，宽度 " + width + " 位。与底层字段共享存储。" :
                            "Bit offset " + offset + ", width " + width + ". Shares storage with the backing field.");
                    }
                }
            } else if (field->receiver == type_symbol::error) {
                code += decl.type.text(text);
                describe(owner, decl.name, decl.name, record.name.text(text));
            } else {
                const auto& entry = declarations.native_definition(field->receiver);
                const auto type = entry.fields.at(field->ordinal).second;
                const auto written = decl.type.text(text);
                if (type == type_symbol::error) code += written;
                else if (is_function_pointer(type)) {
                    code += written;
                    if (!written.contains("->")) code += "\n// " + declarations.spelling(type);
                } else code += declarations.spelling(type);
                describe(owner, decl.name, decl.name, entry.name);
                const auto layout = declarations.layout_of(field->receiver);
                if (field->ordinal < layout.offsets.size()) {
                    const auto offset = std::to_string(layout.offsets[field->ordinal]);
                    const auto owner_name = hover_type_names(entry.name);
                    add_detail(instructions.chinese ? "在 `" + owner_name + "` 中的字节偏移量为 " + offset + "。" :
                               "Byte offset " + offset + " in `" + owner_name + "`.");
                }
            }
            if (auto docs = system_documentation(*field, documentation_view::hover); !docs.empty()) {
                if (!description.empty()) docs += "\n\n" + description;
                description = std::move(docs);
            }
        } else if (const auto* access = std::get_if<member_access>(&name.target)) {
            const auto* member = access->member;
            if (!member) return nullptr;
            description = instructions.localized(member->description);
            if (is_integer(access->receiver)) {
                code = integer_member_signature(access->receiver, member->name);
                origin = instructions.localized("Jvav · Built-in type");
            } else {
                code = (member->method() ? "fun " : "val ") + member->signature();
                if (access->receiver == type_symbol::error) origin = instructions.localized("Jvav · Parameter pack");
                else if (access->receiver == type_symbol::reflection || is_descriptor(access->receiver)) {
                    origin = instructions.chinese ? "Jvav · 编译期反射" : "Jvav · Compile-time reflection";
                    code = (member->method() ? "fun " : "val ") + member->reflection_signature(declarations);
                }
                else if (access->receiver == type_symbol::exception_type || is_text(access->receiver) || is_optional(access->receiver) || is_fixed_array(access->receiver) || declarations.has_enumerator_name(access->receiver))
                    origin = "Jvav · `" + hover_type_names(declarations.spelling(access->receiver)) + "`";
                else if (is_array_type(access->receiver)) origin = instructions.localized("Jvav · Array");
                else if (access->receiver == type_symbol::register_value) origin = instructions.localized("Jvav · Register");
                else origin = instructions.localized("Jvav · Operand");
            }
        } else if (const auto* part = std::get_if<target_access>(&name.target)) {
            if (*part == target_access::incomplete) return nullptr;
            if (*part == target_access::receiver) {
                code = "target";
                description = instructions.localized("Use `target.supports(feature)` to query CPU features or `target.choose(count)` to select an alternative at compile time.");
            } else if (*part == target_access::choose) {
                code = "consteval fun " + std::string(choose_signature);
                description = instructions.localized(choose_description);
            } else {
                code = "consteval fun " + std::string(supports_signature);
                description = instructions.localized(supports_description);
            }
            origin = instructions.localized("Jvav · Compilation target");
        } else if (const auto* parameter = std::get_if<contract_parameter>(&name.target)) {
            code = std::string(name.span.text(*files[index].text)) + ": " + parameter->type;
            origin = instructions.localized(parameter->callback_type_offset ? "Jvav · Function type" : "Jvav · Architecture contract");
        } else if (const auto* command = std::get_if<const instruction_command*>(&name.target)) {
            code = std::string((*command)->name) + std::string((*command)->parameters);
            description = instructions.localized((*command)->description);
            origin = instructions.localized("Jvav · Instruction");
        } else if (const auto* site = std::get_if<instruction_site>(&name.target)) {
            const auto& call = context.files[index].instruction_calls.at(site->node);
            const auto& ins = context.instruction_syntax(call.form);
            code = instruction_call_signature(index, site->node);
            describe(call.form.function.file_index, ins.span, ins.id.span);
        } else if (const auto candidates = name.machine_targets(); !candidates.empty()) {
            for (const auto& candidate : candidates) {
                const auto definition = resolve(candidate);
                if (!definition) continue;
                code = definition->signature;
                describe(definition->file_index, definition->declaration, definition->id);
                if (candidate.kind == machine_kind::address_space) {
                    code.insert(0, "address_space ");
                    description = instructions.localized(address_space_description(candidate.signature));
                }
                append_signature();
            }
        } else if (const auto* scalar = std::get_if<scalar_name>(&name.target)) {
            const auto& entry = declarations.scalars.at(scalar->index);
            const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
            describe(entry.file_index, node.span, std::get<scalar_declaration>(node.value).name);
            code = node.span.text(*files[entry.file_index].text);
        } else if (const auto* type = std::get_if<type_symbol>(&name.target)) {
            if (*type == type_symbol::error) return nullptr;
            if (is_machine_record(*type)) {
                const auto& record = context.record(*type);
                code = machine_signature(record.syntax.span.text(*files[record.file_index].text));
                describe(record.file_index, record.syntax.span, record.syntax.id.span, record.target);
            } else if (is_native_type(*type)) {
                const auto& entry = declarations.native_definition(*type);
                if (entry.object) {
                    code = entry.name;
                    origin = instructions.localized("Jvav · Built-in type");
                    description = instructions.chinese ? "保存经类型擦除的值。使用 `is` 检查具体类型，使用 `as` 或 `as?` 取出该类型的值。" :
                        "A type-erased value. Test the stored type with `is` and recover its value with `as` or `as?`.";
                } else {
                    const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
                    const auto& record = std::get<native_type_declaration>(node.value);
                    const std::string_view text = *files[entry.file_index].text;
                    describe(entry.file_index, node.span, record.name);
                    auto docs = system_documentation(template_source{ entry.file_index, entry.node_index }, documentation_view::hover);
                    use_reference(std::move(docs));
                    const auto& instances = context.files[entry.file_index].record_arguments;
                    if (const auto it = instances.find(*type); it != instances.end()) {
                        code = record.implicit_copy ? "copy struct " : record_prefix(record);
                        code += instance_name(record.local_name(text), it->second);
                    } else if (record.enum_owner.length) {
                        code = record.enum_owner.text(text);
                        code += '.';
                        code += machine_signature(node.span.text(text));
                    } else code = machine_signature(node.span.text(text));
                    if (record.is_annotation) code = "annotation " + code;
                    if (entry.incomplete) add_detail(instructions.chinese ? "不完整结构体 · 仅可通过指针使用" : "Incomplete structure · Use through a pointer");
                }
                const auto layout = declarations.layout_of(*type);
                if (layout.size) {
                    const auto size = std::to_string(layout.size);
                    const auto alignment = std::to_string(layout.alignment);
                    add_detail(instructions.chinese ? "大小 " + size + " 字节 · 对齐 " + alignment + " 字节" :
                               "Size " + size + " bytes · Alignment " + alignment + " bytes");
                }
            } else if (is_enum_type(*type)) {
                const auto& entry = declarations.definition(*type);
                const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
                describe(entry.file_index, node.span, std::get<enum_declaration>(node.value).name);
                code = "enum " + std::string(short_name(entry.name));
                auto docs = system_documentation(template_source{ entry.file_index, entry.node_index }, documentation_view::hover);
                if (docs.empty()) keep_summary(description);
                else use_reference(std::move(docs));
            } else {
                code = declarations.spelling(*type);
                if (name.span.text(*files[index].text) == "int32") code = "int32";
                description = builtin_description(*type, instructions.chinese);
                origin = instructions.localized("Jvav · Built-in type");
            }
        } else if (const auto* member = std::get_if<record_member>(&name.target)) {
            if (!member->index) return nullptr;
            const auto& record = context.record(member->type);
            const auto& field = record.syntax.fields.at(*member->index);
            code = field.span.text(*files[record.file_index].text);
            describe(record.file_index, field.span, field.id.span, record.syntax.id.text);
        } else if (const auto* member = std::get_if<enum_member>(&name.target)) {
            const auto& entry = declarations.definition(member->type);
            const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
            const auto id = std::get<enum_declaration>(node.value).members.at(member->ordinal);
            code = std::string(short_name(entry.name)) + "." + entry.members.at(member->ordinal);
            code += (instructions.chinese ? "\n// 枚举成员序号 " : "\n// Enum constant ordinal: ") + std::to_string(member->ordinal);
            describe(entry.file_index, id, id, entry.name);
            const auto text = exception_description(context, {member->type, static_cast<std::int32_t>(member->ordinal)});
            if (!text.empty() && description.empty()) description = instructions.localized(text);
        } else if (const auto* opcode = std::get_if<const assembly_opcode*>(&name.target)) {
            code = assembly_signature(**opcode);
            description = instructions.description(**opcode, true);
            if (const auto reason = (*opcode)->restriction) {
                description += "\n\n" + std::string(context.files[index].syntax.language(*reason));
            }
        } else if (const auto* reg = std::get_if<const assembly_register*>(&name.target)) {
            code = "register " + std::string((*reg)->name);
            description = instructions.localized((*reg)->role);
        } else {
            const auto& use = std::get<instruction_use>(name.target);
            const auto& entry = *use.entry;
            if (entry.callable) {
                code = entry.name;
                if (entry.label == "__addressof" && is_class_type(use.operand)) {
                    code = "fun __addressof(obj: " + declarations.spelling(use.operand) + "): view void*";
                } else if (entry.label == "__fence" && is_enum_type(use.operand)) {
                    code = "__fence(order: " + declarations.spelling(use.operand) + "): void";
                } else if (entry.label == "__assume_bounds" && is_pointer(use.operand)) {
                    const auto ptr = declarations.spelling(use.operand);
                    code = "fun __assume_bounds(ptr: " + ptr + ", count: usize): " + ptr;
                }
                description = instructions.description(entry);
            } else {
                code = entry.label;
                description = std::string(entry.name) + std::string(instructions.localized(" (reference only)")) +
                    "\n\n" + instructions.reference_markdown(entry, true);
            }
        }

        std::optional<std::size_t> parameter;
        if (const auto* local = std::get_if<binding_name>(&name.target); local && local->file_index == index) parameter = local->offset;
        if (const auto* id = std::get_if<symbol_id>(&name.target); id && id->file_index == index &&
            std::holds_alternative<parameter_symbol>(context[*id].value)) parameter = context[*id].name_span.offset;
        if (parameter && files[index].parameter_types.contains(*parameter)) {
            const auto& types = files[index].parameter_types.at(*parameter);
            const auto* local = std::get_if<binding_name>(&name.target);
            const bool implicit_parameter = local ? local->file_index == index && files[index].locals.at(*parameter).kind == binding_kind::closure_parameter
                                                  : std::holds_alternative<symbol_id>(name.target);
            if (implicit_parameter && types.size() == 1 && !code.contains(':')) {
                code += ": " + declarations.spelling(*types.begin());
            } else {
                if (!description.empty()) description += "\n\n";
                description += instructions.localized("Types in current instances");
                for (const auto type : types) description += " `" + hover_type_names(declarations.spelling(type)) + "`";
            }
        }
        if (!code.empty()) append_signature();
        if (message.empty()) return nullptr;
        return json::object{
            { "contents", json::object{ { "kind", "markdown" }, { "value", std::move(message) } } },
            { "range", range(index, name.span) }
        };
    }
} // namespace jvav
