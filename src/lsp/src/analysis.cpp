#include <library_roles.h>
#include <analysis.h>
#include <header_index.h>
#include <messages.h>
#include <code_analysis/analysis_thread.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/operators.h>
#include <code_analysis/binding/semantics.h>
#include <code_analysis/binding/templates.h>
#include <code_analysis/binding/text_members.h>
#include <code_analysis/parser/parse_members.h>
#include <code_analysis/standard_library.h>

#include <algorithm>
#include <array>
#include <concepts>
#include <future>
#include <iterator>
#include <numeric>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace jvav {
    using namespace mamba;

    integer_flow::bounds integer_type_bounds(type_symbol type) {
        return { integer_limit(type, "min_value"), integer_limit(type, "max_value"), {} };
    }

    namespace {
        std::size_t end_of(source_span span) {
            return span.offset + span.length;
        }

        // Compatibility names and OS adapters stay available to explicit imports.
        // Offer the canonical filesystem declaration when adding a new import.
        bool compatibility_namespace(std::string_view space) {
            return std::ranges::any_of(library_roles::compatibility_aliases, [space](auto alias) { return alias.space == space; });
        }

        bool explicit_import_only(std::string_view space) {
            return compatibility_namespace(space) || space.starts_with(library_roles::adapter_prefix);
        }

        // Keep runtime entry points and shared implementation functions out
        // of suggestions. An application's own jvav_* API is ordinary code.
        bool library_implementation(std::string_view uri, std::string_view path) {
            if (!path.starts_with("std.")) return false;
            const auto name = short_name(path);
            return (name.starts_with("__") || name.starts_with("jvav_")) && uri.contains("/stdlib/");
        }

        // Leave fuzzy matching to the editor. Keep abbreviations such as "satadd"
        // for "saturating_add", but discard impossible matches before we
        // render signatures or build import edits.
        bool matches_completion(std::string_view name, std::string_view word) {
            if (word.size() > name.size()) return false;
            auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
            for (const auto c : name) {
                if (word.empty()) return true;
                if (lower(c) == lower(word.front())) word.remove_prefix(1);
            }
            return word.empty();
        }

        bool is_identifier(std::string_view spelling) {
            return std::visit([](const auto& tokens) {
                return tokens.kinds.size() == 1 && tokens.kinds.front() == token_kind::identifier;
            }, lex({ 0, spelling }));
        }

        token token_at_cursor(const lexed_chunk& line, std::size_t length) {
            return std::visit([&](const auto& columns) -> token {
                if (columns.kinds.empty() || columns.starts.back() + columns.lengths.back() != length)
                    return {token_kind::end_of_file, length, 0};
                return {columns.kinds.back(), columns.starts.back(), columns.lengths.back()};
            }, line);
        }

        // A trailing decimal point belongs to the float until a member name
        // follows it. Re-lex just the digits as they would appear in 1.abs().
        bound_expression integer_before_dot(std::string_view digits) {
            return std::visit([&](const auto& columns) -> bound_expression {
                if (columns.kinds.size() != 1) return {};
                const auto kind = columns.kinds.front();
                if (kind != token_kind::number && kind != token_kind::wide_number) return {};
                if (kind == token_kind::number && columns.integer_values.front() <= integer_limit(type_symbol::integer, "max_value")->magnitude)
                    return {type_symbol::integer, value_category::prvalue, static_cast<std::int32_t>(columns.integer_values.front())};
                return mamba::detail::bind_large_integer(digits);
            }, lex({0, digits}));
        }

        enum class type_site { none, ordinary, parameter };

        type_site type_annotation_at(const syntax_tree& tree, std::string_view text, std::size_t byte) {
            auto contains = [&](source_span span) {
                if (!span.offset && !span.length) return false;
                if (byte >= span.offset) return byte <= end_of(span);
                // A missing type is anchored at the following token, e.g.
                // the closing parenthesis in "fun foo(x:  )".
                return !span.length && span.offset <= text.size() && text.substr(byte, span.offset - byte).find_first_not_of(" \t\r\n") == text.npos;
            };
            for (const auto& node : tree.nodes) {
                if (node.span.offset > byte) continue;
                if (const auto* fn = std::get_if<function_declaration>(&node.value)) {
                    if (fn->return_type && contains(*fn->return_type)) return type_site::ordinary;
                    for (const auto& param : fn->parameters) {
                        if (param.inferred_type || !param.name.length) continue;
                        // Once parsed, the parameter access modifier precedes the type span.
                        // Keep its completion context while editing that token.
                        if (!param.reference && (param.borrow != borrow_kind::none || param.view_pack) &&
                            end_of(param.name) < byte && byte < param.type.offset) return type_site::parameter;
                        if (!contains(param.type)) continue;
                        return param.borrow == borrow_kind::none && !param.value_parameter ? type_site::parameter : type_site::ordinary;
                    }
                } else if (const auto* var = std::get_if<variable_declaration>(&node.value)) {
                    if (var->type && contains(*var->type)) return type_site::ordinary;
                } else if (const auto* alias = std::get_if<scalar_declaration>(&node.value)) {
                    if (contains(alias->base)) return type_site::ordinary;
                } else if (const auto* record = std::get_if<native_type_declaration>(&node.value); record && record->fields) {
                    for (const auto& field : *record->fields) if (contains(field.type)) return type_site::ordinary;
                }
            }
            return type_site::none;
        }

        bool in_loop_body(const syntax_tree& tree, std::size_t byte) {
            for (const auto& node : tree.nodes) {
                if (byte < node.span.offset || byte > end_of(node.span)) continue;
                if (std::holds_alternative<lambda_expression>(node.value)) return false;
                if (std::holds_alternative<while_statement>(node.value) || std::holds_alternative<do_while_statement>(node.value) ||
                    std::holds_alternative<for_statement>(node.value) || std::holds_alternative<pack_iteration>(node.value)) return true;
            }
            return false;
        }

        enum class keyword_site { statement, expression, condition, after_name, iteration };

        keyword_site keywords_at(const lexed_chunk& tokens, std::string_view line, std::size_t word_start, bool block) {
            return std::visit([&](const auto& columns) {
                using enum token_kind;
                using enum keyword_site;
                auto count = columns.kinds.size();
                if (count && columns.starts.back() == word_start) --count;
                if (!count) return statement;
                const auto previous = columns.kinds[count - 1];
                const auto before = count > 1 ? columns.kinds[count - 2] : bad_token;
                if (previous == identifier || previous == close_parenthesis || previous == close_bracket) {
                    // Skip a complete binding, including nested (x, [y]) patterns.
                    auto start = count - 1;
                    if (previous != identifier) {
                        unsigned depth = 1;
                        while (start && depth) {
                            const auto kind = columns.kinds[--start];
                            if (kind == close_parenthesis || kind == close_bracket) ++depth;
                            else if (kind == open_parenthesis || kind == open_bracket) --depth;
                        }
                    }
                    if (start >= 2 && columns.kinds[start - 1] == open_parenthesis) {
                        const auto lead = columns.kinds[start - 2];
                        if (lead == for_keyword) return iteration;
                        if (start >= 3 && columns.kinds[start - 3] == for_keyword &&
                            (lead == constexpr_keyword || (lead == identifier && line.substr(columns.starts[start - 2], columns.lengths[start - 2]) == "await"))) return iteration;
                    }
                    return after_name;
                }
                if (previous == if_keyword || previous == for_keyword) return condition;
                if (previous == unwrap) return after_name;
                if (previous == greater && before == minus) return statement;
                // In a body, '(' can also start the initializer of a for loop.
                // Outside it, the same punctuation can introduce parameters.
                if (block && ((previous == open_parenthesis && before != for_keyword) || previous == comma || previous == colon)) return expression;
                if (previous == open_parenthesis && (before == if_keyword || before == while_keyword)) return expression;
                if (mamba::detail::compound_operation(previous) != bad_token) return expression;
                switch (previous) {
                    case return_keyword: case throw_keyword: case discard_keyword: case unsafe_keyword: case equals: case while_keyword:
                    case plus: case minus: case star: case slash: case percent:
                    case shift_left: case shift_right: case hat: case ampersand: case token_kind::pipe:
                    case tilde: case bang: case coalesce: case double_ampersand: case double_pipe:
                    case double_equals: case bang_equals: case less: case greater: case less_equals: case greater_equals:
                        return expression;
                    default: return statement;
                }
            }, tokens);
        }

        bool in_safe_context(const syntax_tree& tree, std::size_t offset) {
            // The innermost node carries the parser's effective permission,
            // including when a closure resets the enclosing unsafe block.
            for (const auto& node : tree.nodes) {
                if (!node.span.length || offset < node.span.offset || offset >= end_of(node.span)) continue;
                if (node.unsafe_context || node.query) return false;
                if (std::holds_alternative<block_statement>(node.value) || std::holds_alternative<function_declaration>(node.value)) return true;
            }
            return false;
        }

        bool omit_implicit_result_bound(const compilation_context& context, const function_symbol& fn, const function_contracts& declared, const comparison_contract& condition) {
            const bool lower = condition.operation == token_kind::greater_equals;
            if ((!lower && condition.operation != token_kind::less_equals) ||
                !condition.postcondition || condition.guard || condition.when_result_true ||
                !std::holds_alternative<result_operand>(condition.left)) return false;
            const auto* limit = std::get_if<decimal_bound>(&condition.right);
            if (!limit) return false;

            // If the result just copies a narrower parameter, the displayed
            // equality already implies that parameter's machine bounds.
            const auto& returned = fn.inferred.returned_parameters;
            if (!returned.empty() && std::ranges::all_of(returned, [&](std::size_t i) {
                const auto type = std::get<parameter_symbol>(context[fn.parameters[i]].value).type;
                if (integer_width(type) >= integer_width(fn.return_type)) return false;
                const auto bounds = integer_type_bounds(type);
                return (lower ? bounds.lower : bounds.upper) == *limit;
            })) return true;

            // For a widened magnitude such as abs(int), show the sign guarantee
            // and leave the exact machine bound available to the compiler.
            if (lower || limit->negative) return false;
            const comparison_contract nonnegative{ true, result_operand{}, token_kind::greater_equals, decimal_bound{ 0, false } };
            if (!std::ranges::contains(fn.inferred.conditions, nonnegative) &&
                !std::ranges::contains(declared.conditions, nonnegative)) return false;
            return std::ranges::any_of(fn.parameters, [&](symbol_id id) {
                const auto type = std::get<parameter_symbol>(context[id].value).type;
                const auto width = integer_width(type);
                return !is_unsigned_integer(type) && width >= integer_width(type_symbol::integer) &&
                       width < integer_width(fn.return_type) && width <= 64 &&
                       limit->magnitude == (std::uint64_t{ 1 } << (width - 1));
            });
        }

        std::string memory_requirements(const compilation_context& context, const function_symbol& fn,
                                        const function_contracts& declared, bool analyzed) {
            const auto& requirements = analyzed && !fn.inferred.memory.empty() ? fn.inferred.memory : declared.memory;
            auto name = [&](std::size_t i) {
                return i < fn.parameters.size() ? context[fn.parameters[i]].name : std::string("?");
            };
            std::string text;
            bool disjoint = false;
            for (const auto& requirement : requirements) {
                text += text.empty() ? "\n    unsafe requires " : " && ";
                const auto access = requirement.access;
                text += requirement.other ? "disjoint(" : access == instruction_kind::aligned ? "__aligned(" :
                        access == instruction_kind::writable ? "__writable(" : "__readable(";
                text += name(requirement.pointer) + ", ";
                if (requirement.other) text += name(*requirement.other) + ", ";
                if (const auto* index = std::get_if<std::size_t>(&requirement.extent)) text += name(*index);
                else text += std::to_string(std::get<decimal_bound>(requirement.extent).magnitude);
                text += ')';
                if (access == instruction_kind::writable)
                    disjoint |= std::ranges::any_of(requirements, [&](const auto& other) {
                        return other.pointer != requirement.pointer && other.access != instruction_kind::aligned;
                    });
            }
            if (disjoint) text += "\n// writes must not overlap another argument's range";
            return text;
        }

        std::string result_relations(const compilation_context& context, const function_symbol& fn) {
            const auto& summary = fn.inferred;
            auto name = [&](std::size_t i) { return context[fn.parameters[i]].name; };
            auto type = [&](std::size_t i) { return std::get<parameter_symbol>(context[fn.parameters[i]].value).type; };
            std::string text;
            if (const auto& form = summary.linear) {
                auto expression = name(form->parameter);
                if (type(form->parameter) != form->arithmetic_type)
                    expression = "(" + expression + " as " + context.declarations.spelling(form->arithmetic_type) + ")";
                if (form->coefficient == -1) expression = "-" + expression;
                else if (form->coefficient != 1) expression += " * " + std::to_string(form->coefficient);
                if (form->offset < 0) expression += " - " + std::to_string(form->offset).substr(1);
                if (form->offset > 0) expression += " + " + std::to_string(form->offset);
                text += "\n    ensures result == " + expression;
            }
            if (summary.returned_parameters.size() > 1) {
                text += "\n    ensures ";
                for (auto i : summary.returned_parameters) {
                    if (i != summary.returned_parameters.front()) text += " || ";
                    text += "result == " + name(i);
                }
            }
            if (const auto& length = summary.length) {
                auto extent = [](type_symbol t) { return is_text(t) ? ".size()" : ".length"; };
                const auto term = std::string("result") + extent(fn.return_type);
                if (length->minimum == length->maximum) {
                    text += "\n    ensures " + term + " == " + std::to_string(length->minimum);
                } else {
                    if (length->minimum > 0)
                        text += "\n    ensures " + term + " >= " + std::to_string(length->minimum);
                    if (length->maximum) {
                        text += length->minimum > 0 ? " && " : "\n    ensures ";
                        text += term + " <= " + std::to_string(*length->maximum);
                    }
                }
                if (const auto i = length->parameter)
                    text += "\n    ensures " + term + (length->equal ? " == " : " <= ") + name(*i) + extent(type(*i));
            }
            return text;
        }

        bool continuation(unsigned char byte) {
            return (byte & 0xc0) == 0x80;
        }

        // A semantic token covers only the final identifier, even if a
        // namespace qualifier spans multiple lines.
        source_span last_identifier(source_span span, std::string_view text) {
            const auto path = span.text(text);
            const auto dot = path.rfind('.');
            if (dot == path.npos) return span;
            const auto start = path.find_first_not_of(" \t\r\n", dot + 1);
            if (start == path.npos) return { end_of(span), 0 };
            return { span.offset + start, span.length - start };
        }

        // Indices and bits in the semantic token legend below.
        enum token_type { function, parameter_name, variable, type_name, enum_name, enumerator, comment, property, number, type_parameter, keyword, operator_token, method_name, class_name, struct_name, interface_name, namespace_name, decorator };
        enum token_modifier { declaration = 1, read_only = 2, static_member = 4, abstract_member = 8, async_member = 16 };

        token_type category(const symbol& item) {
            if (std::holds_alternative<function_symbol>(item.value)) return function;
            if (std::holds_alternative<parameter_symbol>(item.value)) return parameter_name;
            return variable;
        }

        const function_declaration* machine_body_at(const parse_result& syntax, std::string_view text, std::size_t byte) {
            if (syntax.machines.architectures.empty() && syntax.machines.instructions.empty()) return nullptr;
            const auto& tree = syntax.tree;
            for (const auto id : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto* fn = std::get_if<function_declaration>(&tree[id].value);
                if (!fn || fn->machine_target.empty() || !fn->body()) continue;
                const auto span = tree[*fn->body()].span;
                if (byte < span.offset || byte > end_of(span)) continue;
                if (byte < end_of(span) || !span.text(text).ends_with('}')) return fn;
            }
            return nullptr;
        }

        bool in_member_signature(const machine::architecture& arch, const syntax_tree& tree, std::string_view before_colon) {
            const auto colon = before_colon.size();
            if (colon < arch.span.offset) return false;
            for (const auto& hook : arch.hooks) {
                if (colon < hook.id.span.offset || colon >= end_of(hook.span)) continue;
                if (!hook.code.function) return true;
                const auto* body = std::get<function_declaration>(tree[*hook.code.function].value).body();
                return body && colon < tree[*body].span.offset;
            }
            if (arch.complete) return false;
            // A partially typed parameter can keep the entire hook out of the tree.
            const auto body = before_colon.substr(arch.span.offset);
            const auto pending = body.substr(body.find_last_of("{};") + 1);
            return pending.contains("fun ") || pending.contains("fun\t");
        }
    } // namespace

    json::object analysis::capabilities() {
        return {
            { "positionEncoding", "utf-16" },
            { "textDocumentSync", 2 },
            { "documentFormattingProvider", true },
            { "documentRangeFormattingProvider", true },
            { "documentOnTypeFormattingProvider", json::object{ { "firstTriggerCharacter", "}" }, { "moreTriggerCharacter", json::array{ "\n", "." } } } },
            { "foldingRangeProvider", true },
            { "selectionRangeProvider", true },
            { "documentHighlightProvider", true },
            { "typeDefinitionProvider", true },
            { "implementationProvider", true },
            { "workspaceSymbolProvider", true },
            { "callHierarchyProvider", true },
            { "typeHierarchyProvider", true },
            { "hoverProvider", true },
            { "definitionProvider", true },
            { "referencesProvider", true },
            { "documentSymbolProvider", true },
            { "completionProvider", json::object{ { "triggerCharacters", json::array{ "#", ":", ".", "_", " ", "(", "[", ",", "<", "\"", "/" } } } },
            { "inlayHintProvider", true },
            { "renameProvider", json::object{ { "prepareProvider", true } } },
            { "codeLensProvider", json::object{ { "resolveProvider", false } } },
            { "codeActionProvider", json::object{ { "codeActionKinds", json::array{ "quickfix", "refactor.rewrite", "refactor.extract", "source.fixAll.jvav" } } } },
            { "experimental", json::object{ { "templateExpansion", true }, { "analyzeFunction", true }, { "compareFunction", true }, { "previewFix", true } } },
            { "signatureHelpProvider", json::object{ { "triggerCharacters", json::array{ "<", ",", "(", "[", ":" } },
                                                     { "retriggerCharacters", json::array{ ">", ")", "]" } } } },
            { "semanticTokensProvider", json::object{
                { "legend", json::object{
                    { "tokenTypes", json::array{ "function", "parameter", "variable", "type", "enum", "enumMember", "comment", "property", "number", "typeParameter", "keyword", "operator", "method", "class", "struct", "interface", "namespace", "decorator" } },
                    { "tokenModifiers", json::array{ "declaration", "readonly", "static", "abstract", "async" } }
                } },
                { "range", true },
                { "full", json::object{ { "delta", true } } }
            } }
        };
    }

    analysis::analysis(const mamba::language_pack& language, purpose target)
        : preview(target == purpose::completion), instructions{ std::string_view(language(msg::diagnostic_language)) == "zh" },
          compilation(language, !preview, target), context(compilation.result()) {}

    std::span<const analysis::builtin_member> analysis::integer_type_members() {
        static constexpr builtin_member limits[] = {
            { "min_value", {}, "Gets the smallest value this integer type can represent." },
            { "max_value", {}, "Gets the largest value this integer type can represent." }
        };
        return limits;
    }

    const analysis::builtin_member* analysis::enum_name_property(std::size_t index, type_symbol receiver, std::optional<std::size_t> scalar) const {
        if (!context.declarations.has_enumerator_name(receiver) || context.declarations.field_owner(receiver, "name") != type_symbol::error) return nullptr;
        bool ambiguous = false;
        if (context.lookup_extension(context.files[index].scope, receiver, scalar, "$get$name", ambiguous) || ambiguous) return nullptr;
        static constexpr builtin_member property{"name", "string", "The identifier of the active enum case, without the enum type or payload."};
        return &property;
    }

    std::span<const analysis::builtin_member> analysis::builtin_members(type_symbol receiver) {
        if (receiver == type_symbol::exception_type) {
            static constexpr std::string_view descriptions[] = {
                "Fully qualified name of the exception member.",
                "Name of the original exception type.",
                "Name of the original exception member.",
                "Source of the numeric code, such as POSIX, Win32 or getaddrinfo. Without a code, yields the original type name.",
                "Numeric cause saved at failure. Zero means no code was saved. Interpret nonzero values in the reported domain.",
                "Looks up a saved cause on demand. Falls back to the library description or the exception name. May allocate.",
            };
            static_assert(std::size(descriptions) == std::size(exception_properties));
            static constexpr auto properties = [] {
                std::array<builtin_member, std::size(exception_properties)> members{};
                for (std::size_t i = 0; i < members.size(); ++i) {
                    const auto name = exception_properties[i];
                    members[i] = {name, name == "code" ? "uintptr" : "string", descriptions[i]};
                }
                return members;
            }();
            return properties;
        }
        if (const auto kind = descriptor_kind(receiver)) return reflection_members(*kind);
        if (is_text(receiver)) {
            static constexpr auto members = [](std::string_view view) {
                std::array<builtin_member, std::size(text_members)> result{};
                for (std::size_t i = 0; i < result.size(); ++i) {
                    const auto& member = text_members[i];
                    result[i] = { member.name, member.result.empty() ? view : member.result, member.description, member.parameters };
                }
                return result;
            };
            static constexpr auto utf8 = members("string_view");
            static constexpr auto utf16 = members("string16_view");
            static constexpr auto utf32 = members("string32_view");
            if (owning_string(receiver) == type_symbol::string16) return utf16;
            if (owning_string(receiver) == type_symbol::string32) return utf32;
            return utf8;
        }
        static constexpr builtin_member optional[] = {
            { "has_value", "bool", "Returns `true` when the outer optional contains a value. Reading this property does not unwrap the payload." }
        };
        static constexpr builtin_member array[] = {
            { "length", "int", "Gets the number of array elements. Valid indices start at zero and are less than `length`." }
        };
        static constexpr builtin_member fixed[] = {
            { "length", "usize", "Gets the number of elements in this inline array at compile time." }
        };
        static constexpr builtin_member reg[] = {
            { "encoding", "uint32", "Gets the instruction encoding of this register. Its index in a register array can differ from its encoding." }
        };
        static constexpr builtin_member operand[] = {
            { "bit_width", "int", "Gets the bit width of this integer component. A wide integer can span multiple components." },
            { "is_signed", "bool", "Indicates whether the original integer type is signed. All components share this value." },
            { "is_constant", "bool", "Indicates whether the integer value is known during instruction selection." },
            { "constant", "uint64", "Gets the constant bits of this operand. Check `is_constant` before reading them." },
            { "operation", "operation", "Identifies the operation that produced the operand. Compare it with a member of `std.intrinsic.operation`." },
            { "left", "operand", "Gets the left input of the binary operation that produced this operand." },
            { "right", "operand", "Gets the right input of the binary operation that produced this operand." },
            { "use_register", "operand", "Requires a specific physical register for this operand, as in `right.use_register(x0)`.", "(location: register)", type_symbol::register_value },
            { "use_register", "operand", "Lets the allocator choose a register from the specified array, as in `right.use_register(low)`.", "(registers: register[])", array_of(type_symbol::register_value) }
        };
        if (is_optional(receiver)) return optional;
        if (is_fixed_array(receiver)) return fixed;
        if (is_array_type(receiver)) return array;
        if (receiver == type_symbol::register_value) return reg;
        if (receiver == type_symbol::machine_operand) return operand;
        return {};
    }

    // Use the same signatures as completion and hover. These read-only pages
    // stay outside the compilation so they cannot shadow real declarations.
    const std::map<type_symbol, analysis::builtin_document>& analysis::builtin_documents() {
        static const auto pages = [] {
            std::map<type_symbol, builtin_document> result;
            auto add = [&](std::string_view name, type_symbol type, std::string_view receiver) {
                auto& page = result[type];
                page.uri = "jvav-stdlib:/builtins/" + std::string(name) + ".jvav";
                std::size_t line = 0;
                auto append_line = [&](std::string_view text) {
                    page.text.append(text).push_back('\n');
                    line += 1 + std::ranges::count(text, '\n');
                };
                append_line("// Built-in members of " + std::string(receiver));
                for (const auto& member : builtin_members(type)) {
                    append_line("");
                    append_line("/** " + std::string(member.description) + " */");
                    const auto prefix = (member.method() ? "fun " : "val ") + std::string(receiver) + ".";
                    page.ranges.emplace(&member, json::object{
                        { "start", json::object{ { "line", line }, { "character", prefix.size() } } },
                        { "end", json::object{ { "line", line }, { "character", prefix.size() + member.name.size() } } }
                    });
                    append_line(prefix + member.signature());
                }
            };
            for (const auto& [name, type] : builtin_types)
                if (is_text(type) && !result.contains(type)) add(name, type, name);
            // One page serves every type with the same built-in members.
            add("optional", optional_of(type_symbol::integer), "T?");
            add("array", array_of(type_symbol::integer), "T[]");
            add("fixed_array", fixed_array_of(type_symbol::integer, 1), "T[N]");
            return result;
        }();
        return pages;
    }

    std::optional<std::string_view> analysis::builtin_source(std::string_view uri) {
        for (const auto& [type, page] : builtin_documents()) {
            if (page.uri == uri) return page.text;
        }
        return std::nullopt;
    }

    std::optional<json::array> analysis::bound_tokens(std::size_t index) {
        // Closure lowering can still change the identities of captures.
        if (!context.files[index].closures.empty()) return {};
        index_names(index, index_declarations(index));
        for (const auto& name : files[index].names) {
            const auto* binding = std::get_if<binding_name>(&name.target);
            if (binding && !files[binding->file_index].locals.contains(binding->offset)) return {};
        }
        auto tokens = semantic_tokens(index);
        return std::move(tokens.at("data").as_array());
    }

    static std::string declaration_text(const syntax_tree& tree, std::string_view text, bool for_members);

    static std::optional<std::size_t> single_edit(std::span<const source_revision> revisions) {
        std::optional<std::size_t> edit;
        for (std::size_t i = 0; i < revisions.size(); ++i) {
            if (revisions[i].previous_index == i) continue;
            if (edit || revisions[i].previous_index) return {};
            edit = i;
        }
        return edit;
    }

    void analysis::update(const documents& inputs, std::string_view edited_uri, const token_consumer& on_tokens, const project_observer& observe, std::optional<std::size_t> completion_offset) {
        const bool cold = files.empty();
        std::vector<source_revision> revisions;
        mamba::c_header_calls c_calls;
        std::vector<file> next;
        next.reserve(inputs.size());
        revisions.reserve(inputs.size());
        bool changed = inputs.size() != files.size();
        if (changed) library_constants.reset();

        // Both lists are in URI order. Editor and disk snapshots can share
        // identical bytes even when opening or closing replaces the buffer.
        std::size_t old = 0;
        for (const auto& [uri, input] : inputs) {
            if (library_constants && files[next.size()].uri != uri) library_constants.reset();
            const auto& text = input.text();
            // Preindexed providers and preview dependencies can skip ordinary
            // bodies. Mamba still binds deduced results and constexpr functions.
            const bool dependency = preview ? (edited_uri.empty() ? uri.starts_with("jvav-stdlib:") : uri != edited_uri)
                                            : input.index_only && (input.signatures.target != 0 || !uri.starts_with("jvav-stdlib:"));
            if (uri == header_uri && text == headers.text) {
                c_calls = headers.calls;
                c_calls.file_index = revisions.size();
            }
            if (uri == objc_header_uri && text == objc_headers.text) c_calls.objc_binding_file = revisions.size();
            if (uri == cpp_header_uri && text == cpp_headers.text) c_calls.cpp_binding_file = revisions.size();
            while (old < files.size() && files[old].uri < uri) ++old;
            if (old < files.size() && files[old].uri == uri) {
                const auto index = old++;
                auto& prior = files[index];
                prior.conditional = bool(input.selected);
                if (prior.dependency == dependency && prior.module == input.project && prior.index_only == input.index_only && prior.link_imports == input.link_imports &&
                    prior.signatures.target == input.signatures.target && prior.signatures.constants.data() == input.signatures.constants.data() &&
                    prior.signatures.effects.data() == input.signatures.effects.data() &&
                    (prior.text == text || *prior.text == *text)) {
                    // Unchanged syntax and bindings still reference the original buffer.
                    revisions.push_back({ *prior.text, index, dependency, input.project, input.index_only && !input.link_imports, prior.text, input.signatures.static_imports_only, {}, input.signatures.effects });
                    next.push_back(std::move(prior));
                    continue;
                }
            }

            if (!input.signatures.constants.empty() || (next.size() < files.size() && !files[next.size()].signatures.constants.empty()))
                library_constants.reset();
            changed = true;
            revisions.push_back({ *text, std::nullopt, dependency, input.project, input.index_only && !input.link_imports, text, input.signatures.static_imports_only, {}, input.signatures.effects });
            if (cold && preview && uri == edited_uri) revisions.back().completion_offset = completion_offset;
            auto& source = next.emplace_back(file{ uri, text, {}, {}, {} });
            source.conditional = bool(input.selected);
            source.dependency = dependency;
            source.module = input.project;
            source.index_only = input.index_only;
            source.link_imports = input.link_imports;
            source.signatures = input.signatures;
            // Most generated declarations are ASCII. A reduction lets the
            // compiler check a whole vector of bytes at once.
            unsigned char bits = 0;
            for (unsigned char byte : *text) bits |= byte;
            if (bits < 0x80) continue;
            // A four-byte UTF-8 sequence contributes two UTF-16 units.
            for (std::size_t i = 1; i < text->size(); ++i) {
                if (continuation((*text)[i]) && static_cast<unsigned char>((*text)[i - 1]) < 0xf0) {
                    source.extra_bytes.push_back(i);
                }
            }
        }
        const auto edit = changed ? single_edit(revisions) : std::nullopt;
        std::optional<std::string> prior_declarations;
        decltype(rejected_extensions) exclusions;
        std::unique_ptr<member_probe> prior_probe;
        if (changed || context.c_calls != c_calls) {
            // A probe specializes generic functions against declarations.
            // An ordinary body edit preserves those declarations, including
            // the template bodies and constraints used by the probe.
            if (edit && !preview && files.size() == next.size() && context.c_calls == c_calls &&
                probe && !rejected_extensions.empty()) {
                const auto& prior = files[*edit];
                const auto& input = next[*edit];
                const auto& syntax = context.files[*edit].syntax;
                if (prior.uri == input.uri && prior.module == input.module && !prior.dependency && !input.dependency &&
                    !prior.index_only && !input.index_only && syntax.lexical.diagnostics.empty()) {
                    // A different receiver can replace the scratch compiler on
                    // every edit. Its budget limits instances, not the lifetime
                    // of these owned names. Trim to the latest session at capacity.
                    constexpr std::size_t retained_receivers = 32;
                    const bool trim = rejected_extensions.size() > retained_receivers;
                    std::erase_if(rejected_extensions, [&](const auto& entry) {
                        const auto& [index, key] = entry.first;
                        return index != *edit || key.empty() || key.contains('<') || key.contains('(') || (trim && !probe->receivers.contains(key));
                    });
                    if (!rejected_extensions.empty()) {
                        prior_declarations = declaration_text(syntax.tree, *prior.text, true);
                        exclusions.swap(rejected_extensions);
                    }
                }
            }
            // Take the session out of service until the new parse confirms
            // its inputs. A failed update must not leave a stale probe.
            if (probe && std::ranges::any_of(probe->sources, [&](std::size_t i) {
                    return i >= revisions.size() || revisions[i].previous_index != i;
                })) {
                if (prior_declarations) prior_probe = std::move(probe);
                else probe.reset();
            }
            rejected_extensions.clear();
        }
        files = std::move(next);
        const bool resuming = compilation.checks_pending();
        const bool rebind = changed || context.c_calls != c_calls || resuming;
        const bool deferred = std::ranges::contains(files, occurrence_state::superseded, &file::occurrences);
        if (!rebind && !deferred) return;
        diagnostic_sites.clear();
        auto publish_tokens = [&](std::size_t i) {
            index_names(i, index_declarations(i));
            auto tokens = semantic_tokens(i);
            on_tokens(files[i].uri, std::move(tokens.at("data").as_array()));
        };
        std::vector<std::size_t> rebound;
        bool superseded = false;
        if (rebind) rebound = compilation.update(revisions, c_calls, [&](std::size_t i) {
            // A single consumer cannot introduce templates or concepts.
            if (on_tokens) publish_tokens(i);
            if (resuming && observe.publish) observe.publish(project_phase::bound);
        }, [&] {
            completion_names.reset();
            index_templates();
            if ((cold || resuming || on_tokens) && observe.publish) superseded = !observe.publish(project_phase::bound);
            if (!on_tokens || superseded) return;
            // A new specialization can rebind many providers. Publish only
            // the edited source, never an occurrence from a previous ID space.
            if (edit && context.files[*edit].closures.empty()) publish_tokens(*edit);
        }, [&] { return superseded; });
        if (prior_declarations) {
            const auto& syntax = context.files[*edit].syntax;
            if (syntax.lexical.diagnostics.empty() && *prior_declarations == declaration_text(syntax.tree, *files[*edit].text, true)) {
                rejected_extensions.merge(exclusions);
                if (prior_probe) probe = std::move(prior_probe);
            }
        }
        // Keep the incremental bindings, but don't build an occurrence and
        // completion index for a revision the user has already replaced.
        // Track the debt on the file so moves and removals need no remapping.
        if (superseded || compilation.checks_pending() || (observe.publish && !observe.publish(project_phase::checked))) {
            for (const auto i : rebound) files[i].occurrences = occurrence_state::superseded;
            return;
        }
        if (deferred) {
            for (const auto i : rebound) files[i].occurrences = occurrence_state::current;
            for (std::size_t i = 0; i < files.size(); ++i)
                if (files[i].occurrences == occurrence_state::superseded) rebound.push_back(i);
        }
        receivers_ready = false;
        for (const auto i : rebound) {
            auto& source = files[i];
            source.completions.clear();
            const auto& unit = context.files[i];
            // Templates and concepts publish local bindings used from other
            // files. Ordinary providers need only the capture mappings until
            // a request actually reads their source occurrences.
            const bool provider = source.index_only || (source.signatures.target && source.uri.starts_with("jvav-stdlib:"));
            const bool lazy = provider && source.uri != edited_uri && unit.template_definitions.empty() &&
                unit.syntax.tree.concepts.empty() && unit.syntax.tree.interfaces.empty();
            source.occurrences = lazy ? occurrence_state::on_demand : occurrence_state::current;
        }
        index_occurrences(rebound, cold && !preview ? 6u : 4u, false, observe);
    }

    void analysis::index_occurrences(std::span<std::size_t> rebound, unsigned maximum_workers, bool include_providers, const project_observer& observe) const {
        // Generated headers and template providers can dominate a cold
        // project. Start the largest files first in both passes.
        const auto limit = std::min(maximum_workers, std::thread::hardware_concurrency());
        const auto jobs = rebound.size() >= 8 ? limit : 1u;
        if (jobs > 1) std::ranges::sort(rebound, std::greater{}, [&](std::size_t i) {
            const auto& unit = context.files[i];
            return unit.syntax.tree.nodes.size() + unit.symbols.size();
        });
        std::size_t focused = 0;
        if (jobs > 1 && observe.publish && !observe.editors.empty()) {
            const auto rest = std::ranges::stable_partition(rebound, [&](auto i) { return observe.editors.contains(files[i].uri); });
            focused = rest.begin() - rebound.begin();
        }
        const auto for_rebound = [&](std::size_t begin, std::size_t end, const auto& visit) {
            parallel_for_files(end - begin, jobs, [&](std::size_t slot) { visit(begin + slot); });
        };
        // Build once alongside occurrence indexing. Both jobs only read the
        // published declarations. Temporary completion probes stay lazy.
        std::future<void> names;
        if (!preview && !completion_names && jobs > 1)
            names = std::async(std::launch::async | std::launch::deferred, [this] { indexed_names(); });
        // A lookup can follow captures into another file. Publish all such
        // mappings before looking up any uses, including on a later request.
        std::vector<default_arguments> defaults(rebound.size());
        for_rebound(0, rebound.size(), [&](std::size_t j) {
            const auto i = rebound[j];
            defaults[j] = index_declarations(i, include_providers || files[i].occurrences == occurrence_state::current);
        });
        const auto resolve = [&](std::size_t j) {
            const auto i = rebound[j];
            if (!include_providers && files[i].occurrences == occurrence_state::on_demand) return;
            index_names(i, defaults[j]);
            files[i].occurrences = occurrence_state::current;
        };
        // Name resolution now has all cross-file capture mappings. Publish
        // editor diagnostics before walking the unopened providers.
        if (focused) {
            for_rebound(0, focused, resolve);
            if (!observe.publish(project_phase::editors_indexed)) {
                for (const auto i : rebound.subspan(focused)) files[i].occurrences = occurrence_state::superseded;
                if (names.valid()) names.get();
                return;
            }
        }
        for_rebound(focused, rebound.size(), resolve);
        if (names.valid()) names.get();
    }

    void analysis::index_templates() {
        record_templates.clear();
        scalar_templates.clear();
        concept_names.clear();
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto& unit = context.files[i];
            for (const auto& decl : unit.syntax.tree.concepts) if (decl.name.length && decl.condition)
                concept_names.emplace(qualify(unit.scope.name, decl.name.text(*files[i].text)), binding_name{ i, decl.name.offset });
            for (const auto& decl : unit.syntax.tree.interfaces) if (decl.structural && decl.name.length)
                concept_names.emplace(qualify(unit.scope.name, decl.name.text(*files[i].text)), binding_name{ i, decl.name.offset });
            for (const auto& [node, info] : unit.template_definitions) {
                if (info.primary != template_source{ i, node }) continue;
                const auto* record = std::get_if<native_type_declaration>(&definition(info.primary).value);
                if (record) record_templates.emplace(qualify(unit.scope.name, record->name.text(*files[i].text)), info.primary);
                else if (const auto* scalar = std::get_if<scalar_declaration>(&definition(info.primary).value))
                    scalar_templates.emplace(qualify(unit.scope.name, scalar->name.text(*files[i].text)), info.primary);
            }
        }
    }

    void analysis::index_receivers() const {
        if (receivers_ready) return;
        extensions.clear();
        dot_templates.clear();
        dot_functions.clear();
        by_first_parameter.clear();
        generic_receivers.clear();
        for (const auto& [key, id] : context.functions) {
            const auto& fn = context.function_syntax(id);
            if (fn.template_origin) continue;
            const auto& fun = std::get<function_symbol>(context[id].value);
            if (fn.extension && !fun.default_inputs) extensions.push_back(id);
            if (fn.owner.length || fn.is_lambda || fn.is_instruction) continue;
            index_dot_function(key, id);
            if (!fn.patterns.empty() && !fn.parameters.empty() && !fun.default_inputs) dot_templates.push_back(id);
        }
        receivers_ready = true;
    }

    std::shared_ptr<const json::object> analysis::completion_item(symbol_id id) const {
        const auto& symbol = context[id];
        const auto* fun = std::get_if<function_symbol>(&symbol.value);
        std::optional<function_effects> effects;
        if (fun) {
            const auto& fn = context.function_syntax(id);
            if (fn.is_lambda || fn.owner.length || fn.template_origin || fun->default_inputs || fn.contracts.file_private || fn.overloaded_operator != token_kind::bad_token) return {};
            if (const auto* indexed = indexed_signature(id)) {
                auto& cached = files[id.file_index].indexed_completions[indexed->offset];
                if (!cached) {
                    json::object item{{"label", short_name(symbol.name)}, {"kind", 3}, {"detail", indexed->compact}};
                    attach_function_documentation(item, id);
                    cached = std::make_shared<const json::object>(std::move(item));
                }
                return cached;
            }
            effects = function_effects{fun->inferred_pure, fun->inferred_noalloc, fun->inferred_isolated, fun->inferred_noreturn,
                                       fun->is_noexcept(), fun->mutable_receiver};
        }
        auto& entry = files[id.file_index].completions[id.index];
        if (entry.item && entry.effects == effects) return entry.item;
        json::object item{{"label", short_name(symbol.name)}, {"kind", fun ? 3 : 21}, {"detail", signature(id)}};
        if (fun) attach_function_documentation(item, id);
        else {
            const auto& var = std::get<variable_symbol>(symbol.value);
            attach_completion_documentation(item, id.file_index, definition({id.file_index, var.declaration.index}).span);
        }
        entry = {std::make_shared<const json::object>(std::move(item)), effects};
        return entry.item;
    }

    source_span analysis::operator_site(token_kind op, const call_expression& call, const syntax_tree& tree, std::string_view text) {
        const auto site = call.name;
        if (op == token_kind::call_operator) {
            if (site.text(text) == "(") return site;
            const auto open = text.find_first_not_of(" \t\r\n", end_of(site));
            if (open == text.npos || text[open] != '(') return {};
            return {open, 1};
        }
        // Implicit conversions and automatic dereferences reuse the entire
        // source operand. They must not hide its original binding.
        if (call.arguments.size() == 1) {
            const auto input = tree[call.arguments.front()].span;
            if (site.offset == input.offset && site.length == input.length) return {};
        }
        if (op == token_kind::conversion_operator) {
            const auto end = text.substr(0, site.offset).find_last_not_of(" \t\r\n") + 1;
            const auto prefix = text.substr(0, end);
            if (prefix.ends_with("as?")) return {end - 3, 3};
            if (prefix.ends_with("as")) return {end - 2, 2};
            return {};
        }
        return site;
    }

    void analysis::ensure_occurrences(std::size_t i) const {
        auto& state = files[i].occurrences;
        if (state != occurrence_state::on_demand) return;
        index_names(i, index_declarations(i));
        state = occurrence_state::current;
    }

    bool analysis::references_are_local(std::string_view uri, const json::value& position) const {
        const auto found = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (found == files.end() || found->uri != uri || found->index_only || found->occurrences != occurrence_state::current) return false;
        const std::size_t index = found - files.begin();
        const auto* name = found->name_at(byte_offset(index, position));
        return name && references_are_local(index, *name);
    }

    bool analysis::references_are_local(std::size_t index, const occurrence& name) const {
        // A block local and its captures cannot be referenced by another
        // source. File-level constants and named arguments can be.
        const auto* id = std::get_if<symbol_id>(&name.target);
        if (!id || id->file_index != index || !name.selections.empty() || !std::holds_alternative<variable_symbol>(context[*id].value)) return false;
        const auto scope = local_rename_scope(*id);
        return scope && scope->length < files[index].text->size();
    }

    void analysis::ensure_project_occurrences(const occurrence* query) const {
        const auto* single = query && query->selections.empty() ? &query->target : nullptr;
        const auto* scalar = single ? std::get_if<scalar_name>(single) : nullptr;
        std::string_view spelling;
        if (scalar) {
            const auto& name = context.declarations.scalars.at(scalar->index).name;
            if (!name.starts_with("cpp.")) spelling = short_name(name);
        }
        auto relevant = [&](std::size_t i) {
            if (spelling.empty() || files[i].text->contains(spelling)) return true;
            const auto& unit = context.files[i];
            // A call may carry an alias without spelling it. Check both
            // sources of expression_for, including compile-time results.
            return unit.syntax.has_errors() ||
                std::ranges::any_of(unit.expressions, [&](const auto& e) { return e && e->scalar == scalar->index; }) ||
                std::ranges::any_of(unit.evaluated.values, [&](const auto& e) { return e.second.scalar == scalar->index; });
        };
        std::vector<std::size_t> missing;
        for (std::size_t i = 0; i < files.size(); ++i)
            if (files[i].occurrences == occurrence_state::on_demand && relevant(i)) missing.push_back(i);
        if (!missing.empty()) index_occurrences(missing, 6, true);
    }

    analysis::default_arguments analysis::index_declarations(std::size_t i, bool collect_names) const {
        auto& names = files[i].names;
        auto& numbers = files[i].numbers;
        names.clear();
        files[i].locals.clear();
        numbers.clear();
        const auto& unit = context.files[i];
        auto& unresolved = files[i].unresolved_overloads;
        unresolved.clear();
        for (const auto& diagnostic : unit.binding_diagnostics) {
            if (diagnostic.candidates.empty()) continue;
            const auto candidate = diagnostic.candidates.front();
            const auto id = context.files[candidate.file_index].symbol_for({ candidate.node_index });
            if (!id || !std::holds_alternative<function_symbol>(context[*id].value)) continue;
            if (!context.function_overloads(*id).empty() || context.function_syntax(*id).interface_default || context.function_syntax(*id).method_template())
                unresolved.emplace(end_of(diagnostic.span), candidate);
        }
        // Default expressions are bound in generated bodies. Use the bound
        // copy for lookup, and point captures back to the source parameter.
        default_arguments default_nodes;
        auto& lambdas = files[i].lambda_nodes;
        lambdas.clear();
        auto& captures = files[i].capture_sources;
        captures.clear();
        // Large generated headers contribute mostly declarations. Reserve
        // their symbol slots together to avoid repeatedly moving occurrences.
        if (collect_names && unit.symbols.size() > unit.syntax.tree.nodes.size()) names.reserve(unit.symbols.size());
        for (const auto& [node, closure] : unit.closures) {
            lambdas.emplace(closure.function.index, node);
            for (const auto& capture : closure.captures) captures.emplace(capture.parameter.index, capture.source);
        }
        for (std::size_t j = 0; j < unit.symbols.size(); ++j) {
            // Unopened providers only publish capture mappings here. Their
            // local declarations are indexed on the first navigation request.
            if (!collect_names) {
                const auto* parameter = std::get_if<parameter_symbol>(&unit.symbols[j].value);
                if (!parameter || !parameter->default_function) continue;
            }
            if (const auto* fn = std::get_if<function_symbol>(&unit.symbols[j].value)) {
                if (fn->declaration.index > unit.syntax.tree.root.index) continue;
                const auto& declaration = std::get<function_declaration>(unit.syntax.tree[fn->declaration].value);
                if (declaration.is_lambda || (!declaration.extension && !declaration.accessor_name.empty()) || !declaration.machine_target.empty()) continue;
            } else if (const auto* param = std::get_if<parameter_symbol>(&unit.symbols[j].value)) {
                const auto& owner = std::get<function_symbol>(context[param->function].value);
                const auto& method = context.function_syntax(param->function);
                if (!method.accessor_name.empty() && unit.symbols[j].name_span.offset == method.name.offset) continue;
                if (hidden_local({i, j}) || captures.contains(j) || owner.default_inputs || method.template_origin) continue;
                if (const auto helper = param->default_function) {
                    const auto& fn = std::get<function_symbol>(context[*helper].value);
                    for (std::size_t n = 0; n < fn.parameters.size(); ++n)
                        captures.emplace(fn.parameters[n].index, owner.parameters[(*fn.default_inputs)[n]]);
                    if (!collect_names) continue;
                    const auto position = std::ranges::find(owner.parameters, j, &symbol_id::index) - owner.parameters.begin();
                    const auto& p = method.parameters[position];
                    const auto& tree = unit.syntax.tree;
                    const auto body = *context.function_syntax(*helper).body();
                    const auto result = std::get<block_statement>(tree[body].value).statements.front();
                    const auto root = *std::get<return_statement>(tree[result].value).expression;
                    for (std::size_t n = 0; n < p.default_nodes; ++n)
                        default_nodes.emplace(p.default_value->index - n, root.index - n);
                }
            } else if (const auto* var = std::get_if<variable_symbol>(&unit.symbols[j].value)) {
                if (var->declaration.index > unit.syntax.tree.root.index || hidden_local({i, j})) continue;
                if (const auto* local = std::get_if<variable_declaration>(&unit.syntax.tree[var->declaration].value); local && local->ignored_binding) continue;
            }
            const auto span = unit.symbols[j].name_span;
            if (collect_names && span.length) names.push_back({ span, symbol_id{ i, j }, true });
        }
        return default_nodes;
    }

    bool analysis::hidden_local(symbol_id id) const {
        const auto& symbol = context[id];
        if (symbol.is_implicit_local()) return true;
        // Inlining a trailing block rebinds its argument to an iteration local
        // and its captures to their sources. The old parameter slots remain.
        if (const auto* param = std::get_if<parameter_symbol>(&symbol.value))
            return context.function_syntax(param->function).is_lambda && !files[id.file_index].lambda_nodes.contains(param->function.index);
        const auto* var = std::get_if<variable_symbol>(&symbol.value);
        if (!var) return false;
        // In scan(val input: string) the writable argument slot spans
        // "val input". Only the binding introduced on success is visible.
        const auto& tree = context.files[id.file_index].syntax.tree;
        if (var->declaration.index >= tree.nodes.size()) return true;
        const auto* local = std::get_if<variable_declaration>(&tree[var->declaration].value);
        return local && local->argument_storage;
    }

    void analysis::index_names(std::size_t i, const default_arguments& default_nodes) const {
        auto& names = files[i].names;
        auto& numbers = files[i].numbers;
        const auto& unresolved = files[i].unresolved_overloads;
        const auto& unit = context.files[i];
        const std::string_view text = *files[i].text;
        const auto& declarations = context.declarations;
        auto machine_callee = [&](symbol_id id) {
            const auto& fn = context.function_syntax(id);
            auto key = context[id].name;
            for (const auto& arg : fn.parameters) key += ":" + arg.machine_type;
            return machine_name{ fn.machine_target, std::move(key), fn.is_instruction ? machine_kind::instruction : machine_kind::member };
        };
        auto index_target = [&](source_span receiver, source_span method) {
            names.push_back({ receiver, target_access::receiver, false });
            auto access = target_access::incomplete;
            if (method.text(text) == "supports") access = target_access::supports;
            if (method.text(text) == "choose") access = target_access::choose;
            names.push_back({ method, access, false });
        };
        auto index_member = [&](source_span span, type_symbol receiver, type_symbol argument = type_symbol::error) {
            if (receiver == type_symbol::reflection) return;
            if (span.text(text) == "name") {
                if (const auto* property = enum_name_property(i, receiver)) {
                    names.push_back({span, member_access{receiver, property}, false});
                    return;
                }
            }
            if (is_struct_pointer(receiver)) receiver = pointee(receiver);
            if (is_struct_type(receiver) || is_class_type(receiver)) {
                if (const auto field = find_field(receiver, span.text(text))) names.push_back({ span, *field, false });
                return;
            }
            if (is_machine_record(receiver)) {
                const auto& fields = context.record(receiver).syntax.fields;
                const auto found = std::ranges::find_if(fields, [&](const auto& field) { return field.id.text == span.text(text); });
                record_member member{ receiver, {} };
                if (found != fields.end()) member.index = found - fields.begin();
                names.push_back({ span, member, false });
                return;
            }
            const auto members = builtin_members(receiver);
            if (members.empty()) return;
            const auto found = std::ranges::find_if(members, [&](const builtin_member& member) {
                return member.name == span.text(text) && (argument == type_symbol::error || member.argument == argument);
            });
            names.push_back({ span, member_access{ receiver, found == members.end() ? nullptr : &*found }, false });
        };
        auto resolve_type = [&](source_span span, bool machine_scope) {
            const auto spelling = path_name(span.text(text));
            if (!machine_scope && spelling.find_first_of("<*[(?") != spelling.npos) {
                index_type_names(i, span);
                return;
            }
            const auto identifier = spelling.starts_with("bitint(") || spelling.starts_with("ubitint(")
                ? source_span{ span.offset, spelling.find('(') } : last_identifier(span, text);
            if (!identifier.length) return;
            if (const auto scalar = declarations.named_type(unit.scope, spelling)) {
                names.push_back({ identifier, scalar_name{ *scalar }, false });
                return;
            }
            bool ambiguous = false;
            const auto type = machine_scope && spelling == "operand" ? type_symbol::machine_operand : declarations.resolve(unit.scope, spelling, ambiguous);
            names.push_back({ identifier, type, false });
        };

        // A generated header often repeats the same type thousands of times.
        // Reuse only a single type reference within this file. Parameter
        // names in function types and literal bounds carry their own sites.
        struct type_site { std::size_t index, offset; };
        std::unordered_map<std::string_view, type_site> types;
        auto index_type = [&](source_span span, bool machine_scope = false) {
            if (machine_scope || unit.symbols.size() < 64) return resolve_type(span, machine_scope);
            const auto raw = span.text(text);
            if (const auto it = types.find(raw); it != types.end()) {
                const auto& prior = names[it->second.index];
                names.push_back({{span.offset + it->second.offset, prior.span.length}, prior.target, false});
                return;
            }
            const auto first = names.size(), literals = numbers.size();
            resolve_type(span, false);
            if (names.size() == first + 1 && numbers.size() == literals && !raw.contains(':'))
                types.emplace(raw, type_site{first, names.back().span.offset - span.offset});
        };

        auto index_static_owner = [&](source_span name, symbol_id target) {
            if (!context.function_syntax(target).is_static) return;
            const auto dot = name.text(text).rfind('.');
            if (dot != text.npos) index_type({ name.offset, dot });
        };
        auto index_integer_limit = [&](const qualified_name_expression& name) {
            const auto qualifier = path_name(name.qualifier.text(text));
            bool ambiguous = false;
            const auto type = declarations.resolve(unit.scope, qualifier, ambiguous);
            if (!integer_limit(type, "min_value") || declarations.scalar(unit.scope, qualifier)) return;
            const auto members = integer_type_members();
            const auto found = std::ranges::find(members, name.member.text(text), &builtin_member::name);
            names.push_back({ name.member, member_access{ type, found == members.end() ? nullptr : &*found }, false });
        };
        for (const auto& name : unit.syntax.integer_bound_names) {
            index_type(name.qualifier);
            index_integer_limit(name);
        }

        // Types and instructions have no ordinary symbol ID. Index them
        // alongside bindings so hover and semantic tokens use the same spans.
        const auto& nodes = unit.syntax.tree.nodes;
        // A folded query has no call node left in the executable tree.
        for (const auto& [id, original] : unit.syntax.tree.original_nodes) {
            const auto* query = std::get_if<call_expression>(&original.value);
            if (query && query->instruction == instruction_kind::literal_query)
                names.push_back({ query->name, instruction_use{ find_instruction("is_literal"), type_symbol::error }, false });
        }
        // Lowering a constant property moves the receiver to a synthetic
        // name after the root. Its source span still belongs to the user.
        for (const auto& [id, target] : unit.constant_references) {
            if (id <= unit.syntax.tree.root.index) continue;
            const auto& node = nodes[id];
            if (node.span.length && std::holds_alternative<name_expression>(node.value))
                names.push_back({ last_identifier(node.span, text), target, false });
        }
        auto source_symbol = [&](std::size_t index) {
            auto id = unit.binding_for({ index });
            if (id) return std::optional{ source_binding(*id) };
            return id;
        };
        for (std::size_t origin = 0; origin < unit.syntax.tree.root.index; ++origin) {
            const auto j = default_nodes.contains(origin) ? default_nodes.at(origin) : origin;
            const auto& syntax = nodes[j];
            const auto& value = syntax.value;
            if (const auto* query = std::get_if<unevaluated_expression>(&value); query && query->query != unevaluated_expression::nonthrowing) {
                const auto* entry = find_instruction(query->query == unevaluated_expression::prove ? "proveit" : "sayswho");
                names.push_back({ {syntax.span.offset, entry->label.size()}, instruction_use{ entry, type_symbol::error }, false });
            } else if (const auto constant = unit.constant_references.find(j); constant != unit.constant_references.end()) {
                names.push_back({ last_identifier(syntax.span, text), constant->second, false });
            } else if (const auto address = unit.function_addresses.find(j); address != unit.function_addresses.end()) {
                index_static_owner(syntax.span, address->second);
                names.push_back({ last_identifier(syntax.span, text), address->second, false });
            } else if (const auto* lambda = std::get_if<lambda_expression>(&value)) {
                const auto& decl = std::get<function_declaration>(nodes[lambda->declaration.index].value);
                if (decl.name.text(text) == "->") names.push_back({ decl.name, closure_site{ j }, false });
            } else if (const auto* layout = std::get_if<layout_expression>(&value)) {
                if (layout->type.length) index_type(layout->type);
                index_layout(i, j, *layout);
            } else if (const auto* sequence = std::get_if<assembly_expression>(&value)) {
                index_assembly(i, { j }, *sequence);
            } else if (const auto* literal = std::get_if<literal_expression>(&value)) {
                const auto type = type_of(*literal);
                // A synthesized zero can occupy the span of a whole output
                // declaration. Only written numeric literals start with a digit or dot.
                if (syntax.span.length && syntax.span.offset < text.size() && (type == type_symbol::integer || is_floating(type)) &&
                    std::string_view("0123456789.").contains(text[syntax.span.offset])) numbers.push_back(syntax.span);
            } else if (const auto* fun = std::get_if<function_declaration>(&value)) {
                for (const auto& contract : fun->contracts.ownership) {
                    if (contract.span.offset >= text.size()) continue;
                    const auto clause = contract.span.text(text);
                    const auto offset = clause.substr(0, clause.find('(')).find("dibs");
                    if (offset != clause.npos) names.push_back({ {contract.span.offset + offset, 4}, instruction_use{ find_instruction("dibs"), type_symbol::error }, false });
                }
                if (!fun->extension && !fun->accessor_name.empty()) continue;
                const bool machine_member = !fun->machine_target.empty() && !fun->is_instruction;
                for (const auto& param : fun->parameters) {
                    if (!param.type.length) continue;
                    const auto group = machine::lookup_register_array(context, fun->machine_target, param.machine_type);
                    if (group) names.push_back({ param.type, *group, false });
                    else if (const auto type = machine::lookup_record(context, fun->machine_target, param.machine_type); is_machine_record(type)) {
                        names.push_back({ param.type, type, false });
                    }
                    else index_type(param.type, machine_member);
                }
                if (fun->return_type) index_type(*fun->return_type, machine_member);
            } else if (const auto* var = std::get_if<variable_declaration>(&value)) {
                if (!var->type) continue;
                const auto id = source_symbol(j);
                const auto* bound = id ? std::get_if<variable_symbol>(&context[*id].value) : nullptr;
                if (bound && bound->type && is_machine_record(*bound->type)) names.push_back({ *var->type, *bound->type, false });
                else index_type(*var->type, bound && bound->type == type_symbol::machine_operand);
            } else if (const auto* unary = std::get_if<unary_expression>(&value)) {
                if (unary->operation == token_kind::open_parenthesis) index_type(unary->operator_span);
                if (unary->operation == token_kind::open_bracket) {
                    static constexpr layout_builtin selection{ "[]", "x[i] / x[a..b] / x[a..<b]", "Bit zero is the least significant bit. A single index selects a bool. The upper bound is included with `..` and excluded with `..<`." };
                    const auto* bound = unit.expression_for({ j });
                    if (bound && bound->operation && bound->operation->bit_projection())
                        names.push_back({ unary->operator_span, layout_site{ &selection, j }, false });
                }
                if (unary->operation == token_kind::dot) {
                    const auto* operand = unit.expression_for(unary->operand);
                    const auto* bound = unit.expression_for({ j });
                    if (bound && bound->operation && bound->operation->operation == token_kind::enum_member_name &&
                        unary->operand.index > unit.syntax.tree.root.index && !unit.constant_references.contains(unary->operand.index)) {
                        const auto& input = unit.syntax.tree[unary->operand];
                        if (std::holds_alternative<name_expression>(input.value) && input.span.length) {
                            if (const auto target = source_symbol(unary->operand.index)) names.push_back({input.span, *target, false});
                        }
                    }
                    if (bound && !bound->operation && is_enum_type(bound->type)) {
                        index_type(unit.syntax.tree[unary->operand].span);
                        if (const auto* ordinal = std::get_if<std::int32_t>(&bound->constant))
                            names.push_back({ unary->operator_span, enum_member{ bound->type, static_cast<std::size_t>(*ordinal) }, false });
                    } else if (operand && !unary->binding_arity) {
                        // In [x] the single written name declares the local.
                        // In [x: left] the field and local have distinct sites.
                        const auto* local = unary->named_binding && j + 1 < nodes.size()
                            ? std::get_if<variable_declaration>(&nodes[j + 1].value) : nullptr;
                        if (!local || local->name.offset != unary->operator_span.offset)
                            index_member(unary->operator_span, operand->type);
                    }
                }
            } else if (const auto* decl = std::get_if<scalar_declaration>(&value)) {
                if (const auto scalar = declarations.named_type(unit.scope, decl->name.text(text)))
                    names.push_back({ decl->name, scalar_name{ *scalar }, true });
                index_type(decl->base);
            } else if (const auto* decl = std::get_if<native_type_declaration>(&value)) {
                for (auto base : decl->interfaces) index_type_names(i, base);
                if (decl->is_union || decl->alignment || decl->packing) index_layout_modifiers(i, syntax.span, decl->name);
                auto receiver = type_symbol::error;
                if (decl->patterns.empty()) {
                    const auto found = declarations.types.find(qualify(unit.scope.name, decl->local_name(text)));
                    if (found != declarations.types.end() && is_native_type(found->second)) {
                        const auto& entry = declarations.native_definition(found->second);
                        if (entry.file_index == i && entry.node_index == j) receiver = found->second;
                        else if (decl->forward_declaration() && is_struct_type(found->second) && !entry.is_union && entry.name == found->first)
                            names.push_back({ decl->name, found->second, false });
                    }
                }
                if (decl->fields) {
                    for (std::size_t k = 0; k < decl->fields->size(); ++k) {
                        const auto& field = decl->fields->at(k);
                        if (std::ranges::any_of(decl->properties, [&](const auto& p) { return p.member.name.offset == field.name.offset; })) continue;
                        if (field.name.length) names.push_back({ field.name, field_name{ { i, j }, k, receiver }, true });
                        index_type(field.type);
                    }
                    for (std::size_t k = 0; k < decl->properties.size(); ++k) {
                        const auto& property = decl->properties[k];
                        names.push_back({ property.member.name, field_name{ { i, j }, k, receiver, false, true }, true });
                        if (property.member.type.length) index_type(property.member.type);
                        if (property.getter.length) names.push_back({ property.getter, layout_site{ &getter, {} }, false });
                        if (property.setter.length) names.push_back({ property.setter, layout_site{ &setter, {} }, false });
                    }
                    for (std::size_t k = 0; k < decl->mapped_fields.size(); ++k) {
                        const auto& mapped = decl->mapped_fields[k];
                        if (mapped.member.name.length) names.push_back({ mapped.member.name, field_name{ { i, j }, k, receiver, true }, true });
                        names.push_back({ mapped.at, layout_site{ &field_mapping, {} }, false });
                        if (mapped.member.type.length) index_type(mapped.member.type);
                        const auto backing = std::ranges::find_if(*decl->fields, [&](const auto& field) { return field.name.text(text) == mapped.storage.text(text); });
                        if (backing != decl->fields->end()) {
                            const auto slot = static_cast<std::size_t>(backing - decl->fields->begin());
                            names.push_back({ mapped.storage, field_name{ { i, j }, slot, receiver }, false });
                            if (receiver == type_symbol::error || mapped.selectors.empty()) continue;
                            const auto& fields = declarations.native_definition(receiver).mapped_fields;
                            const auto entry = std::ranges::find(fields, k, &mapped_field::declaration);
                            if (entry == fields.end()) continue;
                            for (std::size_t p = 0; p < entry->path.size(); ++p) {
                                if (const auto* part = std::get_if<source_span>(&mapped.selectors[p]))
                                    index_member(*part, entry->path[p].owner);
                            }
                        }
                    }
                }
                if (!decl->patterns.empty()) names.push_back({ decl->name, template_source{ i, j }, true });
                else if (receiver != type_symbol::error) names.push_back({ decl->name, receiver, true });
            } else if (const auto* decl = std::get_if<enum_declaration>(&value)) {
                const auto found = declarations.types.find(qualify(unit.scope.name, decl->name.text(text)));
                if (found == declarations.types.end()) continue;
                const auto type = found->second;
                if (!is_enum_type(type)) continue;
                const auto& definition = declarations.definition(type);
                if (definition.file_index != i || definition.node_index != j) continue;
                names.push_back({ decl->name, type, true });
                for (std::size_t k = 0; k < decl->members.size(); ++k) {
                    names.push_back({ decl->members[k], enum_member{ type, k }, true });
                }
            } else if (const auto* name = std::get_if<qualified_name_expression>(&value)) {
                if (name->backing) {
                    if (syntax.span.offset != name->member.offset && syntax.span.text(text) == "field")
                        names.push_back({ syntax.span, layout_site{ &property_storage, {} }, false });
                    continue;
                }
                if (const auto target = source_symbol(j)) {
                    names.push_back({ name->qualifier, *target, false });
                    const auto& symbol = context[*target].value;
                    if (const auto* var = std::get_if<variable_symbol>(&symbol); var && var->type) {
                        index_member(name->member, *var->type);
                    } else if (const auto* parameter = std::get_if<parameter_symbol>(&symbol)) {
                        if (is_enum_type(parameter->type) || is_native_type(parameter->type) || is_struct_pointer(parameter->type) || is_machine_record(parameter->type) ||
                            !builtin_members(parameter->type).empty()) {
                            index_member(name->member, parameter->type);
                            continue;
                        }
                        const auto& fn = context.function_syntax(parameter->function);
                        const auto& parameters = std::get<function_symbol>(context[parameter->function].value).parameters;
                        const auto position = std::ranges::find(parameters, *target) - parameters.begin();
                        if (machine::lookup_register_array(context, fn.machine_target, fn.parameters[position].machine_type)) {
                            index_member(name->member, type_symbol::register_value);
                        }
                    }
                    continue;
                }
                if (name->qualifier.text(text) == "target" && machine_body_at(unit.syntax, text, name->dot_offset)) {
                    index_target(name->qualifier, name->member);
                    continue;
                }
                const auto* bound = unit.expression_for({ j });
                if (name->path_prefix && (!bound || !is_enum_type(bound->type))) continue;
                if (!name->contextual_enum()) {
                    index_type(name->qualifier);
                    index_integer_limit(*name);
                }
                if (!bound || !is_enum_type(bound->type)) continue;
                if (const auto* ordinal = std::get_if<std::int32_t>(&bound->constant)) {
                    names.push_back({ name->member, enum_member{ bound->type, static_cast<std::size_t>(*ordinal) }, false });
                }
            } else {
                const auto* call = std::get_if<call_expression>(&value);
                if (!call && !std::holds_alternative<name_expression>(value)) continue;
                if (call && (call->is_range_argument() || (call->iteration_call && call->name.text(text) == "for"))) continue;
                if (call && (call->protocol_member == "$get" || call->protocol_member == "$set") && !call->arguments.empty()) {
                    const auto input = call->arguments.front();
                    if (const auto id = source_symbol(j); id && std::holds_alternative<function_symbol>(context[*id].value) && context.function_syntax(*id).extension)
                        names.push_back({ call->name, *id, false });
                    else if (const auto* receiver = unit.expression_for(input)) index_member(call->name, receiver->type);
                    if (input.index > unit.syntax.tree.root.index && unit.syntax.tree[input].span.length)
                        if (const auto id = unit.symbol_for(input)) names.push_back({ unit.syntax.tree[input].span, *id, false });
                    continue;
                }
                if (call && call->invoke_value) {
                    // Binding resolves name?.(...) to a value call. Synthesized
                    // receivers lie outside the source traversal.
                    const auto callee = call->arguments.front();
                    if (callee.index > unit.syntax.tree.root.index) {
                        const auto* unwrap = std::get_if<unary_expression>(&nodes[callee.index].value);
                        if (unwrap && (unwrap->operation == token_kind::safe_unwrap || unwrap->operation == token_kind::unwrap)) {
                            const auto input = unwrap->operand;
                            if (const auto target = source_symbol(input.index))
                                names.push_back({ call->name, *target, false, {}, true });
                            else if (const auto* field = std::get_if<unary_expression>(&nodes[input.index].value)) {
                                if (const auto* receiver = unit.expression_for(field->operand))
                                    index_member(field->operator_span, receiver->type);
                            }
                        }
                    }
                    continue;
                }
                if (call && text_instruction(call->instruction)) {
                    if (call->instruction == instruction_kind::text_construct) index_type(call->name);
                    else if (const auto* receiver = unit.expression_for(call->arguments.front())) index_member(call->name, receiver->type);
                    continue;
                }
                if (call && (call->instruction == instruction_kind::supports || call->instruction == instruction_kind::choose)) {
                    index_target({ call->name.offset, std::string_view("target").size() }, last_identifier(call->name, text));
                    continue;
                }
                if (call && call->instruction == instruction_kind::use_register && !call->arguments.empty()) {
                    const auto* operand = unit.expression_for(call->arguments.front());
                    const auto* argument = call->arguments.size() > 1 ? unit.expression_for(call->arguments[1]) : nullptr;
                    if (operand && operand->type == type_symbol::machine_operand) index_member(call->name, operand->type, argument ? argument->type : type_symbol::error);
                    continue;
                }
                const auto span = call ? last_identifier(call->name, text) : syntax.span;
                if (!span.length) continue;
                if (call && unit.instruction_calls.contains(j)) {
                    const auto& ins = context.instruction_syntax(unit.instruction_calls.at(j).form);
                    machine_name callee{ ins.target.text, machine::signature(ins), machine_kind::instruction };
                    names.push_back({ span, instruction_site{ std::move(callee), j }, false });
                    continue;
                }
                const auto target = source_symbol(j);
                if (target && hidden_local(*target)) continue;
                if (call && !target) {
                    if (unresolved.contains(end_of(span))) continue;
                    if (auto indirect = indirect_target(i, j, *call)) {
                        names.push_back({ span, *indirect, false, {}, context.declarations.callable_type(binding_type(*indirect)) != type_symbol::error });
                        continue;
                    }
                }
                if (target) {
                    if (call && std::holds_alternative<function_symbol>(context[*target].value)) {
                        const auto op = context.function_syntax(*target).overloaded_operator;
                        if (op != token_kind::bad_token) {
                            const auto site = operator_site(op, *call, unit.syntax.tree, text);
                            if (site.length) {
                                if (op == token_kind::conversion_operator) index_type(call->name);
                                names.push_back({site, *target, false});
                            }
                            continue;
                        }
                    }
                    if (call && !call->labels.empty()) {
                        const auto params = label_parameters(*target);
                        call->for_each_bound_label([&](source_span label, std::size_t position) {
                            if (position < params.size()) names.push_back({ label, params[position], false });
                        });
                    }
                    if (call) index_static_owner(call->name, *target);
                    if (call && !context.function_syntax(*target).machine_target.empty()) {
                        const auto overloads = unit.machine_overloads.find(j);
                        if (overloads == unit.machine_overloads.end() || overloads->second.size() < 2) {
                            names.push_back({ span, machine_callee(*target), false });
                        } else {
                            machine_overloads candidates;
                            for (const auto id : overloads->second) candidates.push_back(machine_callee(id));
                            names.push_back({ span, std::move(candidates), false });
                        }
                        continue;
                    }
                    names.push_back({ span, *target, false });
                    continue;
                }
                if (const auto* ref = std::get_if<name_expression>(&value); ref && ref->template_argument) {
                    index_type_names(i, span);
                    continue;
                }
                if (call) {
                    const auto* bound = unit.expression_for({ j });
                    if (bound && bound->scalar) {
                        names.push_back({ span, scalar_name{ *bound->scalar }, false });
                        continue;
                    }
                    // Field-wise construction has no callee symbol. Named
                    // arguments still refer to the corresponding fields.
                    if (bound && is_native_type(bound->type) && !call->assemble_fields) {
                        const auto& entry = declarations.native_definition(bound->type);
                        if (!entry.enum_owner.empty()) {
                            const auto dot = call->name.text(text).rfind('.');
                            if (dot != text.npos) index_type({call->name.offset, dot});
                        }
                        call->for_each_bound_label([&](source_span label, std::size_t position) {
                            if (position < entry.fields.size())
                                names.push_back({label, field_name{{entry.file_index, entry.node_index}, position, bound->type}, false});
                        });
                    }
                    if (const auto it = unit.record_constructors.find(j); it != unit.record_constructors.end()) {
                        names.push_back({ span, it->second, false });
                        continue;
                    }
                    if (bound && (is_machine_record(bound->type) || is_struct_type(bound->type) || is_class_type(bound->type))) {
                        names.push_back({ span, bound->type, false });
                        continue;
                    }
                    if (call->method) {
                        const auto* receiver = unit.expression_for(call->arguments.front());
                        bool ambiguous = false;
                        if (receiver) {
                            const auto id = context.lookup_extension(unit.scope, receiver->type, receiver->scalar, call->name.text(text), ambiguous);
                            if (id && context.function_overloads(*id).empty())
                                names.push_back({ span, *id, false });
                        }
                        continue;
                    }
                    // Failed deduction still leaves a navigable primary.
                    if (const auto primary = lookup_template(i, path_name(call->name.text(text)))) {
                        if (const auto id = context.files[primary->file_index].symbol_for({ primary->node_index }))
                            names.push_back({ span, *id, false });
                        else names.push_back({ span, *primary, false });
                        continue;
                    }
                }
                const auto spelling = span.text(text);
                if (!spelling.starts_with("__") && !(call && (call->instruction == instruction_kind::literal_query || call->instruction == instruction_kind::assume || call->instruction == instruction_kind::exclusive))) continue;
                const auto* entry = find_instruction(spelling);
                if (!entry) continue;
                const auto* operand = call && !call->arguments.empty() ? unit.expression_for(call->arguments.front()) : nullptr;
                names.push_back({ span, instruction_use{ entry, operand ? operand->type : type_symbol::error }, false });
            }
        }
        for (const auto& arch : unit.syntax.machines.architectures) {
            names.push_back({ arch.id.span, machine_name{ arch.id.text, {}, machine_kind::architecture }, true });
            for (const auto& structure : arch.records) {
                const auto type = machine::lookup_record(context, arch.id.text, structure.id.text);
                if (!is_machine_record(type)) continue;
                const auto& record = context.record(type);
                if (record.file_index != i || record.syntax.id.span.offset != structure.id.span.offset) continue;
                names.push_back({ structure.id.span, type, true });
                for (std::size_t k = 0; k < structure.fields.size(); ++k) {
                    const auto& field = structure.fields[k];
                    names.push_back({ field.id.span, record_member{ type, k }, true });
                    const auto array = machine::lookup_register_array(context, arch.id.text, field.type.text);
                    if (array) names.push_back({ field.type.span, *array, false });
                    else index_type(field.type.span);
                }
            }
            for (const auto& space : arch.spaces) {
                if (space.id.text != "program" && space.id.text != "data" && space.id.text != "stack") continue;
                names.push_back({ space.id.span, machine_name{ arch.id.text, space.id.text, machine_kind::address_space }, true });
                if (!space.type.text.empty()) index_type(space.type.span);
            }
            for (const auto& reg : arch.registers) {
                if (!reg.alias) continue;
                const auto& base = reg.alias->parent;
                const auto parent = std::ranges::find_if(arch.registers, [&](const auto& item) { return item.id.text == base.text; });
                if (parent == arch.registers.end()) continue;
                if (const auto id = unit.symbol_for(parent->declaration)) names.push_back({ base.span, *id, false });
            }
            if (arch.base) names.push_back({ arch.base->span, machine_name{ arch.base->text, {}, machine_kind::architecture }, false });
            for (const auto& hook : arch.hooks) {
                names.push_back({ hook.id.span, machine_name{ arch.id.text, machine::signature(hook), machine_kind::member }, true });
                if (hook.code.function) continue;
                // A contract has a signature but no function body or parameter symbols.
                for (const auto& param : hook.parameters) {
                    names.push_back({ param.id.span, contract_parameter{ std::string(param.type.span.text(text)) }, true });
                    if (param.type.text == "operand") index_type(param.type.span, true);
                }
                if (hook.result) index_type(hook.result->span, true);
            }
        }
        for (const auto& ins : unit.syntax.machines.instructions) {
            names.push_back({ ins.target.span, machine_name{ ins.target.text, {}, machine_kind::architecture }, false });
            names.push_back({ ins.id.span, machine_name{ ins.target.text, machine::signature(ins), machine_kind::instruction }, true });
            index_instruction_commands(i, ins);
            for (const auto& action : ins.stack) index_type(action.type.span);
        }
        index_templates(i);
        index_selections(i);
        index_reflection(i);
        for (const auto& use : unit.syntax.tree.annotations) {
            const auto& call = std::get<call_expression>(unit.syntax.tree[use.invocation].value);
            index_type(call.name);
        }
        // Keep the call site over a synthesized read of its closure at the
        // same offset. Emit at most one semantic token per identifier.
        // Generated constructors and instantiated bodies can reuse the name
        // span of a user-written type, field or method.
        auto priority = [&](const occurrence& name) {
            const auto* id = std::get_if<symbol_id>(&name.target);
            const bool declared_member = name.declaration && (std::holds_alternative<field_name>(name.target) ||
                std::holds_alternative<template_source>(name.target) ||
                (id && std::holds_alternative<function_symbol>(context[*id].value) && context.function_syntax(*id).constructor == constructor_kind::none));
            return std::pair{!declared_member, !name.indirect_call};
        };
        // Sort offsets instead of moving whole occurrences (including their
        // overload lists) on every comparison. Later entries win equal ties.
        struct site { std::size_t offset, index; };
        std::vector<site> order;
        order.reserve(names.size());
        for (std::size_t j = 0; j < names.size(); ++j)
            if (names[j].span.length) order.push_back({names[j].span.offset, j});
        std::ranges::sort(order, [&](site left, site right) {
            if (left.offset != right.offset) return left.offset < right.offset;
            const auto a = priority(names[left.index]), b = priority(names[right.index]);
            return a == b ? left.index > right.index : a < b;
        });
        const auto end = std::ranges::unique(order, {}, &site::offset).begin();
        std::vector<occurrence> selected;
        selected.reserve(end - order.begin());
        for (auto it = order.begin(); it != end; ++it) selected.push_back(std::move(names[it->index]));
        names.swap(selected);
        std::ranges::sort(numbers, {}, &source_span::offset);
        const auto repeated = std::ranges::unique(numbers, {}, &source_span::offset);
        numbers.erase(repeated.begin(), repeated.end());
        // Index only source expressions. Instantiated copies share their source positions.
        auto& sites = files[i].hint_sites;
        sites.clear();
        for (std::size_t j = 0; j < unit.syntax.tree.root.index; ++j) {
            const auto& node = nodes[j];
            if (node.query) sites.push_back({ node.span, { j }, hint_kind::constraint });
            if (const auto* call = std::get_if<call_expression>(&node.value)) {
                const auto anchor = last_identifier(call->name, text);
                const auto id = unit.symbol_for({ j });
                if (id) {
                    if (call->template_arguments.size() < call_template_arguments(*id).size())
                        sites.push_back({ anchor, { j }, hint_kind::arguments });
                }
                const auto* value = unit.expression_for({ j });
                if (value && !std::holds_alternative<std::monostate>(value->constant) &&
                    (id || unit.evaluated.values.contains(j)))
                    sites.push_back({ anchor, { j }, hint_kind::result });
            } else if (const auto* var = std::get_if<variable_declaration>(&node.value); var && var->requires_constant) {
                const auto& expr = nodes[var->initializer.index];
                if (!std::holds_alternative<call_expression>(expr.value) && !std::holds_alternative<literal_expression>(expr.value))
                    sites.push_back({ var->name, var->initializer, hint_kind::result });
            }
            const auto* loop = std::get_if<pack_iteration>(&nodes[j].value);
            if (!loop) continue;
            const auto* pack = files[i].name_at(loop->pack.offset);
            if (!pack) continue;
            std::size_t offset;
            if (const auto* id = std::get_if<symbol_id>(&pack->target)) offset = context[*id].name_span.offset;
            else if (const auto* binding = std::get_if<binding_name>(&pack->target)) offset = binding->offset;
            else continue;
            auto& types = files[i].parameter_types;
            if (types.contains(offset)) types[loop->element.offset] = types.at(offset);
        }
    }

    std::size_t analysis::file::utf16_offset(std::size_t byte) const {
        const auto next = std::ranges::lower_bound(extra_bytes, byte);
        return byte - (next - extra_bytes.begin());
    }

    static std::size_t byte_at(std::string_view text, std::span<const std::size_t> starts, const json::value& position) {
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

    void analysis::apply_changes(std::string& text, const json::array& changes) {
        for (const auto& edit : changes) {
            const auto replacement = std::string_view(edit.at("text").as_string());
            const auto* range = edit.as_object().if_contains("range");
            if (!range) {
                text.assign(replacement);
                continue;
            }
            std::vector<std::size_t> starts{0};
            const auto last = range->at("end").at("line").to_number<std::size_t>();
            while (starts.size() <= last) {
                const auto newline = text.find_first_of("\r\n", starts.back());
                if (newline == text.npos) break;
                starts.push_back(newline + (std::string_view(text).substr(newline).starts_with("\r\n") ? 2 : 1));
            }
            const auto begin = byte_at(text, starts, range->at("start"));
            const auto end = byte_at(text, starts, range->at("end"));
            if (end < begin) throw std::invalid_argument("Reversed edit range");
            text.replace(begin, end - begin, replacement);
        }
    }

    std::size_t analysis::byte_offset(std::size_t index, const json::value& position) const {
        return byte_at(*files[index].text, context.files[index].syntax.lexical.line_starts, position);
    }

    std::string_view analysis::text_before_cursor(std::string_view text, const json::value& params) {
        const auto& position = params.at("position");
        std::vector<std::size_t> starts{0};
        const auto line = position.at("line").to_number<std::size_t>();
        while (starts.size() <= line) {
            const auto newline = text.find_first_of("\r\n", starts.back());
            if (newline == text.npos) return {};
            starts.push_back(newline + (text.substr(newline).starts_with("\r\n") ? 2 : 1));
        }
        return text.substr(0, byte_at(text, starts, position));
    }

    std::string analysis::preview_prefix(std::string_view text, const json::value& params) {
        const auto prefix = text_before_cursor(text, params);
        const auto word = prefix.substr(prefix.find_last_not_of(identifier_characters) + 1);
        if (word.size() < 2 || word.starts_with("__") || !is_identifier(word) ||
            prefix.substr(0, prefix.size() - word.size()).ends_with("::")) return {};
        return std::string(word);
    }

    std::optional<std::string> analysis::preview_qualifier(std::string_view text, const json::value& params) {
        const auto prefix = text_before_cursor(text, params);
        const auto before = prefix.substr(0, prefix.find_last_not_of(identifier_characters) + 1);
        const auto dot = before.find_last_not_of(" \r\n\t");
        if (dot == before.npos || before[dot] != '.') return {};
        const auto receiver = before.substr(0, dot);
        if (receiver.ends_with("()")) {
            const auto method = qualifier_before_dot(receiver.substr(0, receiver.size() - 2));
            if (method.contains('.') && !native_namespace(method)) return std::string(method) + "()";
        }
        const auto path = qualifier_before_dot(receiver);
        if (native_namespace(path)) return {};
        return std::string(path);
    }

    void analysis::select_member_sources(documents& inputs, const std::string& uri, std::string_view qualifier) {
        // A dot names a receiver or a namespace. Binding unrelated modules
        // just to discover their namespace names dominates a cold request.
        preview_namespaces.clear();
        for (const auto& [path, input] : inputs) {
            if (!input.index->scope.name.empty()) preview_namespaces.insert(input.index->scope.name);
        }
        const auto& current = inputs.at(uri).index->scope;
        std::set<std::string_view> modules{current.name};
        const auto prefix = std::string(qualifier) + ".";
        const auto child = preview_namespaces.lower_bound(prefix);
        const bool qualified = preview_namespaces.contains(qualifier) || (child != preview_namespaces.end() && child->starts_with(prefix));
        if (qualified) modules.insert(qualifier);
        // A local named like a namespace wins. If that spelling also occurs
        // on its own, include the providers for either interpretation and
        // let the binder decide. A false match only costs extra work.
        const auto may_be_local = [&] {
            const std::string_view text = *inputs.at(uri).text();
            for (auto pos = text.find(qualifier); pos != text.npos; pos = text.find(qualifier, pos + qualifier.size())) {
                const auto next = text.find_first_not_of(" \r\n\t", pos + qualifier.size());
                if (next == text.npos || text[next] != '.') return true;
            }
            return false;
        };
        if (!qualified || (!qualifier.empty() && !qualifier.contains('.') && may_be_local())) {
            modules.insert(current.imports.begin(), current.imports.end());
            for (const auto& [path, input] : inputs) {
                const auto& index = *input.index;
                if (index.open_receiver || (index.extensions && !path.starts_with("jvav-stdlib:"))) modules.insert(index.scope.name);
            }
        }
        // Follow imports for types mentioned in signatures. An implementation
        // file deep in the bundled library need not be bound just to expose
        // a record, type alias or concept from another file in its module.
        std::set<std::string_view> types;
        auto needed = [&](const auto& path, const source_index& index) {
            if (modules.contains(index.scope.name)) return true;
            if (!types.contains(index.scope.name)) return false;
            return index.declares_types || index.extensions || !path.starts_with("jvav-stdlib:");
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& [path, input] : inputs) {
                if (!needed(path, *input.index) || (qualified && path == uri)) continue;
                const auto& scope = input.index->scope;
                for (const auto& name : scope.imports) changed |= types.insert(name).second;
            }
        }
        std::erase_if(inputs, [&](const auto& entry) { return !needed(entry.first, *entry.second.index); });
    }

    bool analysis::select_preview_sources(documents& inputs, const std::string& uri, std::string_view prefix) {
        preview_namespaces.clear();
        if (prefix.empty()) return false;
        const auto& current = *inputs.at(uri).text();
        // Only an incomplete list may use this filter. Widening a prefix on
        // backspace can expose thousands of auto-imports at once. Rank simple
        // function declarations before binding their bodies, using the same
        // length and label order as append_matches. Keep all ties and exact
        // matches, visible namespaces and files with other kinds of matches.
        using rank = std::tuple<bool, std::size_t, std::string_view>;
        std::set<rank> first;
        std::vector<std::pair<documents::iterator, rank>> candidates;
        documents system_types;
        for (auto it = inputs.begin(); it != inputs.end();) {
            const auto file = it++;
            if (file->first == uri) continue;
            const auto& index = *file->second.index;
            if (index.declares_types && index.scope.name.starts_with(mamba::library_roles::system_prefix))
                system_types.insert(*file);
            // The binding view omits independent sysroot constants. Keep
            // their catalog available even during the first project preview.
            const auto& catalog = file->second.signatures;
            if (!catalog.constants.empty() && catalog.original.contains(prefix)) continue;
            const std::string_view text = *file->second.text();
            if (!text.contains(prefix)) {
                inputs.erase(file);
                continue;
            }
            const auto space = source_namespace(text);
            if (space.empty() || current.contains(space)) continue;
            std::optional<rank> best;
            bool keep = false;
            std::visit([&](const auto& tokens) {
                for (std::size_t i = 0; i < tokens.kinds.size(); ++i) {
                    if (tokens.kinds[i] != token_kind::identifier) continue;
                    const auto name = text.substr(tokens.starts[i], tokens.lengths[i]);
                    if (!name.contains(prefix)) continue;
                    if (!i || tokens.kinds[i - 1] != token_kind::function_keyword || !name.starts_with(prefix) || name == prefix) {
                        keep = true;
                        break;
                    }
                    const rank order{file->first.starts_with("jvav-stdlib:"), name.size(), name};
                    if (!best || order < *best) best = order;
                    first.insert(order);
                    if (first.size() > import_limit) first.erase(std::prev(first.end()));
                }
            }, lex({0, text}));
            if (keep) continue;
            if (best) candidates.emplace_back(file, *best);
            else inputs.erase(file);
        }
        bool clipped = false;
        for (const auto& [file, best] : candidates) {
            if (best <= *first.rbegin()) continue;
            inputs.erase(file);
            clipped = true;
        }
        // A matching header may rely on aliases whose names do not contain
        // the prefix (for example CreateFileW uses DWORD and HANDLE).
        std::set<std::string_view> needed;
        for (const auto& [path, input] : inputs) {
            const auto& scope = input.index->scope;
            if (scope.name.starts_with(mamba::library_roles::system_prefix)) needed.insert(scope.imports.begin(), scope.imports.end());
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& [path, input] : system_types) {
                const auto& scope = input.index->scope;
                if (!needed.contains(scope.name) || !inputs.emplace(path, input).second) continue;
                for (const auto& name : scope.imports) changed |= needed.insert(name).second;
            }
        }
        return clipped;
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
        if (const auto* origin = header_at(index, span)) {
            const auto position = [&](std::size_t delta) {
                return json::object{{"line", origin->line}, {"character", origin->character + delta}};
            };
            return {{"uri", origin->uri}, {"range", json::object{{"start", position(0)}, {"end", position(origin->length)}}}};
        }
        return { { "uri", files[index].uri }, { "range", range(index, span) } };
    }

    json::array analysis::compiler_diagnostics(std::size_t index) const {
        json::array result;
        const std::string_view text = *files[index].text;
        if (!headers.error.empty() || !cpp_headers.error.empty() || !objc_headers.error.empty()) {
            const auto tokens = lex_directives(text);
            for (std::size_t i = 2; i < tokens.kinds.size(); ++i) {
                if (tokens.kinds[i - 2] != token_kind::import_keyword || tokens.kinds[i] != token_kind::string_literal) continue;
                const auto kind = text.substr(tokens.starts[i - 1], tokens.lengths[i - 1]);
                if (kind != "C" && kind != "cpp" && kind != "objc") continue;
                const auto& cache = header_for(kind);
                if (cache.error.empty()) continue;
                result.push_back(json::object{{"range", range(index, {tokens.starts[i], tokens.lengths[i]})},
                    {"message", cache.error}, {"source", "Jvav"}, {"severity", 1}});
            }
        }
        for (const auto& issue : cpp_errors) {
            if (issue.file != index) continue;
            result.push_back(json::object{{"range", range(index, {issue.offset, issue.length})},
                {"message", issue.message}, {"source", "Jvav"}, {"severity", 1}});
        }
        auto publish = [&](std::size_t owner, diagnostic_view view, const binding_diagnostic* binding) {
            auto [span, message, severity] = view;
            if (owner == index && std::ranges::any_of(cpp_errors, [&](const auto& issue) {
                return issue.file == index && issue.offset == span.offset;
            })) return;
            json::array related;
            std::string explanation;
            if (binding) {
                for (const auto& note : binding->notes)
                    related.push_back(json::object{ { "location", location(owner, note.span) }, { "message", note.message } });
            }
            if (binding && binding->has_context()) {
                auto detail = explain_template(context, owner, *binding,
                    [&](std::size_t file) -> std::string_view { return *files[file].text; });
                if (detail.primary && detail.primary->file_index == index) {
                    span = detail.primary->span;
                } else if (binding->custom_assertion && detail.primary) {
                    return;
                } else if (owner != index) {
                    if (!detail.caller || detail.caller->file_index != index) return;
                    related.push_back(json::object{ { "location", location(owner, span) }, { "message", message } });
                    span = detail.caller->call;
                }
                explanation = std::move(detail.message);
                message = explanation;
                for (const auto& note : detail.related) {
                    related.push_back(json::object{ { "location", location(note.file_index, note.span) },
                        { "message", note.message } });
                }
            }
            // Underline each Unicode character just once, including both halves
            // of a surrogate pair, even when the lexer reports individual bytes.
            if (span.offset < text.size() && continuation(text[span.offset])) return;
            while (end_of(span) < text.size() && continuation(text[end_of(span)])) ++span.length;
            json::object diagnostic{
                { "range", range(index, span) }, { "message", message }, { "source", "Jvav" },
                { "severity", severity == diagnostic_severity::error ? 1 : severity == diagnostic_severity::information ? 3 : 2 }
            };
            if (!binding) diagnostic["code"] = severity == diagnostic_severity::error ? "syntax" : "reserved-identifier";
            if (binding && owner == index) {
                const auto code = diagnostic_code(*binding);
                if (!code.empty()) diagnostic["code"] = code;
                if (code == "unreachable") diagnostic["tags"] = json::array{1};
            }
            if (!related.empty()) diagnostic["relatedInformation"] = std::move(related);
            result.push_back(std::move(diagnostic));
        };
        const auto redundant = redundant_unreachable(context.files[index]);
        for (const auto& item : detailed_diagnostics_for(context.files[index])) {
            if (!redundant.contains(item.binding)) publish(index, item.diagnostic, item.binding);
        }
        for (std::size_t i = 0; i < context.files.size(); ++i) {
            if (i == index) continue;
            for (const auto& item : context.files[i].binding_diagnostics) {
                if ((item.instance || item.argument) && item.severity == diagnostic_severity::error)
                    publish(i, { item.span, item.message, item.severity }, &item);
            }
        }
        return result;
    }

    const analysis::occurrence* analysis::file::name_at(std::size_t byte) const {
        const auto next = std::ranges::upper_bound(names, byte, {}, [](const auto& name) { return name.span.offset; });
        if (next == names.begin()) return nullptr;
        const auto& name = *std::prev(next);
        return byte <= end_of(name.span) ? &name : nullptr;
    }

    type_symbol analysis::file::bound_type(source_span span) const {
        const auto* base = name_at(span.offset);
        if (!base || base->span.offset != span.offset || base->span.length != span.length || !base->selections.empty()) return type_symbol::error;
        const auto* type = std::get_if<type_symbol>(&base->target);
        return type ? *type : type_symbol::error;
    }

    analysis::call_context analysis::file::call_at(std::size_t open) const {
        if (open == std::string_view::npos || text->at(open) != '(') return call_context::ordinary;
        const auto end = std::string_view(*text).substr(0, open).find_last_not_of(" \t\r\n");
        const auto* name = end != std::string_view::npos ? name_at(end) : nullptr;
        if (!name) return call_context::ordinary;
        const auto* target = std::get_if<target_access>(&name->target);
        if (target && *target == target_access::supports) return call_context::feature_query;
        const auto* access = std::get_if<member_access>(&name->target);
        if (access && access->receiver == type_symbol::machine_operand && name->span.text(*text) == "use_register") return call_context::register_request;
        return call_context::ordinary;
    }

    std::string analysis::result_sources_clause(symbol_id id) const {
        const auto& declaration = context.function_syntax(id);
        std::string result;
        const auto& origins = declaration.contracts.result_sources;
        if (!origins.parameters.empty()) {
            auto parameter_name = [&](std::size_t i) -> std::string_view {
                if (declaration.has_receiver() && !i) return "this";
                if (i >= declaration.parameters.size()) return {};
                return declaration.parameters[i].name.text(*files[id.file_index].text);
            };
            result += " ensures result from ";
            if (origins.parameters.size() > 1) result += '(';
            if (origins.condition) result += std::string(parameter_name(*origins.condition)) + " ? ";
            for (std::size_t i = 0; i < origins.parameters.size(); ++i) {
                if (i) result += origins.condition ? " : " : ", ";
                result += parameter_name(origins.parameters[i]);
            }
            if (origins.parameters.size() > 1) result += ')';
        }
        return result;
    }

    const library_signature* analysis::indexed_signature(symbol_id id) const {
        const auto& file = files[id.file_index];
        if (!file.index_only || file.signatures.entries.empty()) return nullptr;
        const auto& fn = context.function_syntax(id);
        if (fn.template_origin || std::get<function_symbol>(context[id].value).default_inputs) return nullptr;
        const auto entries = file.signatures.entries;
        auto it = std::ranges::lower_bound(entries, fn.name.offset, {}, &library_signature::offset);
        // A targetless file can have different signatures per platform.
        // Match its completion page before taking a secondary variant.
        const auto preferred = file.signatures.target & -file.signatures.target;
        const library_signature* fallback = nullptr;
        for (; it != entries.end() && it->offset == fn.name.offset; ++it) {
            if (!(it->targets & file.signatures.target) || it->name != fn.name.text(*file.text)) continue;
            if (it->targets & preferred) return &*it;
            if (!fallback) fallback = &*it;
        }
        return fallback;
    }

    static std::size_t member_count(std::span<const exception_value> boundaries) {
        std::size_t count = 0;
        for (std::size_t i = 0; i < boundaries.size(); i += 2)
            count += boundaries[i + 1].ordinal - boundaries[i].ordinal;
        return count;
    }

    static std::string exception_list(const compilation_context& context, const namespace_scope& scope, exception_domain values, std::string_view separator, bool expand) {
        std::string result;
        auto append = [&](std::string_view text) {
            if (!result.empty()) result += separator;
            result += text;
        };
        // A complement stays open even in expanded mode. List only exclusions.
        const bool excluded = values.complement;
        values.complement = false;
        if (!expand) {
            while (!values.empty()) {
                auto best = context.error_sets.end();
                std::size_t size = 0;
                for (auto it = context.error_sets.begin(); it != context.error_sets.end(); ++it) {
                    const auto count = member_count(it->second.boundaries);
                    if (count <= size || !it->second.without(values).empty()) continue;
                    bool ambiguous = false;
                    if (scope.lookup(context.error_sets, short_name(it->first), ambiguous) != it || ambiguous) continue;
                    best = it;
                    size = count;
                }
                if (best == context.error_sets.end()) break;
                append(best->first);
                values = values.without(best->second);
            }
        }
        std::span<const exception_value> rest = values.boundaries;
        while (!rest.empty()) {
            const auto type = rest.front().type;
            std::size_t end = 2;
            while (end < rest.size() && rest[end].type == type) end += 2;
            const auto group = rest.first(end);
            rest = rest.subspan(end);
            const auto count = member_count(group);
            if (!expand && is_enum_type(type) && count > 1) {
                const auto& definition = context.declarations.definition(type);
                if (count == definition.members.size()) {
                    append(definition.name);
                    continue;
                }
                if (count > 3) {
                    append(definition.name + " { " + std::to_string(count) + "/" + std::to_string(definition.members.size()) + " }");
                    continue;
                }
            }
            for (std::size_t i = 0; i < end; i += 2)
                for (auto value = group[i]; value.ordinal < group[i + 1].ordinal; ++value.ordinal)
                    append(exception_name(context, value));
        }
        if (!excluded) return result;
        return result.empty() ? "exception" : "exception except (" + result + ")";
    }

    std::string analysis::signature(symbol_id id, signature_format format, const proof::report* facts, bool expand_exceptions) const {
        const auto& item = context[id];
        auto display_type = [&](type_symbol type, std::optional<source_span> annotation) {
            // A declaration preview may omit the module defining a named type.
            // Prefer its explicit spelling until the full binder resolves it.
            if (preview && type == type_symbol::error && annotation)
                return std::string(annotation->text(*files[id.file_index].text));
            if (const auto callable = context.declarations.callable_type(type); callable != type_symbol::error) type = callable;
            if (annotation && is_pointer(type) && read_only_pointer(path_name(annotation->text(*files[id.file_index].text))))
                return context.declarations.spelling(type) + " view";
            // Preserve the spelling chosen by the author even though aliases
            // have no separate identity in the bound signature.
            if (annotation && is_function_pointer(type)) {
                const auto written = annotation->text(*files[id.file_index].text);
                if (written.contains("->")) {
                    // A template can bind (T) -> T as (int) -> int. Keep the
                    // source's parameter names only if the type still agrees.
                    bool ambiguous = false;
                    if (context.declarations.resolve(context.files[id.file_index].scope, path_name(written), ambiguous) == type)
                        return std::string(written);
                    return context.declarations.spelling(type);
                }
            }
            if (annotation && !context.declarations.scalars.empty()) {
                auto name = path_name(annotation->text(*files[id.file_index].text));
                const auto entry = context.declarations.named_type(context.files[id.file_index].scope, name);
                if (entry && context.declarations.scalars[*entry].kind == scalar_kind::alias) return name;
            }
            if (item.scalar) return context.declarations.scalars[*item.scalar].name;
            return is_machine_record(type) ? context.record(type).syntax.id.text : context.declarations.spelling(type);
        };
        if (const auto* fun = std::get_if<function_symbol>(&item.value)) {
            std::string result;
            const auto& declaration = context.function_syntax(id);
            if (declaration.extension && !declaration.accessor_name.empty()) {
                const auto& text = *files[id.file_index].text;
                const auto type = declaration.return_type ? std::string(declaration.return_type->text(text)) : display_type(fun->return_type, {});
                return "val " + std::string(declaration.owner.text(text)) + "." + std::string(declaration.name.text(text)) + ": " + type;
            }
            const bool dot_call = format == signature_format::dot_call && !declaration.parameters.empty();
            if (format == signature_format::compact || format == signature_format::outline || dot_call) {
                if (const auto* entry = indexed_signature(id))
                    return std::string(dot_call && !entry->dot.empty() ? entry->dot : entry->compact);
            }
            const bool primitive = declaration.primitive || (!declaration.owner.length && !declaration.is_lambda &&
                context.declarations.primitive_namespaces.contains(context.files[id.file_index].scope.name));
            if (!declaration.patterns.empty() && declaration.constructor == constructor_kind::none) {
                auto header = template_header({ id.file_index, fun->declaration.index });
                if (dot_call) {
                    const auto& first = declaration.parameters.front();
                    const auto& tree = context.files[id.file_index].syntax.tree;
                    const auto start = tree[fun->declaration].span.offset;
                    const auto open = header.rfind('(', first.name.offset - start);
                    const auto last = first.default_value ? tree[*first.default_value].span : first.inferred_type ? first.name : first.type;
                    const auto delimiter = header.find_first_of(",)", end_of(last) - start);
                    if (open < delimiter && delimiter != header.npos) {
                        const auto next = header[delimiter] == ',' ? header.find_first_not_of(" \t\r\n", delimiter + 1) : delimiter;
                        if (next != header.npos) header.erase(open + 1, next - open - 1);
                        if (!first.inferred_type && declaration.name.offset >= start && declaration.name.offset - start < open)
                            header.insert(declaration.name.offset - start, std::string(first.type.text(*files[id.file_index].text)) + ".");
                    }
                }
                if (primitive) header.insert(0, "[primitive] ");
                return header;
            }
            const bool analyzed = !preview && format != signature_format::declaration && !declaration.external() && declaration.body() && context.files[id.file_index].flow_for(fun->declaration);
            if (declaration.contracts.file_private) result = "private ";
            else if (declaration.visibility != member_visibility::public_) result = std::string(visibility_spelling(declaration.visibility)) + " ";
            if (primitive) result.insert(0, "[primitive] ");
            if (declaration.modifiers.final_) result += "final ";
            if (declaration.modifiers.abstract) result += "abstract ";
            if (declaration.modifiers.override_) result += "override ";
            else if (declaration.modifiers.virtual_) result += "virtual ";
            if (const auto* external = declaration.external()) {
                result += "extern ";
                result += external->abi_name.text(*files[id.file_index].text);
                if (external->imported) {
                    result += external->dynamic() ? " dynamic import" : " import";
                    if (external->optional()) result += '?';
                    result += " \"" + external->imported->library + "!";
                    result += context.external_name(id);
                    result += '"';
                }
                result += ' ';
            } else if (declaration.declared_pure || (analyzed && fun->inferred_pure)) {
                result += "pure ";
            }
            if (declaration.evaluation == evaluation_policy::constant_capable) result += "constexpr ";
            if (declaration.evaluation == evaluation_policy::immediate) result += "consteval ";
            if (declaration.inlining == inline_policy::preferred) result += "inline ";
            if (declaration.inlining == inline_policy::required) result += "forceinline ";
            if (declaration.asynchronous) result += "async ";
            if (declaration.contracts.constant_time) result += "constant_time ";
            if (declaration.contracts.noalloc || (analyzed && fun->inferred_noalloc)) result += "noalloc ";
            if (declaration.contracts.isolated || (analyzed && fun->inferred_isolated)) result += "isolated ";
            if (declaration.contracts.noreturn || (analyzed && fun->inferred_noreturn)) result += "noreturn ";
            if (declaration.contracts.nodiscard) result += "nodiscard ";
            if (declaration.unsafe_call) result += "unsafe ";
            if (declaration.naked) result += "naked ";
            if (declaration.declared_noexcept || (analyzed && fun->is_noexcept())) result += "noexcept ";
            const bool cpp = files[id.file_index].uri == cpp_header_uri;
            const bool constructor = (cpp && declaration.is_static) || declaration.constructor != constructor_kind::none;
            if (declaration.explicit_conversion) result += "explicit ";
            if (declaration.destructor) result += '~';
            else if (!constructor) {
                if (declaration.is_static && declaration.overloaded_operator == token_kind::bad_token) result += "static ";
                else if (declaration.has_receiver() && !declaration.extension && !cpp) result += fun->mutable_receiver ? "mut " : "view ";
                if (declaration.overloaded_operator == token_kind::bad_token) result += "fun ";
                else if (declaration.overloaded_operator != token_kind::conversion_operator) result += "operator ";
            }
            const auto arguments = call_template_arguments(id);
            const auto& instances = context.files[id.file_index].function_arguments;
            const auto instance = instances.find(id.index);
            const bool owner_instance = declaration.has_receiver() && instance != instances.end() && instance->second.size() > arguments.size();
            if ((declaration.extension || dot_call || (owner_instance && format == signature_format::hover)) && !fun->parameters.empty()) {
                const auto& receiver = context[fun->parameters.front()];
                result += receiver.scalar ? context.declarations.scalars[*receiver.scalar].name :
                    context.declarations.spelling(std::get<parameter_symbol>(receiver.value).type);
                result += ".";
            }
            const auto name = constructor ? declaration.owner_name(*files[id.file_index].text) : std::string(declaration.name.text(*files[id.file_index].text));
            if (!(cpp && declaration.has_receiver()) && !arguments.empty() && (!declaration.template_origin || !abbreviated_template({ id.file_index, declaration.template_origin->index })))
                result += instance_name(name, arguments);
            else result += cpp ? cpp_import_spelling(name) : std::string(name);
            result += '(';
            const std::size_t first = declaration.has_receiver() || dot_call ? 1 : 0;
            for (auto i = first; i < fun->parameters.size(); ++i) {
                if (i != first) result += ", ";
                result += signature(fun->parameters[i]);
            }
            if (fun->c_variadic) result += ", ...";
            result += ')';
            if ((!constructor && !declaration.destructor) || cpp) {
                result += ": ";
                if (declaration.result_reference != borrow_kind::none) result += declaration.result_reference == borrow_kind::mut ? "mut ref " : "ref ";
                const auto produced = context.declarations.deferred_result(fun->return_type);
                if (produced != type_symbol::error) result += "defer " + display_type(produced, declaration.deferred_result);
                else result += display_type(fun->return_type, declaration.return_type);
            }
            // Completion and parameter hints have little room. Keep contracts
            // and the transitive exception set available in hover and proofs.
            if (!facts && format != signature_format::hover && format != signature_format::outline)
                return hover_type_names(std::move(result));
            result += result_sources_clause(id);
            if (const auto& batch = declaration.contracts.batch) {
                const auto& text = *files[id.file_index].text;
                result += "\n    batch_for(" + std::string(batch->operation.text(text)) + ", " + std::string(batch->factory.text(text)) + ")";
            }
            if (declaration.contracts.accepts_all) result += " requires true";
            std::string result_bounds;
            std::string other_postconditions;
            auto append_condition = [&](const comparison_contract& condition, std::string_view text) {
                if (!condition.postcondition) {
                    result += condition.safety ? "\n    unsafe requires " : " requires ";
                    result += text;
                    if (condition.failure.length) {
                        result += " else throw ";
                        result += condition.failure.text(*files[id.file_index].text);
                    }
                    return;
                }
                const auto compares_number = [](const contract_operand& left, const contract_operand& right) {
                    return std::holds_alternative<result_operand>(left) && std::holds_alternative<decimal_bound>(right);
                };
                if (!condition.when_result_true && !condition.guard &&
                    (compares_number(condition.left, condition.right) || compares_number(condition.right, condition.left))) {
                    result_bounds += result_bounds.empty() ? "\n    ensures " : " && ";
                    result_bounds += text;
                } else {
                    other_postconditions += "\n    ensures ";
                    other_postconditions += text;
                }
            };
            const auto& written = declaration.contracts.conditions;
            for (std::size_t i = 0; i < written.size(); ++i) {
                const auto& condition = written[i];
                auto span = condition.span;
                while (condition.failure.length && i + 1 < written.size() && written[i + 1].failure.offset == condition.failure.offset) {
                    const auto next = written[++i].span;
                    span.length = next.offset + next.length - span.offset;
                }
                append_condition(condition, span.text(*files[id.file_index].text));
            }
            if (analyzed) {
                for (const auto& condition : facts ? facts->conditions : fun->inferred.conditions) {
                    if (omit_implicit_result_bound(context, *fun, declaration.contracts, condition)) continue;
                    append_condition(condition, describe_condition(context, id, condition));
                }
            }
            for (const auto& clause : declaration.contracts.ownership) {
                if (clause.parameter >= fun->parameters.size()) continue;
                const auto name = context[fun->parameters[clause.parameter]].name;
                const auto predicate = "__exclusive(" + name + ")";
                switch (clause.effect) {
                    case ownership_effect::require: result += " requires " + predicate; break;
                    case ownership_effect::unsafe_require: result += "\n    unsafe requires " + predicate; break;
                    case ownership_effect::acquire: other_postconditions += "\n    ensures " + predicate; break;
                    case ownership_effect::release: other_postconditions += "\n    ensures !" + predicate; break;
                }
            }
            if (analyzed)
                for (auto i : fun->inferred.owned_parameters)
                    result += "\n    unsafe requires __exclusive(" + context[fun->parameters[i]].name + ")";
            result += memory_requirements(context, *fun, declaration.contracts, analyzed);
            result += result_bounds;
            result += other_postconditions;
            if (const auto* ext = declaration.external(); ext && ext->fallback) {
                result += " else ";
                if (ext->forwarded_call) {
                    const auto& call = context.files[id.file_index].syntax.tree[*ext->forwarded_call];
                    result += std::get<call_expression>(call.value).name.text(*files[id.file_index].text);
                } else result += "{ ... }";
            }
            if (analyzed) result += result_relations(context, *fun);
            if (facts && format == signature_format::hover) {
                for (const auto& fact : facts->ensures)
                    result += "\n    ensures " + fact;
            }
            if (!fun->is_noexcept()) {
                const bool multiline = format == signature_format::hover;
                const auto& scope = context.files[id.file_index].scope;
                const auto separator = multiline ? "\n        " : ", ";
                result += multiline ? "\n    throws\n        " : "  // throws ";
                result += exception_list(context, scope, fun->exceptions.fixed, separator, expand_exceptions);
                bool first = fun->exceptions.fixed.empty();
                for (const auto& term : fun->exceptions.dependent) {
                    if (!first) result += separator;
                    first = false;
                    const auto name = term.parameter < fun->parameters.size() ? context[fun->parameters[term.parameter]].name : "?";
                    if (term.source == exception_source::argument) result += "value(" + name + ")";
                    else if (term.source == exception_source::completion) result += "throws(await " + name + ")";
                    else result += "throws(" + name + ")";
                    if (term.possible != exception_domain::any() && (expand_exceptions || term.possible.complement)) {
                        result += " & (" + exception_list(context, scope, term.possible, multiline ? "\n            " : " | ", expand_exceptions) + ")";
                    }
                }
            }
            return result;
        }
        if (const auto* param = std::get_if<parameter_symbol>(&item.value)) {
            const auto& declaration = context.function_syntax(param->function);
            const auto& fn = std::get<function_symbol>(context[param->function].value);
            const auto index = std::ranges::find(fn.parameters, id) - fn.parameters.begin();
            std::string default_value;
            if (std::cmp_less(index, declaration.parameters.size())) {
                if (const auto value = declaration.parameters[index].default_value) {
                    const auto span = context.files[id.file_index].syntax.tree[*value].span;
                    default_value = " = " + std::string(span.text(*files[id.file_index].text));
                }
            }
            auto prefix = std::string(param->requires_constant ? "constexpr " : "");
            if (param->reference) prefix += param->borrow == borrow_kind::mut ? "mut ref " : "ref ";
            else if (declaration.constructor == constructor_kind::move) prefix += "move ";
            else if (declaration.constructor == constructor_kind::copy) prefix += "view ";
            const auto produced = context.declarations.deferred_result(param->type);
            if (std::cmp_less(index, declaration.parameters.size())) {
                const auto& syntax = declaration.parameters[index];
                if (syntax.move_parameter) prefix += "move ";
                if (syntax.deferred || produced != type_symbol::error) prefix += "defer ";
            }
            const bool by_value = std::cmp_less(index, declaration.parameters.size()) && declaration.parameters[index].value_parameter;
            const auto mode = !prefix.empty() ? "" : by_value ? "value " : param->borrow == borrow_kind::mut ? "mut " : param->borrow == borrow_kind::view ? "view " : "";
            if (!declaration.patterns.empty() || !declaration.machine_target.empty()) {
                const auto& syntax = declaration.parameters[index];
                if (syntax.inferred_type) return prefix + item.name;
                auto type = std::string(syntax.type.text(*files[id.file_index].text));
                if (syntax.borrow == borrow_kind::view && pointer_spelling(path_name(type))) type = "(" + type + ")";
                return prefix + item.name + ": " + (syntax.view_pack ? "view " : mode) + type + (syntax.pack ? "..." : "") + default_value;
            }
            auto name = item.name;
            if (declaration.template_origin && name.contains('$')) {
                const auto& original = context.files[id.file_index].syntax.tree[*declaration.template_origin];
                const auto& params = std::get<function_declaration>(original.value).parameters;
                name = std::string(item.name_span.text(*files[id.file_index].text)) + "[" +
                       std::to_string(index + 1 - params.size()) + "]";
            }
            const auto annotation = std::cmp_less(index, declaration.parameters.size())
                ? std::optional{ declaration.parameters[index].type } : std::nullopt;
            auto type = display_type(produced != type_symbol::error ? produced : param->type, annotation);
            if (param->borrow == borrow_kind::view && is_pointer(param->type)) type = "(" + type + ")";
            return prefix + name + ": " + mode + type + default_value;
        }
        const auto& var = std::get<variable_symbol>(item.value);
        const auto& tree = context.files[id.file_index].syntax.tree;
        const auto& declaration = std::get<variable_declaration>(tree[var.declaration].value);
        if (declaration.requires_constant && var.type == type_symbol::register_value) return std::string(tree[var.declaration].span.text(*files[id.file_index].text));
        if (declaration.requires_constant && var.type == array_of(type_symbol::register_value)) return "val " + item.name + ": register[]";
        const bool slot_view = declaration.type && read_only_pointer(path_name(declaration.type->text(*files[id.file_index].text)));
        const bool show_val = var.read_only && (!slot_view || declaration.keyword == token_kind::val_keyword);
        const auto binding = declaration.explicit_alias && !declaration.match_subject ? (show_val ? "ref " : "mut ref ") : (show_val ? "val " : "var ");
        auto result = (declaration.requires_constant ? "constexpr val " : binding) + item.name;
        if (var.type) {
            const auto produced = context.declarations.deferred_result(*var.type);
            if (produced != type_symbol::error) result = "defer " + result + ": " + display_type(produced, declaration.type);
            else result += ": " + display_type(*var.type, declaration.type);
        }
        return result;
    }

    json::object analysis::semantic_tokens(std::size_t index) const {
        json::array data;
        const auto& source = files[index];
        const auto& lexical = context.files[index].syntax.lexical;
        const auto& starts = lexical.line_starts;
        std::size_t line = 0;
        std::size_t previous = 0;
        std::size_t previous_end = 0;
        auto emit = [&](std::size_t start, std::size_t end, token_type kind, int modifiers) {
            if (start < previous_end || start >= end || end > source.text->size()) return;
            previous_end = end;
            const auto last_line = line;
            while (line + 1 < starts.size() && starts[line + 1] <= start) {
                previous = starts[++line];
            }
            const auto column = source.utf16_offset(start);
            data.push_back(line - last_line);
            data.push_back(column - source.utf16_offset(previous));
            data.push_back(source.utf16_offset(end) - column);
            data.push_back(static_cast<int>(kind));
            data.push_back(modifiers);
            previous = start;
        };

        // Editors can request single-line semantic tokens. Interleave comment
        // lines with the existing sorted name index, including unsaved text.
        auto next = lexical.comments.begin();
        auto emit_comments_before = [&](std::size_t offset) {
            while (next != lexical.comments.end() && next->offset < offset) {
                auto start = next->offset;
                const auto end = start + next->length;
                while (start < end) {
                    const auto text = std::string_view(*source.text).substr(start, end - start);
                    const auto length = std::min(text.size(), text.find_first_of("\r\n"));
                    if (length) emit(start, start + length, comment, 0);
                    start += length;
                    if (start < end && source.text->at(start) == '\r') ++start;
                    if (start < end && source.text->at(start) == '\n') ++start;
                }
                ++next;
            }
        };
        auto literal = source.numbers.begin();
        auto emit_literals_and_comments_before = [&](std::size_t offset) {
            while (literal != source.numbers.end() && literal->offset < offset) {
                emit_comments_before(literal->offset);
                emit(literal->offset, end_of(*literal), number, 0);
                ++literal;
            }
            emit_comments_before(offset);
        };
        const auto& tree = context.files[index].syntax.tree;
        std::map<std::size_t, std::pair<source_span, token_type>> extra;
        for (const auto span : tree.primitive_annotations)
            extra.emplace(span.offset, std::pair{span, decorator});
        for (const auto& use : tree.annotations) {
            if (const auto* call = std::get_if<call_expression>(&tree[use.invocation].value)) {
                const auto span = last_identifier(call->name, *source.text);
                extra.emplace(span.offset, std::pair{span, decorator});
            }
        }
        if (!tree.nodes.empty()) {
            for (auto id : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto* ns = std::get_if<namespace_directive>(&tree[id].value);
                if (!ns) continue;
                const auto path = ns->name.text(*source.text);
                std::visit([&](const auto& tokens) {
                    for (std::size_t k = 0; k < tokens.kinds.size(); ++k) {
                        if (tokens.kinds[k] != token_kind::identifier) continue;
                        const source_span span{ ns->name.offset + tokens.starts[k], tokens.lengths[k] };
                        extra.emplace(span.offset, std::pair{span, namespace_name});
                    }
                }, lex({0, path}));
            }
        }
        auto pending = extra.begin();
        auto emit_through = [&](std::size_t offset) {
            while (pending != extra.end() && pending->first <= offset) {
                const auto& [span, kind] = pending++->second;
                emit_literals_and_comments_before(span.offset);
                emit(span.offset, end_of(span), kind, 0);
            }
            emit_literals_and_comments_before(offset);
        };
        for (const auto& name : source.names) {
            emit_through(name.span.offset);
            token_type kind = function;
            int modifiers = name.declaration ? declaration : 0;
            if (const auto* use = std::get_if<instruction_use>(&name.target); use && use->entry &&
                (use->entry->label == "trustme" || use->entry->label == "dibs" || use->entry->label == "sayswho" || use->entry->label == "proveit")) {
                kind = keyword;
            } else if (name.indirect_call) {
                kind = function;
            } else if (std::holds_alternative<closure_site>(name.target)) {
                kind = operator_token;
            } else if (const auto* layout = std::get_if<layout_site>(&name.target)) {
                kind = layout->operation->name == "[]" ? operator_token : layout->node ? function : keyword;
            } else if (std::holds_alternative<const assembly_register*>(name.target)) {
                kind = variable;
            } else if (const auto* id = std::get_if<symbol_id>(&name.target)) {
                const auto& item = context[*id];
                kind = category(item);
                if (kind == function) {
                    const auto& fn = context.function_syntax(*id);
                    if (fn.overloaded_operator != token_kind::bad_token) kind = operator_token;
                    else if (fn.extension && !fn.accessor_name.empty()) {
                        kind = property;
                        modifiers |= read_only;
                    } else if (fn.owner.length || fn.extension) kind = method_name;
                    if (fn.is_static) modifiers |= static_member;
                    if (fn.modifiers.abstract) modifiers |= abstract_member;
                    if (fn.asynchronous) modifiers |= async_member;
                }
                const auto* var = std::get_if<variable_symbol>(&item.value);
                const auto* param = std::get_if<parameter_symbol>(&item.value);
                if ((var && var->read_only) || (param && param->requires_constant)) modifiers |= read_only;
            } else if (const auto* type = std::get_if<type_symbol>(&name.target)) {
                kind = is_enum_type(*type) || context.declarations.is_data_enum(*type) ? enum_name :
                    context.declarations.is_variant(*type) ? enumerator : type_name;
                if (kind == type_name && is_native_type(*type)) {
                    const auto& record = context.declarations.native_definition(*type);
                    kind = record.is_interface ? interface_name : is_class_type(*type) ? class_name : struct_name;
                    if (record.abstract) modifiers |= abstract_member;
                }
            } else if (const auto* local = std::get_if<binding_name>(&name.target)) {
                const auto& binding = files[local->file_index].locals.at(local->offset);
                kind = binding.kind == binding_kind::interface_name ? interface_name :
                    binding.kind == binding_kind::concept_name || binding.kind == binding_kind::alias ? type_name :
                    binding.kind == binding_kind::type ? type_parameter :
                    binding.kind == binding_kind::value || binding.kind == binding_kind::closure_parameter ? parameter_name : variable;
                if (binding.read_only && kind != type_parameter && kind != interface_name && kind != type_name) modifiers |= read_only;
            } else if (const auto* field = std::get_if<field_name>(&name.target)) {
                kind = property;
                const auto& record = std::get<native_type_declaration>(definition(field->owner).value);
                if (field->declaration(record).access == field_access::val) modifiers |= read_only;
            } else if (const auto* origin = std::get_if<template_source>(&name.target)) {
                const auto& record = std::get<native_type_declaration>(definition(*origin).value);
                kind = record.is_interface ? interface_name : !record.variants.empty() ? enum_name : record.is_class ? class_name : struct_name;
            } else if (std::holds_alternative<scalar_name>(name.target)) {
                kind = type_name;
            } else if (const auto* machine = std::get_if<machine_name>(&name.target)) {
                if (machine->kind == machine_kind::architecture) kind = type_name;
                if (machine->kind == machine_kind::address_space) {
                    kind = property;
                    modifiers |= read_only;
                }
            } else if (std::holds_alternative<contract_parameter>(name.target)) {
                kind = parameter_name;
                modifiers |= read_only;
            } else if (std::holds_alternative<enum_member>(name.target)) {
                kind = enumerator;
                modifiers |= read_only;
            } else if (const auto* field = std::get_if<record_member>(&name.target)) {
                if (!field->index) continue;
                kind = property;
                if (context.record(field->type).syntax.fields.at(*field->index).read_only) modifiers |= read_only;
            } else if (const auto* access = std::get_if<member_access>(&name.target)) {
                if (!access->member) continue;
                kind = access->member->method() ? method_name : property;
                if (kind == property) modifiers |= read_only;
            } else if (const auto* part = std::get_if<target_access>(&name.target)) {
                if (*part == target_access::incomplete) continue;
                if (*part == target_access::receiver) {
                    kind = variable;
                    modifiers |= read_only;
                }
            }
            emit(name.span.offset, end_of(name.span), kind, modifiers);
        }
        emit_through(source.text->size());
        return { { "data", std::move(data) } };
    }

    json::array analysis::symbols(std::size_t index, const std::function<bool(std::string_view)>& matches) const {
        const auto& unit = context.files[index];
        const std::string_view source = *files[index].text;
        // Workspace search needs names and locations only. Filter leaves
        // before formatting signatures, retaining parents of matching children.
        auto include = [&](source_span name) { return !matches || matches(name.text(source)); };
        json::array result;
        for (const auto& decl : unit.syntax.tree.interfaces) {
            if (!decl.structural || !decl.name.length || !include(decl.name)) continue;
            const auto& binding = files[index].locals.at(decl.name.offset);
            result.push_back(json::object{ { "name", decl.name.text(*files[index].text) }, { "kind", 11 },
                { "detail", binding.detail }, { "range", range(index, binding.scope) }, { "selectionRange", range(index, decl.name) } });
        }
        for (const auto& decl : unit.syntax.tree.concepts) {
            if (!decl.name.length || !include(decl.name) || !files[index].locals.contains(decl.name.offset)) continue;
            const auto& binding = files[index].locals.at(decl.name.offset);
            result.push_back(json::object{ { "name", decl.name.text(*files[index].text) }, { "kind", 11 },
                { "detail", binding.detail }, { "range", range(index, binding.scope) },
                { "selectionRange", range(index, decl.name) } });
        }
        auto machine_symbol = [&](const auto& decl, int kind) {
            return json::object{
                { "name", decl.id.text }, { "kind", kind }, { "detail", machine_signature(decl.span.text(*files[index].text)) },
                { "range", range(index, decl.span) }, { "selectionRange", range(index, decl.id.span) }
            };
        };
        for (const auto& arch : unit.syntax.machines.architectures) {
            auto item = machine_symbol(arch, 2);
            json::array members;
            for (const auto& record : arch.records) {
                if (record.id.text.empty()) continue;
                auto structure = machine_symbol(record, 23);
                json::array fields;
                for (const auto& field : record.fields) fields.push_back(machine_symbol(field, 8));
                structure["children"] = std::move(fields);
                members.push_back(std::move(structure));
            }
            for (const auto& hook : arch.hooks) members.push_back(machine_symbol(hook, 6));
            if (!members.empty()) item["children"] = std::move(members);
            result.push_back(std::move(item));
        }
        for (const auto& ins : unit.syntax.machines.instructions)
            if (!matches || matches(ins.id.text)) result.push_back(machine_symbol(ins, 12));
        // The parser publishes methods and enum cases before the type that
        // contains them. Key by declaration offset to keep overloads distinct.
        std::map<std::size_t, std::map<std::size_t, json::object>> members;
        std::map<std::size_t, std::string> primary;
        auto child = [&](source_span name, int kind, std::string_view detail) {
            return json::object{ { "name", name.text(source) }, { "kind", kind }, { "detail", detail },
                { "range", range(index, name) }, { "selectionRange", range(index, name) } };
        };
        // Workspace symbol search still sees constants that were left out
        // of the binder. Merge them at their original declaration offsets.
        const auto& signatures = files[index].signatures;
        auto constants = signatures.constants;
        auto append_constants = [&](std::size_t before) {
            while (!constants.empty() && constants.front().offset < before) {
                const auto& entry = constants.front();
                constants = constants.subspan(1);
                const auto name = entry.name_span();
                if (matches && !matches(name.text(signatures.original))) continue;
                result.push_back(json::object{{"name", name.text(signatures.original)}, {"kind", 14},
                    {"detail", signatures.original.substr(entry.offset, entry.detail_length)},
                    {"range", range(index, {entry.offset, entry.length})}, {"selectionRange", range(index, name)}});
            }
        };
        for (const auto node : std::get<compilation_unit>(unit.syntax.tree[unit.syntax.tree.root].value).members) {
            append_constants(unit.syntax.tree[node].span.offset);
            if (const auto* decl = std::get_if<scalar_declaration>(&unit.syntax.tree[node].value)) {
                if (!include(decl->name)) continue;
                result.push_back(json::object{
                    { "name", decl->name.text(*files[index].text) }, { "kind", 26 },
                    { "detail", decl->base.text(*files[index].text) },
                    { "range", range(index, unit.syntax.tree[node].span) },
                    { "selectionRange", range(index, decl->name) }
                });
                continue;
            }
            const auto& syntax = unit.syntax.tree[node];
            if (const auto* decl = std::get_if<native_type_declaration>(&syntax.value)) {
                if (!decl->name.length) continue;
                const int kind = decl->is_interface ? 11 : decl->enum_owner.length ? 22 : !decl->variants.empty() ? 10 : decl->is_class ? 5 : 23;
                auto& children = members[decl->name.offset];
                for (const auto& mapped : decl->mapped_fields)
                    if (include(mapped.member.name)) children.emplace(mapped.member.name.offset, child(mapped.member.name, 8, "at " + std::string(mapped.path.text(source))));
                for (const auto& property : decl->properties)
                    if (include(property.member.name)) children.emplace(property.member.name.offset, child(property.member.name, 7, property.member.type.text(source)));
                if (decl->fields) {
                    for (const auto& field : *decl->fields) {
                        if (!field.name.length || !include(field.name)) continue;
                        children.emplace(field.name.offset, child(field.name, 8, field.type.text(source)));
                    }
                }
                if (children.empty() && !include(decl->name)) continue;
                auto item = child(decl->name, kind, {});
                item["range"] = range(index, syntax.span);
                if (!matches) {
                    if (!decl->patterns.empty()) item["detail"] = template_header({ index, node.index });
                    else if (decl->is_union || decl->alignment || decl->packing) item["detail"] = machine_signature(syntax.span.text(source));
                    else if (primary.contains(decl->name.offset)) item["detail"] = primary.at(decl->name.offset);
                }
                if (!children.empty()) {
                    json::array items;
                    for (auto& [offset, value] : children) items.push_back(std::move(value));
                    item["children"] = std::move(items);
                }
                if (decl->enum_owner.length) members[decl->enum_owner.offset].emplace(decl->name.offset, std::move(item));
                else result.push_back(std::move(item));
                continue;
            }
            if (const auto* decl = std::get_if<enum_declaration>(&syntax.value)) {
                json::array children;
                for (auto member : decl->members) if (member.length && include(member)) children.push_back(child(member, 22, {}));
                if (children.empty() && !include(decl->name)) continue;
                auto item = child(decl->name, 10, {});
                item["range"] = range(index, syntax.span);
                item["children"] = std::move(children);
                result.push_back(std::move(item));
                continue;
            }
            const auto* fn = std::get_if<function_declaration>(&syntax.value);
            if (fn && (fn->template_origin || (!fn->extension && !fn->accessor_name.empty()) || !fn->machine_target.empty() || fn->is_lambda)) continue;
            const auto id = unit.symbol_for(node);
            if (!id) continue;
            const auto& item = context[*id];
            if (const auto* fun = std::get_if<function_symbol>(&item.value); fun && fun->default_inputs) continue;
            if (!item.name_span.length) continue;
            if (fn && (fn->constructor == constructor_kind::primary || fn->constructor == constructor_kind::field_defaults ||
                       fn->constructor == constructor_kind::inherited_fields)) {
                if (!matches && fn->constructor == constructor_kind::primary && fn->patterns.empty())
                    primary.emplace(fn->owner.offset, signature(*id, signature_format::declaration));
                continue;
            }
            const auto* var = std::get_if<variable_symbol>(&item.value);
            if ((!fn || !fn->destructor) && !include(item.name_span)) continue;
            int kind = var ? (var->read_only ? 14 : 13) : 12;
            if (fn && fn->owner.length) kind = fn->constructor == constructor_kind::none ? 6 : 9;
            if (fn && fn->extension && !fn->accessor_name.empty()) kind = 7;
            if (fn && fn->overloaded_operator != token_kind::bad_token) kind = 25;
            auto symbol = child(item.name_span, kind, matches ? std::string{} : signature(*id, signature_format::outline));
            symbol["range"] = range(index, syntax.span);
            if (fn && fn->destructor) symbol["name"] = "~" + std::string(fn->name.text(source));
            if (fn && fn->owner.length && !fn->extension) members[fn->owner.offset].emplace(fn->name.offset, std::move(symbol));
            else result.push_back(std::move(symbol));
        }
        append_constants(source.size());
        return result;
    }

    std::string analysis::receiver_key(type_symbol type, std::optional<std::size_t> scalar) const {
        // Numeric IDs for user types can change when the preview only binds
        // part of the project. Only share members for stable, named receivers.
        if (scalar) return context.declarations.scalars[*scalar].name;
        if (is_enum_type(type)) return context.declarations.definition(type).name;
        if (is_pointer(type)) {
            auto base = pointee(type);
            while (is_pointer(base)) base = pointee(base);
            if (base != type_symbol::void_type && receiver_key(base, {}).empty()) return {};
            return context.declarations.spelling(type);
        }
        if (is_integer(type) || is_text(type) || is_function_pointer(type) || type == type_symbol::boolean || is_floating(type))
            return context.declarations.spelling(type);
        if (is_struct_type(type) || is_class_type(type)) {
            const auto& record = context.declarations.native_definition(type);
            if (!record.closure_environment && !record.cpp_object) return record.name;
        }
        return {};
    }

    std::optional<symbol_id> analysis::caller_at(std::size_t index, std::size_t byte) const {
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        if (tree.nodes.empty()) return {};
        const auto* root = std::get_if<compilation_unit>(&tree[tree.root].value);
        if (!root) return {};
        std::optional<symbol_id> caller;
        for (const auto id : root->members) {
            const auto& node = tree[id];
            if (byte < node.span.offset || end_of(node.span) < byte) continue;
            const auto* fn = std::get_if<function_declaration>(&node.value);
            if (!fn || fn->is_lambda || fn->template_origin) continue;
            if (fn->constructor == constructor_kind::field_defaults || fn->constructor == constructor_kind::inherited_fields) continue;
            if (fn->constructor == constructor_kind::primary) caller = unit.symbol_for(id);
            else return unit.symbol_for(id);
        }
        return caller;
    }

    void analysis::suggest_enum_arguments(json::array& result, std::size_t index, std::string_view word, const argument_list& list, std::span<const call_signature> signatures, std::optional<std::size_t> dot) const {
        if (!list.source || list.template_arguments) return;
        std::set<type_symbol> types;
        for (const auto& entry : signatures) {
            if (list.position >= entry.parameters.size() || !entry.accepts_labels(list)) continue;
            const auto type = optional_base(entry.parameters[entry.active].type);
            if (is_enum_type(type)) types.insert(type);
        }
        // Overloads may share a spelling. Only omit the type if the member
        // itself identifies a single enum across these signatures.
        std::map<std::string_view, std::size_t> counts;
        for (const auto type : types)
            for (const auto& member : context.declarations.definition(type).members) ++counts[member];
        for (const auto type : types) {
            json::array items;
            suggest_enum_values(items, type);
            const auto& name = context.declarations.definition(type).name;
            for (auto& value : items) {
                auto& item = value.as_object();
                const std::string label(item.at("label").as_string());
                if (!matches_completion(label, word)) continue;
                item["sortText"] = "00" + label;
                const bool ambiguous = counts.at(label) > 1;
                if (dot) {
                    if (ambiguous) item["additionalTextEdits"] = json::array{json::object{{"range", range(index, {*dot, 0})}, {"newText", name}}};
                } else item["insertText"] = (ambiguous ? name : std::string{}) + "." + label;
                result.push_back(std::move(value));
            }
        }
    }

    void analysis::suggest_argument_labels(json::array& result, std::size_t index, std::size_t byte, std::string_view word, const argument_list& list, std::span<const call_signature> signatures) const {
        if (!list.source || list.template_arguments || !list.argument_label.empty()) return;
        const auto positional = list.position - list.supplied_labels.size();
        const auto text = std::string_view(*files[index].text);
        const auto after = text.find_first_not_of(identifier_characters, byte);
        const auto next = text.find_first_not_of(" \t", std::min(after, text.size()));
        const bool colon = next != text.npos && text[next] == ':';
        std::set<std::string_view> seen;
        for (const auto& entry : signatures) {
            if (positional >= entry.parameters.size() || !entry.accepts_labels(list)) continue;
            const auto remaining = std::span(entry.parameters).subspan(positional);
            for (const auto& parameter : remaining) {
                const auto name = parameter.name;
                if (name.empty() || !is_identifier(name) || !matches_completion(name, word) ||
                    std::ranges::contains(list.supplied_labels, name) || !seen.insert(name).second) continue;
                const auto label = std::string(name) + ":";
                json::object item{
                    { "label", label }, { "kind", 5 }, { "detail", parameter.label },
                    { "insertText", colon ? std::string(name) : label + " " }, { "sortText", "0" + label }
                };
                auto docs = system_documentation(entry.source, name);
                if (!docs.empty()) item["documentation"] = json::object{ { "kind", "markdown" }, { "value", std::move(docs) } };
                result.push_back(std::move(item));
            }
        }
    }

    member_access_scope analysis::access_scope(std::size_t index, std::optional<symbol_id> caller) const {
        source_span owner{};
        if (caller) {
            const auto& fn = context.function_syntax(*caller);
            if (!fn.extension) owner = fn.owner;
        }
        return {context, context.files[index], *files[index].text, caller, owner};
    }

    bool analysis::covers_receiver(const unbound_members& missing, const receiver_argument& argument) const {
        const auto type = argument.type;
        if (!missing.generic_providers_bound) return !argument.scalar && library_receiver_type(type) && builtin_receiver(type);
        if (library_receiver_type(type)) return !argument.scalar || !context.declarations.scalars[*argument.scalar].distinct();
        if (argument.scalar || (!is_native_type(type) && !is_enum_type(type))) return false;
        // Byte spans can convert to other layouts. Scalars, pointers and
        // literals also need conversion checks against the full overload set.
        if (is_struct_type(type) && context.declarations.span_pointer(type) != type_symbol::error) return false;
        const auto key = receiver_key(type, {});
        return !key.empty() && !key.contains('<') && !missing.records.contains(key);
    }

    analysis::member_key analysis::member_cache_key(const receiver_argument& argument) const {
        // Extensions depend on the type. Ordinary dot calls can additionally
        // bind the receiver by reference or convert an integer constant that fits.
        member_key key{receiver_key(argument.type, argument.scalar), argument.storage, {}, argument.safe_context};
        // Local preview compilations renumber symbols, but the declaration
        // before an edit in its own body retains its byte offset.
        if (argument.caller && (is_native_type(argument.type) || is_struct_pointer(argument.type) || is_optional(argument.type)))
            key.caller_offset = context[*argument.caller].name_span.offset;
        if (const auto* n = std::get_if<std::int32_t>(&argument.constant)) key.integer = std::to_string(*n);
        if (const auto* n = std::get_if<sized_integer>(&argument.constant)) key.integer = n->decimal;
        return key;
    }

    analysis::receiver_storage analysis::storage_for(std::optional<unsigned> qualifiers) {
        if (!qualifiers) return receiver_storage::temporary;
        if (*qualifiers & 2) return receiver_storage::volatile_object;
        return *qualifiers & 1 ? receiver_storage::read_only : receiver_storage::writable;
    }

    analysis::receiver_storage analysis::completion_storage(const compilation_unit_result& unit, node_id node) const {
        const auto& nodes = unit.syntax.tree.nodes;
        while (const auto* group = std::get_if<parenthesized_expression>(&nodes[node.index].value))
            node = group->expression;
        // The incomplete member access currently counts as a read. A
        // mutating completion can still select the other viable overload.
        if (unit.access_overloads.contains(node.index)) return receiver_storage::writable;
        return storage_for(mamba::detail::storage_qualifiers(context, unit, nodes, node));
    }

    analysis::receiver_argument analysis::symbol_receiver(const compilation_unit_result& file, const symbol& binding) {
        const auto& nodes = file.syntax.tree.nodes;
        receiver_argument result{type_symbol::error, binding.scalar};
        if (const auto* param = std::get_if<parameter_symbol>(&binding.value)) result.type = param->type;
        if (const auto* var = std::get_if<variable_symbol>(&binding.value)) {
            result.type = var->type.value_or(type_symbol::error);
            if (var->read_only && is_integer(result.type) && !var->borrowed_field && var->declaration.index < nodes.size()) {
                const auto* decl = std::get_if<variable_declaration>(&nodes[var->declaration.index].value);
                if (decl && !decl->iteration_parameter) {
                    const auto* init = file.expression_for(decl->initializer);
                    if (init && init->converted_type() == result.type) result.constant = init->converted_constant();
                }
            }
        }
        result.storage = storage_for(mamba::detail::storage_qualifiers(binding, nodes));
        if (const auto* param = std::get_if<parameter_symbol>(&binding.value); param && param->borrowed_handle() && param->borrow == borrow_kind::mut)
            result.storage = receiver_storage::writable;
        if (const auto* local = std::get_if<variable_symbol>(&binding.value); local && is_class_type(result.type))
            result.storage = local->restricted_view || local->read_only_path ? receiver_storage::read_only : receiver_storage::writable;
        return result;
    }

    bool analysis::permits_borrow(receiver_storage storage, borrow_kind borrow) {
        if (borrow == borrow_kind::none || storage == receiver_storage::unknown || storage == receiver_storage::writable) return true;
        return storage != receiver_storage::volatile_object && borrow == borrow_kind::view;
    }

    bool analysis::requires_unsafe_call(symbol_id id) const {
        if (const auto* entry = indexed_signature(id)) return entry->unsafe_call;
        const auto& fn = context.function_syntax(id);
        if (!fn.external() && !fn.unsafe_call) return false;
        const auto& signature = std::get<function_symbol>(context[id].value);
        // Keep calls whose safety can depend on the missing arguments. In
        // particular, the C importer supplies checks for selected APIs.
        if (!fn.patterns.empty() || signature.allocation == allocation_effect::deallocate) return false;
        if (!signature.c_variadic && (fn.contracts.declares_safety() || signature.inferred.checked_call)) return false;
        if (fn.external() && id.file_index == context.c_calls.file_index && context.c_calls.declarations.contains(fn.name.offset)) return false;
        if (fn.unsafe_call || signature.c_variadic || is_pointer(signature.return_type)) return true;
        return std::ranges::any_of(signature.parameters, [&](symbol_id parameter) {
            return is_pointer(std::get<parameter_symbol>(context[parameter].value).type);
        });
    }

    analysis::receiver_match analysis::match_parameter(const receiver_argument& argument, type_symbol expected, std::optional<std::size_t> target, borrow_kind borrow) const {
        using enum receiver_match;
        const auto& [receiver, scalar, storage, constant, safe_context, caller] = argument;
        if (expected == type_symbol::error) return none;
        if (scalar != target && ((scalar && context.declarations.scalars[*scalar].distinct()) ||
                                 (target && context.declarations.scalars[*target].distinct()))) return none;
        if (expected == receiver) return exact;
        if (borrow != borrow_kind::none) return none;
        if (mamba::detail::value_conversion(context.declarations, receiver, expected)) return convertible;
        if (is_integer(receiver) && is_integer(expected) && !std::holds_alternative<std::monostate>(constant) &&
            !std::holds_alternative<std::monostate>(resize_integer(constant, expected))) return constant_fit;
        return none;
    }

    void analysis::index_dot_function(std::string_view key, symbol_id id) const {
        const auto slot = dot_functions.size();
        auto add = [&](symbol_id overload) {
            const auto& fn = context.function_syntax(overload);
            if (fn.parameters.empty() || fn.parameters.front().reference) return;
            const auto& function = std::get<function_symbol>(context[overload].value);
            if (function.default_inputs) return;
            if (!fn.patterns.empty()) {
                if (generic_receivers.empty() || generic_receivers.back() != slot) generic_receivers.push_back(slot);
            } else {
                if (function.parameters.empty()) return;
                const auto& parameter = context[function.parameters.front()];
                const auto type = std::get<parameter_symbol>(parameter.value).type;
                auto& entries = by_first_parameter[type];
                if (entries.empty() || entries.back() != slot) entries.push_back(slot);
            }
            if (slot == dot_functions.size()) dot_functions.emplace_back(key, id);
        };
        add(id);
        for (const auto overload : context.function_overloads(id)) add(overload);
    }

    std::vector<std::size_t> analysis::dot_candidates(const receiver_argument& argument) const {
        auto result = generic_receivers;
        // Check conversions once per type, including integer literal fits.
        // Access, alias, safety and overload checks still use match_dot_receiver.
        const bool literal = is_integer(argument.type) && !std::holds_alternative<std::monostate>(argument.constant);
        for (const auto& [type, entries] : by_first_parameter) {
            if (!mamba::detail::value_conversion(context.declarations, argument.type, type) && !(literal && is_integer(type))) continue;
            result.insert(result.end(), entries.begin(), entries.end());
        }
        std::ranges::sort(result);
        result.erase(std::unique(result.begin(), result.end()), result.end());
        return result;
    }

    analysis::receiver_match analysis::match_dot_receiver(symbol_id id, const receiver_argument& argument) const {
        using enum receiver_match;
        const auto& [receiver, scalar, storage, constant, safe_context, caller] = argument;
        const auto& function = std::get<function_symbol>(context[id].value);
        const auto& fn = context.function_syntax(id);
        if (fn.parameters.empty() || fn.owner.length || fn.template_origin || fn.is_instruction || fn.is_lambda || function.default_inputs ||
            fn.parameters.front().reference || fn.overloaded_operator != token_kind::bad_token) return none;
        if (safe_context && requires_unsafe_call(id)) return none;
        const auto& first = fn.parameters.front();
        if (first.borrow != borrow_kind::none && (scalar || !permits_borrow(storage, first.borrow))) return none;
        if (fn.patterns.empty()) {
            if (function.parameters.empty()) return none;
            const auto& parameter = context[function.parameters.front()];
            const auto& param = std::get<parameter_symbol>(parameter.value);
            return match_parameter(argument, param.type, parameter.scalar, param.borrow);
        }
        const auto text = std::string_view(*files[id.file_index].text);
        if (first.inferred_type) return generic;
        const auto type = path_name(first.type.text(text));
        if (std::ranges::any_of(fn.patterns, [&](const auto& pattern) {
            return !pattern.value_parameter && pattern.spelling.text(text) == type;
        })) return generic;
        const auto& file = context.files[id.file_index];
        // A type parameter can occur under a pointer or more than once in
        // a callback. Reuse deduction without binding the rest of the call.
        if (pointer_spelling(type) || function_type_spelling(type) || type.contains('<')) {
            const mamba::detail::type_deduction deduction{context, file.syntax.tree, text};
            bool matched = false;
            for (const auto& pattern : fn.patterns) {
                if (pattern.value_parameter || pattern.implicit) continue;
                const auto part = deduction.component(type, receiver, pattern.spelling.text(text));
                if (!part) continue;
                if (*part == type_symbol::error || (*part == type_symbol::void_type && !is_function_pointer(receiver))) return none;
                matched = true;
            }
            if (matched) return generic;
        }
        const auto& owner = file.scope;
        bool ambiguous = false;
        const auto expected = context.declarations.resolve(owner, type, ambiguous);
        return ambiguous ? none : match_parameter(argument, expected, context.declarations.scalar(owner, type), first.borrow);
    }

    void analysis::rank_member(json::object& item, member_group group, bool needs_import, receiver_match match) {
        // Editors compare sortText lexically. Keep the label available for
        // fuzzy matching and use it to break ties within each group.
        std::string key;
        key += static_cast<char>('0' + std::to_underlying(group));
        key += needs_import ? '1' : '0';
        key += static_cast<char>('0' + std::to_underlying(receiver_match::exact) - std::to_underlying(match));
        key += item.at("label").as_string();
        item["sortText"] = key;
    }

    std::vector<analysis::dot_import> analysis::projected_calls(std::size_t index, const receiver_argument& argument, const unbound_members& missing, const std::set<std::string, std::less<>>& names) const {
        std::vector<dot_import> result;
        const auto& scope = context.files[index].scope;
        const auto mask = builtin_receiver(argument.type);
        auto calls = missing.functions;
        while (!calls.empty()) {
            const auto& first = calls.front();
            const library_dot* selected = nullptr;
            auto best = receiver_match::none;
            do {
                const auto& call = calls.front();
                calls = calls.subspan(1);
                if (best == receiver_match::exact || (argument.safe_context && call.unsafe) || (call.borrow != borrow_kind::none && (argument.scalar || !permits_borrow(argument.storage, call.borrow)))) continue;
                auto rank = call.generic ? (call.generic & mask ? receiver_match::generic : receiver_match::none)
                                         : match_parameter(argument, call.parameter, {}, call.borrow);
                if (rank <= best) continue;
                selected = &call;
                best = rank;
            } while (!calls.empty() && calls.front().key == first.key);
            if (!selected || selected->primitive || (first.platform && best == receiver_match::convertible) || !missing.files.contains(first.uri)) continue;
            const auto name = short_name(first.key);
            if (names.contains(name) || library_implementation(first.uri, first.key)) continue;
            bool ambiguous = false;
            if (context.lookup_call(scope, name, ambiguous) != context.functions.end() || ambiguous) continue;
            if (context.lookup_extension(scope, argument.type, argument.scalar, name, ambiguous) || ambiguous) continue;
            if (!missing.generic_providers_bound && (first.shadowed & mask)) continue;
            auto item = json::parse(instructions.chinese && !selected->localized.empty() ? selected->localized : selected->item);
            item.as_object()["detail"] = selected->detail;
            item.as_object()["kind"] = 2;
            rank_member(item.as_object(), member_group::ufcs, true, best);
            result.emplace_back(first.key, std::move(item.as_object()));
        }
        return result;
    }

    void analysis::append_interface_methods(json::array& result, std::size_t index, const receiver_argument& argument) const {
        const auto& defaults = context.files[index].interface_methods;
        if (const auto it = defaults.find(argument.type); it != defaults.end()) {
            const auto declared = result.size();
            for (const auto& method : it->second) {
                const auto id = method.id;
                const auto& fn = context.function_syntax(id);
                if (argument.safe_context && requires_unsafe_call(id)) continue;
                const auto name = fn.name.text(*files[id.file_index].text);
                if (std::ranges::any_of(std::span(result.data(), declared), [&](const auto& item) {
                    return item.at("kind").template to_number<int>() != 2 && item.at("label").as_string() == name;
                })) continue;
                json::object item{ { "label", name }, { "kind", 2 }, { "detail", method_template_header(method) } };
                rank_member(item, member_group::interface_default);
                attach_function_documentation(item, id);
                result.push_back(std::move(item));
            }
        }
    }

    json::array analysis::member_completions(std::size_t index, const receiver_argument& argument, const completion_scope* peers, const unbound_members* missing) const {
        const auto receiver = argument.type;
        const auto scalar = argument.scalar;
        if (peers) {
            const auto found = peers->members.find(member_cache_key(argument));
            if (found != peers->members.end()) return found->second;
            // The local binder only loaded workspace dependencies. Even a
            // nonempty result could omit imported functions and constraints.
            // Let complete_edit bind the receiver's providers on a miss.
            return {};
        }
        if (is_optional(receiver)) {
            auto payload = argument;
            payload.type = optional_base(receiver);
            auto result = member_completions(index, payload, nullptr, missing);
            for (auto& member : declared_members(index, argument)) {
                auto& item = member.as_object();
                const auto hidden = std::ranges::remove_if(result, [&](const auto& existing) { return existing.at("label") == item.at("label"); });
                result.erase(hidden.begin(), hidden.end());
                rank_member(item, member_group::field);
                result.push_back(std::move(member));
            }
            return result;
        }
        auto result = declared_members(index, argument);
        if (is_native_type(receiver) && context.declarations.overloaded_operators.contains(token_kind::star)) {
            const auto access = access_scope(index, argument.caller);
            std::set<type_symbol> visited{receiver};
            auto layer = argument;
            while (auto target = dereferenced_receiver(layer, access)) {
                if (!visited.insert(target->type).second) break;
                // A declaration in an outer layer hides every overload of the
                // same name underneath it, including inaccessible declarations.
                for (auto& item : declared_members(index, *target)) {
                    const std::string_view name = item.at("label").as_string();
                    const bool shadowed = std::ranges::any_of(visited, [&](type_symbol type) {
                        if (type == target->type) return false;
                        const auto methods = context.methods.find(type);
                        if (methods != context.methods.end() && methods->second.contains(std::string(name))) return true;
                        const auto templates = context.method_templates.find(type);
                        if (templates != context.method_templates.end() && templates->second.contains(name)) return true;
                        if (context.declarations.field_owner(type, name) != type_symbol::error) return true;
                        bool ambiguous = false;
                        return context.lookup_extension(access.file.scope, type, {}, name, ambiguous).has_value() || ambiguous;
                    });
                    if (!shadowed) result.push_back(std::move(item));
                }
                layer = *target;
            }
        }
        for (auto& entry : result) {
            auto& item = entry.as_object();
            rank_member(item, item.at("kind").to_number<int>() == 2 ? member_group::method : member_group::field);
        }
        append_interface_methods(result, index, argument);
        const auto& scope = context.files[index].scope;
        const auto insertion = import_point(index);
        const auto declared = result.size();
        json::array importable;
        index_receivers();
        const auto& excluded = excluded_members(index, receiver, scalar);
        for (const auto id : extensions) {
            const auto& fn = context.function_syntax(id);
            if (excluded.contains(context[id].name)) continue;
            if (argument.safe_context && requires_unsafe_call(id)) continue;
            const auto name = fn.name.text(*files[id.file_index].text);
            const bool getter = !fn.accessor_name.empty();
            const auto key = getter ? std::string_view(fn.accessor_name) : name;
            if (std::ranges::any_of(std::span(result.data(), declared), [&](const auto& item) {
                return item.at("label").as_string() == name && (item.at("kind").template to_number<int>() == 2) != getter;
            })) continue;
            bool ambiguous = false;
            const auto target = context.lookup_extension(scope, receiver, scalar, key, ambiguous);
            if (ambiguous || (target && context[*target].name != context[id].name)) continue;
            json::object item{ { "label", name }, { "kind", getter ? 10 : 2 } };
            if (!target) {
                const auto& space = context.files[id.file_index].scope.name;
                if (primitive_function(id) || fn.contracts.file_private || space.empty() || space == scope.name || std::ranges::contains(scope.imports, space)) continue;
                auto candidate = scope;
                candidate.imports.push_back(space);
                const auto imported = context.lookup_extension(candidate, receiver, scalar, key, ambiguous);
                if (ambiguous || !imported || context[*imported].name != context[id].name) continue;
                insertion.attach(item, space);
            }
            item["detail"] = signature(id);
            attach_function_documentation(item, id);
            const auto text = std::string_view(*files[id.file_index].text);
            const bool generic = std::ranges::any_of(fn.patterns, [&](const auto& pattern) {
                return !pattern.value_parameter && pattern.spelling.text(text) == fn.owner.text(text);
            });
            rank_member(item, member_group::extension, !target, generic ? receiver_match::generic : receiver_match::exact);
            (target ? result : importable).push_back(std::move(item));
        }
        if (missing && !missing->generic_providers_bound) {
            const auto mask = builtin_receiver(receiver);
            for (const auto& extension : missing->extensions) {
                if (!(extension.receivers & mask) || (argument.safe_context && extension.unsafe) || !missing->files.contains(extension.uri)) continue;
                bool ambiguous = false;
                if (context.lookup_extension(scope, receiver, scalar, extension.key, ambiguous) || ambiguous) continue;
                auto value = json::parse(instructions.chinese && !extension.localized.empty() ? extension.localized : extension.item);
                const bool getter = value.at("kind").to_number<int>() == 10;
                if (std::ranges::any_of(std::span(result.data(), declared), [&](const auto& item) {
                    return item.at("label").as_string() == extension.name && (item.at("kind").template to_number<int>() == 2) != getter;
                })) continue;
                insertion.attach(value.as_object(), extension.space);
                importable.push_back(std::move(value));
            }
        }
        std::set<std::string, std::less<>> names;
        for (const auto& entry : result) {
            const auto& label = entry.at("label").as_string();
            names.emplace(label.data(), label.size());
        }
        std::vector<dot_import> functions;
        if (missing && library_receiver_type(receiver)) functions = projected_calls(index, argument, *missing, names);
        const auto projected = functions.size();
        for (const auto slot : dot_candidates(argument)) {
            const auto& [key, id] = dot_functions[slot];
            const auto& fn = context.function_syntax(id);
            if (fn.contracts.file_private && id.file_index != index) continue;
            const auto name = fn.name.text(*files[id.file_index].text);
            if (name.empty() || names.contains(name) || name.starts_with("_cpp_") || name.starts_with("jvav_cpp_")) continue;
            if (library_implementation(files[id.file_index].uri, context[id].name)) continue;
            auto selected = id;
            auto rank_of = [&](symbol_id target) {
                const auto rank = match_dot_receiver(target, argument);
                return rank == receiver_match::generic && excluded.contains(context[target].name) ? receiver_match::none : rank;
            };
            auto best = rank_of(id);
            for (const auto overload : context.function_overloads(id)) {
                if (best == receiver_match::exact) break;
                const auto rank = rank_of(overload);
                if (rank <= best) continue;
                selected = overload;
                best = rank;
            }
            if (best == receiver_match::none) continue;
            bool ambiguous = false;
            const auto visible = context.lookup_call(scope, name, ambiguous);
            if (ambiguous || (visible != context.functions.end() && visible->second != id)) continue;
            const auto& space = context.files[id.file_index].scope.name;
            const bool needs_import = visible == context.functions.end();
            if (needs_import && (context.function_syntax(selected).primitive || context.declarations.primitive_namespaces.contains(space))) continue;
            if (needs_import) {
                const auto& uri = files[id.file_index].uri;
                if (is_header(uri) || space.empty() || key != qualify(space, name)) continue;
                // Avoid proposing an unrelated platform header solely because
                // a numeric receiver widens to its first C argument.
                if (best == receiver_match::convertible && fn.external() && space.starts_with(mamba::library_roles::system_prefix)) continue;
                auto candidate = scope;
                candidate.imports.push_back(space);
                const auto imported = context.lookup_call(candidate, name, ambiguous);
                if (ambiguous || imported == context.functions.end() || imported->second != id) continue;
                // An extension takes precedence over a free function, including
                // extensions brought into scope by this very same import.
                if (context.lookup_extension(candidate, receiver, scalar, name, ambiguous) || ambiguous) continue;
            } else if (context.lookup_extension(scope, receiver, scalar, name, ambiguous) || ambiguous) continue;
            json::object item{ { "label", name }, { "kind", 2 }, { "detail", signature(selected, signature_format::dot_call) } };
            rank_member(item, member_group::ufcs, needs_import, best);
            attach_function_documentation(item, selected);
            if (needs_import) {
                functions.emplace_back(key, std::move(item));
            } else {
                result.push_back(std::move(item));
                names.emplace(name);
            }
        }
        if (projected) std::ranges::inplace_merge(functions, functions.begin() + projected, {}, &dot_import::first);
        for (auto& [key, item] : functions) {
            insertion.attach(item, key.substr(0, key.rfind('.')));
            importable.push_back(std::move(item));
        }
        if (host_tools && cpp_environment && !scalar && std::ranges::contains(scope.imports, "cpp")) {
            for (const auto& candidate : cpp_receiver_candidates(*cpp_environment, context.declarations.spelling(receiver))) {
                bool ambiguous = false;
                const auto visible = context.lookup_call(scope, candidate.name, ambiguous);
                if (ambiguous || (visible != context.functions.end() && files[visible->second.file_index].uri != cpp_header_uri) ||
                    context.lookup_extension(scope, receiver, scalar, candidate.name, ambiguous) || ambiguous || !names.insert(candidate.name).second) continue;
                json::object item{{"label", candidate.name}, {"kind", 2}, {"detail", candidate.detail}};
                const bool unsafe = argument.safe_context && is_integer(receiver) && !cpp_checked_integer_algorithms(context.declarations.spelling(receiver), cpp_environment.get());
                rank_member(item, unsafe ? member_group::unsafe_ufcs : member_group::ufcs, false, receiver_match::generic);
                if (unsafe) {
                    item["labelDetails"] = json::object{{"detail", "  unsafe"}};
                    item["detail"] = "unsafe " + candidate.detail;
                }
                result.push_back(std::move(item));
            }
        }
        const auto previously_visible = result.size();
        std::vector<import_candidate> native;
        suggest_header_imports(native, result, index, {}, {}, false, {}, &argument);
        for (auto i = previously_visible; i < result.size(); ++i) names.emplace(result[i].at("label").as_string());
        // Selecting a visible function must never silently import a new
        // extension which would change what that call means.
        for (auto& item : importable) {
            const auto& label = item.at("label").as_string();
            if (!names.contains(std::string_view(label.data(), label.size()))) result.push_back(std::move(item));
        }
        for (const auto& [directive, candidate, _] : native) {
            if (names.contains(candidate->at("label").as_string())) continue;
            auto item = *candidate;
            insertion.attach(item, directive);
            result.push_back(std::move(item));
        }
        std::ranges::stable_sort(result, {}, [](const json::value& item) -> std::string_view {
            return item.at("sortText").as_string();
        });
        return result;
    }

    void analysis::suggest_static_methods(json::array& result, type_symbol type, const member_access_scope& access, bool safe_context) const {
        const auto& declarations = context.declarations;
        for (auto parent = type; is_native_type(parent); parent = declarations.native_definition(parent).base)
            suggest_methods(result, declarations.native_definition(parent).name, access, safe_context);
    }

    void analysis::suggest_methods(json::array& result, std::string_view owner, const member_access_scope& access, bool safe_context, type_symbol receiver, receiver_storage storage) const {
        const bool is_static = receiver == type_symbol::error;
        auto append = [&](symbol_id id) {
            const auto& method = context.function_syntax(id);
            const auto& function = std::get<function_symbol>(context[id].value);
            if (function.default_inputs || !method.owner.length || method.is_static != is_static || method.destructor || !method.accessor_name.empty() ||
                method.constructor != constructor_kind::none || method.overloaded_operator != token_kind::bad_token) return;
            if (files[id.file_index].uri == cpp_header_uri &&
                (method.is_static || method.name.text(*files[id.file_index].text).starts_with("_cpp_"))) return;
            if ((safe_context && requires_unsafe_call(id)) || !access.allows(id, receiver)) return;
            if (!is_static && !method.extension && storage == receiver_storage::read_only && function.mutable_receiver) return;
            const auto detail = method.method_template() ? method_template_header(bind_method_template(id, receiver)) : signature(id);
            json::object item{ { "label", method.name.text(*files[id.file_index].text) }, { "kind", 2 }, { "detail", detail } };
            attach_function_documentation(item, id);
            result.push_back(std::move(item));
        };
        // The binder has already substituted inherited signatures and removed
        // overridden slots. Generic methods remain on the source declaration.
        const auto groups = context.methods.find(receiver);
        if (groups != context.methods.end()) {
            for (const auto& [name, methods] : groups->second)
                for (const auto id : methods) append(id);
        }
        const auto templates = context.method_templates.find(receiver);
        if (templates != context.method_templates.end()) {
            for (const auto& [name, methods] : templates->second)
                for (const auto id : methods) append(id);
        }
        const auto prefix = method_key(owner, {});
        for (auto it = context.functions.lower_bound(prefix); it != context.functions.end() && it->first.starts_with(prefix); ++it) {
            const auto id = it->second;
            const auto& method = context.function_syntax(id);
            if (method.template_origin || (templates != context.method_templates.end() && method.has_receiver() && method.method_template())) continue;
            if (groups != context.methods.end() && !method.extension && method.patterns.size() <= context.declarations.native_definition(receiver).type_arguments.size()) continue;
            append(id);
        }
    }

    void analysis::suggest_cpp(json::array& result, std::string_view owner, std::string_view prefix, cpp_lookup lookup) const {
        const bool members = lookup == cpp_lookup::members;
        const bool names = owner.empty() && !members && cpp_headers.cpp_names;
        if (!host_tools || (!names && !cpp_environment)) return;
        std::set<std::string> existing;
        for (const auto& entry : result) {
            const auto& label = entry.as_object().at("label").as_string();
            existing.emplace(label.data(), label.size());
        }
        auto append = [&](const mamba::cpp_candidate& candidate) {
            if (lookup == cpp_lookup::types && !candidate.record) return;
            if (existing.contains(candidate.name)) return;
            const int kind = members ? 2 : candidate.record ? 7 : 3;
            result.push_back(json::object{{"label", candidate.name}, {"kind", kind}, {"detail", candidate.detail}});
        };
        if (names) {
            const auto& candidates = *cpp_headers.cpp_names;
            auto it = std::ranges::lower_bound(candidates, prefix, {}, &mamba::cpp_candidate::name);
            for (; it != candidates.end() && it->name.starts_with(prefix); ++it) append(*it);
        } else {
            for (const auto& candidate : mamba::cpp_candidates(*cpp_environment, owner, prefix, members)) append(candidate);
        }
    }

    std::optional<analysis::receiver_argument> analysis::dereferenced_receiver(const receiver_argument& argument, const member_access_scope& access) const {
        const auto type = argument.type;
        if (!is_native_type(type)) return {};
        const auto& record = context.declarations.native_definition(type);
        std::optional<receiver_argument> best;
        int rank = -1;
        for (const auto id : context.lookup_operators(access.file.scope, token_kind::star, 1, std::span(&type, 1))) {
            const auto& fn = context.function_syntax(id);
            if (fn.parameters.size() != 1 || !access.allows(id, type) || (argument.safe_context && requires_unsafe_call(id))) continue;
            const auto& input = fn.parameters.front();
            if (!permits_borrow(argument.storage, input.borrow)) continue;
            const auto& signature = std::get<function_symbol>(context[id].value);
            auto output = signature.return_type;
            if (fn.patterns.empty()) {
                if (signature.parameters.size() != 1 || std::get<parameter_symbol>(context[signature.parameters.front()].value).type != type) continue;
            } else {
                // While typing "box." there need not be an instance of the
                // dereference operator yet. Its owner's arguments are known.
                if (!fn.owner.length || id.file_index != record.file_index || !fn.return_type || record.type_arguments.size() != fn.patterns.size()) continue;
                const auto& owner = definition({record.file_index, record.node_index});
                const auto* decl = std::get_if<native_type_declaration>(&owner.value);
                if (!decl || decl->name.offset != fn.owner.offset) continue;
                const auto& text = *files[id.file_index].text;
                const auto result = fn.return_type->text(text);
                for (std::size_t i = 0; i < fn.patterns.size(); ++i)
                    if (fn.patterns[i].spelling.text(text) == result) output = record.type_arguments[i].type;
            }
            const int priority = 2 * fn.patterns.empty() + (input.borrow != borrow_kind::view);
            if (rank == priority) best.reset();
            if (rank >= priority) continue;
            rank = priority;
            best.reset();
            if (fn.result_reference == borrow_kind::none || output == type_symbol::error) continue;
            const auto storage = fn.result_reference == borrow_kind::mut ? receiver_storage::writable : receiver_storage::read_only;
            best = receiver_argument{output, {}, storage, {}, argument.safe_context, argument.caller};
        }
        return best;
    }

    json::array analysis::declared_members(std::size_t index, const receiver_argument& argument) const {
        auto receiver = argument.type;
        auto storage = argument.storage;
        json::array result;
        auto method = [&](std::string_view name, std::string detail, std::string_view summary) {
            result.push_back(json::object{
                { "label", name }, { "kind", 2 }, { "detail", std::move(detail) },
                { "documentation", json::object{ { "kind", "markdown" }, { "value", instructions.localized(summary) } } }
            });
        };
        if (const auto* property = enum_name_property(index, receiver, argument.scalar)) {
            result.push_back(json::object{
                {"label", property->name}, {"kind", 10}, {"detail", property->signature()},
                {"documentation", json::object{{"kind", "markdown"}, {"value", instructions.localized(property->description)}}}
            });
        }
        if (is_struct_pointer(receiver)) {
            storage = storage_for(qualifiers(receiver));
            receiver = pointee(receiver);
        }
        if (is_struct_type(receiver) || is_class_type(receiver)) {
            const auto& record = context.declarations.native_definition(receiver);
            const auto access = access_scope(index, argument.caller);
            for (auto type = receiver; is_native_type(type); type = context.declarations.native_definition(type).base) {
                const auto& parent = context.declarations.native_definition(type);
                if (parent.closure_environment || parent.object || parent.cpp_object || !parent.variants.empty()) break;
                const auto* decl = std::get_if<native_type_declaration>(&definition({ parent.file_index, parent.node_index }).value);
                for (std::size_t i = 0; i < parent.fields.size(); ++i) {
                    if (!access.allows(parent, i, receiver)) continue;
                    const auto& [name, field] = parent.fields[i];
                    if (parent.properties.contains(name) || hidden_header_name(files[parent.file_index].uri, name)) continue;
                    json::object item{ { "label", name }, { "kind", 5 }, { "detail", context.declarations.spelling(field) } };
                    if (decl && decl->fields && i < decl->fields->size()) {
                        auto docs = system_documentation(field_name{ { parent.file_index, parent.node_index }, i }, documentation_view::completion);
                        if (!docs.empty()) item["documentation"] = json::object{ { "kind", "markdown" }, { "value", std::move(docs) } };
                        else attach_completion_documentation(item, parent.file_index, decl->fields->at(i).name);
                    }
                    describe_callback(item, field);
                    result.push_back(std::move(item));
                }
                if (!decl) continue;
                for (const auto& [name, ordinal] : parent.properties) {
                    const auto& property = decl->properties.at(ordinal);
                    const auto& member = property.member;
                    if (!access.allows(member.visibility, parent.file_index, decl->name, member.friends, receiver)) continue;
                    const auto result_type = binding_type(field_name{ { parent.file_index, parent.node_index }, ordinal, type, false, true });
                    auto detail = result_type == type_symbol::error ? std::string(member.type.text(*files[parent.file_index].text)) : context.declarations.spelling(result_type);
                    detail += " { get";
                    if (member.access != field_access::val && access.allows(property.setter_visibility, parent.file_index, decl->name, member.friends, receiver)) detail += ", set";
                    json::object item{ { "label", name }, { "kind", 10 }, { "detail", detail + " }" } };
                    attach_completion_documentation(item, parent.file_index, member.name);
                    result.push_back(std::move(item));
                }
                for (const auto& mapped : parent.mapped_fields) {
                    if (mapped.type == type_symbol::error) continue;
                    const auto& mapping = decl->mapped_fields.at(mapped.declaration);
                    const auto& member = mapping.member;
                    if (!access.allows(member.visibility, parent.file_index, decl->name, member.friends, receiver)) continue;
                    const auto detail = context.declarations.spelling(mapped.type) + " at " + std::string(mapping.path.text(*files[parent.file_index].text));
                    json::object item{ { "label", mapped.name }, { "kind", 5 }, { "detail", detail } };
                    attach_completion_documentation(item, parent.file_index, member.name);
                    result.push_back(std::move(item));
                }
            }
            suggest_methods(result, record.name, access, argument.safe_context, receiver, storage);
            if (record.cpp_object) suggest_cpp(result, record.name, {}, cpp_lookup::members);
            return result;
        }
        if (is_machine_record(receiver)) {
            const auto& record = context.record(receiver);
            for (const auto& member : record.syntax.fields) {
                const auto detail = member.span.text(*files[record.file_index].text);
                json::object item{ { "label", member.id.text }, { "kind", 5 }, { "detail", detail } };
                attach_completion_documentation(item, record.file_index, member.span);
                result.push_back(std::move(item));
            }
            return result;
        }
        for (const auto& member : builtin_members(receiver)) {
            json::object item{
                { "label", member.name }, { "kind", member.method() ? 2 : 10 }, { "detail", is_descriptor(receiver) ? member.reflection_signature(context.declarations) : member.signature() },
                { "documentation", json::object{ { "kind", "markdown" }, { "value", instructions.localized(member.description) } } }
            };
            if (member.method()) item["labelDetails"] = json::object{ { "detail", member.parameters } };
            result.push_back(std::move(item));
        }
        return result;
    }

    static auto import_rank(std::string_view label, std::string_view space, bool workspace, bool prefix) {
        return std::tuple{!prefix, !workspace, label.size(), label, space};
    }

    bool analysis::import_insertion::append_matches(json::array& items, std::span<const import_candidate> candidates, std::string_view word) const {
        // Limit the response, never the index. Exact matches are also used
        // by quick fixes and must retain every possible namespace.
        constexpr auto limit = import_limit;
        struct match {
            const import_candidate* candidate;
            std::string_view label;
            bool prefix;
        };
        std::vector<match> matches;
        std::unordered_map<std::string_view, std::size_t> origins;
        auto append = [&](const import_candidate& candidate) {
            // Only copy candidates that made it onto this page. The preview
            // keeps the immutable originals for the next keystroke.
            auto item = *candidate.item;
            // The editor preview restores the description and edit from the
            // first item in this namespace. Preserve any per-item label details.
            std::optional<std::size_t> origin;
            if (format == encoding::shared && !item.contains("labelDetails")) {
                const auto [entry, first] = origins.try_emplace(candidate.space, items.size());
                if (!first) origin = entry->second;
            }
            attach(item, candidate.space, origin);
            items.push_back(std::move(item));
        };
        for (const auto& candidate : candidates) {
            const std::string_view label = candidate.item->at("label").as_string();
            if (label == word) append(candidate);
            else if (matches_completion(label, word)) matches.push_back({ &candidate, label, label.starts_with(word) });
        }
        const bool incomplete = matches.size() > limit;
        // The startup catalog and live bindings publish names in different
        // orders. Rank short pages too so the first selection stays put.
        if (incomplete || !word.empty()) {
            std::ranges::partial_sort(matches, matches.begin() + std::min(limit, matches.size()), {}, [](const match& entry) {
                return std::pair{import_rank(entry.label, entry.candidate->space, entry.candidate->workspace, entry.prefix), entry.candidate};
            });
            if (incomplete) matches.resize(limit);
        }
        for (const auto& match : matches) append(*match.candidate);
        return incomplete;
    }

    // Imports, declaration headers and their documentation determine which
    // project names are visible. Only skip source bodies, never generated nodes.
    static std::string declaration_text(const syntax_tree& tree, std::string_view text, bool for_members = false) {
        std::string result;
        std::size_t next = 0;
        for (const auto id : std::get<compilation_unit>(tree[tree.root].value).members) {
            if (id.index > tree.root.index) break;
            const auto* fn = std::get_if<function_declaration>(&tree[id].value);
            if (!fn || !fn->body() || !fn->machine_target.empty() || fn->is_lambda) continue;
            // A template body can change viability without changing its
            // signature. So can the predicates and inferred results it uses.
            if (for_members && (!fn->patterns.empty() || fn->deduce_result || fn->unsafe_call || fn->owner.length || fn->evaluation != evaluation_policy::ordinary)) continue;
            const auto body = tree[*fn->body()].span;
            if (body.offset < next || end_of(body) > text.size()) continue;
            result.append(text.substr(next, body.offset - next)).push_back('\0');
            next = end_of(body);
        }
        return result.append(text.substr(next));
    }

    analysis::edit_hovers analysis::capture_hovers(std::string_view uri) const {
        edit_hovers result;
        const auto file = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (file == files.end() || file->uri != uri) return result;
        const auto index = static_cast<std::size_t>(file - files.begin());
        const auto& tree = context.files[index].syntax.tree;
        std::map<std::pair<std::size_t, std::size_t>, std::shared_ptr<const json::value>> rendered;
        const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
        std::size_t member = 0;
        for (const auto& name : file->names) {
            if (name.declaration || name.indirect_call || !name.selections.empty()) continue;
            const auto* id = std::get_if<symbol_id>(&name.target);
            if (!id || id->file_index == index || !std::holds_alternative<function_symbol>(context[*id].value)) continue;
            const auto& fn = context.function_syntax(*id);
            if ((!fn.external() && files[id->file_index].module != "$std") || fn.deduce_result ||
                !fn.patterns.empty() || fn.template_origin || fn.has_receiver() || !context.function_overloads(*id).empty()) continue;
            if (!name.span.length || end_of(name.span) > file->text->size() ||
                name.span.text(*file->text).find_first_not_of(identifier_characters) != std::string_view::npos) continue;
            while (member < members.size() && end_of(tree[members[member]].span) <= name.span.offset) ++member;
            if (member == members.size() || members[member].index >= tree.root.index) break;
            const auto* caller = std::get_if<function_declaration>(&tree[members[member]].value);
            if (!caller || !caller->body()) continue;
            const auto body = tree[*caller->body()].span;
            if (body.offset > name.span.offset || end_of(name.span) > end_of(body)) continue;
            auto& contents = rendered[{id->file_index, id->index}];
            if (!contents) {
                auto item = hover(index, name);
                if (item.is_null()) continue;
                contents = std::make_shared<const json::value>(std::move(item.at("contents")));
            }
            result.entries.push_back({name.span, member, body.offset, contents});
        }
        if (!result.entries.empty()) {
            result.source = file->text;
            result.declarations = declaration_text(tree, *file->text);
        }
        return result;
    }

    json::value analysis::edit_hovers::lookup(std::string_view text, const json::value& params, const language_pack& language) const {
        if (!source) return nullptr;
        const auto prefix = text_before_cursor(text, params);
        const auto start = prefix.find_last_not_of(identifier_characters) + 1;
        const auto end = std::min(text.size(), text.find_first_not_of(identifier_characters, start));
        if (start == end) return nullptr;
        const auto word = text.substr(start, end - start);
        // Imports, overloads and the local scope up to the reference must
        // still match, even if an earlier function changed its line count.
        const auto parsed = parse_sources({&text, 1}, {}, language);
        const auto& tree = parsed.front().tree;
        if (declaration_text(tree, text) != declarations) return nullptr;
        const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
        const auto found = std::ranges::find_if(entries, [&](const entry& item) {
            if (item.member >= members.size() || item.name.text(*source) != word) return false;
            const auto* fn = std::get_if<function_declaration>(&tree[members[item.member]].value);
            if (!fn || !fn->body()) return false;
            const auto body = tree[*fn->body()].span;
            if (body.offset > start || end > end_of(body)) return false;
            return text.substr(body.offset, end - body.offset) == std::string_view(*source).substr(item.body_start, end_of(item.name) - item.body_start);
        });
        if (found == entries.end()) return nullptr;
        const auto& position = params.at("position");
        const auto column = position.at("character").to_number<std::size_t>() - (prefix.size() - start);
        auto at = [&](std::size_t offset) { return json::object{{"line", position.at("line")}, {"character", offset}}; };
        return json::object{{"contents", *found->contents}, {"range", json::object{{"start", at(column)}, {"end", at(column + word.size())}}}};
    }

    static std::optional<std::string_view> completion_import(const namespace_scope& scope, const auto& entries, std::string_view path) {
        bool ambiguous = false;
        const auto found = scope.lookup(entries, short_name(path), ambiguous);
        if (ambiguous || (found != entries.end() && found->first != path)) return {};
        if (found != entries.end()) return std::string_view{};
        const auto dot = path.rfind('.');
        if (dot == path.npos || explicit_import_only(path.substr(0, dot))) return {};
        return path.substr(0, dot);
    }

    // For a broad query, visit each imported namespace once. A unique
    // spelling already identifies the visible path. Only a collision
    // needs Mamba's shadowing and ambiguity rules.
    template<class Value>
    class completion_lookup {
        const namespace_scope& scope;
        const std::map<std::string, Value, std::less<>>& entries;
        std::unordered_map<std::string_view, std::string_view> visible;
        std::size_t probes = 0;

        void index_namespace(std::string_view space) {
            std::string prefix(space);
            if (!prefix.empty()) prefix += '.';
            for (auto it = entries.lower_bound(prefix); it != entries.end();) {
                const std::string_view path = it->first;
                if (!path.starts_with(prefix)) break;
                const auto dot = path.find('.', prefix.size());
                if (dot == path.npos) {
                    const auto [match, added] = visible.try_emplace(path.substr(prefix.size()), path);
                    if (!added && match->second != path) match->second = {};
                    ++it;
                } else {
                    // Skip the entire nested namespace in lexical order.
                    std::string next(path.substr(0, dot));
                    next += static_cast<char>('.' + 1);
                    it = entries.lower_bound(next);
                }
            }
        }

    public:
        completion_lookup(const namespace_scope& scope, const std::map<std::string, Value, std::less<>>& entries) : scope(scope), entries(entries) {}

        std::optional<std::string_view> operator()(std::string_view path) {
            constexpr auto threshold = 64;
            if (++probes == threshold) {
                index_namespace(scope.name);
                for (const auto& name : scope.imports) index_namespace(name);
            }
            if (probes < threshold) return completion_import(scope, entries, path);
            if (const auto match = visible.find(short_name(path)); match != visible.end()) {
                if (match->second.empty()) return completion_import(scope, entries, path);
                if (match->second != path) return {};
                return std::string_view{};
            }
            const auto dot = path.rfind('.');
            if (dot == path.npos || explicit_import_only(path.substr(0, dot))) return {};
            return path.substr(0, dot);
        }
    };

    static bool selects_function(const compilation_context& context, const namespace_scope& scope, std::string_view qualifier, std::string_view name, symbol_id id) {
        bool conflict = false;
        const auto selected = context.lookup_call(scope, qualify(qualifier, short_name(name)), conflict);
        return !conflict && selected != context.functions.end() && context[selected->second].name == context[id].name;
    }

    void analysis::suggest_instruction_names(json::array& result, const namespace_scope& scope, std::string_view word, const import_insertion* insertion, const std::map<std::string, symbol_id, std::less<>>& visible) const {
        completion_lookup operations(scope, context.instructions);
        for (const auto& [path, forms] : context.instructions) {
            const auto name = short_name(path);
            if (!matches_completion(name, word) || visible.contains(name) || context.functions.contains(path)) continue;
            bool ambiguous = false;
            if (scope.lookup_function(context.functions, name, ambiguous) != context.functions.end() || ambiguous) continue;
            const auto space = operations(path);
            if (!space) continue;
            json::object item{ { "label", name }, { "kind", 3 }, { "detail", "" } };
            if (!space->empty()) {
                if (insertion) insertion->attach(item, *space);
                else item["jvavImport"] = *space;
            }
            for (const auto form : forms) suggest_instruction_calls(result, form, item);
        }
    }

    void analysis::suggest_enum_values(json::array& result, type_symbol type) const {
        if (!is_enum_type(type)) return;
        const auto& entry = context.declarations.definition(type);
        const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
        const auto& decl = std::get<enum_declaration>(node.value);
        for (std::size_t i = 0; i < entry.members.size(); ++i) {
            json::object item{ { "label", entry.members[i] }, { "kind", 20 }, { "detail", entry.name } };
            attach_completion_documentation(item, entry.file_index, decl.members[i]);
            const auto text = exception_description(context, {type, static_cast<std::int32_t>(i)});
            if (!text.empty() && !item.contains("documentation"))
                item["documentation"] = json::object{ { "kind", "markdown" }, { "value", instructions.localized(text) } };
            result.push_back(std::move(item));
        }
    }

    bool analysis::exclude_unsafe_call(symbol_id id, member_names& unavailable) const {
        if (!requires_unsafe_call(id)) return false;
        if (is_header(files[id.file_index].uri))
            unavailable.emplace(short_name(context[id].name));
        return true;
    }

    void analysis::suggest_namespace_functions(json::array& result, const namespace_scope& caller, std::string_view qualifier, std::string_view space, bool absolute, const import_insertion& insertion, bool safe_call, member_names& unavailable) const {
        for (const auto& [path, id] : context.functions) {
            const auto& fn = context.function_syntax(id);
            if (hidden_header_name(files[id.file_index].uri, path) || library_implementation(files[id.file_index].uri, path)) continue;
            if (fn.is_lambda || fn.owner.length || fn.template_origin || std::get<function_symbol>(context[id].value).default_inputs || (fn.contracts.file_private && id.file_index != caller.file_index)) continue;
            const auto name = std::string_view(path).substr(0, path.find('$'));
            const auto owner_end = name.rfind('.');
            if (owner_end == name.npos) continue;
            const auto module = name.substr(0, owner_end);
            // file.open resolves to the static member. Only a rooted reference
            // should also expose the legacy free function.
            if (!absolute && compatibility_namespace(module)) continue;
            if (space.empty()) {
                if (explicit_import_only(module)) continue;
                if (short_name(module) != qualifier || module == caller.name || primitive_function(id)) continue;
            } else if (module != space) continue;
            if (safe_call && exclude_unsafe_call(id, unavailable)) continue;
            json::object item{ { "label", short_name(name) }, { "kind", 3 }, { "detail", signature(id) } };
            if (!absolute) {
                auto scope = caller;
                if (space.empty()) {
                    scope.imports.emplace_back(module);
                    insertion.attach(item, module);
                }
                if (!selects_function(context, scope, qualifier, name, id)) continue;
            }
            attach_function_documentation(item, id);
            result.push_back(std::move(item));
        }
    }

    std::set<std::string_view> analysis::child_namespaces(std::string_view path, const completion_scope* peers) const {
        // A parent such as std need not declare anything itself. During an
        // edit most modules are only present in the previous project snapshot.
        std::set<std::string_view> result;
        const auto prefix = path.empty() ? std::string{} : std::string(path) + ".";
        auto collect = [&](const auto& entries, auto name) {
            for (auto it = entries.lower_bound(prefix); it != entries.end(); ++it) {
                const std::string_view space = name(*it);
                if (!space.starts_with(prefix)) break;
                const auto tail = space.substr(prefix.size());
                const auto child = tail.substr(0, tail.find('.'));
                if (!child.empty()) result.insert(child);
            }
        };
        collect(context.declarations.namespaces, std::identity{});
        collect(preview_namespaces, std::identity{});
        if (peers) collect(peers->modules, [](const auto& entry) -> std::string_view { return entry.first; });
        return result;
    }

    json::array analysis::global_completions(std::size_t index, std::string_view path, std::string_view word, bool safe_call) const {
        json::array result;
        for (const auto child : child_namespaces(path)) {
            if (matches_completion(child, word))
                result.push_back(json::object{{"label", child}, {"kind", 9}, {"detail", qualify(path, child)}});
        }

        const auto& scope = context.files[index].scope;
        const auto& catalog = indexed_names();
        const auto headers = indexed_constants();
        auto collect = [&](std::string_view space) {
            const auto module = catalog.modules.find(space);
            if (module == catalog.modules.end()) return;
            for (const auto i : module->second) {
                const auto& entry = catalog.entries[i];
                const auto label = entry.label(headers);
                if (!matches_completion(label, word)) continue;
                bool ambiguous = false;
                if (entry.origin == completion_index::entry::header) {
                    result.push_back(*headers[entry.header_index].completion());
                } else if (entry.origin == completion_index::entry::constant) {
                    const auto it = context.constants.find(entry.key);
                    if (it == context.constants.end() || (path.empty() && scope.lookup(context.constants, label, ambiguous) != it)) continue;
                    result.push_back(*completion_item(it->second));
                } else {
                    const auto it = context.functions.find(entry.key);
                    if (it == context.functions.end() || (path.empty() && scope.lookup_function(context.functions, label, ambiguous) != it)) continue;
                    const auto id = it->second;
                    if (safe_call && requires_unsafe_call(id)) continue;
                    if (context.function_syntax(id).contracts.file_private) {
                        if (id.file_index == index)
                            result.push_back(json::object{{"label", label}, {"kind", 3}, {"detail", signature(id)}});
                    } else if (auto item = completion_item(id)) result.push_back(*item);
                }
            }
        };
        suggest_types(word, false, {}, [&](const auto& table, std::string_view name, int kind, std::string_view detail, std::optional<template_source> source = {}) {
            if (kind != 7 && kind != 22) return;
            const auto label = short_name(name);
            bool ambiguous = false;
            const auto found = scope.lookup(table, qualify(path, label), ambiguous);
            if (found == table.end() || found->first != name || ambiguous) return;
            json::object item{{"label", label}, {"kind", kind}, {"detail", detail}};
            if (source) attach_completion_documentation(item, source->file_index, definition(*source).span);
            result.push_back(std::move(item));
        });
        if (!path.empty()) collect(path);
        else {
            collect(scope.name);
            for (const auto& imported : scope.imports)
                if (imported != scope.name) collect(imported);
        }
        return result;
    }

    // Header spellings refer to the same immutable library text as signature_index.
    // An edit of ordinary code changes neither their order nor their labels.
    std::span<analysis::indexed_constant> analysis::indexed_constants() const {
        if (library_constants) return library_constants->entries;
        std::size_t slots = 0, bytes = 0;
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto& owner = context.files[i].scope.name;
            for (const auto& entry : files[i].signatures.constants) {
                slots = std::max(slots, std::size_t(entry.path_order) + 1);
                bytes += owner.size() + 1 + entry.name_length;
            }
        }
        constant_index catalog;
        auto& [paths, entries] = catalog;
        paths.reserve(bytes);
        entries.resize(slots);
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto& index = files[i].signatures;
            const auto& owner = context.files[i].scope.name;
            const bool workspace = files[i].module != "$std" && files[i].uri.starts_with("file:");
            for (const auto& entry : index.constants) {
                const auto detail = index.original.substr(entry.offset, entry.detail_length);
                const auto name = entry.name_span().text(index.original);
                const auto first = paths.size();
                if (!owner.empty()) {
                    paths.insert(paths.end(), owner.begin(), owner.end());
                    paths.push_back('.');
                }
                paths.insert(paths.end(), name.begin(), name.end());
                const std::string_view path(paths.data() + first, paths.size() - first);
                entries[entry.path_order] = {path, name, detail, entry.label_order, workspace};
            }
        }
        std::erase_if(entries, [](const auto& row) { return row.name.empty(); });
        return library_constants.emplace(std::move(catalog)).entries;
    }

    const analysis::completion_index& analysis::indexed_names() const {
        if (completion_names) return *completion_names;
        completion_index catalog;
        using entry = completion_index::entry;
        const auto headers = indexed_constants();
        catalog.entries.reserve(headers.size() + context.constants.size() + context.functions.size());
        std::vector<std::size_t> ordered_headers;
        if (!headers.empty()) ordered_headers.resize(std::ranges::max_element(headers, {}, &indexed_constant::label_order)->label_order + 1, std::string_view::npos);
        // Constants are published in path order, so most adjacent entries
        // share a module. Map iterators remain valid across insertions.
        auto module = catalog.modules.end();
        auto add = [&](entry::source kind, const std::string& key, std::string_view path, bool workspace, std::size_t header = 0, bool primitive = false) {
            const auto label = short_name(path);
            const auto i = catalog.entries.size();
            auto& name = catalog.entries.emplace_back(entry{kind, key, path.size() - label.size(), label.size(), header});
            const auto space = name.space(headers);
            if (module == catalog.modules.end() || module->first != space)
                module = catalog.modules.try_emplace(std::string(space)).first;
            module->second.push_back(i);
            if (kind == entry::header) ordered_headers[headers[header].label_order] = i;
            else if (!primitive && !space.empty()) catalog.ranks[{!workspace, label.size()}].push_back({i, completion_letters(label)});
        };
        auto workspace = [&](symbol_id id) { return !files[id.file_index].uri.starts_with("jvav-stdlib:"); };
        // Preserve publication order for visible names and untruncated lists.
        std::size_t next = 0;
        auto append_header = [&](std::size_t i) { add(entry::header, {}, headers[i].path, false, i); };
        for (const auto& [path, id] : context.constants) {
            while (next < headers.size() && headers[next].path < path) append_header(next++);
            add(entry::constant, path, path, workspace(id));
        }
        while (next < headers.size()) append_header(next++);
        for (const auto& [key, id] : context.functions) {
            const auto& fn = context.function_syntax(id);
            if (fn.is_lambda || fn.owner.length || fn.template_origin || fn.overloaded_operator != token_kind::bad_token || std::get<function_symbol>(context[id].value).default_inputs) continue;
            if (library_implementation(files[id.file_index].uri, context[id].name)) continue;
            add(entry::function, key, context[id].name, workspace(id), 0, primitive_function(id));
        }
        // Append the preordered suffix to each length bucket. Only live
        // declarations need sorting, including after a fresh template bind.
        for (const auto i : ordered_headers) {
            if (i == std::string_view::npos) continue;
            const auto label = catalog.entries[i].label(headers);
            const auto& header = headers[catalog.entries[i].header_index];
            catalog.ranks[{!header.workspace, label.size()}].push_back({i, completion_letters(label)});
        }
        const auto less = [&](auto a, auto b) {
            const auto& x = catalog.entries[a.index];
            const auto& y = catalog.entries[b.index];
            if (const auto order = x.label(headers) <=> y.label(headers); order != 0) return order < 0;
            if (const auto order = x.space(headers) <=> y.space(headers); order != 0) return order < 0;
            return a.index < b.index;
        };
        for (auto& [rank, ids] : catalog.ranks) {
            const auto split = std::ranges::find_if(ids, [&](auto item) { return catalog.entries[item.index].origin == entry::header; });
            std::sort(ids.begin(), split, less);
            if (split != ids.begin() && split != ids.end()) std::inplace_merge(ids.begin(), split, ids.end(), less);
        }
        return completion_names.emplace(std::move(catalog));
    }

    void analysis::completion_index::search(const namespace_scope& scope, std::span<const indexed_constant> headers, std::string_view word, std::string_view exact, const auto& offer) const {
        // Visible names never compete for auto-import slots.
        std::set<std::string_view> direct{scope.name, ""};
        direct.insert(scope.imports.begin(), scope.imports.end());
        std::vector<std::size_t> local;
        for (const auto space : direct) {
            const auto module = modules.find(space);
            if (module == modules.end()) continue;
            for (const auto i : module->second) {
                const auto label = entries[i].label(headers);
                if ((exact.empty() || label == exact) && matches_completion(label, word)) local.push_back(i);
            }
        }
        std::ranges::sort(local);
        for (const auto i : local) offer(i, false);

        // Keep all exact alternatives, even beyond the page boundary. Each
        // length bucket is ordered by label and namespace. A prefix query
        // jumps into it directly, and fuzzy lookup fills only leftover slots.
        auto outside = [&](const match& m) { return !direct.contains(entries[m.index].space(headers)); };
        auto label = [&](const match& m) { return entries[m.index].label(headers); };
        const auto query = exact.empty() ? word : exact;
        if (!matches_completion(query, word)) return;
        for (bool library : {false, true}) {
            const auto bucket = ranks.find({library, query.size()});
            if (bucket == ranks.end()) continue;
            for (const auto& m : std::ranges::equal_range(bucket->second, query, {}, label))
                if (outside(m)) offer(m.index, false);
        }
        if (!exact.empty()) return;
        for (const auto& [rank, ids] : ranks) {
            if (rank.second <= word.size()) continue;
            auto first = std::ranges::lower_bound(ids, word, {}, label);
            for (; first != ids.end() && label(*first).starts_with(word); ++first)
                if (outside(*first) && offer(first->index, true)) return;
        }
        const auto required = completion_letters(word);
        for (const auto& [rank, ids] : ranks) {
            if (rank.second < word.size()) continue;
            for (const auto& m : ids) {
                if ((m.letters & required) != required) continue;
                const auto text = label(m);
                if (text.starts_with(word) || !matches_completion(text, word)) continue;
                if (outside(m) && offer(m.index, true)) return;
            }
        }
    }

    const std::shared_ptr<const json::object>& analysis::indexed_constant::completion() {
        if (!item) item = std::make_shared<const json::object>(json::object{{"label", name}, {"kind", 21}, {"detail", detail}});
        return item;
    }

    void analysis::suggest_constants(std::string_view space, const auto& suggest) const {
        const auto& catalog = indexed_names();
        const auto module = catalog.modules.find(space);
        if (module == catalog.modules.end()) return;
        const auto headers = indexed_constants();
        for (const auto i : module->second) {
            const auto& name = catalog.entries[i];
            if (name.origin == completion_index::entry::function) continue;
            if (name.origin == completion_index::entry::header) {
                auto& header = headers[name.header_index];
                suggest(header.path, header.completion());
            } else if (const auto it = context.constants.find(name.key); it != context.constants.end()) {
                suggest(it->first, completion_item(it->second));
            }
        }
    }

    void analysis::suggest_types(std::string_view word, bool machine_body, std::string_view features, const auto& suggest) const {
        const auto& declarations = context.declarations;
        for (const auto& entry : declarations.scalars) {
            if (!matches_completion(short_name(entry.name), word)) continue;
            if (is_function_pointer(entry.base)) {
                const auto detail = "using " + std::string(short_name(entry.name)) + " = " + declarations.spelling(entry.base);
                suggest(declarations.types, entry.name, 7, detail, template_source{ entry.file_index, entry.node_index });
            } else if (!is_native_type(entry.base))
                suggest(declarations.types, entry.name, 7, entry.name, template_source{ entry.file_index, entry.node_index });
        }
        for (const auto& [path, type] : declarations.types) {
            if (!matches_completion(short_name(path), word)) continue;
            if (!is_native_type(type)) continue;
            const auto& record = declarations.native_definition(type);
            if (record.object) suggest(declarations.types, path, 7, path);
            else if (!record.closure_environment && record.enum_owner.empty())
                suggest(declarations.types, path, record.is_interface ? 8 : !record.variants.empty() ? 13 : is_class_type(type) ? 7 : 22, path, template_source{ record.file_index, record.node_index });
        }
        for (const auto& [path, id] : concept_names) {
            if (!matches_completion(short_name(path), word)) continue;
            const auto& locals = files[id.file_index].locals;
            if (const auto it = locals.find(id.offset); it != locals.end())
                suggest(concept_names, path, 8, it->second.detail);
        }
        for (const auto& [path, source] : scalar_templates) {
            if (matches_completion(short_name(path), word)) suggest(scalar_templates, path, 7, template_header(source), source);
        }
        for (const auto& [path, source] : record_templates) {
            if (!matches_completion(short_name(path), word)) continue;
            const auto& record = std::get<native_type_declaration>(definition(source).value);
            if (!record.enum_owner.length)
                suggest(record_templates, path, record.is_interface ? 8 : !record.variants.empty() ? 13 : record.is_class ? 7 : 22, template_header(source), source);
        }
        for (const auto& entry : declarations.enums) {
            if (!matches_completion(short_name(entry.name), word)) continue;
            if (machine_body && short_name(entry.name) == "cpu_feature" && entry.name != features) continue;
            suggest(declarations.types, entry.name, 13, entry.name, template_source{ entry.file_index, entry.node_index });
        }
    }

    bool analysis::primitive_function(symbol_id id) const {
        if (context.declarations.primitive_namespaces.contains(context.files[id.file_index].scope.name)) return true;
        // A mixed overload set still has an ordinary entry point.
        return context.function_syntax(id).primitive &&
            std::ranges::all_of(context.function_overloads(id), [&](symbol_id other) {
                return context.function_syntax(other).primitive;
            });
    }

    void analysis::visit_library_names(const std::function<void(std::size_t, const json::object&, bool, bool, bool)>& offer) const {
        for (const auto& [path, id] : context.constants)
            offer(id.file_index, *completion_item(id), false, false, false);
        for (const auto& [key, id] : context.functions) {
            if (library_implementation(files[id.file_index].uri, context[id].name)) continue;
            if (auto item = completion_item(id)) offer(id.file_index, *item, requires_unsafe_call(id), false, primitive_function(id));
        }
        for (const auto& [path, forms] : context.instructions) {
            if (context.functions.contains(path)) continue;
            for (const auto form : forms) {
                json::array items;
                suggest_instruction_calls(items, form, {{"label", short_name(path)}, {"kind", 3}});
                for (const auto& item : items) offer(form.function.file_index, item.as_object(), false, true, false);
            }
        }
        suggest_types({}, false, {}, [&](const auto&, std::string_view path, int kind, std::string_view detail, std::optional<template_source> source = {}) {
            json::object item{{"label", short_name(path)}, {"kind", kind}, {"detail", detail}};
            if (source) {
                attach_completion_documentation(item, source->file_index, definition(*source).span);
                // A native alias uses the target's documentation, but
                // the catalog must export it from the file declaring it.
                const auto& declarations = context.declarations;
                const auto alias = declarations.scalar_names.find(path);
                const auto owner = alias == declarations.scalar_names.end() ? source->file_index : declarations.scalars[alias->second].file_index;
                offer(owner, item, false, false, false);
            } else if (const auto it = concept_names.find(path); it != concept_names.end()) {
                offer(it->second.file_index, item, false, false, false);
            } else if (const auto type = context.declarations.types.find(path); type != context.declarations.types.end()) {
                offer(context.declarations.native_definition(type->second).file_index, item, false, false, false);
            }
        });
    }

    bool analysis::member_preview::matches(std::string_view text) const {
        if (!source || text.size() < start + suffix) return false;
        const std::string_view old = *source;
        return text.starts_with(old.substr(0, start)) && text.ends_with(old.substr(old.size() - suffix)) &&
               text.substr(start, text.size() - suffix - start).find_first_of("\r\n") == text.npos;
    }

    std::optional<json::value> analysis::member_preview::lookup(const request& query) const {
        if (members.empty() || line != query.line || receiver != query.receiver || !matches(query.text)) return {};
        return members;
    }

    std::optional<json::value> analysis::member_preview::capture(const analysis& snapshot, std::string_view uri, const request& query, const unbound_members* missing) {
        if (snapshot.available_headers && snapshot.available_headers->pending()) return {};
        const auto file = std::ranges::lower_bound(snapshot.files, uri, {}, &file::uri);
        if (file == snapshot.files.end() || file->uri != uri) return {};
        const auto index = static_cast<std::size_t>(file - snapshot.files.begin());
        const auto& unit = snapshot.context.files[index];
        const auto& lines = unit.syntax.lexical.line_starts;
        if (query.line >= lines.size()) return {};
        *this = {};
        line = query.line;
        start = lines[line];
        const std::string_view previous = *file->text;
        const auto end = std::min(previous.size(), previous.find_first_of("\r\n", start));
        suffix = previous.size() - end;
        source = file->text;
        if (!matches(query.text)) return {};
        const auto caller = snapshot.caller_at(index, start);
        if (!caller) return {};
        const auto& tree = unit.syntax.tree;
        const auto& fn = snapshot.context.function_syntax(*caller);
        if (!fn.body() || !fn.machine_target.empty() || !fn.patterns.empty() || fn.has_constant_parameters()) return {};
        const auto& body = tree[*fn.body()];
        const auto* block = std::get_if<block_statement>(&body.value);
        if (!block || body.span.offset >= start || end >= end_of(body.span)) return {};

        // Only a complete statement line in the outer block can be replaced
        // without changing the visibility of earlier bindings.
        std::optional<symbol_id> visible;
        auto remember = [&](symbol_id id) {
            if (snapshot.context[id].name == query.receiver && !snapshot.hidden_local(id)) visible = id;
        };
        if (fn.parameters.empty() || !fn.parameters.back().pack)
            for (const auto id : std::get<function_symbol>(snapshot.context[*caller].value).parameters) remember(id);
        for (const auto child : block->statements) {
            const auto& node = tree[child];
            if (node.span.offset >= start) {
                if (node.span.offset < end && end_of(node.span) > end) return {};
                continue;
            }
            if (end_of(node.span) > start) return {};
            const auto* var = std::get_if<variable_declaration>(&node.value);
            if (var && !var->ignored_binding)
                if (const auto id = unit.symbol_for(child)) remember(*id);
        }
        if (!visible) return {};
        auto argument = symbol_receiver(unit, snapshot.context[*visible]);
        if (argument.type == type_symbol::error || (missing && !snapshot.covers_receiver(*missing, argument))) return {};
        argument.safe_context = in_safe_context(tree, start);
        argument.caller = caller;
        receiver = query.receiver;
        members = snapshot.member_completions(index, argument, nullptr, missing);
        if (members.empty()) return {};
        return members;
    }

    std::optional<analysis::name_completion> analysis::edited_member(std::string_view uri, std::string_view text, const json::value& params, const unbound_members* missing) const {
        const auto prefix = text_before_cursor(text, params);
        const auto start = prefix.find_last_not_of(identifier_characters) + 1;
        if (!start || prefix[start - 1] != '.') return {};
        const auto dot = start - 1;
        const auto path = qualifier_before_dot(prefix.substr(0, dot));
        if (prefix.substr(0, dot - path.size()).ends_with("::")) return {};
        if (!dot || (prefix[dot - 1] >= '0' && prefix[dot - 1] <= '9')) return {};
        const auto file = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (file == files.end() || file->uri != uri) return {};
        const std::string_view previous = *file->text;
        if (!previous.starts_with(prefix.substr(0, dot))) return {};
        // Only the member being completed may differ. In particular the
        // receiver, its lexical scope and declarations below it must match.
        const auto end = std::min(text.size(), text.find_first_not_of(identifier_characters, start));
        const auto old_end = previous.substr(dot).starts_with('.')
            ? std::min(previous.size(), previous.find_first_not_of(identifier_characters, start)) : dot;
        if (previous.substr(old_end) != text.substr(end)) return {};
        const auto index = static_cast<std::size_t>(file - files.begin());
        const auto& tree = context.files[index].syntax.tree;
        const auto caller = caller_at(index, dot - 1);
        if (!caller) return {};
        const bool safe = in_safe_context(tree, dot - 1);
        bool resolved = false;
        std::optional<json::array> items;
        const auto separator = prefix.substr(0, dot).find_last_not_of(" \t\r\n");
        if (separator != prefix.npos && (prefix[separator] == '(' || prefix[separator] == ',' || prefix[separator] == ':')) {
            // A leading dot has no receiver. In a named argument the previous
            // identifier denotes the parameter, not a value to dereference.
            const auto list = arguments_at(index, dot);
            if (!list || (prefix[separator] == ':' && list->argument_label.empty())) return {};
            suggest_enum_arguments(items.emplace(), index, {}, *list, call_signatures(index, dot, *list), dot);
            resolved = true;
        } else items = suggest_fields(index, prefix.substr(0, start), {}, safe, nullptr, resolved, missing);
        if (!resolved && missing && missing->namespaces.contains(path)) return {};
        if (!resolved && !path.empty() && !path.contains('.') && !native_namespace(path) && !context.declarations.namespaces.contains(path)) {
            const auto type = file->bound_type({dot - path.size(), path.size()});
            if ((is_class_type(type) || is_struct_type(type)) && !context.declarations.is_data_enum(type)) {
                suggest_static_methods(items.emplace(), type, access_scope(index, caller), safe);
                resolved = true;
            }
        }
        if (!resolved || !items || items->empty()) return {};
        const auto& position = params.at("position");
        name_completion edit;
        edit.mode = name_completion::lookup::member;
        edit.names = std::move(*items);
        edit.source = std::make_shared<const std::string>(text);
        edit.start = start;
        edit.end = end;
        edit.line = position.at("line").to_number<std::size_t>();
        edit.column = position.at("character").to_number<std::size_t>() - (prefix.size() - start);
        edit.word = text.substr(start, end - start);
        return edit;
    }

    std::optional<analysis::completion_scope> analysis::capture_scope(std::string_view uri, std::string_view text, const json::value& params) const {
        // Never freeze a provisional set of native imports into the
        // receiver cache. The next revision can warm it once scanning ends.
        if (available_headers && available_headers->pending()) return {};
        const auto file = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (file == files.end() || file->uri != uri) return {};
        const auto index = static_cast<std::size_t>(file - files.begin());
        const auto& unit = context.files[index];
        completion_scope result;
        result.headers = available_headers;
        if (std::ranges::contains(unit.scope.imports, "cpp")) result.cpp_names = cpp_headers.cpp_names;
        result.source = file->text;
        result.project = file->module;
        result.declarations = declaration_text(unit.syntax.tree, *file->text);
        result.member_declarations = declaration_text(unit.syntax.tree, *file->text, true);
        // Resolve only the receiver at the requested dot. The local binder
        // verifies its type and storage before using a cached member list.
        const auto prefix = text_before_cursor(text, params);
        const auto before = prefix.substr(0, prefix.find_last_not_of(identifier_characters) + 1);
        const auto dot = before.find_last_not_of(" \t\r\n");
        const bool member = dot != before.npos && before[dot] == '.';
        const auto owner = member ? qualifier_before_dot(before.substr(0, dot)) : std::string_view{};
        if (member) {
            auto remember = [&](const receiver_argument& argument) {
                const auto key = member_cache_key(argument);
                if (!key.type.empty() && !result.members.contains(key)) result.members.emplace(key, member_completions(index, argument));
            };
            for (std::size_t i = 0; i < std::min(unit.expressions.size(), unit.syntax.tree.root.index); ++i) {
                const auto& call = unit.expressions[i];
                if (!call || end_of(unit.syntax.tree.nodes[i].span) != dot || !std::holds_alternative<call_expression>(unit.syntax.tree.nodes[i].value)) continue;
                const receiver_argument argument{call->type, call->scalar, completion_storage(unit, {i}), call->constant, !unit.syntax.tree.nodes[i].unsafe_context, caller_at(index, unit.syntax.tree.nodes[i].span.offset)};
                if (is_struct_type(call->type) || is_class_type(call->type)) remember(argument);
                const auto key = member_cache_key(argument);
                if (result.members.contains(key)) result.receivers[end_of(unit.syntax.tree.nodes[i].span)] = key;
            }
            for (const auto& symbol : unit.symbols) {
                if (std::holds_alternative<function_symbol>(symbol.value) || symbol.name_span.text(*file->text) != owner) continue;
                auto argument = symbol_receiver(unit, symbol);
                argument.safe_context = true;
                argument.caller = caller_at(index, symbol.name_span.offset);
                remember(argument);
            }
            // Keep the same receiver warm before and after typing a dot. The
            // lexer treats "1." as a float until a member name follows it.
            for (std::size_t i = 0; i < unit.syntax.tree.root.index; ++i) {
                const auto& node = unit.syntax.tree.nodes[i];
                const auto* statement = std::get_if<expression_statement>(&node.value);
                const auto id = statement ? statement->expression : node_id{i};
                const auto& operand = unit.syntax.tree[id];
                if (!std::holds_alternative<literal_expression>(operand.value)) continue;
                if (end_of(operand.span) != dot && end_of(operand.span) != dot + 1) continue;
                const auto spelling = operand.span.text(*file->text);
                if (spelling.ends_with('.')) {
                    if (statement) continue;
                    const auto integer = integer_before_dot(spelling.substr(0, spelling.size() - 1));
                    if (integer.type != type_symbol::error)
                        remember({integer.type, {}, receiver_storage::temporary, integer.constant, !operand.unsafe_context});
                    continue;
                }
                if (!statement) {
                    const auto tail = std::string_view(*file->text).substr(end_of(operand.span));
                    if (!tail.starts_with('.') || tail.starts_with("..")) continue;
                }
                if (const auto* value = unit.expression_for(id))
                    remember({value->type, value->scalar, receiver_storage::temporary, value->constant, !operand.unsafe_context});
            }
        }
        // Imported functions can provide the type of a local or the receiver
        // of a member access. Keep the actual workspace definitions available
        // to the lightweight binder, including unsaved editor buffers.
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (i == index || is_header(files[i].uri)) continue;
            const auto& space = context.files[i].scope.name;
            const bool imported = std::ranges::contains(unit.scope.imports, space);
            document dependency;
            dependency.saved = files[i].text;
            dependency.project = files[i].module;
            dependency.index_only = files[i].index_only;
            dependency.signatures = files[i].signatures;
            if (!space.empty()) result.modules[space][files[i].uri] = dependency;
            if ((space == unit.scope.name || imported) && !files[i].uri.starts_with("jvav-stdlib:"))
                result.dependencies[files[i].uri] = std::move(dependency);
        }
        // A member request only needs the imported alias, if any. For
        // names, defer documentation and signatures until the label matches.
        if (member && (owner.empty() || !std::ranges::any_of(unit.scope.imports, [&](const auto& space) { return short_name(space) == owner; })))
            return result;
        if (!member) result.prefix = prefix.substr(before.size());
        if (!member) suggest_types(result.prefix, false, {}, [&](const auto& table, std::string_view path, int kind, std::string_view detail, std::optional<template_source> source = {}) {
            if (source && source->file_index == index) return;
            if (!source) {
                const auto found = concept_names.find(path);
                // Built-in types are also present in the local preview.
                if (found == concept_names.end() || found->second.file_index == index) return;
            }
            const auto space = completion_import(unit.scope, table, path);
            if (!space) return;
            if (source) {
                const auto& owner = files[source->file_index];
                if (hidden_header_name(owner.uri, path)) return;
                if (!space->empty() && is_header(owner.uri)) return;
            }
            json::object item{{"label", short_name(path)}, {"kind", kind}, {"detail", detail}};
            if (source) attach_completion_documentation(item, source->file_index, definition(*source).span);
            result.entries.push_back({std::string(*space), std::make_shared<const json::object>(std::move(item)), false, source && !files[source->file_index].uri.starts_with("jvav-stdlib:")});
        });
        completion_lookup constants(unit.scope, context.constants), functions(unit.scope, context.functions);
        auto collect = [&](completion_lookup<symbol_id>& lookup, std::string_view path, symbol_id id) {
            if (id.file_index == index) return;
            const auto& file = files[id.file_index];
            const auto& module = context.files[id.file_index].scope.name;
            if (member ? short_name(module) != owner : !matches_completion(short_name(path), result.prefix)) return;
            if (hidden_header_name(file.uri, path)) return;
            if (member) {
                if (library_implementation(file.uri, path)) return;
                if (!std::ranges::contains(unit.scope.imports, module) || context.declarations.namespaces.contains(owner) || !selects_function(context, unit.scope, owner, path, id)) return;
                if (auto item = completion_item(id)) result.qualified[std::string(owner)].push_back({{}, std::move(item), requires_unsafe_call(id)});
                return;
            }
            const auto space = lookup(path);
            if (!space || (!space->empty() && is_header(file.uri))) return;
            if (auto item = completion_item(id)) {
                const bool unsafe_call = std::holds_alternative<function_symbol>(context[id].value) && requires_unsafe_call(id);
                result.entries.push_back({std::string(*space), std::move(item), unsafe_call, !file.uri.starts_with("jvav-stdlib:")});
            }
        };
        if (member) {
            for (const auto& [key, id] : context.functions) collect(functions, context[id].name, id);
            return result;
        }
        const auto& catalog = indexed_names();
        const auto headers = indexed_constants();
        std::size_t ranked_imports = 0;
        catalog.search(unit.scope, headers, result.prefix, {}, [&](std::size_t i, bool ranked) {
            const auto before = result.entries.size();
            const auto& name = catalog.entries[i];
            using entry = completion_index::entry;
            if (name.origin == entry::header) {
                auto& header = headers[name.header_index];
                if (const auto space = constants(header.path)) result.entries.push_back({std::string(*space), header.completion(), false, header.workspace});
            } else if (name.origin == entry::constant) {
                if (const auto it = context.constants.find(name.key); it != context.constants.end()) collect(constants, it->first, it->second);
            } else if (const auto it = context.functions.find(name.key); it != context.functions.end()) {
                collect(functions, context[it->second].name, it->second);
            }
            if (ranked && result.entries.size() != before) {
                result.entries.back().ranked = true;
                ++ranked_imports;
            }
            return ranked_imports > import_limit;
        });
        result.ranked_page = ranked_imports > import_limit;
        // The one-file preview has no machine declarations from other
        // modules. Capture these forms before the local shadowing check.
        json::array forms;
        suggest_instruction_names(forms, unit.scope, result.prefix, nullptr, {});
        for (auto& item : forms) result.entries.push_back({{}, std::make_shared<const json::object>(std::move(item.as_object()))});
        return result;
    }

    // A name preview is short lived. Bind a workspace namespace only when it
    // can contribute a label or the meaning of a candidate. Follow imports
    // across all files of a namespace, including cycles and qualified uses.
    struct preview_rank {
        bool fuzzy;
        std::size_t length;
        std::string_view label, space;
        auto operator<=>(const preview_rank&) const = default;
    };

    static preview_rank rank_workspace_name(std::string_view label, std::string_view space, std::string_view word) {
        return {!label.starts_with(word), label.size(), label, space};
    }

    static std::optional<preview_rank> select_name_providers(documents& workspace, const std::string& uri, std::string_view word, std::size_t limit, bool prefix_only = false) {
        std::multimap<std::string_view, const source_index*> providers;
        std::set<std::string_view> needed;
        std::vector<std::string_view> pending;
        auto require = [&](std::string_view name) {
            if (needed.insert(name).second) pending.push_back(name);
        };
        const auto& scope = workspace.at(uri).index->scope;
        require(scope.name);
        for (const auto& name : scope.imports) require(name);
        std::set<preview_rank> page;
        std::map<std::string_view, preview_rank> best;
        bool skipped_fuzzy = false;
        for (const auto& [path, input] : workspace) {
            const auto& index = *input.index;
            const auto& name = index.scope.name;
            providers.emplace(name, &index);
            if (name.empty() || !index.preview_names || index.extensions) {
                require(name);
                continue;
            }
            if (needed.contains(name)) continue;
            for (const auto span : *index.preview_names) {
                const auto label = span.text(*input.text());
                // A full prefix page outranks every fuzzy candidate. Keep
                // a lower bound for the existing post-bind cutoff check.
                if (prefix_only && !label.starts_with(word)) {
                    skipped_fuzzy = true;
                    continue;
                }
                if (!matches_completion(label, word)) continue;
                if (!limit || label == word) {
                    require(name);
                    break;
                }
                const auto rank = rank_workspace_name(label, name, word);
                auto [entry, added] = best.try_emplace(name, rank);
                if (!added && rank < entry->second) entry->second = rank;
                if (page.size() <= limit || rank < *page.rbegin()) {
                    page.insert(rank);
                    if (page.size() > limit + 1) page.erase(std::prev(page.end()));
                }
            }
        }
        for (const auto& [name, rank] : best)
            if ((!prefix_only || !rank.fuzzy) && rank <= *page.rbegin()) require(name);
        while (!pending.empty()) {
            const auto [first, last] = providers.equal_range(pending.back());
            pending.pop_back();
            for (auto it = first; it != last; ++it) {
                const auto& index = *it->second;
                for (const auto& name : index.scope.imports) require(name);
                for (const auto& name : index.preview_qualifiers) require(name);
                if (index.default_hash) require(mamba::library_roles::hash_fields);
            }
        }
        std::optional<preview_rank> omitted;
        if (skipped_fuzzy) omitted = preview_rank{true, 0, {}, {}};
        for (const auto& [name, rank] : best)
            if (!needed.contains(name) && (!omitted || rank < *omitted)) omitted = rank;
        std::erase_if(workspace, [&](const auto& entry) { return !needed.contains(entry.second.index->scope.name); });
        return omitted;
    }

    // A sparse prefix needs fuzzy candidates from the start. Probe the
    // sorted library labels first so it doesn't cost a second workspace bind.
    static bool has_library_prefix_page(const documents& inputs, std::string_view word, std::size_t limit, bool include_headers) {
        std::size_t count = 0;
        for (const auto& [path, input] : inputs) {
            const auto& catalog = input.completions;
            if (!catalog.target || catalog.names.empty()) continue;
            const auto last = std::ranges::partition_point(catalog.names, [](const auto& entry) { return !entry.instruction; });
            auto label = [&](const library_name& entry) { return catalog.labels.substr(entry.label, entry.length); };
            auto first = std::ranges::lower_bound(catalog.names.begin(), last, word, {}, label);
            for (; first != last && label(*first).starts_with(word); ++first)
                if ((first->targets & catalog.target) && !first->primitive && !first->unsafe_call && first->length > word.size() && ++count > limit) return true;
        }
        // Native imports compete for the same slots. The real page below
        // still has to prove that enough of these names are usable here.
        return include_headers && header_index::standard_prefix_count(word.front()) > limit - count;
    }

    std::optional<analysis::name_completion> analysis::startup_completion(const documents& inputs, const std::string& uri, const json::value& params, const language_pack& language) const {
        const auto current = inputs.find(uri);
        if (current == inputs.end() || uri.starts_with("jvav-stdlib:")) return {};
        const auto& text = *current->second.text();
        const auto prefix = text_before_cursor(text, params);
        const auto start = prefix.find_last_not_of(identifier_characters) + 1;
        const auto separator = prefix.substr(0, start).find_last_not_of(" \t\r\n");
        if (start == prefix.size() || prefix[start] == '_' || (separator != prefix.npos && prefix[separator] == '.')) return {};

        // Preindexed names need no syntax or symbols. Use the live buffer
        // for changed providers, even when the disk copy has a catalog.
        documents workspace;
        for (const auto& [path, source] : inputs) {
            if (source.completions.target && !source.completions.labels.empty()) continue;
            if (path.starts_with("jvav-stdlib:")) return {};
            workspace.emplace(path, source);
        }
        if (!workspace.contains(uri)) return {};
        const auto word = prefix.substr(start);
        auto bind = [&](const documents& sources) {
            auto local = header_preview(language);
            local->update(sources, uri, {}, {}, prefix.size());
            return local->edited_name(uri, text, &params, nullptr, &inputs);
        };
        // Even a library prefix outranks a fuzzy workspace hit. For the
        // first letter, try binding just prefix providers before pulling in
        // modules that only contain the letter inside a name.
        bool prefix_only = word.size() == 1 && workspace.size() > 1 && has_library_prefix_page(inputs, word, import_limit, bool(available_headers));
        for (;;) {
            auto selected = workspace;
            const auto omitted = select_name_providers(selected, uri, word, import_limit, prefix_only);
            if (selected.size() == inputs.size()) return {};
            auto choices = bind(selected);
            if (!choices) return {};
            if (!omitted) return choices;
            // Lexical hits include private names, shadowed functions and
            // unsafe calls. Only trust the cutoff if real eligible imports
            // fill the page plus the sentinel that requests a narrower list.
            std::size_t ahead = 0;
            for (const auto& candidate : choices->imports) {
                const std::string_view label = candidate.item->at("label").as_string();
                if (label == word || !matches_completion(label, word)) continue;
                const bool earlier = candidate.workspace ? rank_workspace_name(label, candidate.space, word) < *omitted
                                                         : omitted->fuzzy && label.starts_with(word);
                if (earlier) ++ahead;
            }
            if (ahead > import_limit) return choices;
            if (prefix_only && omitted->fuzzy) {
                prefix_only = false;
                continue;
            }
            select_name_providers(workspace, uri, word, 0);
            return bind(workspace);
        }
    }

    std::optional<json::value> analysis::startup_members(const documents& inputs, const std::string& uri, const json::value& params, std::string_view receiver, const language_pack& language) const {
        const auto root = receiver.substr(0, receiver.find('.'));
        if (root.empty() || uri.starts_with("jvav-stdlib:")) return {};
        const auto current = inputs.find(uri);
        if (current == inputs.end()) return {};
        const auto& source = current->second;
        const auto& index = *source.index;
        const auto& scope = index.scope;
        const auto& text = *source.text();
        const auto prefix = text_before_cursor(text, params);
        if (!index.import_uses || index.extensions || index.declares_types) return {};
        // Require a real identifier at the cursor. Another occurrence
        // could declare a local or a parameter hiding the imported name.
        const auto dot = prefix.find_last_not_of(identifier_characters);
        if (dot == prefix.npos || !dot || prefix[dot] != '.') return {};
        const auto end = prefix.find_last_not_of(" \t\r\n", dot - 1);
        if (end == prefix.npos) return {};
        bool found = false;
        for (const auto& use : *index.import_uses) {
            if (use.name.text(text) != root) continue;
            using role = source_index::import_use::role;
            if (use.kind == role::member || use.kind == role::member_value) continue;
            if (use.kind != role::name) return {};
            if (use.name.offset + receiver.size() == end + 1) {
                if (prefix.substr(0, use.name.offset).ends_with("::")) return {};
                found = true;
                continue;
            }
            const auto next = text.find_first_not_of(" \t\r\n", end_of(use.name));
            if (next == text.npos || text[next] != '.') return {};
        }
        if (!found) return {};
        auto imported = [&](std::string_view name) { return name == scope.name || std::ranges::contains(scope.imports, name); };
        // A precomputed page cannot account for a visible compatibility alias.
        for (const auto& alias : library_roles::compatibility_aliases)
            if (root == alias.name && imported(alias.space)) return {};
        const library_members* page = nullptr;
        for (const auto& [path, provider] : inputs) {
            if (path == uri) continue;
            const auto& catalog = provider.completions;
            const auto& name = provider.index->scope.name;
            // Extensions from unimported workspace modules are auto-import
            // candidates too. A bundled page cannot describe those methods.
            if (!catalog.target && provider.index->extensions) return {};
            if (!imported(name)) continue;
            if (!catalog.target) {
                // Checkout-only runtime files may have no namespace. They
                // cannot hide a receiver whose spelling they never mention.
                if (name.starts_with("std.") || provider.text()->contains(root)) return {};
                continue;
            }
            for (const auto& candidate : catalog.members) {
                if (candidate.receiver != receiver || !(candidate.targets & catalog.target)) continue;
                if (page) return {};
                page = &candidate;
            }
        }
        if (!page) return {};

        // Only parse the current buffer to recover its effective permissions
        // and insertion point. No symbol IDs cross the snapshot boundary.
        auto local = header_preview(language);
        local->update({*current}, uri, {}, {}, prefix.size());
        if (!local->caller_at(0, end) || !in_safe_context(local->context.files[0].syntax.tree, end)) return {};
        const auto insertion = local->import_point(0);
        auto items = json::parse(page->items);
        bool ambiguous = false;
        const auto qualified = scope.imported_namespace(root, ambiguous);
        if (receiver.ends_with("()") && (ambiguous || !qualified.empty())) return {};
        const auto next = text.find_first_not_of(" \t", std::min(text.size(), text.find_first_not_of(identifier_characters, prefix.size())));
        const bool calling = next != text.npos && text[next] == '(';
        bool rerank = false;
        for (auto& value : items.as_array()) {
            auto& item = value.as_object();
            const auto kind = item.at("kind").to_number<unsigned>();
            if (kind == 20 && instructions.chinese) {
                // The prebuilt member page stores the English documentation once.
                auto* docs = item.if_contains("documentation");
                if (docs && docs->is_object()) {
                    auto* value = docs->as_object().if_contains("value");
                    if (value && value->is_string()) {
                        const std::string_view english = value->as_string();
                        const auto text = instructions.localized(english);
                        if (text != english) *value = text;
                    }
                }
            }
            const bool function = kind == 3;
            // The index also includes functions usable only as callbacks.
            if (function && (ambiguous || calling)) return {};
            const auto* details = item.if_contains("labelDetails");
            if (!details || !details->as_object().contains("description")) continue;
            const std::string space(details->at("description").as_string());
            // A type and a namespace may have the same short name. Only a
            // directly imported namespace is visible once that name is taken.
            if (function && ((!qualified.empty() && qualified != space) || space == scope.name)) return {};
            if (imported(space)) {
                item.erase("labelDetails");
                if (function) item.erase("sortText");
                else {
                    // rank_member places the import flag just after the group.
                    item.at("sortText").as_string()[1] = '0';
                    rerank = true;
                }
            } else {
                insertion.attach(item, space);
            }
        }
        // Static methods and enum values retain declaration order.
        if (rerank) {
            if (std::ranges::any_of(items.as_array(), [](const auto& item) { return !item.as_object().contains("sortText"); })) return {};
            std::ranges::stable_sort(items.as_array(), {}, [](const json::value& item) -> std::string_view {
                return item.at("sortText").as_string();
            });
        }
        // Return the same page as a bound member request. The client filters
        // the typed suffix and can ask again as workspace extensions arrive.
        return json::object{{"isIncomplete", true}, {"items", std::move(items)}};
    }

    std::optional<json::value> analysis::complete_startup(const documents& inputs, const std::string& uri, const json::value& params, const language_pack& language) const {
        auto choices = startup_completion(inputs, uri, params, language);
        if (!choices) return {};
        auto items = choices->complete(params);
        if (items || !choices->pending_headers || choices->pending_headers->pending()) return items;
        // The initial header scan can finish even between lookup and rendering.
        // Refresh once against the finished index before binding a full preview.
        choices = startup_completion(inputs, uri, params, language);
        return choices ? choices->complete(params) : std::nullopt;
    }

    void analysis::suggest_library_names(const documents& inputs, const namespace_scope& scope, std::string_view word, bool safe_call, const std::map<std::string, symbol_id, std::less<>>& visible, json::array& result, std::vector<import_candidate>& imports) const {
        struct match {
            std::string_view label, space;
            std::size_t row;
            unsigned kind;
            bool workspace;

            json::object item() const {
                return {{"label", label}, {"kind", kind}, {"data", json::object{{"library", row}}}};
            }
        };
        // Match the separate function, constant and type tables used by
        // completion_lookup. A visible type cannot shadow a free function.
        auto lookup_key = [](std::string_view label, unsigned kind) {
            return std::tuple{label, kind == 3 || kind == 21 ? kind : 0u};
        };
        using key = std::tuple<std::string_view, unsigned>;
        std::map<key, std::string_view> direct;
        // A declaration from an already bound import (including C) can
        // shadow an automatic import or collide with a second visible name.
        // Own the labels because appending can relocate the result array.
        std::set<std::tuple<std::string, unsigned>, std::less<>> bound;
        std::set<key> ambiguous;
        for (const auto& item : result) {
            const auto* kind = item.as_object().if_contains("kind");
            if (!kind || item.as_object().contains("jvavImport")) continue;
            const auto k = kind->to_number<unsigned>();
            if (k == 3 || k == 7 || k == 8 || k == 13 || k == 21 || k == 22)
                bound.emplace(lookup_key(item.at("label").as_string(), k));
        }
        struct visible_match {
            std::string_view label, space, payload;
            unsigned kind;
        };
        std::vector<visible_match> local;
        std::vector<match> page;
        page.reserve(import_limit + 1);
        auto rank = [&](const match& entry) {
            return import_rank(entry.label, entry.space, entry.workspace, entry.label.starts_with(word));
        };
        auto offer = [&](const match& entry) {
            if (entry.label == word) {
                if (!direct.contains(lookup_key(entry.label, entry.kind)))
                    imports.push_back({std::string(entry.space), std::make_shared<const json::object>(entry.item()), entry.workspace});
                return;
            }
            // Keep one extra candidate for isIncomplete. Exact alternatives
            // and directly visible names never compete for these slots.
            if (page.size() > import_limit && rank(entry) >= rank(page.front())) return;
            if (direct.contains(lookup_key(entry.label, entry.kind))) return;
            if (page.size() > import_limit) {
                std::ranges::pop_heap(page, {}, rank);
                page.pop_back();
            }
            page.push_back(entry);
            std::ranges::push_heap(page, {}, rank);
        };
        enum class lookup { visible_names, instructions, prefix, fuzzy };
        const auto required = completion_letters(word);
        auto scan = [&](lookup mode) {
            for (const auto& [path, source] : inputs) {
                const auto& catalog = source.completions;
                const bool workspace = !path.starts_with("jvav-stdlib:");
                if (catalog.names.empty() || !catalog.target) continue;
                const std::string_view space = source.index->scope.name;
                const bool imported = space.empty() || space == scope.name || std::ranges::contains(scope.imports, space);
                if (!imported && explicit_import_only(space)) continue;
                if (mode != lookup::instructions && imported != (mode == lookup::visible_names)) continue;
                // Within each file the generator orders ordinary names and
                // instruction forms separately, then by label in each group.
                const auto split = std::ranges::partition_point(catalog.names, [](const auto& entry) { return !entry.instruction; });
                const auto last = mode == lookup::instructions ? catalog.names.end() : split;
                auto it = mode == lookup::instructions ? split : catalog.names.begin();
                auto label_of = [&](const library_name& name) { return catalog.labels.substr(name.label, name.length); };
                if (mode == lookup::prefix) it = std::ranges::lower_bound(it, last, word, {}, label_of);
                for (; it != last; ++it) {
                    if (mode != lookup::prefix && (it->letters & required) != required) continue;
                    const auto label = label_of(*it);
                    if (mode == lookup::prefix && !label.starts_with(word)) break;
                    if ((!imported && it->primitive) || !(it->targets & catalog.target) || (safe_call && it->unsafe_call)) continue;
                    // A fuzzy pass starts only when prefixes didn't fill the
                    // page. Once full, its worst entry is necessarily fuzzy.
                    // Within one origin, length rules out longer names before we
                    // touch the label bytes or probe either visibility map.
                    if (mode == lookup::fuzzy && page.size() > import_limit && workspace == page.front().workspace && label.size() > page.front().label.size()) continue;
                    if (mode == lookup::fuzzy && label.starts_with(word)) continue;
                    if ((mode != lookup::prefix && !matches_completion(label, word)) || visible.contains(label)) continue;
                    const auto name = lookup_key(label, it->kind);
                    if (bound.contains(name)) {
                        if (mode == lookup::visible_names && space != scope.name) {
                            const auto path = qualify(scope.name, label);
                            const auto local_name = it->kind == 3 ? context.functions.contains(path)
                                : it->kind == 21 ? context.constants.contains(path) : context.declarations.types.contains(path);
                            if (!local_name) ambiguous.insert(name);
                        }
                        continue;
                    }
                    if (!imported && mode != lookup::instructions) {
                        offer({label, space, catalog.first + (it - catalog.names.begin()), it->kind, workspace});
                        continue;
                    }
                    const auto payload = instructions.chinese && it->localized != it->end
                        ? catalog.items.substr(it->localized, it->end - it->localized)
                        : catalog.items.substr(it->item, it->localized - it->item);
                    if (mode == lookup::instructions) {
                        if (direct.contains(lookup_key(label, 3))) continue;
                        // Instruction forms can change insertion text and
                        // filtering. The editor needs these before selection.
                        auto item = json::parse(payload);
                        if (!imported) item.as_object()["jvavImport"] = space;
                        result.push_back(std::move(item));
                    } else {
                        auto [prior, added] = direct.try_emplace(lookup_key(label, it->kind), space);
                        if (!added && prior->second != space && prior->second != scope.name)
                            prior->second = space == scope.name ? space : std::string_view{};
                        local.push_back({label, space, payload, it->kind});
                    }
                }
            }
        };
        scan(lookup::visible_names);
        if (!ambiguous.empty()) {
            result.erase(std::remove_if(result.begin(), result.end(), [&](const auto& item) {
                const auto* kind = item.as_object().if_contains("kind");
                return kind && ambiguous.contains(lookup_key(item.at("label").as_string(), kind->template to_number<unsigned>()));
            }), result.end());
        }
        for (const auto& entry : local)
            if (direct.at(lookup_key(entry.label, entry.kind)) == entry.space) result.push_back(json::parse(entry.payload));
        scan(lookup::instructions);
        scan(lookup::prefix);
        if (page.size() <= import_limit) scan(lookup::fuzzy);
        std::ranges::sort_heap(page, {}, rank);
        for (const auto& entry : page) {
            imports.push_back({std::string(entry.space), std::make_shared<const json::object>(entry.item()), entry.workspace});
        }
    }

    std::optional<analysis::name_completion> analysis::complete_edit(const completion_scope& scope, const std::string& uri, std::string_view text, const json::value& params, const language_pack& language) {
        analysis local(language, purpose::completion);
        local.available_headers = scope.headers;
        local.cpp_headers.cpp_names = scope.cpp_names;
        auto input = scope.dependencies;
        const auto prefix = text_before_cursor(text, params);
        const auto before = prefix.substr(0, prefix.find_last_not_of(identifier_characters) + 1);
        const auto dot = before.find_last_not_of(" \t\r\n");
        std::optional<std::string_view> qualifier;
        if (dot != before.npos && before[dot] == '.') {
            // If only the dot and its suffix were inserted, the compiler
            // already knows the result of this exact call, even if its
            // factory lives in a library absent from the local binder.
            const auto call = scope.receivers.find(dot);
            const auto end = std::min(text.size(), text.find_first_not_of(identifier_characters, before.size()));
            if (call != scope.receivers.end() && scope.source->starts_with(text.substr(0, dot)) &&
                std::string_view(*scope.source).substr(dot) == text.substr(end)) {
                const auto& position = params.at("position");
                name_completion edit;
                edit.mode = name_completion::lookup::member;
                edit.names = scope.members.at(call->second);
                edit.source = std::make_shared<const std::string>(text);
                edit.start = before.size();
                edit.end = end;
                edit.line = position.at("line").to_number<std::size_t>();
                edit.column = position.at("character").to_number<std::size_t>() - (prefix.size() - before.size());
                edit.word = text.substr(edit.start, edit.end - edit.start);
                return edit;
            }
            const auto owner = qualifier_before_dot(before.substr(0, dot));
            if (!native_namespace(owner)) qualifier = owner;
            const auto module = scope.modules.find(owner);
            if (module != scope.modules.end()) input.insert(module->second.begin(), module->second.end());
        }
        input[uri].saved = std::make_shared<const std::string>(text);
        input[uri].project = scope.project;
        // Workspace providers follow the same preview rules as the library:
        // keep inferred results and compile-time bodies, skip ordinary ones.
        local.update(input, uri, {}, {}, prefix.size());
        const auto index = std::ranges::lower_bound(local.files, uri, {}, &file::uri) - local.files.begin();
        const auto& expected = qualifier ? scope.member_declarations : scope.declarations;
        const bool unchanged = declaration_text(local.context.files[index].syntax.tree, text, qualifier.has_value()) == expected;
        // If a local preview cannot resolve the receiver, let the queued
        // revision answer instead of binding its library a second time.
        if (!unchanged) return {};
        return local.edited_name(uri, text, &params, &scope);
    }

    std::optional<analysis::name_completion> analysis::edited_name(std::string_view uri, std::string_view text, const json::value* request, const completion_scope* scope, const documents* startup) const {
        const auto file = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (file == files.end() || file->uri != uri) return {};
        const auto index = static_cast<std::size_t>(file - files.begin());
        const auto& syntax = context.files[index].syntax;
        const std::string_view previous = *file->text;
        const bool changed = previous != text;
        const auto cursor = !request ? static_cast<std::size_t>(std::ranges::mismatch(previous, text).in2 - text.begin())
                            : changed ? text_before_cursor(text, *request).size()
                                      : byte_at(text, syntax.lexical.line_starts, request->at("position"));
        const auto start = text.substr(0, cursor).find_last_not_of(identifier_characters) + 1;
        const auto end = std::min(text.size(), text.find_first_not_of(identifier_characters, start));
        // A just-typed dot has no member token yet. Only the preview has
        // bound the receiver in the current buffer, including any new locals.
        const bool dot = preview && request && start == end && start && text[start - 1] == '.';
        if ((!dot && start == end) || !previous.starts_with(text.substr(0, start))) return {};
        const auto old_end = std::min(previous.size(), previous.find_first_not_of(identifier_characters, start));
        if (previous.substr(old_end) != text.substr(end)) return {};
        const auto word = text.substr(start, end - start);
        const auto old_word = previous.substr(start, old_end - start);
        // Typing immediately before a keyword can form one identifier. Its
        // scope is the position before the old token, not after the keyword.
        const bool before_token = !old_word.empty() && cursor > start && text.substr(cursor, end - cursor) == old_word;
        if ((!dot && !is_identifier(word)) || (!before_token && !old_word.empty() && !is_identifier(old_word))) return {};
        const auto before = text.substr(0, start);
        const auto separator = before.find_last_not_of(" \t\r\n");
        const bool member = separator != before.npos && before[separator] == '.';
        if (scope && word.starts_with("_")) return {};
        const bool native = member && native_namespace(qualifier_before_dot(before.substr(0, separator)));
        // Reject changes outside the word before parsing. For an accepted
        // edit only its own body can supply the expression and initializer.
        std::vector<parse_result> parsed;
        if (changed) parsed = mamba::detail::parse_members({ &text, 1 }, {}, {}, syntax.language, {}, [cursor](std::size_t) {
            return mamba::detail::member_bodies{false, cursor};
        });
        const auto& current = parsed.empty() ? syntax : parsed.front();
        const auto& tree = current.tree;
        auto matches = [&](source_span span) { return span.offset == start && end_of(span) == end; };
        const bool expression = std::ranges::any_of(tree.nodes, [&](const auto& node) {
            if (const auto* call = std::get_if<call_expression>(&node.value)) return matches(call->name);
            if (const auto* path = std::get_if<qualified_name_expression>(&node.value)) return matches(path->member);
            if (const auto* op = std::get_if<unary_expression>(&node.value)) return op->operation == token_kind::dot && matches(op->operator_span);
            return std::holds_alternative<name_expression>(node.value) && matches(node.span);
        });
        if (!dot && !native && !expression) return {};
        const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
        const bool inside_body = std::ranges::any_of(members, [&](node_id id) {
            const auto& node = tree[id];
            if (const auto* fn = std::get_if<function_declaration>(&node.value)) {
                if (!fn->body() || !fn->machine_target.empty()) return false;
                const auto span = tree[*fn->body()].span;
                return span.offset <= start && end <= end_of(span);
            }
            return std::holds_alternative<variable_declaration>(node.value) && node.span.offset < start && end <= end_of(node.span);
        });
        if (!inside_body) return {};
        const auto& starts = syntax.lexical.line_starts;
        const std::size_t line = std::ranges::upper_bound(starts, start) - starts.begin() - 1;
        name_completion edit;
        edit.start = start;
        edit.end = old_end;
        edit.line = line;
        edit.column = file->utf16_offset(start) - file->utf16_offset(starts[line]);
        edit.word = word;
        if (scope && !scope->prefix.empty()) edit.prefix_length = scope->prefix.size();
        else if (request && !member && cursor > start) edit.prefix_length = cursor - start;
        completion_capture capture{ edit, {}, scope, startup };
        for (const auto& node : tree.nodes) {
            const auto* var = std::get_if<variable_declaration>(&node.value);
            if (var && node.span.offset < start && end <= end_of(node.span)) capture.initializers.push_back(var->name.offset);
        }
        auto members_at_dot = completions(index, before_token ? start : old_end, {}, &capture);
        if (native) {
            if (edit.mode != name_completion::lookup::native_namespace) return {};
        } else if (member) {
            // Member lookup only depends on the receiver. Keep the complete
            // list as in a dot-triggered request, including extension imports.
            if (!members_at_dot.is_array() || (members_at_dot.as_array().empty() && edit.mode != name_completion::lookup::member)) return {};
            edit.mode = name_completion::lookup::member;
            edit.names = std::move(members_at_dot.as_array());
            edit.source = file->text;
        }
        if (!edit.source || !edit.update(text)) return {};
        return edit;
    }

    bool analysis::name_completion::update(std::string_view text) {
        const std::string_view previous = *source;
        const auto suffix = previous.substr(end);
        if (text.size() < start + suffix.size()) return false;
        if (!text.starts_with(previous.substr(0, start)) || !text.ends_with(suffix)) return false;
        const auto next = text.substr(start, text.size() - start - suffix.size());
        // A member list depends only on the receiver. Other lists include
        // prefix-indexed imports and must be refreshed when the prefix changes.
        if ((ranked_page || pending_headers) && next != word) return false;
        if (mode != lookup::member && next.substr(0, prefix_length) != std::string_view(word).substr(0, prefix_length)) return false;
        if (!next.empty() && (next.find_first_not_of(identifier_characters) != next.npos || !is_identifier(next))) return false;
        // A cached list for 1.e must not survive the change to 1.e3.
        if (mode == lookup::member && start >= 2 && text[start - 1] == '.' && text[start - 2] >= '0' && text[start - 2] <= '9' &&
            (next.starts_with('e') || next.starts_with('E'))) {
            const auto prefix = text.substr(0, start + next.size());
            const auto line = prefix.substr(prefix.find_last_of("\r\n") + 1);
            if (token_at_cursor(lex({0, line}), line.size()).kind != token_kind::identifier) return false;
        }
        word = next;
        return true;
    }

    std::optional<json::value> analysis::name_completion::complete(const json::value& params) const {
        const auto& position = params.at("position");
        const auto character = position.at("character").to_number<std::size_t>();
        if (position.at("line").to_number<std::size_t>() != line || character < column || character - column > word.size()) return {};
        const auto prefix = std::string_view(word).substr(0, character - column);
        if (ranked_page && prefix.size() != prefix_length) return {};
        if (prefix.size() < prefix_length && mode == lookup::name) return {};
        const auto* options = params.as_object().if_contains("context");
        if (options && options->is_object()) {
            const auto* trigger = options->as_object().if_contains("triggerCharacter");
            if (trigger && !(prefix.empty() && *trigger == ".") && !(prefix.ends_with('_') && *trigger == "_")) return {};
        }
        if (pending_headers && pending_headers->supersedes_preview()) return {};
        // The cached ordinary and dot-triggered lists omit reserved functions.
        if (prefix.starts_with("__") && mode != lookup::native_namespace) return {};
        if (mode == lookup::member) {
            if (pending_headers) return json::object{{"isIncomplete", true}, {"items", names}};
            if (names.empty()) return json::object{{"isIncomplete", true}, {"items", json::array{}}};
            return names;
        }
        const auto* shared = params.as_object().if_contains("jvavSharedImports");
        using encoding = import_insertion::encoding;
        auto page = insertion;
        if (shared && *shared == true) page.format = encoding::shared;
        if (shared && *shared == "pattern" && prefix != "_") page.format = encoding::pattern;
        json::array result;
        result.reserve(names.size() + std::min(imports.size(), import_limit));
        for (const auto& item : names) {
            if (!matches_completion(item.at("label").as_string(), prefix)) continue;
            auto& copy = result.emplace_back(item).as_object();
            // Captured instruction forms share the insertion site with
            // ordinary imports. Standard clients need complete edits.
            if (page.format != encoding::pattern) {
                if (const auto* space = item.as_object().if_contains("jvavImport")) {
                    copy.erase("jvavImport");
                    insertion.attach(copy, space->as_string());
                }
            }
        }
        const bool incomplete = page.append_matches(result, imports, prefix);
        if (mode == lookup::name && prefix == "_") return instructions.references(prefix, nullptr, insertion, {}, std::move(result));
        const bool more_instructions = scope && instructions.suggest_assembly(result, *scope, prefix, page);
        return page.finish(std::move(result), incomplete || more_instructions || pending_headers);
    }

    analysis::visible_bindings analysis::bindings_at(std::size_t index, std::size_t byte, operand_scope scope,
                                                      std::span<const std::size_t> initializers) const {
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        const std::string_view text = *files[index].text;
        const auto prefix = text.substr(0, byte);
        // Follow just the scopes enclosing the cursor. A declaration becomes
        // visible after its initializer, and an unbraced body has its own scope.
        visible_bindings bindings;
        auto& [visible, enclosing, instruction_scope, property_field] = bindings;
        const bool global_operand = scope == operand_scope::global;
        auto add_variable = [&](node_id node) {
            const auto& syntax = tree[node];
            const auto* var = std::get_if<variable_declaration>(&syntax.value);
            if (!var || var->ignored_binding || end_of(syntax.span) >= byte) return;
            if (std::ranges::contains(initializers, var->name.offset)) return;
            if (const auto id = unit.symbol_for(node); id && !hidden_local(*id)) {
                visible.insert_or_assign(context[*id].name, *id);
            }
        };
        // Match and catch bindings can occur inside any operand. Each is
        // visible only in its own guard and body.
        if (scope == operand_scope::ordinary || scope == operand_scope::register_) {
            for (const auto& node : tree.nodes) {
                if (byte < node.span.offset || byte > end_of(node.span)) continue;
                if (const auto* attempt = std::get_if<try_expression>(&node.value)) {
                    for (const auto& handler : attempt->handlers) {
                        if (!handler.binding || byte < tree[handler.guard.value_or(handler.body)].span.offset) continue;
                        const auto body = tree[handler.body].span;
                        if (byte < end_of(body) || (byte == end_of(body) && !body.text(text).ends_with('}')))
                            add_variable(*handler.binding);
                    }
                    continue;
                }
                const auto* selection = std::get_if<match_statement>(&node.value);
                if (!selection || selection->form == match_form::iteration) continue;
                for (const auto& arm : selection->arms) {
                    if (arm.bindings.empty() || byte > end_of(tree[arm.body].span)) continue;
                    if (byte < tree[arm.guard.value_or(arm.body)].span.offset) continue;
                    for (auto binding : arm.bindings) add_variable(binding);
                }
            }
        }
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
                if (!fun->extension && !fun->accessor_name.empty()) {
                    if (!tree[*body].span.length) return;
                    if (!fun->parameters.empty() && fun->parameters.back().name.text(text) != "field") property_field = true;
                }
                instruction_scope = fun->machine_target.empty() && fun->evaluation == evaluation_policy::ordinary;
                if (global_operand) return;
                for (const auto& owner : lineage(fun->machine_target)) {
                    auto add_storage = [&](const auto& storage) {
                        const auto id = context.files[owner.file_index].symbol_for(storage.declaration);
                        if (id) visible.try_emplace(storage.id.text, *id);
                    };
                    for (const auto& reg : owner.syntax->registers) add_storage(reg);
                    for (const auto& array : owner.syntax->groups) add_storage(array);
                }
                if (const auto id = unit.symbol_for(node)) {
                    enclosing = id;
                    for (const auto param : std::get<function_symbol>(context[*id].value).parameters) {
                        if (!context[param].name.empty() && !context[param].is_implicit_local()) visible.insert_or_assign(context[param].name, param);
                    }
                }
                self(self, *body);
            } else if (const auto* block = std::get_if<block_statement>(&value)) {
                if (block->architecture_scope) return;
                for (const auto child : block->statements) {
                    add_variable(child);
                    self(self, child);
                }
            } else if (const auto* attempt = std::get_if<try_expression>(&value)) {
                self(self, attempt->body);
                for (const auto& handler : attempt->handlers) {
                    const auto span = tree[handler.body].span;
                    if (byte < span.offset || byte >= end_of(span)) continue;
                    self(self, handler.body);
                }
            } else if (const auto* loop = std::get_if<for_statement>(&value)) {
                add_variable(loop->initializer);
                self(self, loop->body);
            } else if (const auto* loop = std::get_if<pack_iteration>(&value)) {
                self(self, loop->body);
            } else if (const auto* loop = std::get_if<while_statement>(&value)) {
                self(self, loop->body);
            } else if (const auto* loop = std::get_if<do_while_statement>(&value)) {
                self(self, loop->body);
            } else if (const auto* selection = std::get_if<match_statement>(&value)) {
                for (const auto& arm : selection->arms) {
                    if (selection->form == match_form::iteration) {
                        // Unlike an ordinary arm, the guard and body are
                        // separated by the source, which sees the outer scope.
                        const auto within = [&](node_id part) {
                            const auto span = tree[part].span;
                            return byte >= span.offset && byte <= end_of(span);
                        };
                        if (!within(arm.body) && !(arm.guard && within(*arm.guard))) continue;
                        for (auto field : arm.bindings) add_variable(field);
                        if (!arm.pattern.length && selection->subject) {
                            const auto id = unit.symbol_for(*selection->subject);
                            if (id && context[*id].name == "it") visible.insert_or_assign("it", *id);
                            else if (!arm.bindings.empty()) {
                                if (const auto receiver = unit.symbol_for(arm.bindings.front())) visible.insert_or_assign("it", *receiver);
                            }
                        }
                    }
                    self(self, arm.body);
                }
                if (selection->fallback) self(self, *selection->fallback);
            } else if (const auto* branch = std::get_if<if_statement>(&value)) {
                self(self, branch->then_branch);
                if (branch->else_branch) self(self, *branch->else_branch);
            }
        };
        for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
            if (node.index > tree.root.index) break;
            if (scope == operand_scope::ordinary || global_operand) add_variable(node);
            visit(visit, node);
        }
        if (!global_operand) suggest_closure_locals(index, byte, visible, [&](node_id body) { visit(visit, body); });
        // A loop used as a value can be nested in an initializer or await.
        // Its bindings are visible only inside that loop.
        if (!global_operand) {
            for (auto it = tree.nodes.rbegin(); it != tree.nodes.rend(); ++it) {
                if (byte < it->span.offset || byte >= end_of(it->span)) continue;
                const auto* control = std::get_if<control_expression>(&it->value);
                if (control && control->kind == control_kind::loop) visit(visit, control->statement);
            }
        }
        return bindings;
    }

    json::value analysis::completions(std::size_t index, std::size_t byte, std::string_view trigger, completion_capture* capture, std::optional<header_language>* search, bool loading_headers, std::string_view exact_import, import_insertion::encoding format) const {
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        const std::string_view text = *files[index].text;
        json::array result;

        const auto& comments = unit.syntax.lexical.comments;
        const auto next = std::ranges::lower_bound(comments, byte, {}, &comment_span::offset);
        if (next != comments.begin()) {
            const auto& comment = *std::prev(next);
            const auto end = comment.offset + comment.length;
            if (byte < end || (byte == end && !text.substr(comment.offset, comment.length).ends_with("*/"))) return result;
        }

        // Reuse the lexer for the current line so escaped quotes behave the
        // same while typing as they do in a complete source file.
        const auto prefix = text.substr(0, byte);
        const auto start = prefix.find_last_of("\r\n") + 1;
        const auto line = prefix.substr(start);
        const auto original = line.substr(line.find_last_not_of(identifier_characters) + 1);
        const auto word = capture ? std::string_view(capture->choices.word).substr(0, capture->choices.prefix_length) : original;
        const auto first = line.find_first_not_of(" \t", line.rfind(';') + 1);
        const auto header = first == line.npos ? std::string_view{} : line.substr(first);
        const bool importing = header.starts_with("import ") || header.starts_with("import\t");
        const bool model = (header.starts_with("architecture ") || header.starts_with("architecture\t")) && header.contains(':') && !header.contains('{');
        auto statement = header.substr(header.find_last_of("{}") + 1);
        statement.remove_prefix(std::min(statement.size(), statement.find_first_not_of(" \t")));
        const bool overriding = (statement.starts_with("override ") || statement.starts_with("final override ")) && !statement.contains('(');
        const bool address_space = statement.starts_with("address_space ") || statement.starts_with("address_space\t");
        const auto& arguments = unit.syntax.machines.write_arguments;
        const auto argument = std::ranges::find_if(arguments, [&](source_span span) { return span.offset <= byte && byte <= end_of(span); });
        const bool in_mode = argument != arguments.end();
        const auto before_word = prefix.substr(0, byte - original.size());
        const auto separator = before_word.find_last_not_of(" \t\r\n");
        const bool after_dot = separator != prefix.npos && prefix[separator] == '.' && (!separator || prefix[separator - 1] != '.');
        const bool after_colon = separator != prefix.npos && prefix[separator] == ':' && !unit.syntax.machines.architectures.empty();
        const auto call = files[index].call_at(separator);
        const auto tokens = lex({ start, line });
        if (host_tools && header_paths && importing) {
            const auto path = std::visit([&](const auto& columns) -> std::optional<json::array> {
                using enum token_kind;
                for (std::size_t i = 2; i < columns.kinds.size(); ++i) {
                    if (columns.kinds[i - 2] != import_keyword || columns.kinds[i - 1] != identifier) continue;
                    const auto kind = line.substr(columns.starts[i - 1], columns.lengths[i - 1]);
                    const bool angle = (kind == "cpp" || kind == "objc") && columns.kinds[i] == less;
                    if (kind != "cpp" && kind != "C" && kind != "objc") continue;
                    if (!angle && columns.kinds[i] != unterminated_string) continue;
                    const auto literal = line.substr(columns.starts[i]);
                    if ((!angle && !literal.starts_with('"')) || literal.contains('\\') || literal.contains('\0')) continue;
                    if (angle && literal.find_first_of(">\t ;") != literal.npos) continue;
                    return header_completions(index, byte, literal.substr(1), kind, angle, search);
                }
                return {};
            }, tokens);
            if (path) return *path;
        }
        if (trigger == "\"" || trigger == "/") return result;
        const auto tail = token_at_cursor(tokens, line.size());
        bound_expression literal;
        switch (tail.kind) {
            case token_kind::floating_number:
            case token_kind::invalid_floating:
                if (!line.ends_with('.')) return result;
                literal = integer_before_dot(tail.text(line).substr(0, tail.length - 1));
                if (literal.type == type_symbol::error) return result;
                break;
            case token_kind::number:
            case token_kind::wide_number:
            case token_kind::invalid_integer:
            case token_kind::unterminated_string:
            case token_kind::unterminated_character:
            case token_kind::range_closed:
            case token_kind::range_until:
            case token_kind::ellipsis:
                return result;
            default: break;
        }

        const auto position = in_mode || importing ? instruction_position::outside : suggest_instruction_syntax(result, index, before_word);
        if (position == instruction_position::argument) return result;
        const bool layout_query = prefix.contains("offsetof") || prefix.contains("alignof") || prefix.contains("sizeof");
        const bool argument_start = separator != prefix.npos && (prefix[separator] == '(' || prefix[separator] == ',');
        const auto argument_separator = after_dot ? prefix.substr(0, separator).find_last_not_of(" \t\r\n") : separator;
        const bool argument_value = argument_separator != prefix.npos && (prefix[argument_separator] == '(' || prefix[argument_separator] == ',' || prefix[argument_separator] == ':');
        const auto active = !importing && !in_mode && (argument_value || prefix.contains('<') || layout_query || imports_native_instructions(unit.scope))
            ? arguments_at(index, byte) : std::nullopt;
        if (active && active->layout && active->layout->name == "offsetof" && active->position) {
            if (active->position != 1 || before_word.size() < active->name_offset) return result;
            return offset_fields(index, before_word.substr(active->name_offset));
        }
        const bool in_callback_type = std::ranges::any_of(tree.function_types, [&](const auto& fn) {
            return byte > fn.span.offset && (byte <= end_of(fn.span) ||
                (!fn.result.length && prefix.find_first_not_of(" \t\r\n", end_of(fn.span)) == prefix.npos));
        });
        const bool layout_operand = active && active->layout && active->position == 0 && active->layout->name != "alignas" && active->layout->name != "pack";
        const bool accepts_expression = layout_operand && (active->layout->name == "sizeof" || active->layout->name == "alignof");
        const bool in_template = active && active->template_arguments;
        const auto choices = in_template ? template_arguments_at(*active) : template_argument_choices{};
        const bool value_argument = !choices.value_types.empty();
        const bool mixed_arguments = value_argument && choices.accepts_type;
        const auto annotation = type_annotation_at(tree, text, byte);
        const bool type_operand = in_callback_type || layout_operand || annotation != type_site::none;
        const bool types_only = (type_operand || in_template) && !accepts_expression && !value_argument;
        const auto next_token = text.find_first_not_of(" \t", std::min(text.size(), text.find_first_not_of(identifier_characters, byte)));
        // A bare function name can also be taken as a callback. A method
        // receiver or an existing argument list makes the call unambiguous.
        const bool calling = next_token != text.npos && text[next_token] == '(';
        const bool safe_context = (after_dot || calling) && in_safe_context(tree, after_dot ? separator : before_word.size());
        const bool safe_call = safe_context && calling;
        // Reserved names are absent from the public index. A direct prefix
        // lookup keeps instruction completion independent of the catalog.
        auto append_internal = [&](json::array& items, std::string_view space) {
            if (!word.starts_with("__") || !space.starts_with("std.")) return;
            const auto prefix = qualify(space, word);
            for (auto it = context.functions.lower_bound(prefix); it != context.functions.end() && it->first.starts_with(prefix); ++it) {
                const auto id = it->second;
                if (context.files[id.file_index].scope.name != space || !library_implementation(files[id.file_index].uri, context[id].name)) continue;
                if (safe_call && requires_unsafe_call(id)) continue;
                if (auto item = completion_item(id)) items.push_back(*item);
            }
        };
        auto append_visible_internal = [&](json::array& items) {
            if (!word.starts_with("__")) return;
            append_internal(items, unit.scope.name);
            for (const auto& space : unit.scope.imports)
                if (space != unit.scope.name) append_internal(items, space);
        };
        auto suggest_static = [&](std::string_view qualifier, const member_access_scope& access) {
            bool ambiguous = false;
            const auto type = context.declarations.resolve(unit.scope, qualifier, ambiguous);
            if (is_native_type(type)) {
                suggest_static_methods(result, type, access, safe_context);
            } else if (const auto it = unit.scope.lookup(record_templates, qualifier, ambiguous); it != record_templates.end())
                suggest_methods(result, it->first, access, safe_context);
        };
        // Resolve :: before receiver completion, even when a local shadows
        // the first component. Rooted references never need an import edit.
        if (line.contains("::")) {
            const auto root = std::visit([&](const auto& columns) -> std::optional<std::string> {
                using enum token_kind;
                const auto& kinds = columns.kinds;
                auto end = kinds.size();
                if (!original.empty() && end && kinds[end - 1] == identifier) --end;
                auto first = end;
                while (first >= 2 && kinds[first - 1] == dot && kinds[first - 2] == identifier) first -= 2;
                if (first < 2 || kinds[first - 1] != colon || kinds[first - 2] != colon ||
                    columns.starts[first - 2] + 1 != columns.starts[first - 1]) return {};
                std::string path;
                for (auto i = first; i < end; i += 2) {
                    if (!path.empty()) path += '.';
                    path += line.substr(columns.starts[i], columns.lengths[i]);
                }
                return path;
            }, tokens);
            if (root) {
                if (capture) return nullptr;
                auto items = global_completions(index, *root, word, safe_call);
                if (root->empty()) append_visible_internal(items);
                else {
                    append_internal(items, *root);
                    suggest_static(*root, access_scope(index, caller_at(index, byte)));
                    for (auto& item : result) {
                        const std::string_view label = item.at("label").as_string();
                        if (!matches_completion(label, word)) continue;
                        const auto path = qualify(*root, label);
                        if (context.functions.contains(path) || context.functions.contains(private_name(path, index))) continue;
                        items.push_back(std::move(item));
                    }
                }
                return items;
            }
        }
        const auto* peers = capture ? capture->peers : nullptr;
        bool resolved = false;
        std::vector<call_signature> signatures;
        if (active && argument_value && !types_only && !active->template_arguments && (prefix[argument_separator] != ':' || !active->argument_label.empty())) {
            signatures = call_signatures(index, byte, *active);
            suggest_enum_arguments(result, index, word, *active, signatures, after_dot ? std::optional{separator} : std::nullopt);
            if (after_dot) return result;
        }
        const bool pending_headers = after_dot && available_headers && available_headers->pending();
        auto members = after_dot && !types_only && !importing ? suggest_fields(index, before_word, literal, safe_context, peers, resolved) : std::nullopt;
        // A C++ specialization may still need Clang. A Jvav receiver
        // resolved by this revision can answer independently of that work.
        if (loading_headers && !resolved && after_dot) {
            const auto path = qualifier_before_dot(prefix.substr(0, separator));
            if (!native_namespace(path) && !context.declarations.namespaces.contains(path) && child_namespaces(path).empty()) return nullptr;
        }
        if (members) {
            if (pending_headers) {
                if (!capture) return json::object{{"isIncomplete", true}, {"items", std::move(*members)}};
                capture->choices.pending_headers = available_headers;
            }
            // A resolved receiver with zero viable methods can answer now.
            // An unbound call still has to wait for the project or Clang.
            if (preview && resolved && members->empty() && (peers || !preview_namespaces.empty())) {
                if (!capture) return json::object{{"isIncomplete", true}, {"items", json::array{}}};
                capture->choices.mode = name_completion::lookup::member;
            }
            return std::move(*members);
        }
        const bool in_register = active && active->register_position.has_value();
        std::optional<instruction_slot> slot;
        if (active && active->accepts_register() && register_operand_name.starts_with(word)) {
            result.push_back(json::object{
                { "label", register_of.label }, { "kind", 3 }, { "detail", register_of.name },
                { "documentation", json::object{ { "kind", "markdown" }, { "value", instructions.description(register_of) } } }
            });
        }
        if (!in_register && !type_operand && !in_template && !importing && !in_mode && position == instruction_position::outside && statement.contains('('))
            slot = suggest_operands(result, index, byte, statement, word);
        const auto lead = line.substr(0, line.size() - original.size());
        const auto preceding = lead.substr(0, lead.find_last_not_of(" \t") + 1);
        if (lead.size() != preceding.size() && preceding.ends_with("ensures result") && matches_completion("from", word))
            return json::array{json::object{{"label", "from"}, {"kind", 14}, {"detail", "ensures result from"}}};
        if (preceding.ends_with("unsafe") && matches_completion("naked", word))
            result.push_back(json::object{{"label", "naked"}, {"kind", 14}, {"detail", "unsafe naked fun"}});
        if ((trigger == "," || trigger == "<") && !in_template && !type_operand) return result;
        const auto* arrow = separator != prefix.npos && prefix[separator] == '>' ? files[index].name_at(separator) : nullptr;
        const bool after_lambda = arrow && std::holds_alternative<closure_site>(arrow->target);
        if (trigger == " " && !slot && !in_register && !in_template && !type_operand && !importing && !model && !overriding && !address_space && !in_mode && call == call_context::ordinary && !after_colon && !after_lambda) return result;
        if (trigger == "(" && !slot && !in_register && !type_operand && !in_mode && header != "instruction(" && call == call_context::ordinary) return result;

        const auto& declarations = context.declarations;
        auto integer_limits = [&](type_symbol type) {
            json::array items;
            for (const auto& member : integer_type_members()) {
                items.push_back(json::object{
                    { "label", member.name }, { "kind", 21 }, { "detail", integer_member_signature(type, member.name) },
                    { "documentation", json::object{ { "kind", "markdown" }, { "value", instructions.localized(member.description) } } }
                });
            }
            return items;
        };
        if (const auto* name = files[index].name_at(byte); name && !types_only && !importing) {
            if (const auto* field = std::get_if<record_member>(&name->target); field && !name->declaration) return member_completions(index, {field->type}, peers);
            if (const auto* part = std::get_if<target_access>(&name->target); part && *part != target_access::receiver) {
                result.push_back(json::object{
                    { "label", "supports" }, { "kind", 2 }, { "detail", supports_signature },
                    { "documentation", json::object{ { "kind", "markdown" }, { "value", instructions.localized(supports_description) } } }
                });
                result.push_back(json::object{
                    { "label", "choose" }, { "kind", 2 }, { "detail", choose_signature },
                    { "documentation", json::object{ { "kind", "markdown" }, { "value", instructions.localized(choose_description) } } }
                });
                return result;
            }
            if (const auto* access = std::get_if<member_access>(&name->target)) {
                if (is_integer(access->receiver)) return integer_limits(access->receiver);
                return member_completions(index, {access->receiver}, peers);
            }
        }
        if (model) {
            for (const auto& file : context.files) {
                for (const auto& candidate : file.syntax.machines.architectures) {
                    if (candidate.id.span.offset < byte && byte <= end_of(candidate.span) && &file == &unit) continue;
                    result.push_back(json::object{ { "label", candidate.id.text }, { "kind", 7 } });
                }
            }
            return result;
        }
        if (importing) {
            const auto after_c_header = std::visit([&](const auto& columns) {
                using enum token_kind;
                auto n = columns.kinds.size();
                if (n && !original.empty() && columns.kinds.back() == identifier) --n;
                return n >= 3 && columns.kinds[n - 3] == import_keyword && columns.kinds[n - 2] == identifier &&
                    line.substr(columns.starts[n - 2], columns.lengths[n - 2]) == "C" && columns.kinds[n - 1] == string_literal;
            }, tokens);
            if (after_c_header) {
                if (matches_completion("link", word)) result.push_back(json::object{ { "label", "link" }, { "kind", 14 } });
                return result;
            }
            // Replace only the current segment. VS Code filters against the
            // text inside this range, which excludes any already typed dots.
            const auto path = header.substr(6);
            const auto segment = path.find_last_of(" \t.") + 1;
            const auto parent = path_name(path.substr(0, segment));
            if (!parent.empty() && !parent.ends_with('.')) return result;
            const auto offset = byte - (path.size() - segment);
            const auto suffix = text.substr(byte).find_first_not_of(identifier_characters);
            const auto end = suffix == text.npos ? text.size() : byte + suffix;
            const auto replacement = range(index, { offset, end - offset });
            const auto current = parent + std::string(text.substr(offset, end - offset));
            const auto& spaces = preview_namespaces.empty() ? declarations.namespaces : preview_namespaces;
            for (const auto& space : spaces) {
                if (!space.starts_with(parent) || space == unit.scope.name) continue;
                if (space != current && std::ranges::contains(unit.scope.imports, space)) continue;
                const auto tail = std::string_view(space).substr(parent.size());
                if (tail.empty()) continue;
                json::object edit{ { "range", replacement }, { "newText", tail } };
                result.push_back(json::object{
                    { "label", space }, { "filterText", tail }, { "kind", 9 }, { "textEdit", std::move(edit) }
                });
            }
            return result;
        }
        if (header.starts_with("instruction(") && !header.contains(')')) {
            for (const auto& file : context.files) {
                for (const auto& arch : file.syntax.machines.architectures) {
                    if (std::ranges::any_of(arch.hooks, [](const auto& h) { return !h.code.function; })) continue;
                    result.push_back(json::object{ { "label", arch.id.text }, { "kind", 9 } });
                }
            }
            return result;
        }
        const auto* machine_body = machine_body_at(unit.syntax, text, byte);
        const bool selecting = machine_body && machine_body->selects_instructions();
        std::string_view features;
        if (machine_body) {
            const auto type = machine::cpu_feature_type(context, machine_body->machine_target);
            if (is_enum_type(type)) features = declarations.definition(type).name;
        }
        for (const auto& arch : unit.syntax.machines.architectures) {
            if (in_mode || call == call_context::feature_query) break;
            if (byte < arch.span.offset || byte > end_of(arch.span) || (arch.complete && byte == end_of(arch.span))) continue;
            const auto bases = lineage(arch.id.text);
            if (call == call_context::register_request) {
                suggest_storage(result, bases, storage_context::register_request);
                return result;
            }
            for (const auto& structure : arch.records) {
                if (structure.id.text.empty() || byte <= end_of(structure.id.span) || byte >= end_of(structure.span)) continue;
                if (!after_colon) {
                    for (const auto* keyword : { "val", "var" }) result.push_back(json::object{ { "label", keyword }, { "kind", 14 } });
                    return result;
                }
                suggest_storage(result, bases, storage_context::parameter_type);
                for (const auto& type : builtin_types) {
                    if (type.type != type_symbol::void_type) result.push_back(json::object{ { "label", type.name }, { "kind", 7 } });
                }
                for (const auto* type : { "bitint", "ubitint" }) result.push_back(json::object{ { "label", type }, { "kind", 7 } });
                return result;
            }
            const bool stack = uses_operand_stack(bases);
            if (!stack && after_colon && !machine_body && (statement.starts_with("register ") || statement.starts_with("register(") || statement.starts_with("register\t"))) {
                for (const auto& type : builtin_types) {
                    if (is_unsigned_integer(type.type)) result.push_back(json::object{ { "label", type.name }, { "kind", 7 } });
                }
                result.push_back(json::object{ { "label", "ubitint" }, { "kind", 7 }, { "detail", "ubitint(N)" } });
                for (const auto* form : { "scalable", "matrix" }) {
                    result.push_back(json::object{ { "label", form }, { "kind", 7 }, { "detail", std::string(form) + "(bits)" } });
                }
                return result;
            }
            if (address_space && !machine_body) {
                const auto space = statement.substr(statement.find_first_of(" \t"));
                const auto colon = space.find(':');
                if (colon == space.npos) {
                    for (const std::string_view id : { "program", "data", "stack" }) {
                        if (stack && id == "stack") continue;
                        if (std::ranges::any_of(arch.spaces, [&](const auto& entry) { return entry.id.text == id && entry.id.span.offset != byte - word.size(); })) continue;
                        result.push_back(json::object{ { "label", id }, { "kind", 10 }, { "detail", instructions.localized(address_space_description(id)) } });
                    }
                    return result;
                }
                const auto id = path_name(space.substr(0, colon));
                const auto limit = id == "program" ? 32u : 64u;
                for (const auto& type : builtin_types) {
                    if (!is_unsigned_integer(type.type) || integer_width(type.type) > limit) continue;
                    result.push_back(json::object{ { "label", type.name }, { "kind", 7 } });
                }
                result.push_back(json::object{ { "label", "ubitint" }, { "kind", 7 }, { "detail", "ubitint(N)" } });
                return result;
            }
            if (after_colon && in_member_signature(arch, tree, prefix.substr(0, separator))) {
                result.clear();
                suggest_records(result, arch.id.text);
                if (!stack) {
                    result.push_back(json::object{ { "label", "operand" }, { "kind", 7 } });
                    suggest_storage(result, bases, storage_context::parameter_type);
                }
                result.push_back(json::object{ { "label", stack ? "local_slot" : "stack_slot" }, { "kind", 7 } });
                for (const auto& type : builtin_types) {
                    if (type.type != type_symbol::void_type) result.push_back(json::object{ { "label", type.name }, { "kind", 7 } });
                }
                return result;
            }
            suggest_hooks(result, bases, machine_body);
            if (overriding) return result;
            for (std::size_t i = 0; i < context.files.size(); ++i) {
                for (const auto& ins : context.files[i].syntax.machines.instructions) {
                    if (!std::ranges::any_of(bases, [&](const auto& entry) { return entry.syntax->id.text == ins.target.text; })) continue;
                    if (!selecting && std::ranges::any_of(ins.operands, [](const auto& p) { return p.direction == machine::access::temporary; })) continue;
                    std::string parameters = "(";
                    for (const auto& operand : ins.operands) {
                        if (operand.direction == machine::access::temporary) continue;
                        if (parameters.size() > 1) parameters += ", ";
                        parameters += operand.type.span.text(*files[i].text);
                    }
                    parameters += ")";
                    result.push_back(json::object{
                        { "label", ins.id.text }, { "kind", 3 }, { "labelDetails", json::object{ { "detail", parameters } } },
                        { "detail", "instruction(" + ins.target.text + ") " + ins.id.text + parameters }
                    });
                }
            }
            if (machine_body) {
                if (selecting && after_colon) result.push_back(json::object{ { "label", "operand" }, { "kind", 7 } });
                break;
            }
            auto keyword = [&](const char* label) { result.push_back(json::object{ { "label", label }, { "kind", 14 } }); };
            keyword("address_space");
            keyword("struct");
            keyword("fun");
            keyword("override");
            keyword("consteval");
            keyword("final");
            if (stack) {
                keyword("operand_stack");
                keyword("local_slots");
            } else {
                keyword("register");
                keyword("val");
                if (header.starts_with("val ") && header.contains(':') && !header.contains('=')) {
                    return json::array{ json::object{ { "label", "register[]" }, { "kind", 7 } } };
                }
                suggest_storage(result, bases, storage_context::declaration);
            }
            return result;
        }
        auto reserved_names = [&](bool at_statement) {
            json::array names;
            append_visible_internal(names);
            return instruction_completions(index, byte, word, at_statement, std::move(names));
        };
        if (!after_dot && !types_only && word.starts_with("__") && statement != word) return reserved_names(false);
        if (machine_body && call != call_context::feature_query) suggest_records(result, machine_body->machine_target);

        auto insertion = import_point(index);
        // An empty namespace means the name is already visible. Reject a
        // candidate if importing it would leave the short name ambiguous.
        completion_lookup types(unit.scope, declarations.types);
        auto import_for = [&](const auto& entries, std::string_view path) -> std::optional<std::string_view> {
            if constexpr (std::same_as<decltype(entries), decltype((declarations.types))>)
                if (&entries == &declarations.types) return types(path);
            return completion_import(unit.scope, entries, path);
        };
        if (preceding.ends_with('[') && preceding.find_first_not_of(" \t") == preceding.size() - 1) {
            json::array annotations;
            if (matches_completion("primitive", word))
                annotations.push_back(json::object{{"label", "primitive"}, {"kind", 14}, {"detail", "[primitive]"}});
            for (const auto& [path, type] : declarations.types) {
                if (!matches_completion(short_name(path), word) || !mamba::detail::annotation_definition(context, type)) continue;
                const auto space = import_for(declarations.types, path);
                if (!space) continue;
                const auto& record = declarations.native_definition(type);
                json::object item{{"label", short_name(path)}, {"kind", 22}, {"detail", path}};
                attach_completion_documentation(item, record.file_index, definition({record.file_index, record.node_index}).span);
                if (!space->empty()) insertion.attach(item, *space);
                annotations.push_back(std::move(item));
            }
            return annotations;
        }
        if (trigger == "[") return json::array{};
        std::vector<import_candidate> imports;
        auto type_item = [&](std::string_view label, int kind, std::string_view detail, std::optional<template_source> source) {
            json::object item{{"label", label}, {"kind", kind}, {"detail", detail}};
            if (source) attach_completion_documentation(item, source->file_index, definition(*source).span);
            return item;
        };
        struct type_import {
            std::string_view path, space;
            int kind;
            std::optional<template_source> source;
            bool workspace;
            std::optional<std::string> detail;

            std::string_view label() const { return path.substr(space.size() + 1); }
        };
        std::vector<type_import> type_imports;
        auto suggest = [&](const auto& entries, std::string_view path, int kind, std::string_view detail, std::optional<template_source> source = {}) {
            if (capture && capture->peers && source && source->file_index != index) return;
            if (source && hidden_header_name(files[source->file_index].uri, path)) return;
            const auto space = import_for(entries, path);
            if (!space) return;
            if (!space->empty() && source && is_header(files[source->file_index].uri)) return;
            const auto label = short_name(path);
            if (space->empty()) {
                result.push_back(type_item(label, kind, detail, source));
                return;
            }
            if (!matches_completion(label, word)) return;
            const bool workspace = source && !files[source->file_index].uri.starts_with("jvav-stdlib:");
            if (label == word) {
                imports.push_back({std::string(*space), std::make_shared<const json::object>(type_item(label, kind, detail, source)), workspace});
                return;
            }
            // Paths belong to the declaration tables. Only computed signatures
            // (for example, template headers) need storage until selection.
            auto& entry = type_imports.emplace_back(type_import{path, *space, kind, source, workspace, {}});
            if (detail != path) entry.detail.emplace(detail);
        };
        auto append_type_imports = [&] {
            // At most one page of non-exact types can survive the final merge
            // with functions and constants. Keep one more to signal truncation.
            std::vector<std::size_t> order;
            if (type_imports.size() > import_limit + 1) {
                order.resize(type_imports.size());
                std::iota(order.begin(), order.end(), std::size_t{0});
                auto rank = [&](std::size_t i) {
                    const auto& entry = type_imports[i];
                    const auto label = entry.label();
                    return std::pair{import_rank(label, entry.space, entry.workspace, label.starts_with(word)), i};
                };
                std::ranges::nth_element(order, order.begin() + import_limit + 1, {}, rank);
                order.resize(import_limit + 1);
                std::ranges::sort(order);
                if (capture) capture->choices.ranked_page = true;
            }
            for (std::size_t i = 0; i < std::min(type_imports.size(), import_limit + 1); ++i) {
                const auto& entry = type_imports[order.empty() ? i : order[i]];
                const auto detail = entry.detail ? std::string_view(*entry.detail) : entry.path;
                auto item = type_item(entry.label(), entry.kind, detail, entry.source);
                imports.push_back({std::string(entry.space), std::make_shared<const json::object>(std::move(item)), entry.workspace});
            }
            type_imports.clear();
        };
        auto suggest_cached = [&](completion_lookup<symbol_id>& lookup, std::string_view path, symbol_id id, bool enclosing) {
            if (capture && capture->peers && id.file_index != index) return;
            const auto& file = files[id.file_index];
            if (hidden_header_name(file.uri, path)) return;
            const auto space = lookup(path);
            if (!space || (!space->empty() && is_header(file.uri))) return;
            auto cached = completion_item(id);
            if (!cached) return;
            if (enclosing) {
                auto item = std::make_shared<json::object>(*cached);
                (*item)["detail"] = signature(id, signature_format::declaration);
                cached = std::move(item);
            }
            if (space->empty()) result.push_back(*cached);
            else imports.push_back({std::string(*space), std::move(cached), !file.uri.starts_with("jvav-stdlib:")});
        };
        auto suggest_view = [&] {
            if (!matches_completion("view", word)) return;
            const auto docs = annotation == type_site::parameter
                ? instructions.localized("A `view T` parameter provides read-only access to local or global storage. Multiple views may share a location. Use `view (int*)` to read the pointer itself by reference.")
                : instructions.localized("Use `view int*` to read an integer through a pointer and `int* view` to prevent reassignment of the pointer. The two can be combined as `view int* view`. A parameter of type `view (int*)` provides read-only access to the pointer itself during the call.");
            result.push_back(json::object{ { "label", "view" }, { "kind", 14 },
                { "documentation", json::object{ { "kind", "markdown" }, { "value", docs } } } });
        };
        header_completion header_results;
        // Only interactive completion can retrigger. Import fixes need all
        // candidates so the selected declaration is unambiguous.
        auto header_progress = [&]() -> header_completion* {
            if (!available_headers || word.empty() || !exact_import.empty() || !available_headers->pending()) return nullptr;
            const auto prefix_match = [&](const json::object& item) {
                const std::string_view label = item.at("label").as_string();
                return matches_completion(label.substr(0, word.size()), word);
            };
            header_results.has_prefix = (word.size() == 1 && (!result.empty() || !imports.empty())) || imports.size() > import_limit ||
                std::ranges::any_of(result, [&](const auto& item) { return prefix_match(item.as_object()); }) ||
                std::ranges::any_of(imports, [&](const auto& candidate) { return prefix_match(*candidate.item); });
            return &header_results;
        };
        auto type_choices = [&](bool allow_view = false) -> json::value {
            append_type_imports();
            if (allow_view) suggest_view();
            if (allow_view && !machine_body && !layout_operand && !value_argument && position == instruction_position::outside)
                suggest_header_imports(imports, result, index, {}, word, true, {}, nullptr, header_progress(), capture && capture->peers);
            insertion.format = format;
            const bool incomplete = insertion.append_matches(result, imports, word);
            return insertion.finish(std::move(result), incomplete || header_results.incomplete);
        };

        auto suggest_members = [&](type_symbol type, std::string_view space = {}) {
            const auto first = result.size();
            suggest_enum_values(result, type);
            if (!space.empty())
                for (auto i = first; i < result.size(); ++i) insertion.attach(result[i].as_object(), space);
        };
        if (call == call_context::feature_query) {
            if (!features.empty()) suggest(declarations.types, features, 13, features);
            return type_choices();
        }
        if (in_mode) {
            const auto path = machine::write_mode_type;
            const auto mode = declarations.types.find(path);
            const auto typed = path_name(prefix.substr(argument->offset));
            if (mode != declarations.types.end() && typed.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.") == typed.npos) {
                const auto dot = typed.rfind('.');
                if (dot == typed.npos) {
                    suggest(declarations.types, path, 13, path);
                    return type_choices();
                }
                const auto qualifier = typed.substr(0, dot);
                if (qualifier == short_name(path)) {
                    result.clear();
                    if (const auto space = import_for(declarations.types, path)) suggest_members(mode->second, *space);
                    return result;
                }
                result.clear();
            }
        }
        if (argument_start && active && !types_only) suggest_argument_labels(result, index, byte, word, *active, signatures);
        if (!after_dot) suggest_parameters(result, index, byte, (types_only || in_template) && !mixed_arguments ? std::optional<bool>{types_only} : std::nullopt);
        if (separator != prefix.npos && prefix[separator] == ':' && header.contains('<') &&
            (header.contains("fun ") || header.starts_with("class ") || header.starts_with("struct ")) &&
            !header.contains('>')) {
            result.push_back(json::object{ { "label", "auto" }, { "kind", 14 }, { "detail", "Infer the value parameter type" } });
        }
        if (value_argument) {
            bool suggest_bool = false;
            bool suggest_null = false;
            for (const auto type : choices.value_types) {
                suggest_bool |= type == type_symbol::boolean || type == type_symbol::error;
                suggest_null |= is_pointer(type) || type == type_symbol::error;
                if (!is_enum_type(type)) continue;
                const auto first = result.size();
                suggest_enum_values(result, type);
                if (!after_dot) {
                    const auto prefix = std::string(short_name(declarations.definition(type).name)) + ".";
                    for (auto i = first; i < result.size(); ++i) {
                        auto& label = result[i].as_object().at("label");
                        label = prefix + std::string(label.as_string());
                    }
                }
            }
            if (after_dot && !result.empty()) return result;
            if (suggest_bool) {
                for (const auto flag : { "true", "false" }) result.push_back(json::object{ { "label", flag }, { "kind", 12 } });
            }
            if (suggest_null) result.push_back(json::object{ { "label", "null" }, { "kind", 12 } });
        }
        if ((!value_argument || mixed_arguments) && !after_dot) {
            for (const std::string_view name : { "bitint", "ubitint", "bitfloat" }) {
                if (!matches_completion(name, word)) continue;
                result.push_back(json::object{ { "label", name }, { "kind", 7 }, { "detail", std::string(name) + (name == "bitfloat" ? "(N, E)" : "(N)") } });
            }
            for (const auto& type : builtin_types) {
                if (!matches_completion(type.name, word)) continue;
                result.push_back(json::object{ { "label", type.name }, { "kind", 7 } });
            }
            suggest_types(word, bool(machine_body), features, suggest);
            append_type_imports();
        }
        auto suggest_enum_members = [&](std::string_view path) {
            const auto found = declarations.types.find(path);
            if (found == declarations.types.end()) return;
            if (const auto space = import_for(declarations.types, path)) suggest_members(found->second, *space);
        };
        // A transitive include can expose a declaration under several
        // headers. The textual index must not add a rejected call back.
        member_names unavailable;
        auto suggest_namespace = [&](std::string_view qualifier, bool calls_only) {
            if (peers && !types_only) {
                const auto found = peers->qualified.find(qualifier);
                if (found != peers->qualified.end()) {
                    for (const auto& entry : found->second)
                        if (!safe_call || !entry.unsafe_call) result.push_back(*entry.item);
                    return;
                }
            }
            const auto lookup = types_only ? cpp_lookup::types : cpp_lookup::names;
            if (qualifier.starts_with("cpp.")) suggest_cpp(result, qualifier, word, lookup);
            const bool absolute = declarations.namespaces.contains(qualifier);
            bool ambiguous = false;
            const auto space = absolute ? qualifier : unit.scope.imported_namespace(qualifier, ambiguous);
            if (space.empty() && (ambiguous || qualifier.empty() || qualifier.contains('.'))) return;
            if (!types_only) {
                suggest_namespace_functions(result, unit.scope, qualifier, space, absolute, insertion, safe_call, unavailable);
                append_internal(result, space);
            }
            if (!absolute) return;
            const auto owner = std::string(space) + ".";
            auto belongs = [&](std::string_view path) {
                return path.starts_with(owner) && path.size() == owner.size() + short_name(path).size();
            };
            auto add = [&](std::string_view path, int kind) {
                if (belongs(path)) result.push_back(json::object{ { "label", short_name(path) }, { "kind", kind }, { "detail", path } });
            };
            for (const auto& entry : declarations.scalars) {
                if (is_native_type(entry.base)) continue;
                const auto& target = entry.alias_of ? declarations.scalars[*entry.alias_of] : entry;
                if (!calls_only || target.distinct()) add(entry.name, 7);
            }
            for (const auto& [path, type] : declarations.types)
                if (is_native_type(type) && (!calls_only || !declarations.incomplete(type)))
                    add(path, is_class_type(type) ? 7 : 22);
            for (const auto& [path, source] : scalar_templates) {
                if (!belongs(path)) continue;
                if (calls_only && std::get<scalar_declaration>(definition(source).value).kind != scalar_kind::distinct) continue;
                result.push_back(json::object{ { "label", short_name(path) }, { "kind", 7 }, { "detail", template_header(source) } });
            }
            for (const auto& [path, source] : record_templates) {
                if (!belongs(path)) continue;
                const auto& record = std::get<native_type_declaration>(definition(source).value);
                result.push_back(json::object{ { "label", short_name(path) }, { "kind", record.is_class ? 7 : 22 },
                                               { "detail", template_header(source) } });
            }
            if (space == "cpp") suggest_cpp(result, {}, word, lookup);
            if (!calls_only) {
                for (const auto& entry : declarations.enums) add(entry.name, 13);
                if (types_only) return;
                suggest_constants(space, [&](std::string_view path, const auto& item) {
                    if (belongs(path)) result.push_back(*item);
                });
            }
            if (machine_body || position != instruction_position::outside) return;
            for (const auto& [path, forms] : context.instructions) {
                if (!belongs(path) || context.functions.contains(path)) continue;
                const json::object item{ { "label", short_name(path) }, { "kind", 3 } };
                for (const auto form : forms) suggest_instruction_calls(result, form, item);
            }
        };
        auto namespace_choices = [&](std::string_view qualifier) -> json::value {
            if (!machine_body && !value_argument && position == instruction_position::outside) {
                imports.clear();
                suggest_header_imports(imports, result, index, qualifier, word, types_only, std::move(unavailable));
                if (capture && native_namespace(qualifier)) {
                    auto& choices = capture->choices;
                    choices.mode = name_completion::lookup::native_namespace;
                    choices.source = files[index].text;
                    choices.names = std::move(result);
                    choices.imports = std::move(imports);
                    choices.insertion = insertion;
                    return nullptr;
                }
                if (insertion.append_matches(result, imports, word))
                    return json::object{ { "isIncomplete", true }, { "items", std::move(result) } };
            }
            return std::move(result);
        };
        const auto access = access_scope(index, after_dot ? caller_at(index, byte) : std::nullopt);
        auto suggest_unimported_members = [&](std::string_view qualifier, bool calls_only) {
            if (qualifier.empty() || qualifier.contains('.') || declarations.namespaces.contains(qualifier)) return;
            auto methods = [&](const auto& entries, std::string_view path) {
                const auto space = import_for(entries, path);
                if (!space || space->empty()) return;
                const auto first = result.size();
                suggest_methods(result, path, access, safe_context);
                for (auto i = first; i < result.size(); ++i) insertion.attach(result[i].as_object(), *space);
            };
            for (const auto& [path, type] : declarations.types) {
                if (short_name(path) != qualifier) continue;
                if (!calls_only && is_enum_type(type)) suggest_enum_members(path);
                if (is_struct_type(type) || is_class_type(type)) methods(declarations.types, path);
            }
            for (const auto& [path, source] : record_templates) {
                if (short_name(path) == qualifier) methods(record_templates, path);
            }
        };
        if (accepts_expression) suggest_view();
        if (types_only && !after_dot) {
            if (annotation == type_site::parameter && !in_template && separator != prefix.npos && prefix[separator] == ':') {
                if (matches_completion("mut", word)) {
                    const auto docs = instructions.localized("A `mut T` parameter requires writable local or global storage. No other argument may refer to overlapping storage. Passing a `mut` argument does not synchronize threads.");
                    result.push_back(json::object{ { "label", "mut" }, { "kind", 14 }, { "documentation", json::object{ { "kind", "markdown" }, { "value", docs } } } });
                }
                if (matches_completion("value", word))
                    result.push_back(json::object{ { "label", "value" }, { "kind", 14 }, { "documentation", instructions.localized("Use value T to pass an ordinary value and stop automatic forwarding of storage and literal origin.") } });
            }
            if (layout_operand && active->layout->name == "offsetof") {
                result.clear();
                imports.clear();
                for (const auto& [name, type] : declarations.types) {
                    if (is_struct_type(type) && !declarations.incomplete(type)) suggest(declarations.types, name, 22, name);
                }
            }
            return type_choices(true);
        }
        // Before '(' the parser can split a qualified name into multiple
        // accesses. Bound receivers have already taken precedence above.
        if (after_dot) {
            const auto path = qualifier_before_dot(prefix.substr(0, separator));
            if (path.starts_with("cpp.") || (types_only && native_namespace(path))) {
                result.clear();
                suggest_namespace(path, false);
                if (!types_only) suggest_static(path, access);
                return namespace_choices(path);
            }
            if (!path.empty() && !native_namespace(path)) {
                bool ambiguous = false;
                const auto parent = declarations.resolve(unit.scope, path, ambiguous);
                const native_type_declaration* sum = nullptr;
                std::size_t owner = 0;
                if (declarations.is_data_enum(parent)) {
                    const auto& entry = declarations.native_definition(parent);
                    owner = entry.file_index;
                    sum = std::get_if<native_type_declaration>(&definition({owner, entry.node_index}).value);
                } else if (const auto primary = unit.scope.lookup(record_templates, path, ambiguous); primary != record_templates.end()) {
                    owner = primary->second.file_index;
                    sum = std::get_if<native_type_declaration>(&definition(primary->second).value);
                }
                if (sum && !sum->variants.empty()) {
                    result.clear();
                    for (const auto& variant : sum->variants) {
                        const auto label = variant.name.text(*files[owner].text);
                        json::object item{{"label", label}, {"kind", 20}, {"detail", qualify(path, label)}};
                        attach_completion_documentation(item, owner, variant.name);
                        result.push_back(std::move(item));
                    }
                    return result;
                }
                const auto children = child_namespaces(path, peers);
                const bool module = declarations.namespaces.contains(path);
                if (module || !children.empty()) {
                    result.clear();
                    for (const auto child : children)
                        result.push_back(json::object{{"label", child}, {"kind", 9}, {"detail", qualify(path, child)}});
                    if (module) {
                        const auto first_member = result.size();
                        suggest_namespace(path, false);
                        // The command-line driver loads bundled modules by import.
                        // A path segment alone does not select a module yet.
                        if (path != unit.scope.name && !std::ranges::contains(unit.scope.imports, path) &&
                            std::ranges::any_of(context.files, [&](const auto& source) {
                                return source.scope.name == path && files[source.scope.file_index].uri.starts_with("jvav-stdlib:");
                            })) {
                            for (auto i = first_member; i < result.size(); ++i) insertion.attach(result[i].as_object(), path);
                        }
                    }
                    return result;
                }
            }
        }
        if (types_only) return json::array{};
        for (const auto& syntax : tree.nodes) {
            // Once '(' is present the parser stores the whole path on the call.
            if (const auto* callee = std::get_if<call_expression>(&syntax.value)) {
                if (byte <= callee->name.offset || byte > end_of(callee->name)) continue;
                const auto path = callee->name.text(text);
                const auto dot = path.rfind('.');
                if (dot == path.npos || byte <= callee->name.offset + dot) continue;
                const auto qualifier = path_name(path.substr(0, dot));
                result.clear();
                suggest_namespace(qualifier, true);
                suggest_static(qualifier, access);
                suggest_unimported_members(qualifier, true);
                return namespace_choices(qualifier);
            }
            if (const auto* name = std::get_if<qualified_name_expression>(&syntax.value)) {
                // The binder also represents an implicit case field as a
                // qualified name. There is no dot at that completion site.
                if (!name->qualifier.length || byte <= name->dot_offset || byte > end_of(name->member)) continue;
                result.clear();
                if (machine_body && byte < name->member.offset) {
                    if (const auto* next = files[index].name_at(name->member.offset)) {
                        if (const auto* field = std::get_if<record_member>(&next->target)) return member_completions(index, {field->type});
                        if (const auto* access = std::get_if<member_access>(&next->target)) return member_completions(index, {access->receiver});
                    }
                }
                const auto qualifier = path_name(name->qualifier.text(text));
                if (machine_body && qualifier == "cpu_feature") {
                    if (!features.empty()) suggest_enum_members(features);
                    return result;
                }
                bool ambiguous = false;
                const auto type = declarations.resolve(unit.scope, qualifier, ambiguous);
                if (integer_limit(type, "min_value") && !declarations.scalar(unit.scope, qualifier)) return integer_limits(type);
                if (is_enum_type(type)) {
                    suggest_members(type);
                } else if (selecting && !ambiguous && qualifier == short_name(machine::operation_type)) {
                    suggest_enum_members(machine::operation_type);
                } else if (!ambiguous) {
                    suggest_namespace(qualifier, false);
                    suggest_static(qualifier, access);
                    if (type == type_symbol::error) suggest_unimported_members(qualifier, false);
                }
                return namespace_choices(qualifier);
            }
        }

        // A missing receiver during error recovery is still a member site.
        // Only machine bodies have a further lookup using their register scope.
        if (after_dot && !machine_body) return json::array{};
        if (!value_argument) {
            const bool block = std::ranges::any_of(tree.nodes, [&](const auto& node) {
                return node.span.offset < byte && byte < end_of(node.span) && std::holds_alternative<block_statement>(node.value);
            });
            const auto site = keywords_at(tokens, line, line.size() - original.size(), block);
            const bool expression = site == keyword_site::expression || site == keyword_site::condition;
            if (!expression && !block && !accepts_expression) suggest_view();
            if (!block && !statement.contains('=') && (statement.contains("var ") || statement.contains("val "))) {
                const auto field = statement.substr(0, statement.size() - std::min(statement.size(), original.size()));
                const auto at = field.rfind(" at ");
                for (const auto& node : tree.nodes) {
                    if (node.span.offset > byte || byte > end_of(node.span)) continue;
                    const auto* record = std::get_if<native_type_declaration>(&node.value);
                    if (!record || !record->fields || record->is_union || record->is_annotation || record->is_interface) continue;
                    if (at == field.npos) {
                        if (!field.contains('[') && matches_completion("at", word))
                            result.push_back(json::object{ { "label", field_mapping.name }, { "kind", 14 }, { "detail", field_mapping.signature }, { "documentation", instructions.localized(field_mapping.description) } });
                    } else if (field.find_first_not_of(" \t", at + 4) == field.npos) {
                        json::array choices;
                        for (const auto& backing : *record->fields) {
                            if (reference_field(backing.access) || (backing.access == field_access::val && field.contains("var "))) continue;
                            if (std::ranges::any_of(record->properties, [&](const auto& property) { return property.member.name.offset == backing.name.offset; })) continue;
                            const auto name = backing.name.text(text);
                            const auto type = backing.type.text(text);
                            if (!matches_completion(name, word)) continue;
                            if (field.contains("mut var ") && backing.access != field_access::mut_var) continue;
                            choices.push_back(json::object{ { "label", name }, { "kind", 5 }, { "detail", type } });
                        }
                        if (!choices.empty()) return choices;
                    }
                    break;
                }
            }
            if (!block && header == original && separator != prefix.npos && separator < start &&
                (matches_completion("get", word) || matches_completion("set", word))) {
                const auto last = prefix.substr(0, separator + 1);
                const auto previous = last.substr(last.find_last_of("\r\n") + 1);
                if (!previous.contains(" at ") && (previous.contains("var ") || previous.contains("val "))) {
                    for (const auto& node : tree.nodes) {
                        const auto* decl = std::get_if<native_type_declaration>(&node.value);
                        if (!decl || !decl->fields || decl->is_union || decl->is_interface || decl->is_annotation ||
                            node.span.offset > separator || end_of(node.span) < separator) continue;
                        for (const auto* accessor : { &getter, &setter }) {
                            if (accessor == &setter && !previous.contains("var ")) continue;
                            if (matches_completion(accessor->name, word))
                                result.push_back(json::object{ { "label", accessor->name }, { "kind", 14 }, { "detail", accessor->signature }, { "documentation", instructions.localized(accessor->description) } });
                        }
                        break;
                    }
                }
            }
            if (!block && header == original && matches_completion("link", word)) {
                const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
                const auto first = std::ranges::find_if(members, [&](node_id node) {
                    return !std::holds_alternative<namespace_directive>(tree[node].value);
                });
                if (first == members.end() || tree[*first].span.offset >= before_word.size())
                    result.push_back(json::object{ { "label", "link" }, { "kind", 14 } });
            }
            auto keywords = [&](std::initializer_list<std::string_view> choices) {
                for (const auto keyword : choices) {
                    if (matches_completion(keyword, word)) result.push_back(json::object{ { "label", keyword }, { "kind", 14 } });
                }
            };
            keywords({"null", "requires", "noexcept", "await", "yield", "try", "unsafe", "match", "true", "false", "typeof", "move", "ref", "if", "do", "for", "while", "throw", "return"});
            if (in_loop_body(tree, byte)) keywords({"break", "continue"});
            if (site == keyword_site::condition) keywords({"constexpr"});
            if (site == keyword_site::iteration) keywords({"in"});
            if (site == keyword_site::after_name) keywords({"is", "as", "as?"});
            if (!expression) {
                keywords({"discard", "catch", "constexpr", "val", "var", "else", "mut ref"});
                if (!block) keywords({"namespace", "import", "architecture", "instruction", "enum", "error_set", "struct", "class", "public", "private", "fun",
                    "static", "mut", "volatile", "pure", "async", "constant_time", "noalloc", "isolated", "noreturn", "nodiscard", "distinct", "using",
                    "concept", "interface", "type", "where", "naked", "annotation", "copy", "dynamic", "batch_for", "ensures", "ensures result from", "consteval", "inline", "forceinline", "extern", "operator",
                    "abstract", "final", "override", "virtual", "internal", "protected", "explicit", "friend", "init"});
            }
            for (const auto& op : layout_operations) {
                if (!matches_completion(op.name, word)) continue;
                result.push_back(json::object{ { "label", op.name }, { "kind", 14 }, { "detail", op.signature }, { "documentation", instructions.localized(op.description) } });
            }
        }

        const auto scope = slot ? (slot->storage == instruction_storage::global ? operand_scope::global : operand_scope::local)
                                : in_register ? operand_scope::register_ : operand_scope::ordinary;
        auto [visible, enclosing, instruction_scope, property_field] = bindings_at(index, byte, scope,
            capture ? std::span<const std::size_t>(capture->initializers) : std::span<const std::size_t>{});
        if (property_field && matches_completion(property_storage.name, word))
            result.push_back(json::object{ { "label", property_storage.name }, { "kind", 6 }, { "detail", instructions.localized(property_storage.description) } });

        // With a trailing dot, the parser can treat a call on the next line
        // as a qualified call. Recover only the path on the edited line.
        if (machine_body && line.ends_with('.')) {
            const auto receiver = std::visit([&](const auto& columns) {
                const auto& kinds = columns.kinds;
                if (kinds.size() < 2 || kinds.back() != token_kind::dot) return type_symbol::error;
                auto first = kinds.size() - 2;
                while (first >= 2 && kinds[first - 1] == token_kind::dot && kinds[first - 2] == token_kind::identifier) first -= 2;
                const auto token = [&](std::size_t i) { return line.substr(columns.starts[i], columns.lengths[i]); };
                const auto found = visible.find(token(first));
                if (found == visible.end()) return type_symbol::error;
                const auto& symbol = context[found->second].value;
                auto type = type_symbol::error;
                if (const auto* var = std::get_if<variable_symbol>(&symbol)) type = var->type.value_or(type_symbol::error);
                if (const auto* arg = std::get_if<parameter_symbol>(&symbol)) type = arg->type;
                for (auto i = first + 2; i < kinds.size(); i += 2) {
                    if (!is_machine_record(type)) return type_symbol::error;
                    const auto& record = context.record(type);
                    const auto& fields = record.syntax.fields;
                    const auto field = std::ranges::find_if(fields, [&](const auto& item) { return item.id.text == token(i); });
                    if (field == fields.end()) return type_symbol::error;
                    type = record.field_types[field - fields.begin()];
                }
                return type;
            }, tokens);
            if (is_machine_record(receiver) || !builtin_members(receiver).empty()) return member_completions(index, {receiver});
        }

        if (after_dot) return json::array{};
        if (!in_register && word.starts_with("__")) return reserved_names(instruction_scope);
        if ((slot || in_register) && instruction_scope) {
            json::array operands;
            for (const auto& [name, id] : visible) {
                if (!name.starts_with(word)) continue;
                const auto& item = context[id];
                if (in_register) {
                    if (!register_operand_width(item, active->register_mnemonic)) continue;
                    const auto* var = std::get_if<variable_symbol>(&item.value);
                    if (*active->register_position == 0 && (!var || var->read_only)) continue;
                } else if (const auto* param = std::get_if<parameter_symbol>(&item.value)) {
                    if (slot->storage != instruction_storage::argument && slot->storage != instruction_storage::jvm_slot) continue;
                    if (param->requires_constant || (slot->written && (param->view_type || param->borrow == borrow_kind::view))) continue;
                } else if (const auto* var = std::get_if<variable_symbol>(&item.value)) {
                    if (slot->storage == instruction_storage::argument || (slot->written && var->read_only)) continue;
                } else continue;
                operands.push_back(json::object{ { "label", name }, { "kind", 6 }, { "detail", signature(id) } });
            }
            return operands;
        }
        if (!machine_body && !in_template && !value_argument) {
            for (std::string_view name : { "is_literal", "trustme", "dibs", "sayswho", "proveit" }) {
                if (!matches_completion(name, word)) continue;
                const auto& query = *find_instruction(name);
                result.push_back(json::object{ { "label", query.label }, { "kind", name == "is_literal" ? 3 : 14 }, { "detail", query.name }, { "documentation", instructions.description(query) } });
            }
        }
        if (machine_body && !visible.contains("target")) {
            result.push_back(json::object{ { "label", "target" }, { "kind", 6 }, { "detail", "target.supports, target.choose" } });
        }
        // The body being edited can invalidate its own inferred contracts.
        auto detail = [&](symbol_id id) {
            return signature(id, id == enclosing ? signature_format::declaration : signature_format::compact);
        };
        completion_lookup constants(unit.scope, context.constants), functions(unit.scope, context.functions);
        const auto& catalog = indexed_names();
        const auto headers = indexed_constants();
        using entry = completion_index::entry;
        auto offer = [&](std::size_t i) {
            const auto& name = catalog.entries[i];
            const auto label = name.label(headers);
            if (name.origin == entry::header) {
                if ((capture && capture->peers) || visible.contains(label)) return;
                auto& header = headers[name.header_index];
                const auto space = constants(header.path);
                if (!space) return;
                if (space->empty()) result.push_back(*header.completion());
                else imports.push_back({std::string(*space), header.completion(), header.workspace});
                return;
            }
            if (name.origin == entry::constant) {
                if (visible.contains(label)) return;
                const auto it = context.constants.find(name.key);
                if (it != context.constants.end() && it->second.file_index != index) suggest_cached(constants, it->first, it->second, false);
                return;
            }
            const auto it = context.functions.find(name.key);
            if (it == context.functions.end()) return;
            const auto id = it->second;
            const auto& path = context[id].name;
            const auto& fn = context.function_syntax(id);
            if ((value_argument && fn.evaluation == evaluation_policy::ordinary) || (safe_call && exclude_unsafe_call(id, unavailable))) return;
            if (fn.contracts.file_private) {
                if (id.file_index == index) visible.try_emplace(std::string(short_name(path.substr(0, path.find('$')))), id);
                return;
            }
            if (!visible.contains(label)) suggest_cached(functions, path, id, id == enclosing);
        };
        std::vector<std::pair<std::size_t, import_candidate>> page;
        catalog.search(unit.scope, headers, word, exact_import, [&](std::size_t i, bool ranked) {
            const auto before = imports.size();
            offer(i);
            if (!ranked || imports.size() == before) return false;
            page.emplace_back(i, std::move(imports.back()));
            imports.pop_back();
            return page.size() > import_limit;
        });
        if (capture && page.size() > import_limit) capture->choices.ranked_page = true;
        std::ranges::sort(page, {}, [](const auto& item) { return item.first; });
        for (auto& item : page) imports.push_back(std::move(item.second));
        if (!capture && word != "_") insertion.format = format;
        if (!machine_body && position == instruction_position::outside && !(capture && capture->peers))
            suggest_instruction_names(result, unit.scope, word, capture ? nullptr : &insertion, visible);
        for (const auto& [name, id] : visible) {
            if (!matches_completion(name, word)) continue;
            const auto& item = context[id];
            if (name == "it" && item.name == "this") {
                if (const auto field = find_field(binding_type(id), name)) {
                    const auto type = binding_type(*field);
                    result.push_back(json::object{ { "label", name }, { "kind", 21 }, { "detail", "val it: " + context.declarations.spelling(type) } });
                }
                continue;
            }
            const auto* var = std::get_if<variable_symbol>(&item.value);
            if (capture && capture->peers && var && var->type.value_or(type_symbol::error) == type_symbol::error) return nullptr;
            if (value_argument && var && !var->read_only) continue;
            if (const auto* param = std::get_if<parameter_symbol>(&item.value)) {
                if (value_argument && !param->requires_constant) continue;
                const auto& fn = context.function_syntax(param->function);
                if (!fn.parameters.empty() && fn.parameters.back().pack && fn.parameters.back().name.offset == item.name_span.offset) {
                    result.push_back(json::object{ { "label", name + "..." }, { "kind", 6 }, { "detail", "Expand parameter pack" } });
                }
            }
            const int kind = category(item) == function ? 3 : (var && var->read_only ? 21 : 6);
            if (kind == 3 && !context.function_overloads(id).empty()) {
                for (const auto overload : context.function_overloads(id)) {
                    if (safe_call && requires_unsafe_call(overload)) continue;
                    json::object entry{ { "label", name }, { "kind", kind }, { "detail", detail(overload) } };
                    attach_function_documentation(entry, overload);
                    result.push_back(std::move(entry));
                }
                continue;
            }
            json::object entry{ { "label", name }, { "kind", kind }, { "detail", detail(id) } };
            if (kind == 3) attach_function_documentation(entry, id);
            describe_callback(entry, binding_type(id));
            result.push_back(std::move(entry));
        }
        if (capture && capture->peers) {
            if (machine_body || value_argument || position != instruction_position::outside || in_template) return nullptr;
            std::size_t peer_imports = 0;
            for (const auto& external : capture->peers->entries) {
                const std::string_view label = external.item->at("label").as_string();
                if (!matches_completion(label, word) || visible.contains(label)) continue;
                if (safe_call && external.unsafe_call) {
                    if (external.space.empty()) unavailable.emplace(label);
                    continue;
                }
                if (external.space.empty()) result.push_back(*external.item);
                else {
                    if (external.ranked) ++peer_imports;
                    imports.push_back({external.space, external.item, external.workspace});
                }
            }
            // The local binder can reject an import shadowed by a new local
            // or unsafe at this site. Fall back if the page can no longer
            // prove that every omitted candidate ranks below the cutoff.
            if (capture->peers->ranked_page) {
                if (peer_imports <= import_limit) return nullptr;
                capture->choices.ranked_page = true;
            }
        }
        if (capture && capture->startup) {
            if (machine_body || value_argument || position != instruction_position::outside || in_template) return nullptr;
            // Unbound imports disappear from the local binder's scope.
            // Classify bundled names using the directives in the live buffer.
            const auto& source = capture->startup->at(files[index].uri);
            suggest_library_names(*capture->startup, source.index->scope, word, safe_call, visible, result, imports);
        }
        // Clang's name list includes unbound declarations. Let actual
        // bindings win, and keep unrelated import alternatives available.
        if (word.size() >= 2 && (std::ranges::contains(unit.scope.imports, "cpp") || (capture && capture->peers && capture->peers->cpp_names)))
            suggest_cpp(result, {}, word);
        if (!machine_body && !value_argument && position == instruction_position::outside) {
            suggest_header_imports(imports, result, index, {}, word, false, std::move(unavailable), nullptr, header_progress(), capture && capture->peers);
            if (capture && header_results.incomplete) capture->choices.pending_headers = available_headers;
        }
        const bool assembly = instruction_scope && statement == original;
        if (capture) {
            auto& choices = capture->choices;
            choices.source = files[index].text;
            choices.names = std::move(result);
            choices.imports = std::move(imports);
            choices.insertion = insertion;
            choices.instructions = instructions;
            if (assembly) choices.scope = unit.scope;
            return nullptr;
        }
        // While a native import is loading, a name with no local match may
        // already exist in that header. Wait for it before suggesting edits
        // that would introduce a different declaration of the same name.
        if (loading_headers && result.empty() && !imports.empty()) return nullptr;
        const bool incomplete = insertion.append_matches(result, imports, word);
        if (word == "_") return instruction_completions(index, byte, word, false, std::move(result));
        const bool more_instructions = assembly && instructions.suggest_assembly(result, unit.scope, word, insertion);
        return insertion.finish(std::move(result), incomplete || more_instructions || header_results.incomplete);
    }

    json::value analysis::request(std::string_view method, const json::value& params, std::optional<header_language>* search, bool loading_headers) const {
        const bool hierarchy = method.starts_with("callHierarchy/") || method.starts_with("typeHierarchy/");
        const auto& document = params.at(hierarchy ? "item" : "textDocument");
        const std::string_view uri = document.at("uri").as_string();
        const auto found = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (found == files.end() || found->uri != uri) return nullptr;
        const std::size_t index = found - files.begin();
        ensure_occurrences(index);
        if (method == "jvav/templateExpansion" || (method == "textDocument/codeLens" && !context.files[index].template_definitions.empty()))
            ensure_project_occurrences();
        if (method == "textDocument/inlayHint") return inlay_hints(index, params.at("range"));
        if (method == "textDocument/codeLens") return code_lenses(index);
        if (method == "textDocument/codeAction") return code_actions(index, params);
        if (method == "textDocument/documentSymbol") return symbols(index);
        if (method == "textDocument/semanticTokens/full" || method == "textDocument/semanticTokens/full/delta" ||
            method == "textDocument/semanticTokens/range") return semantic_tokens(index);
        if (method == "textDocument/foldingRange" || method == "textDocument/selectionRange" || method == "textDocument/formatting" ||
            method == "textDocument/rangeFormatting" || method == "textDocument/onTypeFormatting") return editing(index, method, params);

        const auto byte = byte_offset(index, hierarchy ? document.at("selectionRange").at("start") : params.at("position"));
        if (method == "jvav/analyzeFunction") return proof_request(index, byte, nullptr);
        if (method == "jvav/compareFunction") return proof_request(index, byte, &params.at("previousText"));
        if (method == "jvav/templateExpansion") return template_request(index, byte, params);
        if (method == "textDocument/signatureHelp") return signature_help(index, byte);
        if (method == "textDocument/completion") {
            const auto* options = params.as_object().if_contains("context");
            const auto* trigger = options && options->is_object() ? options->as_object().if_contains("triggerCharacter") : nullptr;
            const auto* shared = params.as_object().if_contains("jvavSharedImports");
            const auto format = shared && *shared == "pattern" ? import_insertion::encoding::pattern : import_insertion::encoding::full;
            return completions(index, byte, trigger && trigger->is_string() ? std::string_view(trigger->as_string()) : std::string_view{}, nullptr, search, loading_headers, {}, format);
        }
        if (method == "textDocument/hover") {
            const auto* expand = params.as_object().if_contains("jvavExpandExceptions");
            return hover_at(index, byte, expand && expand->is_bool() && expand->as_bool());
        }
        if (host_tools && method == "textDocument/definition" && (!headers.dependencies.empty() || !cpp_headers.dependencies.empty() || !objc_headers.dependencies.empty())) {
            auto target = header_definition(index, byte);
            if (!target.is_null()) return target;
        }
        const auto* name = found->name_at(byte);
        if (!name) return nullptr;
        const bool needs_references = method == "textDocument/references" || method == "textDocument/rename" || method == "textDocument/prepareRename";
        const bool current_file_only = needs_references && references_are_local(index, *name);
        if (needs_references && !current_file_only) ensure_project_occurrences(name);
        if (hierarchy || method == "textDocument/prepareTypeHierarchy" || method == "textDocument/prepareCallHierarchy" ||
            method == "textDocument/typeDefinition" || method == "textDocument/implementation" || method == "textDocument/documentHighlight")
            return navigate(index, *name, method);
        if (method == "textDocument/prepareRename") return rename(index, *name, nullptr);
        if (method == "textDocument/rename") return rename(index, *name, &params.at("newName"));

        const auto& target = name->target;
        if (std::holds_alternative<layout_site>(target) || std::holds_alternative<closure_site>(target)) return nullptr;
        if (std::holds_alternative<const assembly_opcode*>(target) || std::holds_alternative<const assembly_register*>(target)) return nullptr;
        if (const auto* access = std::get_if<member_access>(&target)) {
            if (method != "textDocument/definition" || !access->member) return nullptr;
            const auto& pages = builtin_documents();
            auto page = pages.find(access->receiver);
            if (page == pages.end()) page = std::ranges::find_if(pages, [&](const auto& entry) {
                return entry.second.ranges.contains(access->member);
            });
            if (page == pages.end()) return nullptr;
            return json::object{ { "uri", page->second.uri }, { "range", page->second.ranges.at(access->member) } };
        }
        if (std::holds_alternative<instruction_use>(target) || std::holds_alternative<target_access>(target) || std::holds_alternative<contract_parameter>(target) || std::holds_alternative<const instruction_command*>(target)) return nullptr;
        if (const auto* type = std::get_if<type_symbol>(&target); type && !is_enum_type(*type) && !is_native_type(*type) && !is_machine_record(*type)) return nullptr;
        if (const auto* type = std::get_if<type_symbol>(&target); type && is_native_type(*type) && context.declarations.native_definition(*type).object) return nullptr;
        if (const auto* field = std::get_if<record_member>(&target); field && !field->index) return nullptr;
        if (method == "textDocument/definition") {
            if (!name->selections.empty()) {
                json::array locations;
                for (const auto& selection : name->selections) {
                    auto where = selected_location(selection);
                    if (!std::ranges::contains(locations, json::value(where))) locations.push_back(std::move(where));
                }
                return locations;
            }
            if (const auto candidates = name->machine_targets(); !candidates.empty()) {
                json::array locations;
                for (const auto& candidate : candidates) {
                    const auto definition = resolve(candidate, name->declaration);
                    if (!definition) continue;
                    auto hit = location(definition->file_index, definition->id);
                    if (candidates.size() == 1) return hit;
                    locations.push_back(std::move(hit));
                }
                if (locations.empty()) return nullptr;
                return locations;
            }
            if (const auto* local = std::get_if<binding_name>(&target))
                return location(local->file_index, files[local->file_index].locals.at(local->offset).name);
            if (const auto* source = std::get_if<template_source>(&target))
                return location(source->file_index, std::get<native_type_declaration>(definition(*source).value).name);
            if (std::holds_alternative<field_name>(target)) return selected_location(target);
            if (const auto* scalar = std::get_if<scalar_name>(&target)) {
                const auto& entry = context.declarations.scalars.at(scalar->index);
                const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
                return location(entry.file_index, std::get<scalar_declaration>(node.value).name);
            }
            if (const auto* id = std::get_if<symbol_id>(&target)) return location(id->file_index, context[*id].name_span);
            if (const auto* field = std::get_if<record_member>(&target)) {
                const auto& record = context.record(field->type);
                return location(record.file_index, record.syntax.fields.at(*field->index).id.span);
            }
            if (const auto* type = std::get_if<type_symbol>(&target); type && is_machine_record(*type)) {
                const auto& record = context.record(*type);
                return location(record.file_index, record.syntax.id.span);
            }
            if (const auto* type = std::get_if<type_symbol>(&target); type && is_native_type(*type)) return selected_location(target);
            const auto* member = std::get_if<enum_member>(&target);
            const auto& entry = context.declarations.definition(member ? member->type : std::get<type_symbol>(target));
            const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
            const auto& decl = std::get<enum_declaration>(node.value);
            return location(entry.file_index, member ? decl.members.at(member->ordinal) : decl.name);
        }

        const bool declarations = params.at("context").at("includeDeclaration").as_bool();
        json::array result;
        const auto end = current_file_only ? index + 1 : files.size();
        for (std::size_t i = current_file_only ? index : 0; i < end; ++i) {
            for (const auto& hit : files[i].names) {
                if ((declarations || !hit.declaration) && references(hit, *name)) {
                    result.push_back(location(i, hit.span));
                }
            }
        }
        return result;
    }
} // namespace jvav
