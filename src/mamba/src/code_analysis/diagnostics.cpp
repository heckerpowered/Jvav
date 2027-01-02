#include <code_analysis/compilation.h>
#include <code_analysis/warnings.h>

#include <messages.h>

#include <algorithm>
#include <type_traits>

namespace mamba {
    static std::string_view message(lexical_error error, const language_pack& language) noexcept {
        using enum lexical_error;
        switch (error) {
            case invalid_character: return language(msg::invalid_character);
            case unterminated_character: return language(msg::unterminated_character);
            case unterminated_string: return language(msg::unterminated_string);
            case unterminated_comment: return language(msg::unterminated_comment);
            case invalid_binary: return language(msg::invalid_binary);
            case invalid_octal: return language(msg::invalid_octal);
            case invalid_decimal: return language(msg::invalid_decimal);
            case invalid_hexadecimal: return language(msg::invalid_hexadecimal);
            case invalid_exponent: return language(msg::invalid_exponent);
            case floating_overflow: return language(msg::floating_overflow);
            case integer_overflow: return language(msg::integer_overflow);
        }
        return language(msg::lexical_error);
    }

    std::string_view warning_code(const binding_diagnostic& issue) {
        if (issue.reason == msg::file_check_then_act) return "check-then-act";
        if (issue.reason == msg::base_exact_match) return "base-exact-match";
        const auto& detail = issue.detail;
        if (std::holds_alternative<binding_diagnostic::constant_condition>(detail)) return "constant-condition";
        if (std::holds_alternative<binding_diagnostic::unreachable_code>(detail)) return "unreachable";
        if (std::holds_alternative<binding_diagnostic::ignored_result>(detail)) return "ignored-result";
        if (std::holds_alternative<binding_diagnostic::qualified_name>(detail)) return "qualified-name";
        if (std::holds_alternative<binding_diagnostic::unreleased_access>(detail)) return "unreleased-access";
        if (const auto* resource = std::get_if<binding_diagnostic::unavailable_resource>(&detail)) return resource->code;
        return {};
    }

    template<class View>
    static std::vector<View> collect_diagnostics(const compilation_unit_result& result) {
        // Preserve phase order when several diagnostics refer to the same byte.
        std::vector<View> diagnostics;
        auto add = [&](diagnostic_view view, const binding_diagnostic* binding = nullptr) {
            if (view.severity == diagnostic_severity::warning && result.syntax.suppresses(view.span, binding ? warning_code(*binding) : "reserved-identifier")) return;
            if constexpr (std::is_same_v<View, diagnostic_view>) diagnostics.push_back(view);
            else diagnostics.push_back({ view, binding });
        };
        for (const auto& item : result.syntax.lexical.diagnostics)
            add({ { item.offset, item.length }, message(item.error, result.syntax.language) });
        for (const auto& item : result.syntax.syntax_diagnostics)
            add({ item.span, item.message, item.severity });
        for (const auto& item : result.binding_diagnostics)
            add({ item.span, item.message, item.severity }, &item);
        for (const auto& item : result.explanations)
            add({ item.span, item.message, item.severity }, &item);
        std::ranges::stable_sort(diagnostics, {}, [](const auto& item) {
            if constexpr (std::is_same_v<View, diagnostic_view>) return item.span.offset;
            else return item.diagnostic.span.offset;
        });
        return diagnostics;
    }

    std::vector<diagnostic_view> diagnostics_for(const compilation_unit_result& result) {
        return collect_diagnostics<diagnostic_view>(result);
    }

    std::vector<detailed_diagnostic_view> detailed_diagnostics_for(const compilation_unit_result& result) {
        return collect_diagnostics<detailed_diagnostic_view>(result);
    }
    namespace {
        // Keep a diagnostic on one line even for a long pack or a literal
        // containing line breaks. Never split a UTF-8 code point.
        std::string brief(std::string_view text) {
            auto end = std::min<std::size_t>(text.size(), 72);
            end = std::min(end, text.find_first_of("\r\n"));
            if (end == text.size()) return std::string(text);
            while (end && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80) --end;
            return std::string(text.substr(0, end)) + "…";
        }
    }

