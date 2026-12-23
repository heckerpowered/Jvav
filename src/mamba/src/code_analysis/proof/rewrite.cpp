#include "discovery.h"
#include "induction.h"
#include "model.h"

#include <messages.h>

#include <algorithm>
#include <cctype>

namespace mamba::proof {
    namespace {
        // Prefer fewer arithmetic operations and local bindings. Reordering
        // terms of equal cost is not an editor action.
        std::size_t operations(std::string_view code) {
            return std::ranges::count_if(code, [](char c) { return std::string_view("+-*/%&|^~!=<>").contains(c); });
        }

        std::string compact(std::string_view code) {
            std::string result;
            for (unsigned char c : code) if (!std::isspace(c)) result.push_back(c);
            return result;
        }

        std::optional<std::string> projection(const function& fn) {
            try {
                integers math(30000);
                execution query(math, fn);
                const auto inputs = query.parameters();
                const auto domain = query.domain(fn, inputs, false);
                if (!domain) return {};
                const auto result = query.run(inputs, domain);
                for (std::size_t i = 0; i < inputs.size(); ++i) {
                    if (fn.type(i) == fn.signature.return_type && !math.both(domain, invert(math.same(result, inputs[i]))))
                        return fn.parameter(i).name;
                }
                const auto witness = math.witness(domain);
                for (auto digit : result.digits)
                    if (math.both(domain, witness[digit] ? invert(digit) : digit)) return {};
                return display(result, witness, fn.signature.return_type);
            } catch (incomplete) {
                return {};
            }
        }

        // Generate candidates from repeated calls. A law of the callee by
        // itself cannot prove a rewrite: the combined argument might violate
        // its range or overflow in this particular caller.
        std::vector<std::string> compositions(const function& fn, node_id expr, std::string_view source) {
            const auto& tree = fn.file.syntax.tree;
            auto call = [&](node_id node) -> const call_expression* {
                const auto* c = std::get_if<call_expression>(&tree[node].value);
                if (!c || c->instruction != instruction_kind::none || c->method || c->invoke_value || c->defaults_used ||
                    !c->labels.empty() || !c->template_arguments.empty() || c->arguments.empty() || c->arguments.size() > 2) return nullptr;
                return c;
            };
            const auto* outer = call(expr);
            if (!outer) return {};
            const auto first = outer->arguments[0];
            const auto* inner = call(first);
            const auto target = fn.file.symbol_for(expr);
            if (!inner || !target || fn.file.symbol_for(first) != target || inner->arguments.size() != outer->arguments.size()) return {};
            auto text = [&](node_id node) { return std::string(tree[node].span.text(source)); };
            std::vector candidates{ text(first) };
            if (inner->arguments.size() == 2) {
                const auto& name = outer->name;
                const auto prefix = std::string(name.text(source)) + "(" + text(inner->arguments[0]) + ", ";
                const auto a = inner->arguments[1], b = outer->arguments[1];
                if (a.index == b.index || text(a) == text(b)) return candidates;
                if (std::holds_alternative<name_expression>(tree[a].value) && std::holds_alternative<name_expression>(tree[b].value))
                    candidates.push_back(prefix + text(a) + " + " + text(b) + ")");
                candidates.push_back(prefix + text(b) + ")");
            }
            return candidates;
        }

        // Never edit the active syntax tree while considering a replacement.
        // Rebinding checks overload resolution, implicit conversions and the
        // user's written contracts before the independent equivalence proof.
        bool verified(const function& fn, std::span<const std::string_view> sources, source_span range, std::string_view replacement) {
            std::string text(sources[fn.id.file_index]);
            text.replace(range.offset, range.length, replacement);
            std::vector<std::string_view> next(sources.begin(), sources.end());
            next[fn.id.file_index] = text;
            const auto rewritten = analyze_sources(next, {}, fn.language(), fn.context.c_calls, fn.context.modules);
            const auto id = rewritten.corresponding_function(fn.context, fn.id);
            if (!id || id->file_index != fn.id.file_index) return false;
            for (const auto& file : rewritten.files)
                if (file.syntax.has_errors() || std::ranges::any_of(file.binding_diagnostics, [](const auto& d) {
                    return d.severity == diagnostic_severity::error;
                })) return false;
            if (fn.signature.return_type == type_symbol::void_type)
                return same_state_update(fn, function(rewritten, *id));
            return compare(fn.context, fn.id, rewritten, *id).status == verdict::equivalent;
        }
    }