    std::string describe_instance(const compilation_context& context, symbol_id id, std::string_view source) {
        const auto& file = context.files[id.file_index];
        auto title = std::string(context.function_syntax(id).name.text(source));
        const auto args = file.function_arguments.find(id.index);
        if (args == file.function_arguments.end()) return title;
        title += '<';
        std::size_t count = 0;
        for (const auto& arg : args->second) {
            if (count) title += ", ";
            if (++count > 4 || title.size() >= 72) {
                title += "…";
                break;
            }
            if (!arg.record_template.empty()) {
                title += arg.record_template;
                continue;
            }
            if (arg.read_only && !is_pointer(arg.type)) title += "view ";
            if (const auto* n = std::get_if<std::int32_t>(&arg.value)) title += std::to_string(*n);
            else if (const auto* n = std::get_if<sized_integer>(&arg.value)) title += brief(n->decimal);
            else if (const auto* flag = std::get_if<bool>(&arg.value)) title += *flag ? "true" : "false";
            else if (const auto* n = std::get_if<float>(&arg.value)) title += std::to_string(*n) + "f";
            else if (const auto* n = std::get_if<double>(&arg.value)) title += std::to_string(*n);
            else if (const auto* text = std::get_if<constant_string>(&arg.value)) title += "\"" + brief(**text) + "\"";
            else if (arg.scalar) title += context.declarations.scalars[*arg.scalar].name;
            else title += brief(context.declarations.spelling(arg.type));
            if (arg.read_only && is_pointer(arg.type)) title += " view";
        }
        return title + ">";
    }

    namespace {
        source_span declaration_name(const syntax_node& node) {
            if (const auto* fn = std::get_if<function_declaration>(&node.value)) return fn->name;
            if (const auto* scalar = std::get_if<scalar_declaration>(&node.value)) return scalar->name;
            return std::get<native_type_declaration>(node.value).name;
        }

        std::string declaration_title(const syntax_node& node, std::string_view text,
                                      std::span<const machine::operand> operands) {
            const auto* fn = std::get_if<function_declaration>(&node.value);
            const auto* record = std::get_if<native_type_declaration>(&node.value);
            const auto& patterns = fn ? fn->patterns : record ? record->patterns : std::get<scalar_declaration>(node.value).patterns;
            std::string title;
            if (fn && !fn->machine_target.empty()) title = fn->machine_target + ".";
            if (fn && fn->owner.length) title += std::string(fn->owner.text(text)) + ".";
            title += declaration_name(node).text(text);
            if (!patterns.empty()) {
                title += '<';
                for (std::size_t j = 0; j < patterns.size(); ++j) {
                    if (j) title += ", ";
                    if (title.size() > 96) { title += "…"; break; }
                    if (patterns[j].value_parameter) title += "val ";
                    title += brief(patterns[j].spelling.text(text));
                    if (patterns[j].annotation) title += ": " + brief(patterns[j].annotation->text(text));
                    if (patterns[j].pack) title += "...";
                }
                title += '>';
            }
            if (!fn) return title;
            title += '(';
            const std::size_t first = fn->has_receiver() ? 1 : 0;
            for (auto i = first; i < fn->parameters.size(); ++i) {
                if (i != first) title += ", ";
                if (title.size() > 144) { title += "…"; break; }
                const auto& p = fn->parameters[i];
                if (i < operands.size()) {
                    if (operands[i].early) title += "early ";
                    switch (operands[i].direction) {
                        case machine::access::input: title += "in "; break;
                        case machine::access::output: title += "out "; break;
                        case machine::access::update: title += "inout "; break;
                        case machine::access::temporary: title += "temporary "; break;
                    }
                }
                if (p.requires_constant && fn->machine_target.empty()) title += "constexpr ";
                if (p.name.length) title += std::string(p.name.text(text)) + ": ";
                if (p.borrow == borrow_kind::view || p.view_pack) title += "view ";
                if (p.borrow == borrow_kind::mut) title += "mut ";
                const bool grouped = p.borrow == borrow_kind::view && pointer_spelling(path_name(p.type.text(text)));
                if (grouped) title += '(';
                title += brief(p.type.text(text));
                if (grouped) title += ')';
                if (p.pack) title += "...";
                if (p.default_value) title += " = …";
            }
            title += ')';
            if (fn->return_type) title += ": " + brief(fn->return_type->text(text));
            if (fn->constraint) title += " where " + brief(fn->constraint->span.text(text));
            return title;
        }

        diagnostic_note describe_declaration(const compilation_context& context, const language_pack& language,
                                             template_source site, std::string_view text, bool selected) {
            const auto& file = context.files[site.file_index];
            const auto& node = file.syntax.tree.nodes[site.node_index];
            const auto* fn = std::get_if<function_declaration>(&node.value);
            const auto name = declaration_name(node);
            const auto info = file.template_definitions.find(site.node_index);
            auto label = selected ? msg::selected_overload : msg::candidate_overload;
            if (info != file.template_definitions.end()) {
                if (info->second.constrained && info->second.primary == site)
                    label = selected ? msg::selected_constrained : msg::candidate_template;
                else if (info->second.primary == site) label = selected ? msg::selected_primary : msg::template_definition;
                else if (info->second.parameters.empty()) label = selected ? msg::selected_full : msg::candidate_full;
                else label = selected ? msg::selected_partial : msg::candidate_partial;
            } else if (selected && fn && fn->owner.length) {
                label = fn->extension ? msg::selected_extension : msg::selected_member;
            }
            std::span<const machine::operand> operands;
            if (fn && fn->is_instruction) {
                for (const auto& instruction : file.syntax.machines.instructions) {
                    if (instruction.code.function && instruction.code.function->index == site.node_index) {
                        operands = instruction.operands;
                        break;
                    }
                }
            }
            return { site.file_index, name, language(label, declaration_title(node, text, operands)) };
        }