    std::optional<rewrite> simplify(const compilation_context& context, symbol_id id, std::span<const std::string_view> sources) {
        const function fn(context, id);
        if (sources.size() != context.files.size() || !fn.well_formed() || fn.syntax.external() ||
            !fn.syntax.body() || fn.syntax.template_origin || !fn.syntax.patterns.empty() || fn.syntax.has_constant_parameters() ||
            fn.syntax.contracts.constant_time || fn.syntax.is_lambda) return {};
        if (fn.signature.return_type == type_symbol::void_type) {
            const auto edit = redundant_update(fn, sources[id.file_index]);
            if (edit && verified(fn, sources, edit->range, edit->replacement)) return edit;
            return {};
        }
        if (!fn.effect_free() || (!is_integer(fn.signature.return_type) && fn.signature.return_type != type_symbol::boolean)) return {};
        const auto& tree = fn.file.syntax.tree;
        const auto* block = std::get_if<block_statement>(&tree[*fn.syntax.body()].value);
        if (!block || block->statements.empty() || block->requires_constant || block->architecture_scope) return {};
        const auto* exit = std::get_if<return_statement>(&tree[block->statements.back()].value);
        if (!exit || !exit->expression) return {};
        const bool statements = block->statements.size() != 1;
        const auto start = tree[statements ? block->statements.front() : *exit->expression].span.offset;
        const auto end = tree[*exit->expression].span;
        if (end.offset + end.length <= start || end.offset + end.length > sources[id.file_index].size()) return {};
        const source_span range{ start, end.offset + end.length - start };
        const auto old = range.text(sources[id.file_index]);
        if (old.size() > 4096 || old.contains("//") || old.contains("/*")) return {};
        const auto cost = operations(old);
        const auto nested = compositions(fn, *exit->expression, sources[id.file_index]);
        if (!cost && !statements && nested.empty()) return {};
        auto offer = [&](const std::string& value, bool loop) -> std::optional<rewrite> {
            const auto replacement = statements ? "return " + value : value;
            if (compact(old) == compact(replacement) || !verified(fn, sources, range, replacement)) return {};
            const auto title = loop ? msg::rewrite_series : msg::rewrite_expression;
            return rewrite{ range, replacement, fn.language()(title, value) };
        };
        if (statements) {
            if (const auto method = proved_gcd(fn); method && *method != gcd_algorithm::remainder) {
                const auto& a = fn.parameter(0).name;
                const auto& b = fn.parameter(1).name;
                std::string remainder = "remainder";
                while (remainder == a || remainder == b) remainder += "_";
                const auto source = sources[id.file_index];
                const auto start_line = source.substr(0, start).rfind('\n') + 1;
                std::string indent(source.substr(start_line, start - start_line));
                if (indent.find_first_not_of(" \t") != std::string::npos) indent = "    ";
                const std::string next = (source.contains("\r\n") ? "\r\n" : "\n") + indent;
                const auto inner = next + (indent.starts_with('\t') ? "\t" : "    ");
                const auto locals = "var " + a + " = " + a + next + "var " + b + " = " + b + next;
                const auto replacement = locals + "while (" + b + " != 0) {" + inner + "val " + remainder + " = " + a + " % " + b +
                    inner + a + " = " + b + inner + b + " = " + remainder + next + "}" + next + "return " + a;
                if (verified(fn, sources, range, replacement)) return rewrite{ range, replacement, fn.language()(msg::rewrite_gcd) };
            }
            if (const auto series = sum_formula(fn)) return offer(*series, true);
        }
        for (const auto& candidate : nested)
            if (auto change = offer(candidate, false)) return change;
        auto choices = simplified_polynomials(fn);
        if (choices.empty()) {
            if (const auto simple = projection(fn)) choices.push_back(*simple);
        }
        std::ranges::stable_sort(choices, {}, [](const auto& code) { return std::pair{ operations(code), code.size() }; });
        for (const auto& candidate : choices) {
            if (operations(candidate) >= cost && !(statements && operations(candidate) == cost && candidate.size() + 7 < old.size())) continue;
            if (auto change = offer(candidate, false)) return change;
        }
        return {};
    }
} // namespace mamba::proof