        std::string assertion_text(const compilation_context& context, const pack_argument& input, std::string_view name, std::string_view message) {
            const auto type = input.scalar ? context.declarations.scalars[*input.scalar].name : context.declarations.spelling(input.type);
            const auto display = type.contains('<') ? std::string_view(type) : short_name(type);
            std::string result;
            while (!message.empty()) {
                if (message.starts_with("{function}")) {
                    result += name;
                    message.remove_prefix(sizeof("{function}") - 1);
                } else if (message.starts_with("{position}")) {
                    result += std::to_string(input.position);
                    message.remove_prefix(sizeof("{position}") - 1);
                } else if (message.starts_with("{type}")) {
                    result += brief(display);
                    message.remove_prefix(sizeof("{type}") - 1);
                } else {
                    result += message.front();
                    message.remove_prefix(1);
                }
            }
            return result;
        }
    }

    template_diagnostic explain_template(const compilation_context& context, std::size_t owner,
        const binding_diagnostic& diagnostic, const std::function<std::string_view(std::size_t)>& source) {
        const auto& language = context.files[owner].syntax.language;
        template_diagnostic result{ diagnostic.message, diagnostic.requirements, {} };
        std::vector<symbol_id> calls;
        for (auto id = diagnostic.instance; id; ) {
            const auto& sites = context.files[id->file_index].instantiation_sites;
            const auto it = sites.find(id->index);
            if (it == sites.end()) break;
            calls.push_back(*id);
            result.caller = it->second;
            id = it->second.parent;
        }
        if (diagnostic.custom_assertion) {
            if (diagnostic.argument) {
                const auto& input = *diagnostic.argument;
                result.message = assertion_text(context, input, input.call.text(source(input.file_index)), diagnostic.message);
                result.primary = { input.file_index, input.span };
            } else if (result.caller) {
                result.primary = { result.caller->file_index, result.caller->call };
            }
            return result;
        }
        if (diagnostic.argument) {
            const auto& arg = *diagnostic.argument;
            result.primary = { arg.file_index, arg.span };
            const auto type = arg.scalar ? context.declarations.scalars[*arg.scalar].name : context.declarations.spelling(arg.type);
            result.message = language(arg.template_argument ? msg::pack_template_error : msg::pack_argument_error,
                                      std::to_string(arg.position), brief(type), diagnostic.message);
            result.related.push_back({ owner, diagnostic.span, language(msg::pack_expression) });
        } else if (!calls.empty()) {
            const auto inner = calls.front();
            result.message = language(msg::template_context, diagnostic.message,
                                      describe_instance(context, inner, source(inner.file_index)));
        }
        auto location = [&](symbol_id id) -> const instantiation_site& {
            return context.files[id.file_index].instantiation_sites.at(id.index);
        };
        std::vector<template_source> shown;
        auto add_selection = [&](const std::optional<template_source>& selected) {
            if (!selected || std::ranges::find(shown, *selected) != shown.end()) return;
            shown.push_back(*selected);
            result.related.push_back(describe_declaration(context, language, *selected, source(selected->file_index), true));
        };
        add_selection(diagnostic.selected);
        if (!calls.empty()) add_selection(location(calls.front()).selection);
        // Keep the entry point and the two calls nearest to the failure.
        auto add_call = [&](symbol_id id) {
            const auto& site = location(id);
            result.related.push_back({ site.file_index, site.call,
                language(msg::template_call_site, describe_instance(context, id, source(id.file_index))) });
            add_selection(site.selection);
        };
        if (calls.size() > 3) {
            add_call(calls.back());
            const auto& first_skipped = location(calls[calls.size() - 2]);
            result.related.push_back({ first_skipped.file_index, first_skipped.call,
                language(msg::template_skipped, std::to_string(calls.size() - 3)) });
            calls.resize(2);
        }
        for (auto id : std::views::reverse(calls)) add_call(id);
        for (std::size_t i = 0; i < diagnostic.candidates.size(); ++i) {
            const auto candidate = diagnostic.candidates[i];
            if (i == 3) {
                const auto& node = context.files[candidate.file_index].syntax.tree.nodes[candidate.node_index];
                const auto* fn = std::get_if<function_declaration>(&node.value);
                const auto name = declaration_name(node);
                const auto label = fn && !fn->machine_target.empty() ? msg::more_overloads : msg::template_more_candidates;
                result.related.push_back({ candidate.file_index, name,
                    language(label, std::to_string(diagnostic.candidates.size() - i)) });
                break;
            }
            result.related.push_back(describe_declaration(context, language, candidate, source(candidate.file_index), false));
        }
        return result;
    }
} // namespace mamba
