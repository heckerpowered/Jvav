#include <quick_fixes.h>
#include <code_analysis/warnings.h>
#include <messages.h>

#include <algorithm>
#include <iterator>

namespace jvav {
    using namespace mamba;

    namespace {
        // Consume the line break only when the statement owns the whole line.
        // Preserve a trailing comment, a following statement and the UTF-8 BOM.
        source_span removal(std::string_view text, source_span span) {
            auto begin = text.substr(0, span.offset).find_last_of("\r\n") + 1;
            if (!begin && text.starts_with("\xef\xbb\xbf")) begin = 3;
            auto end = span.offset + span.length;
            auto next = std::min(text.size(), text.find_first_not_of(" \t", end));
            if (next < text.size() && text[next] == ';') {
                end = next + 1;
                next = std::min(text.size(), text.find_first_not_of(" \t", end));
            }
            if (text.substr(begin, span.offset - begin).find_first_not_of(" \t") == text.npos &&
                (next == text.size() || text[next] == '\r' || text[next] == '\n')) {
                if (next < text.size() && text[next] == '\r') ++next;
                if (next < text.size() && text[next] == '\n') ++next;
                return {begin, next - begin};
            }
            return {span.offset, end - span.offset};
        }
    }

    // One insertion, deletion, substitution or adjacent transposition.
    bool analysis::quick_fixes::one_edit(std::string_view a, std::string_view b) {
        if (a.size() > b.size()) std::swap(a, b);
        if (b.size() - a.size() > 1) return false;
        while (!a.empty() && a.front() == b.front()) {
            a.remove_prefix(1);
            b.remove_prefix(1);
        }
        if (a.size() < b.size()) return a == b.substr(1);
        if (a.empty()) return false;
        return a.substr(1) == b.substr(1) ||
            (a.size() >= 2 && a[0] == b[1] && a[1] == b[0] && a.substr(2) == b.substr(2));
    }

    std::string analysis::quick_fixes::visible_type(std::string_view path) const {
        const auto& types = project.context.declarations.types;
        bool ambiguous = false;
        const auto local = unit.scope.lookup(types, short_name(path), ambiguous);
        return std::string(!ambiguous && local != types.end() && local->first == path ? short_name(path) : path);
    }

    std::string_view analysis::diagnostic_code(const binding_diagnostic& issue) {
        using diagnostic = binding_diagnostic;
        const auto& detail = issue.detail;
        if (issue.severity == diagnostic_severity::information) return "sayswho";
        if (issue.reason == msg::proveit_failed) return "proveit";
        if (issue.severity == diagnostic_severity::warning) return warning_code(issue);
        if (!issue.instance && !issue.selected && !issue.argument && !issue.custom_assertion && issue.requirements.empty()) {
            if (std::holds_alternative<diagnostic::restricted_member>(detail)) return "member-inaccessible";
            if (const auto* choices = std::get_if<diagnostic::overload_set>(&detail))
                return choices->ambiguous ? "ambiguous-overload" : "no-matching-overload";
            if (issue.reason == msg::duplicate_declaration && !std::holds_alternative<diagnostic::source_problem>(detail))
                return "duplicate-declaration";
        }
        // A failed deduction belongs to the written call even when the compiler
        // also points at its template. Instantiation errors may refer to a different tree.
        if (issue.has_context()) {
            const auto* deduction = std::get_if<diagnostic::template_deduction>(&detail);
            if (!deduction || issue.instance || issue.selected || issue.argument || issue.custom_assertion) return {};
            if (deduction->reason != diagnostic::template_deduction::constraint_failure &&
                (issue.candidates.size() != 1 || !issue.requirements.empty())) return {};
        }
        if (issue.numeric_cast != type_symbol::error) return "numeric-cast";
        if (std::holds_alternative<diagnostic::readonly_assignment>(detail)) return "readonly-assignment";
        if (std::holds_alternative<diagnostic::unknown_name>(detail)) return "unknown-name";
        if (std::holds_alternative<diagnostic::ambiguous_name>(detail)) return "ambiguous-name";
        if (std::holds_alternative<diagnostic::argument_names>(detail)) return "argument-name";
        if (std::holds_alternative<diagnostic::argument_list>(detail)) return "argument-count";
        if (std::holds_alternative<diagnostic::expected_value>(detail)) return "type-mismatch";
        if (std::holds_alternative<diagnostic::integer_to_boolean>(detail)) return "integer-to-boolean";
        if (std::holds_alternative<diagnostic::logical_operands>(detail)) return "logical-operands";
        if (std::holds_alternative<diagnostic::reference_argument>(detail)) return "reference-argument";
        if (std::holds_alternative<diagnostic::missing_override>(detail)) return "missing-override";
        if (std::holds_alternative<diagnostic::missing_return>(detail)) return "missing-return";
        if (std::holds_alternative<diagnostic::missing_case>(detail)) return "missing-case";
        if (std::holds_alternative<diagnostic::static_call>(detail)) return "static-call";
        if (std::holds_alternative<diagnostic::template_deduction>(detail)) return "template-deduction";
        if (std::holds_alternative<diagnostic::atomic_order>(detail)) return "atomic-order";
        if (std::holds_alternative<diagnostic::suspended_lock>(detail)) return "suspended-lock";
        if (std::holds_alternative<diagnostic::async_result>(detail)) return "async-result";
        if (std::holds_alternative<diagnostic::await_operand>(detail)) return "invalid-await";
        if (std::holds_alternative<diagnostic::yield_operand>(detail)) return "invalid-yield";
        if (std::holds_alternative<diagnostic::value_parameter>(detail)) return "parameter-storage";
        if (std::holds_alternative<diagnostic::borrow_argument>(detail)) return "borrow-argument";
        if (std::holds_alternative<diagnostic::local_reference>(detail)) return "local-reference";
        if (std::holds_alternative<diagnostic::input_requirement>(detail)) return "input-requirement";
        if (std::holds_alternative<diagnostic::integer_choices>(detail)) return "integer-constraint";
        if (std::holds_alternative<diagnostic::register_request>(detail)) return "register-request";
        if (std::holds_alternative<diagnostic::native_operands>(detail)) return "native-operands";
        if (std::holds_alternative<diagnostic::feature_argument>(detail)) return "cpu-feature";
        if (std::holds_alternative<diagnostic::register_write>(detail)) return "register-write";
        if (std::holds_alternative<diagnostic::invalid_operator>(detail)) return "invalid-operator";
        if (std::holds_alternative<diagnostic::index_range>(detail)) return "index-out-of-bounds";
        if (std::holds_alternative<diagnostic::array_size>(detail)) return "array-size";
        if (std::holds_alternative<diagnostic::unimplemented_method>(detail)) return "missing-implementation";
        if (std::holds_alternative<diagnostic::missing_requirement>(detail)) return "missing-implementation";
        if (std::holds_alternative<diagnostic::lambda_parameter>(detail)) return "lambda-parameter";
        if (std::holds_alternative<diagnostic::lambda_arity>(detail)) return "lambda-arity";
        if (std::holds_alternative<diagnostic::inferred_result>(detail)) return "return-type-deduction";
        if (issue.reason == msg::mutable_receiver) return "writable-receiver";
        if (issue.reason == msg::argument_writable || issue.reason == msg::argument_initial_value ||
            issue.reason == msg::argument_inference || issue.reason == msg::argument_scope) return "output-argument";
        if (issue.reason == msg::instance_required) return "instance-required";
        if (issue.reason == msg::async_main || issue.reason == msg::async_signature) return "async-signature";
        if (issue.reason == msg::annotation_duplicate || issue.reason == msg::native_attr_duplicate) return "duplicate-annotation";
        if (issue.reason == msg::annotation_type || issue.reason == msg::annotation_schema || issue.reason == msg::annotation_constant ||
            issue.reason == msg::native_attr_argument || issue.reason == msg::native_attr_conflict || issue.reason == msg::native_attr_subject)
            return "invalid-annotation";
        if (issue.reason == msg::void_parameter) return "void-parameter";
        if (issue.reason == msg::integer_width_limit) return "integer-width";
        if (issue.reason == msg::unknown_type) return "unknown-name";
        if (std::holds_alternative<diagnostic::field_initialization>(detail)) return "field-initialization";
        if (const auto* effect = std::get_if<diagnostic::function_effect>(&detail)) {
            using enum diagnostic::function_effect::kind;
            switch (effect->rule) {
                case exceptions: case lambda_exceptions: case top_level_exceptions: return "unhandled-exception";
                case isolation: return "isolated-effect";
                case allocation: return "noalloc-effect";
                case constant: case purity: return "impure-effect";
                case no_return: return "noreturn-contract";
                case naked: return "naked-function";
                case inlining: return "forceinline";
            }
        }
        if (issue.reason == msg::invalid_base || issue.reason == msg::inheritance_cycle || issue.reason == msg::mixed_inheritance ||
            issue.reason == msg::multiple_bases || issue.reason == msg::final_base || issue.reason == msg::missing_base_constructor ||
            issue.reason == msg::hidden_field || issue.reason == msg::hidden_method || issue.reason == msg::final_override ||
            issue.reason == msg::incompatible_override || issue.reason == msg::invalid_super || issue.reason == msg::interface_conflict)
            return "inheritance";
        if (const auto* transfer = std::get_if<diagnostic::transfer_error>(&detail)) {
            using enum diagnostic::transfer_error::kind;
            switch (transfer->reason) {
                case invalid_move: return "invalid-move";
                case cannot_move: return "cannot-move";
                case cannot_copy: return "cannot-copy";
                case use_after_move: return "use-after-move";
                case expired_reference: return "expired-reference";
                case misplaced_ref: return "misplaced-ref";
                case slice: return "implicit-slice";
                case local_return: return "local-reference-return";
                case wrong_source: return "reference-source";
            }
        }
        if (const auto* problem = std::get_if<diagnostic::source_problem>(&detail)) {
            using enum diagnostic::source_problem::kind;
            switch (problem->reason) {
                case void_variable: return "void-variable";
                case void_return: return "void-return";
                case discard_void: return "nodiscard-void";
                case no_override: return "no-override";
                case duplicate_local: return "duplicate-local";
                case optional_call: return "optional-call";
                case ordinary_call: return "unexpected-optional-call";
                case not_template: return "not-template";
                case positional_only: return "positional-only";
                case not_callable: return "not-callable";
                case redundant_unwrap: return "redundant-unwrap";
                case integer_negation: return "integer-negation";
                case boolean_complement: return "boolean-complement";
                case boolean_cast: return "boolean-cast";
                case duplicate_case: return "duplicate-case";
                case reference_return: return "reference-return";
                case outside_loop: return "outside-loop";
                case outside_function: return "outside-function";
                case exception_type: return "exception-type";
                case integer_range: return "integer-range";
                case invalid_optional: return "invalid-optional";
                case non_integer_index: return "non-integer-index";
            }
        }
        return {};
    }

    // A for constexpr loop has a separate statement ID per iteration, but
    // only one editable source range. Never gray out or delete that range
    // when even one copy can execute.
    std::set<const binding_diagnostic*> analysis::redundant_unreachable(const compilation_unit_result& unit) {
        std::set<const binding_diagnostic*> redundant;
        if (unit.expanded_iterations.empty()) return redundant;
        const auto& tree = unit.syntax.tree;
        std::set<std::size_t> dead;
        std::map<std::pair<std::size_t, std::size_t>, const binding_diagnostic*> first;
        for (const auto& issue : unit.binding_diagnostics) {
            const auto* code = std::get_if<binding_diagnostic::unreachable_code>(&issue.detail);
            if (!code || issue.has_context() || code->statement.index <= tree.root.index) continue;
            dead.insert(code->statement.index);
            if (!first.try_emplace({issue.span.offset, issue.span.length}, &issue).second) redundant.insert(&issue);
        }
        if (first.empty()) return redundant;
        for (const auto& [owner, graph] : unit.control_flow) {
            for (const auto& boundary : graph.boundaries) {
                if (boundary.statement.index <= tree.root.index || dead.contains(boundary.statement.index)) continue;
                const auto span = tree[boundary.statement].span;
                auto match = first.find({span.offset, span.length});
                if (match != first.end()) redundant.insert(match->second);
            }
        }
        return redundant;
    }

    void analysis::quick_fixes::collect(bool quick, bool fix_all) {
        const auto& sites = project.diagnostic_sites.at(index);
        std::set<std::string_view> selected;
        if (quick) {
            syntax_fixes();
            const auto redundant = redundant_unreachable(unit);
            for (const auto& issue : unit.binding_diagnostics) {
                if (redundant.contains(&issue)) continue;
                if (issue.severity == diagnostic_severity::warning && unit.syntax.suppresses(issue.span, warning_code(issue))) continue;
                if (!intersects(issue.span)) {
                    const auto* deduction = std::get_if<binding_diagnostic::template_deduction>(&issue.detail);
                    if (!deduction) continue;
                    if (!intersects(deduction->callee) && std::ranges::none_of(deduction->inputs, [&](node_id input) {
                        return input.index < tree.root.index && intersects(tree[input].span);
                    })) continue;
                }
                compiler_fix(issue);
                if (!automatic && !source.conditional && !unit.syntax.has_errors() && !offered_sites.contains({issue.span.offset, issue.span.length, diagnostic_code(issue)}))
                    semantic_recovery(issue);
            }
            for (const auto& site : sites) {
                if (!intersects(site.span)) continue;
                if (auto change = cleanup(site)) {
                    offer(site, *change);
                    selected.insert(site.code);
                } else individual(site);
            }
        }
        if (!fix_all && selected.empty()) return;
        std::map<std::string_view, std::vector<replacement>> groups;
        for (const auto& site : sites) {
            if (!fix_all && !selected.contains(site.code)) continue;
            if (auto change = cleanup(site)) groups[site.code].push_back(std::move(*change));
        }
        std::vector<replacement> all;
        for (auto& [code, changes] : groups) {
            if (selected.contains(code) && changes.size() > 1) {
                const auto title = std::string(changes.front().title) +
                    (chinese ? "（修复文件中所有同类问题）" : " (fix all occurrences in this file)");
                batch("quickfix", title, changes, 2);
            }
            if (fix_all) std::ranges::move(changes, std::back_inserter(all));
        }
        if (fix_all && !all.empty())
            batch("source.fixAll.jvav", chinese ? "批量清理 Jvav 导入和冗余代码" : "Clean up Jvav imports and redundant code", all, 1);
    }

    bool analysis::quick_fixes::intersects(source_span span) const {
        return span.offset <= last && end_of(span) >= first;
    }

    bool analysis::quick_fixes::has_comment(source_span span) const {
        const auto& comments = unit.syntax.lexical.comments;
        const auto it = std::ranges::lower_bound(comments, span.offset, {}, &comment_span::offset);
        if (it != comments.begin() && it[-1].offset + it[-1].length > span.offset) return true;
        return it != comments.end() && it->offset < end_of(span);
    }

    std::span<const analysis::quick_fixes::source_token> analysis::quick_fixes::tokens_in(source_span span) const {
        // Lex the file once per request so a slice starting in a comment or
        // string never interprets part of that literal as a modifier or name.
        if (!file_tokens) {
            auto& tokens = file_tokens.emplace();
            std::visit([&](const auto& columns) {
                tokens.reserve(columns.kinds.size());
                for (std::size_t i = 0; i < columns.kinds.size(); ++i) {
                    const auto kind = columns.kinds[i] == token_kind::escaped_string ? token_kind::string_literal : columns.kinds[i];
                    tokens.push_back({kind, {columns.starts[i], columns.lengths[i]}});
                }
            }, lex({0, text}));
        }
        auto offset = [](const source_token& token) { return token.span.offset; };
        const auto begin = std::ranges::lower_bound(*file_tokens, span.offset, {}, offset);
        auto end = std::ranges::lower_bound(begin, file_tokens->end(), end_of(span), {}, offset);
        if (begin != end && end_of(end[-1].span) > end_of(span)) --end;
        return {begin, end};
    }

    std::string analysis::quick_fixes::fresh_name(std::string base) const {
        const auto tokens = tokens_in({0, text.size()});
        auto taken = [&](std::string_view name) {
            return std::ranges::any_of(tokens, [&](const auto& token) { return token.span.text(text) == name; });
        };
        if (!taken(base)) return base;
        for (unsigned suffix = 2; ; ++suffix) {
            auto word = base + std::to_string(suffix);
            if (!taken(word)) return word;
        }
    }

    json::object analysis::quick_fixes::edit(const replacement& change) const {
        return {{"range", project.range(index, change.span)}, {"newText", change.text}};
    }

    json::object analysis::quick_fixes::workspace(json::array edits) const {
        return {{"changes", json::object{{source.uri, std::move(edits)}}}};
    }

    void analysis::quick_fixes::action(const diagnostic_site& site, std::string_view title, json::value changes, bool preferred) {
        offered_sites.emplace(site.span.offset, site.span.length, site.code);
        json::object item{{"title", title}, {"kind", "quickfix"}, {"edit", std::move(changes)}};
        if (preferred) item["isPreferred"] = true;
        // Only attach a client's diagnostic when it still identifies this site.
        // The edit itself always comes from the current bound source.
        if (diagnostics && diagnostics->is_array()) {
            const auto range = project.range(index, site.span);
            for (const auto& entry : diagnostics->as_array()) {
                if (!entry.is_object()) continue;
                const auto& diagnostic = entry.as_object();
                const auto* code = diagnostic.if_contains("code");
                const auto* where = diagnostic.if_contains("range");
                const auto* owner = diagnostic.if_contains("source");
                const bool matches = site.code.empty() ? !code : code && code->is_string() && std::string_view(code->as_string()) == site.code;
                if (!matches ||
                    !where || *where != range || (owner && *owner != "Jvav")) continue;
                item["diagnostics"] = json::array{entry};
                break;
            }
        }
        // One edit can address several diagnostics, e.g. an invalid reference binding
        // and a forbidden async parameter on the same declaration.
        for (auto& previous : result) {
            auto* candidate = previous.if_object();
            if (!candidate || !candidate->contains("edit") || candidate->at("edit") != item.at("edit")) continue;
            if (!preferred) candidate->erase("isPreferred");
            if (const auto* entries = item.if_contains("diagnostics")) {
                auto& attached = (*candidate)["diagnostics"];
                if (attached.is_null()) attached = json::array{};
                for (const auto& entry : entries->as_array())
                    if (!std::ranges::contains(attached.as_array(), entry)) attached.as_array().push_back(entry);
            }
            return;
        }
        result.emplace_back(std::move(item));
    }

    void analysis::quick_fixes::offer(const diagnostic_site& site, const replacement& change, bool preferred) {
        if (end_of(change.span) > text.size() || change.span.text(text) == change.text) return;
        action(site, change.title, workspace(json::array{edit(change)}), preferred);
    }

    void analysis::quick_fixes::batch(std::string_view kind, std::string_view title, std::vector<replacement>& changes, std::size_t minimum) {
        // Nested rewrites refer to the same snapshot. Never send overlapping edits.
        std::ranges::sort(changes, {}, [](const auto& change) { return std::pair{change.span.offset, change.span.length}; });
        json::array edits;
        std::size_t end = 0;
        for (const auto& change : changes) {
            if (change.span.offset < end) continue;
            edits.emplace_back(edit(change));
            end = end_of(change.span);
        }
        if (edits.size() >= minimum)
            result.emplace_back(json::object{{"title", title}, {"kind", kind}, {"edit", workspace(std::move(edits))}});
    }

    std::optional<analysis::quick_fixes::replacement> analysis::quick_fixes::cleanup(const diagnostic_site& site) const {
        auto span = site.span;
        if (!source.conditional && site.code == "prefer-val")
            return replacement{span, "val", chinese ? "将 var 改为 val" : "Change var to val"};
        if (site.code == "unused-import" || site.code == "redundant-import") {
            // An inactive branch may depend on this namespace.
            if (source.conditional || has_comment(span)) return {};
            if (site.code == "unused-import")
                return replacement{removal(text, span), {}, chinese ? "移除未使用的导入" : "Remove unused import"};
            return replacement{removal(text, span), {}, chinese ? "移除多余的导入" : "Remove redundant import"};
        }
        if (!site.node) return {};
        const auto& node = tree[*site.node];
        if (source.conditional && node.span.text(text).find_first_of("\r\n") != text.npos) return {};
        if (site.code == "redundant-cast") {
            const auto& cast = std::get<unary_expression>(node.value);
            const auto start = end_of(tree[cast.operand].span);
            if (start > span.offset || has_comment(span)) return {};
            return replacement{{start, end_of(span) - start}, {}, chinese ? "移除多余的类型转换" : "Remove redundant cast"};
        }
        if (site.code != "boolean-comparison" || has_comment(node.span)) return {};
        const auto& op = std::get<binary_expression>(node.value);
        const bool left = std::holds_alternative<literal_expression>(tree[op.left].value);
        const auto& literal = std::get<literal_expression>(tree[left ? op.left : op.right].value);
        const auto& other = tree[left ? op.right : op.left];
        if (other.unsafe_prefix || other.move_prefix || other.ref_prefix || other.span.offset < node.span.offset ||
            end_of(other.span) > end_of(node.span)) return {};
        const bool negate = std::get<bool>(literal.value) != (op.operation == token_kind::double_equals);
        auto value = std::string(other.span.text(text));
        if (!std::holds_alternative<name_expression>(other.value) &&
            !std::holds_alternative<qualified_name_expression>(other.value) &&
            !std::holds_alternative<parenthesized_expression>(other.value)) value = "(" + value + ")";
        if (negate) value.insert(0, "!");
        return replacement{node.span, std::move(value), chinese ? "简化布尔比较" : "Simplify Boolean comparison"};
    }

    // Only remove complete statements from a list. An unbraced branch,
    // a for header and a value-producing block need their surrounding syntax.
    std::span<const node_id> analysis::quick_fixes::siblings(node_id id, bool include_top_level) const {
        const auto end = id.index < tree.root.index ? tree.root.index : tree.nodes.size();
        for (std::size_t i = id.index + 1; i < end; ++i) {
            const auto& parent = tree.nodes[i];
            const auto* block = std::get_if<block_statement>(&parent.value);
            if (!block || !parent.span.text(text).starts_with('{')) continue;
            if (std::ranges::contains(block->statements, id.index, &node_id::index)) return block->statements;
        }
        if (!include_top_level) return {};
        const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
        if (std::ranges::contains(members, id.index, &node_id::index)) return members;
        return {};
    }

    void analysis::quick_fixes::suggest_name(const diagnostic_site& site, std::string_view name) {
        const auto title = std::string(chinese ? "改为 '" : "Change to '") + std::string(name) + "'";
        offer(site, {site.span, std::string(name), title}, false);
    }

    void analysis::quick_fixes::spelling(source_span span, binding_diagnostic::unknown_name target) {
        const auto word = span.text(text);
        if (target == binding_diagnostic::unknown_name::namespace_) {
            std::size_t count = 0;
            for (const auto& path : project.context.declarations.namespaces) {
                if (path.empty() || !one_edit(word, path)) continue;
                suggest_name({span, "unknown-name", {}}, path);
                if (++count == 3) break;
            }
            return;
        }
        if (word.size() < 3 || word.find_first_not_of(identifier_characters) != word.npos) return;
        // Ask at the beginning of the name so a typo in its first letter
        // cannot filter out the intended declaration. Keep the same scope,
        // access checks and receiver as ordinary completion.
        const auto choices = project.completions(index, span.offset, {});
        if (choices.is_null()) return;
        const auto& items = choices.is_array() ? choices.as_array() : choices.at("items").as_array();
        const auto matches = [&](int kind) {
            using name = binding_diagnostic::unknown_name;
            switch (target) {
                case name::value: return kind == 6 || kind == 21;
                case name::function: return kind == 3;
                case name::type: return kind == 7 || kind == 8 || kind == 13 || kind == 22 || kind == 25;
                case name::member: return kind == 5 || kind == 10 || kind == 20;
                case name::method: return kind == 2;
                case name::namespace_: return false;
            }
            return false;
        };
        std::set<std::string_view> names;
        for (const auto& value : items) {
            const auto& item = value.as_object();
            const auto* kind = item.if_contains("kind");
            if (!kind || !matches(kind->to_number<int>()) || item.contains("additionalTextEdits") ||
                item.contains("textEdit") || item.contains("jvavImport")) continue;
            const std::string_view name = item.at("label").as_string();
            if (name.find_first_not_of(identifier_characters) != name.npos || !one_edit(word, name)) continue;
            if (!names.insert(name).second) continue;
            suggest_name({span, "unknown-name", {}}, name);
            if (names.size() == 3) break;
        }
    }

    std::optional<source_span> analysis::quick_fixes::prefix_before(source_span span, std::string_view keyword) const {
        const auto end = text.substr(0, span.offset).find_last_not_of(" \t") + 1;
        if (end < keyword.size() || end == span.offset) return {};
        const auto start = end - keyword.size();
        if (text.substr(start, keyword.size()) != keyword || (start && identifier_characters.contains(text[start - 1]))) return {};
        return source_span{start, span.offset - start};
    }

    std::optional<node_id> analysis::quick_fixes::enclosing_statement(node_id expression) const {
        const auto span = tree[expression].span;
        for (auto i = expression.index + 1; i < tree.root.index; ++i) {
            const auto& parent = tree.nodes[i];
            const auto* block = std::get_if<block_statement>(&parent.value);
            if (!block || parent.span.offset > span.offset || end_of(parent.span) < end_of(span) ||
                !parent.span.text(text).starts_with('{')) continue;
            for (auto statement : block->statements) {
                const auto range = tree[statement].span;
                if (range.offset <= span.offset && end_of(range) >= end_of(span)) return statement;
            }
        }
        return {};
    }

    void analysis::quick_fixes::reference_argument(source_span span, bool required) {
        const diagnostic_site site{span, "reference-argument", {}};
        if (span.text(text).find_first_not_of(identifier_characters) != text.npos) return;
        if (required) {
            offer(site, {{span.offset, 0}, "ref ", chinese ? "在实参前添加 ref" : "Pass argument by ref"}, false);
            return;
        }
        // The syntax node starts at the operand. Only remove a standalone
        // prefix when there is no intervening comment or line break.
        if (const auto prefix = prefix_before(span, "ref"))
            offer(site, {*prefix, {}, chinese ? "移除实参前的 ref" : "Remove ref from argument"}, false);
    }

    void analysis::quick_fixes::boolean_conversion(source_span span, node_id expression) {
        if (expression.index >= tree.root.index) return;
        const diagnostic_site site{span, "integer-to-boolean", expression};
        const auto& node = tree[expression];
        if (node.move_prefix || node.ref_prefix || node.unsafe_prefix ||
            (source.conditional && span.text(text).find_first_of("\r\n") != text.npos)) return;
        auto inner = expression;
        while (const auto* group = std::get_if<parenthesized_expression>(&tree[inner].value)) inner = group->expression;
        if (const auto* assignment = std::get_if<assignment_expression>(&tree[inner].value)) {
            const auto op = assignment->operator_span;
            if (assignment->operation == token_kind::equals && op.offset >= span.offset && end_of(op) <= end_of(span) &&
                op.text(text) == "=" && std::holds_alternative<name_expression>(tree[assignment->target].value))
                offer(site, {op, "==", chinese ? "将赋值改为相等比较" : "Compare with == instead of assigning"}, false);
            return;
        }
        auto value = std::string(span.text(text));
        if (!std::holds_alternative<name_expression>(node.value) && !std::holds_alternative<literal_expression>(node.value) &&
            !std::holds_alternative<parenthesized_expression>(node.value)) value = "(" + value + ")";
        offer(site, {span, value + " != 0", chinese ? "判断是否非零" : "Check for a nonzero value"}, false);
    }

    void analysis::quick_fixes::qualify_name(const diagnostic_site& site, binding_diagnostic::ambiguous_name kind) {
        const auto word = site.span.text(text);
        if (word.find_first_not_of(identifier_characters) != word.npos) return;
        const auto& context = project.context;
        for (const auto& space : unit.scope.imports) {
            const auto path = qualify(space, word);
            using name = binding_diagnostic::ambiguous_name;
            if (kind == name::type) {
                if (!context.declarations.types.contains(path) && !context.declarations.scalar_names.contains(path)) continue;
            } else if (kind != name::value || !context.constants.contains(path)) {
                const auto it = context.functions.find(path);
                if (it == context.functions.end() || context.function_syntax(it->second).contracts.file_private) continue;
            }
            suggest_name(site, path);
        }
    }

    // Favor an exact parameter-name match. A literal is always an explicit
    // choice, never a preferred fix or part of a bulk edit.
    std::vector<std::string> analysis::quick_fixes::values_for(const visible_bindings& visible, type_symbol type, std::string_view preferred, bool literals) const {
        std::vector<std::string> result;
        if (type == type_symbol::void_type || type == type_symbol::error) return result;
        for (const auto& [name, id] : visible.names) {
            const auto& symbol = project.context[id];
            if (name.empty() || name == "_" || name.find_first_not_of(identifier_characters) != name.npos ||
                symbol.scalar || project.binding_type(id) != type) continue;
            if (name == preferred) result.insert(result.begin(), name);
            else if (result.size() < 3) result.push_back(name);
        }
        if (!literals) return result;
        if (type == type_symbol::boolean) {
            result.emplace_back("true");
            result.emplace_back("false");
        } else if (is_integer(type)) result.emplace_back("0");
        else if (is_floating(type)) result.emplace_back(type == type_symbol::single ? "0.0f" : "0.0");
        else if (type == type_symbol::string || type == type_symbol::string_view) result.emplace_back("\"\"");
        else if (is_enum_type(type)) {
            const auto& entry = project.context.declarations.definition(type);
            const auto name = visible_type(entry.name);
            for (std::size_t i = 0; i < std::min<std::size_t>(entry.members.size(), 4); ++i)
                result.emplace_back(name + "." + entry.members[i]);
        }
        else if (is_optional(type)) result.emplace_back("null");
        return result;
    }

    void analysis::quick_fixes::missing_arguments(const diagnostic_site& site, const binding_diagnostic::argument_list& args) {
        if (args.call.index >= tree.root.index || source.conditional) return;
        const auto& syntax = tree[args.call];
        const auto* call = std::get_if<call_expression>(&syntax.value);
        if (!call || call->trailing_lambda || call->defaults_used || call->invoke_value ||
            call->name.offset != site.span.offset || !syntax.span.text(text).ends_with(')')) return;
        const auto& context = project.context;
        const auto& fn = std::get<function_symbol>(context[args.function].value);
        if (context.files[args.function.file_index].syntax.tree.nodes.empty()) return;
        const auto& declaration = context.function_syntax(args.function);
        if (fn.variadic || fn.c_variadic || !declaration.patterns.empty() || declaration.parameters.size() != fn.parameters.size()) return;
        const auto fixed = fn.parameters.size();
        const auto count = call->arguments.size();
        const auto receiver = static_cast<std::size_t>(call->method);
        if (fixed < receiver || count < receiver) return;
        const auto close = end_of(syntax.span) - 1;
        if (count > fixed) {
            if (!call->labels.empty()) return;
            for (auto i = fixed; i < count; ++i)
                if (!project.effect_free(index, call->arguments[i])) return;
            auto begin = tree[call->arguments[fixed]].span.offset;
            if (fixed > receiver) begin = end_of(tree[call->arguments[fixed - 1]].span);
            else {
                const auto open = text.find_first_not_of(" \t\r\n", end_of(call->name));
                if (open >= begin || text[open] != '(') return;
                begin = open + 1;
            }
            if (begin >= close || has_comment({begin, close - begin})) return;
            offer(site, {{begin, close - begin}, {}, chinese ? "移除多余的尾部实参" : "Remove extra trailing arguments"}, false);
            return;
        }
        if (count >= fixed || args.supplied.size() < count) return;
        const auto visible = project.bindings_at(index, close);
        struct missing_argument {
            std::string label;
            std::vector<std::string> choices;
        };
        std::vector<missing_argument> missing;
        bool positional = call->labels.empty();
        for (auto i = receiver; i < fixed; ++i) {
            if (std::ranges::contains(args.supplied, i) || declaration.parameters[i].default_value ||
                fn.inherited_defaults.contains(i)) continue;
            const auto& symbol = context[fn.parameters[i]];
            const auto& param = std::get<parameter_symbol>(symbol.value);
            if (param.requires_constant || param.reference || param.borrow == borrow_kind::mut || symbol.scalar ||
                symbol.name.empty() || symbol.name.find_first_not_of(identifier_characters) != text.npos) return;
            auto candidates = values_for(visible, param.type, symbol.name);
            if (candidates.empty()) return;
            positional &= i == count + missing.size();
            missing.push_back({symbol.name + ": ", std::move(candidates)});
        }
        if (missing.empty()) return;
        const auto previous = text.substr(0, close).find_last_not_of(" \t\r\n");
        if (previous == text.npos || previous < end_of(call->name)) return;
        const auto prefix = count == receiver ? "" : text[previous] == ',' ? " " : ", ";
        // Start with matching names. Vary one slot at a time to keep the
        // number of choices bounded even when many parameters share a type.
        auto complete = [&](std::size_t slot, std::size_t choice, bool named) {
            std::string value;
            for (std::size_t i = 0; i < missing.size(); ++i) {
                if (i) value += ", ";
                if (named) value += missing[i].label;
                value += missing[i].choices[i == slot ? choice : 0];
            }
            const auto title = (named ? (chinese ? "补全实参 " : "Add argument ") :
                                       (chinese ? "添加位置实参 " : "Add positional argument ")) + value;
            offer(site, {{close, 0}, prefix + value, title}, false);
        };
        complete(0, 0, true);
        if (positional) complete(0, 0, false);
        unsigned alternatives = 0;
        for (std::size_t i = 0; i < missing.size(); ++i) {
            for (std::size_t j = 1; j < missing[i].choices.size(); ++j) {
                if (++alternatives > 6) return;
                complete(i, j, true);
                if (positional && missing.size() == 1) complete(i, j, false);
            }
        }
    }

    std::string analysis::quick_fixes::indent_at(std::size_t offset) const {
        const auto start = text.substr(0, offset).find_last_of("\r\n") + 1;
        const auto line = text.substr(start, offset - start);
        return std::string(line.substr(0, line.find_first_not_of(" \t")));
    }

    std::string analysis::quick_fixes::append_statement(source_span block, std::string statement) const {
        const auto close = end_of(block) - 1;
        const auto previous = text.substr(0, close).find_last_not_of(" \t");
        const auto indent = indent_at(close);
        if (previous != text.npos && text[previous] == '\n') {
            const auto extra = indent.contains('\t') ? "\t" : "    ";
            return extra + statement + (text.contains("\r\n") ? "\r\n" : "\n") + indent;
        }
        const auto prefix = previous != text.npos && text[previous] != '{' && text[previous] != ';' ? "; " : " ";
        return prefix + statement + " ";
    }

    // A function try body's last brace closes the last handler. Only offer
    // a local edit if the missing return can belong to a single block.
    static std::optional<node_id> return_block(const syntax_tree& tree, node_id body) {
        const auto* block = std::get_if<block_statement>(&tree[body].value);
        if (!block || block->statements.size() != 1) return body;
        const auto& first = tree[block->statements.front()];
        const auto* attempt = std::get_if<try_expression>(&first.value);
        if (!attempt || attempt->kind != try_kind::statement || first.span.offset != tree[body].span.offset) return body;

        auto may_fall_through = [&](node_id branch) {
            const auto& statements = std::get<block_statement>(tree[branch].value).statements;
            if (statements.empty()) return true;
            const auto& last = tree[statements.back()].value;
            return !std::holds_alternative<return_statement>(last) && !std::holds_alternative<throw_statement>(last);
        };
        std::optional<node_id> target;
        if (may_fall_through(attempt->body)) target = attempt->body;
        for (const auto& handler : attempt->handlers) {
            if (!may_fall_through(handler.body)) continue;
            if (target) return {};
            target = handler.body;
        }
        return target;
    }

    void analysis::quick_fixes::missing_return(const diagnostic_site& site, const binding_diagnostic::missing_return& missing) {
        if (missing.site.index >= tree.root.index || source.conditional) return;
        const auto& node = tree[missing.site];
        const auto* fn = std::get_if<function_declaration>(&node.value);
        auto position = end_of(node.span);
        source_span block{};
        if (fn) {
            if (!fn->body() || fn->expression_body || !fn->patterns.empty()) return;
            const auto target = return_block(tree, *fn->body());
            if (!target) return;
            const auto& body = tree[*target];
            const auto* statements = std::get_if<block_statement>(&body.value);
            if (!statements || !body.span.text(text).ends_with('}')) return;
            block = body.span;
            position = end_of(block) - 1;
            if (!statements->statements.empty()) {
                const auto& last = tree[statements->statements.back()];
                const auto* tail = std::get_if<expression_statement>(&last.value);
                const auto* value = tail ? unit.expression_for(tail->expression) : nullptr;
                if (value && !tail->discarded && value->type == missing.type && !value->scalar &&
                    !std::holds_alternative<assignment_expression>(tree[tail->expression].value))
                    offer(site, {{last.span.offset, 0}, "return ", chinese ? "返回最后一个表达式的值" : "Return the last expression"}, false);
            }
        } else if (!std::holds_alternative<return_statement>(node.value) || node.span.text(text) != "return") return;
        for (const auto& value : values_for(project.bindings_at(index, position), missing.type)) {
            const auto title = (chinese ? "返回 " : "Return ") + value;
            auto insertion = fn ? append_statement(block, "return " + value) : " " + value;
            offer(site, {{position, 0}, std::move(insertion), title}, false);
        }
    }

    void analysis::quick_fixes::numeric_conversion(const diagnostic_site& site, const binding_diagnostic& issue) {
        const auto span = site.span;
        if (source.conditional && span.text(text).find_first_of("\r\n") != text.npos) return;
        auto operand = std::string(span.text(text));
        bool grouped = false;
        std::optional<node_id> expression;
        for (std::size_t i = 0; i < tree.root.index; ++i) {
            const auto& node = tree.nodes[i];
            if (node.span.offset != span.offset || node.span.length != span.length) continue;
            grouped |= std::holds_alternative<parenthesized_expression>(node.value) || std::holds_alternative<literal_expression>(node.value) ||
                       std::holds_alternative<name_expression>(node.value) || std::holds_alternative<qualified_name_expression>(node.value);
            if (!expression && unit.expression_for({i})) expression = node_id{i};
        }
        if (!grouped) operand = "(" + operand + ")";
        const auto cast = "as " + project.context.declarations.spelling(issue.numeric_cast);
        const auto title = project.instructions.localized(is_floating(issue.numeric_cast) ? "Allow rounding" : "Convert explicitly");
        offer(site, {span, "(" + operand + " " + cast + ")", std::string(title) + " (" + cast + ")"}, false);
        if (expression && !std::holds_alternative<binding_diagnostic::expected_value>(issue.detail))
            expected_value(site, {*expression, issue.numeric_cast});
    }

    void analysis::quick_fixes::expected_value(const diagnostic_site& site, const binding_diagnostic::expected_value& expected) {
        const auto id = expected.expression;
        if (id.index >= tree.root.index || source.conditional) return;
        const auto& node = tree[id];
        const auto* value = unit.expression_for(id);
        if (!value || value->type == type_symbol::error || value->scalar || node.unsafe_prefix ||
            node.move_prefix || node.ref_prefix || node.span.offset != site.span.offset ||
            node.span.length != site.span.length || has_comment(site.span)) return;
        const auto from = value->type;
        const auto to = expected.type;
        const auto& types = project.context.declarations;
        const auto original = std::string(node.span.text(text));
        auto operand = original;
        if (!std::holds_alternative<name_expression>(node.value) && !std::holds_alternative<parenthesized_expression>(node.value) &&
            !std::holds_alternative<literal_expression>(node.value)) operand = "(" + operand + ")";
        if (is_optional(from) && element_type(from) == to) {
            for (const auto& fallback : values_for(project.bindings_at(index, node.span.offset), to)) {
                const auto title = (chinese ? "为空时使用 " : "Use fallback ") + fallback;
                offer(site, {site.span, "(" + operand + " ?: " + fallback + ")", title}, false);
            }
        }
        if (is_optional(from) && to == type_symbol::boolean)
            offer(site, {site.span, operand + ".has_value", chinese ? "检查是否有值" : "Check whether a value is present"}, false);
        if ((is_distinct_type(from) && types.representation(from) == to) ||
            (from == type_symbol::boolean && is_integer(to)) || (is_integer(from) && is_integer(to) &&
             std::holds_alternative<std::monostate>(value->constant))) {
            const auto cast = "as " + types.spelling(to);
            const auto title = (chinese ? "显式转换 " : "Convert explicitly using ") + cast;
            offer(site, {site.span, "(" + operand + " " + cast + ")", title}, false);
        }
        if (is_distinct_type(to) && types.representation(to) == from) {
            const auto type = types.spelling(to);
            const auto title = (chinese ? "构造 " : "Construct ") + type;
            offer(site, {site.span, type + "(" + original + ")", title}, false);
        }
        if (is_integer(from) && is_integer(to) && integer_width(to) <= 64 &&
            !std::holds_alternative<std::monostate>(value->constant) && project.effect_free(index, id)) {
            const auto* number = std::get_if<std::int32_t>(&value->constant);
            const auto* sized = std::get_if<sized_integer>(&value->constant);
            if (number || sized) {
                const bool negative = number ? *number < 0 : sized->decimal.starts_with('-');
                const auto limit = types.spelling(to) + (negative ? ".min_value" : ".max_value");
                offer(site, {site.span, limit, (chinese ? "将数值限制为 " : "Clamp the value to ") + limit}, false);
            }
        }
        if ((std::holds_alternative<name_expression>(node.value) || std::holds_alternative<literal_expression>(node.value)) &&
            project.effect_free(index, id)) {
            for (const auto& alternative : values_for(project.bindings_at(index, node.span.offset), to)) {
                if (alternative == original) continue;
                const auto title = (chinese ? "改用符合类型的值 " : "Use a value of the expected type ") + alternative;
                offer(site, {site.span, alternative, title}, false);
            }
        }
        declaration_type_fixes(site, id, from);
    }

    void analysis::quick_fixes::declaration_type_fixes(const diagnostic_site& site, node_id id, type_symbol from) {
        if (from == type_symbol::void_type || from == type_symbol::null_pointer || is_fixed_array(from)) return;
        const auto& node = tree[id];
        const auto& types = project.context.declarations;
        for (auto i = id.index + 1; i < tree.root.index; ++i) {
            const auto& parent = tree.nodes[i];
            if (const auto* ret = std::get_if<return_statement>(&parent.value); ret && ret->expression && ret->expression->index == id.index) {
                const auto owner = project.caller_at(index, node.span.offset);
                if (!owner || owner->file_index != index || project.context[*owner].scalar) return;
                const auto& fn = project.context.function_syntax(*owner);
                if (!fn.return_type || fn.is_lambda || fn.template_origin || !fn.patterns.empty() || fn.modifiers.dispatch() ||
                    fn.resumable() || fn.result_reference != borrow_kind::none || fn.overloaded_operator != token_kind::bad_token ||
                    fn.constructor != constructor_kind::none || fn.destructor || !fn.accessor_name.empty() || fn.name.text(text) == "main") return;
                const auto type = types.spelling(from);
                const auto title = (chinese ? "修改函数签名，将返回类型改为 " : "Change function signature to return ") + type;
                checked_option(site, {*fn.return_type, type, title});
                return;
            }
            const auto* decl = std::get_if<variable_declaration>(&parent.value);
            if (!decl || decl->initializer.index != id.index) continue;
            if (!decl->type || decl->argument_storage || decl->explicit_alias || decl->requires_constant || decl->iteration_parameter ||
                decl->type->offset <= end_of(decl->name) || end_of(*decl->type) > node.span.offset || siblings({i}, false).empty()) return;
            const auto colon = text.find_first_not_of(" \t", end_of(decl->name));
            if (colon >= decl->type->offset || text[colon] != ':' || has_comment({colon, end_of(*decl->type) - colon})) return;
            if (is_integer(from) || is_floating(from) || from == type_symbol::boolean || is_text(from)) {
                const auto type = types.spelling(from);
                const auto title = (chinese ? "将局部变量类型改为 " : "Change local variable type to ") + type;
                offer(site, {*decl->type, type, title}, false);
            }
            offer(site, {{colon, end_of(*decl->type) - colon}, {}, chinese ? "移除类型标注并推断局部变量类型" : "Infer the local variable type"}, false);
            return;
        }
    }

    void analysis::quick_fixes::missing_case(const diagnostic_site& site, const binding_diagnostic::missing_case& missing) {
        if (missing.selection.index >= tree.root.index || source.conditional) return;
        const auto& node = tree[missing.selection];
        const auto* selection = std::get_if<match_statement>(&node.value);
        if (!selection || selection->fallback || (selection->form != match_form::result && !node.span.text(text).starts_with("match")) ||
            !node.span.text(text).ends_with('}') || selection->arms.empty()) return;
        const auto close = end_of(node.span) - 1;
        std::vector<std::string> bodies;
        if (selection->form == match_form::statement) bodies.emplace_back("{}");
        else {
            auto body = selection->arms.front().body;
            if (const auto* jump = std::get_if<return_statement>(&tree[body].value); jump && jump->expression) body = *jump->expression;
            const auto* value = unit.expression_for(missing.selection);
            if (!value || value->type == type_symbol::error) value = unit.expression_for(body);
            if (!value || value->scalar) return;
            bodies = values_for(project.bindings_at(index, close), value->type);
        }
        auto add = [&](const std::string& label) {
            for (const auto& body : bodies) {
                const auto arm = label + " -> " + body;
                const auto title = (chinese ? "添加分支 " : "Add arm ") + arm;
                offer(site, {{close, 0}, append_statement(node.span, arm), title}, false);
            }
        };
        if (!missing.label.empty()) add(missing.label);
        if (!fallback_sites.insert(close).second) return;
        add("else");
        if (missing.label.empty()) return;
        std::vector<std::string> labels;
        for (const auto& issue : unit.binding_diagnostics) {
            if (issue.has_context()) continue;
            const auto* other = std::get_if<binding_diagnostic::missing_case>(&issue.detail);
            if (!other || other->selection.index != missing.selection.index) continue;
            if (other->label.empty()) return;
            if (!std::ranges::contains(labels, other->label)) labels.push_back(other->label);
        }
        if (labels.size() < 2) return;
        for (const auto& body : bodies) {
            std::string arms;
            for (const auto& label : labels) {
                auto insertion = append_statement(node.span, label + " -> " + body);
                if (!arms.empty() && !insertion.contains('\n') && !insertion.starts_with(';')) arms += ';';
                arms += insertion;
            }
            auto title = std::string(chinese ? "补齐所有缺少的分支" : "Add all missing match arms");
            if (selection->form != match_form::statement) title += (chinese ? "，返回 " : " returning ") + body;
            offer(site, {{close, 0}, std::move(arms), title}, false);
        }
    }

    void analysis::quick_fixes::void_statement(const diagnostic_site& site, node_id id, bool returning) {
        const auto& node = tree[id];
        const auto span = node.span;
        if (has_comment(span) || siblings(id).empty()) return;
        if (returning) {
            const auto* jump = std::get_if<return_statement>(&node.value);
            if (!jump || !jump->expression || !span.text(text).starts_with("return")) return;
            const auto input = *jump->expression;
            const auto& expression = tree[input];
            if (expression.span.offset < span.offset + 6 || end_of(expression.span) != end_of(span)) return;
            if (project.effect_free(index, input))
                offer(site, {span, "return", chinese ? "移除返回值" : "Return without a value"}, false);
            const auto* value = unit.expression_for(input);
            if (!value || value->type == type_symbol::error || expression.unsafe_prefix || expression.move_prefix || expression.ref_prefix) return;
            auto statement = std::string(expression.span.text(text));
            if (value->type != type_symbol::void_type) statement.insert(0, "discard ");
            offer(site, {span, statement + "; return", chinese ? "保留表达式求值后返回" : "Evaluate the expression and return"}, false);
        } else {
            const auto* decl = std::get_if<variable_declaration>(&node.value);
            if (!decl || decl->argument_storage || decl->explicit_alias || decl->requires_constant || decl->iteration_parameter) return;
            const auto& input = tree[decl->initializer];
            const auto* value = unit.expression_for(decl->initializer);
            if (decl->type && value && value->type != type_symbol::void_type && value->type != type_symbol::error) {
                declaration_type_fixes(site, decl->initializer, value->type);
                return;
            }
            if (!value || value->type != type_symbol::void_type || input.unsafe_prefix || input.move_prefix || input.ref_prefix ||
                input.span.offset <= span.offset || end_of(input.span) != end_of(span)) return;
            offer(site, {{span.offset, input.span.offset - span.offset}, {}, chinese ? "保留调用并移除 void 绑定" : "Keep the call without a void binding"}, false);
        }
    }

    void analysis::quick_fixes::remove_modifier(const diagnostic_site& site, const syntax_node& node, bool override_) {
        const auto* fn = std::get_if<function_declaration>(&node.value);
        if (!fn || fn->name.offset != site.span.offset || fn->template_origin) return;
        if (override_) {
            const auto end = text.substr(0, node.span.offset).find_last_not_of(" \t\r\n") + 1;
            if (end < 8 || text.substr(end - 8, 8) != "override" || (end > 8 && identifier_characters.contains(text[end - 9]))) return;
            const source_span span{end - 8, node.span.offset - end + 8};
            offer(site, {span, {}, chinese ? "移除 override" : "Remove override"}, false);
            offer(site, {span, "virtual ", chinese ? "声明为新的虚方法" : "Declare a new virtual method"}, false);
            return;
        }
        if (!fn->contracts.nodiscard || node.span.offset >= site.span.offset) return;
        const auto start = text.find("nodiscard", node.span.offset);
        if (start >= site.span.offset || (start && identifier_characters.contains(text[start - 1])) ||
            has_comment({node.span.offset, site.span.offset - node.span.offset})) return;
        const auto end = text.find_first_not_of(" \t", start + 9);
        if (end > site.span.offset) return;
        offer(site, {{start, end - start}, {}, chinese ? "移除 void 函数上的 nodiscard" : "Remove nodiscard from void function"}, false);
    }

    void analysis::quick_fixes::call_syntax(const diagnostic_site& site, const syntax_node& node, binding_diagnostic::source_problem::kind problem) {
        const auto* call = std::get_if<call_expression>(&node.value);
        if (!call || !call->name.length || end_of(call->name) >= end_of(node.span) || call->trailing_lambda ||
            !node.span.text(text).ends_with(')')) return;
        const auto start = end_of(call->name);
        const auto next = text.find_first_not_of(" \t\r\n", start);
        if (next >= end_of(node.span)) return;
        using problem_kind = binding_diagnostic::source_problem;
        if (problem == problem_kind::optional_call && text[next] == '(')
            offer(site, {{next, 0}, "?.", chinese ? "使用可选调用 ?.()" : "Use optional invocation ?.()"});
        if (problem == problem_kind::ordinary_call && text.substr(next).starts_with("?.("))
            offer(site, {{next, 2}, {}, chinese ? "改为普通调用" : "Use an ordinary call"});
        if (problem == problem_kind::not_callable && text[next] == '(' &&
            text.find_first_not_of(" \t\r\n", next + 1) == end_of(node.span) - 1)
            offer(site, {{next, end_of(node.span) - next}, {}, chinese ? "直接使用该值" : "Use the value without calling it"}, false);
        if (problem == problem_kind::not_template && text[next] == '<' && !call->template_arguments.empty()) {
            const auto last = end_of(tree[call->template_arguments.back()].span);
            const auto end = text.find_first_not_of(" \t\r\n", last);
            if (end <= next || end >= end_of(node.span) || text[end] != '>' || has_comment({next, end - next + 1})) return;
            offer(site, {{next, end - next + 1}, {}, chinese ? "移除显式模板实参" : "Remove explicit template arguments"}, false);
        }
        if (problem == problem_kind::positional_only && !call->labels.empty())
            positional_arguments(site, call->labels, end_of(node.span));
    }

    void analysis::quick_fixes::positional_arguments(const diagnostic_site& site, std::span<const source_span> labels, std::size_t limit) {
        if (labels.empty() || limit > text.size()) return;
        json::array edits;
        std::string positional;
        auto start = labels.front().offset;
        for (const auto label : labels) {
            if (label.offset < start || end_of(label) > limit) return;
            const auto colon = text.find_first_not_of(" \t", end_of(label));
            if (colon >= limit || text[colon] != ':') return;
            const auto end = text.find_first_not_of(" \t", colon + 1);
            if (end >= limit) return;
            if (site.code == "argument-name") positional.append(text.substr(start, label.offset - start));
            else edits.emplace_back(edit({{label.offset, end - label.offset}, {}, {}}));
            start = end;
        }
        const auto title = chinese ? "按原顺序改用位置实参" : "Use positional arguments in the written order";
        if (site.code == "argument-name") {
            // A misspelled label can hide a different parameter order.
            const auto begin = labels.front().offset;
            checked_option(site, {{begin, start - begin}, std::move(positional), title});
        } else action(site, title, workspace(std::move(edits)), false);
    }

    void analysis::quick_fixes::remove_duplicate_case(const diagnostic_site& site, const syntax_node& node) {
        const auto* selection = std::get_if<match_statement>(&node.value);
        if (!selection) return;
        for (const auto& arm : selection->arms) {
            if (!arm.bindings.empty() || arm.pattern.length) continue;
            for (const auto test : arm.tests) {
                const auto* comparison = std::get_if<binary_expression>(&tree[test].value);
                if (!comparison || !comparison->match_label) continue;
                const auto& label = tree[comparison->right];
                if (label.span.offset != site.span.offset || label.span.length != site.span.length ||
                    (!std::holds_alternative<literal_expression>(label.value) &&
                     !std::holds_alternative<qualified_name_expression>(label.value))) continue;
                auto span = label.span;
                if (arm.tests.size() == 1) {
                    const auto end = end_of(tree[arm.body].span);
                    if (end <= span.offset || end > end_of(node.span)) return;
                    span = removal(text, {span.offset, end - span.offset});
                } else if (arm.tests.back().index == test.index) {
                    const auto comma = text.substr(0, span.offset).find_last_not_of(" \t\r\n");
                    if (comma == text.npos || text[comma] != ',') return;
                    span = {comma, end_of(span) - comma};
                } else {
                    const auto comma = text.find_first_not_of(" \t\r\n", end_of(span));
                    if (comma == text.npos || text[comma] != ',') return;
                    span.length = comma + 1 - span.offset;
                }
                if (!has_comment(span)) offer(site, {span, {}, chinese ? "移除重复的匹配项" : "Remove duplicate match case"}, false);
                return;
            }
        }
    }

    void analysis::quick_fixes::source_fix(const diagnostic_site& site, const binding_diagnostic::source_problem& problem) {
        if (problem.node.index >= tree.root.index || source.conditional) return;
        const auto& node = tree[problem.node];
        if (!node.span.length || end_of(node.span) > text.size()) return;
        using enum binding_diagnostic::source_problem::kind;
        switch (problem.reason) {
            case outside_loop: case outside_function: case exception_type: case integer_range: case invalid_optional: case non_integer_index:
                return control_options(site, problem);
            case reference_return:
                offer(site, {{site.span.offset, 0}, "ref ", chinese ? "按引用返回此参数" : "Return this parameter by reference"}, false);
                return;
            case duplicate_case: return remove_duplicate_case(site, node);
            case void_variable: return void_statement(site, problem.node, false);
            case void_return: return void_statement(site, problem.node, true);
            case discard_void: return remove_modifier(site, node, false);
            case no_override: return remove_modifier(site, node, true);
            case duplicate_local: {
                const auto* name = source.name_at(site.span.offset);
                if (name && name->declaration && name->span.offset == site.span.offset &&
                    std::holds_alternative<variable_declaration>(node.value)) rename_binding(site, *name, true);
                return;
            }
            case boolean_complement:
                if (site.span.text(text) == "~") offer(site, {site.span, "!", chinese ? "使用逻辑非 !" : "Use logical negation !"}, false);
                return;
            case integer_negation: case boolean_cast: {
                const auto* unary = std::get_if<unary_expression>(&node.value);
                if (!unary || has_comment(node.span)) return;
                const auto& input = tree[unary->operand];
                if (input.unsafe_prefix || input.ref_prefix || input.move_prefix) return;
                const auto value = std::string(input.span.text(text));
                if (problem.reason == integer_negation) {
                    offer(site, {node.span, "((" + value + ") == 0)", chinese ? "判断是否为零" : "Compare with zero"}, false);
                    if (site.span.text(text) == "!") offer(site, {site.span, "~", chinese ? "使用按位取反 ~" : "Use bitwise complement ~"}, false);
                } else offer(site, {node.span, "((" + value + ") != 0)", chinese ? "判断是否非零" : "Check for a nonzero value"}, false);
                return;
            }
            case redundant_unwrap: {
                const auto token = site.span.text(text);
                if (token == "!!" || token == "?")
                    offer(site, {site.span, {}, chinese ? "移除不适用的解包运算符" : "Remove invalid unwrap operator"}, false);
                return;
            }
            default: return call_syntax(site, node, problem.reason);
        }
    }

    void analysis::quick_fixes::static_access(const diagnostic_site& site, const binding_diagnostic::static_call& method) {
        if (method.call.index >= tree.root.index || source.conditional) return;
        const auto* call = std::get_if<call_expression>(&tree[method.call].value);
        if (!call || call->implicit_receiver || call->arguments.empty()) return;
        const auto id = call->arguments.front();
        const auto& receiver = tree[id];
        if (!std::holds_alternative<name_expression>(receiver.value) || receiver.unsafe_prefix || receiver.move_prefix ||
            receiver.ref_prefix || !unit.binding_for(id) || end_of(receiver.span) > site.span.offset) return;
        const auto& fn = project.context.function_syntax(method.method);
        if (!fn.owner.length || !fn.patterns.empty()) return;
        const auto& owner = project.context.files[method.method.file_index];
        const auto path = qualify(owner.scope.name, fn.owner_name(*project.files[method.method.file_index].text));
        const auto title = (chinese ? "通过类型调用 " : "Call through type ") + path;
        offer(site, {receiver.span, path, title}, false);
    }

    void analysis::quick_fixes::logical_operands(const diagnostic_site& site, const binding_diagnostic::logical_operands& operands) {
        const auto op = site.span.text(text);
        if ((op != "&&" && op != "||") || operands.left.index >= tree.root.index || operands.right.index >= tree.root.index) return;
        json::array edits;
        for (const auto id : {operands.left, operands.right}) {
            const auto* value = unit.expression_for(id);
            const auto& input = tree[id];
            if (!value || input.unsafe_prefix || input.ref_prefix || input.move_prefix || !input.span.length) return;
            if (!is_integer(value->type)) continue;
            edits.emplace_back(edit({input.span, "((" + std::string(input.span.text(text)) + ") != 0)", {}}));
        }
        const auto* left = unit.expression_for(operands.left);
        const auto* right = unit.expression_for(operands.right);
        if (edits.size() == 2 && left->type == right->type && project.effect_free(index, operands.right)) {
            const auto bitwise = std::string(op.substr(0, 1));
            const auto title = (chinese ? "使用按位运算 " : "Use bitwise operator ") + bitwise;
            offer(site, {site.span, bitwise, title}, false);
        }
        if (!edits.empty())
            action(site, chinese ? "将整数操作数与零比较" : "Compare integer operands with zero", workspace(std::move(edits)), false);
    }

    void analysis::quick_fixes::declare_assignment(const diagnostic_site& site, bool shadow) {
        if (source.conditional || site.span.text(text).find_first_not_of(identifier_characters) != text.npos) return;
        for (std::size_t i = 0; i < tree.root.index; ++i) {
            const auto& node = tree.nodes[i];
            if (node.span.offset != site.span.offset) continue;
            const auto* statement = std::get_if<expression_statement>(&node.value);
            if (!statement || statement->discarded) continue;
            const auto* update = std::get_if<assignment_expression>(&tree[statement->expression].value);
            if (!update || update->operation != token_kind::equals || update->operator_span.text(text) != "=" ||
                !std::holds_alternative<name_expression>(tree[update->target].value) || siblings({i}, false).empty()) return;
            const auto* value = unit.expression_for(update->value);
            if (!value || value->type == type_symbol::void_type || value->type == type_symbol::error ||
                value->type == type_symbol::null_pointer) return;
            const source_span insert{site.span.offset, 0};
            offer(site, {insert, "val ", shadow ? (chinese ? "用 val 创建同名局部变量" : "Shadow with a new local val") :
                (chinese ? "声明为局部 val" : "Declare a local val")}, false);
            if (!shadow) offer(site, {insert, "var ", chinese ? "声明为局部 var" : "Declare a local var"}, false);
            return;
        }
    }

    void analysis::quick_fixes::capture_result(const diagnostic_site& site, node_id expression) {
        if (source.conditional) return;
        for (auto i = expression.index + 1; i < tree.root.index; ++i) {
            const auto* statement = std::get_if<expression_statement>(&tree.nodes[i].value);
            if (!statement || statement->expression.index != expression.index) continue;
            if (siblings({i}, false).empty()) return;
            const auto* value = unit.expression_for(expression);
            if (!value || value->noreturn || value->type == type_symbol::error || value->type == type_symbol::void_type) return;
            std::string name = "result";
            for (unsigned suffix = 2; text.contains(name); ++suffix) {
                if (suffix > 30) return;
                name = "result" + std::to_string(suffix);
            }
            const auto title = (chinese ? "将返回值保存到 " : "Store the result in ") + name;
            offer(site, {{tree[expression].span.offset, 0}, "val " + name + " = ", title}, false);
            const auto caller = project.caller_at(index, site.span.offset);
            if (!caller) return;
            const auto& fn = project.context.function_syntax(*caller);
            const auto& symbol = project.context[*caller];
            if (!fn.body() || fn.expression_body || fn.resumable() || fn.result_reference != borrow_kind::none ||
                fn.deduce_result || symbol.scalar != value->scalar || std::get<function_symbol>(symbol.value).return_type != value->type) return;
            const auto* block = std::get_if<block_statement>(&tree[*fn.body()].value);
            if (block && !block->statements.empty() && block->statements.back().index == i)
                offer(site, {{tree[expression].span.offset, 0}, "return ", chinese ? "直接返回调用结果" : "Return the call result"}, false);
            return;
        }
    }

    void analysis::quick_fixes::simplify_branch(const diagnostic_site& site, node_id statement, bool condition) {
        const auto& node = tree[statement];
        const auto& branch = std::get<if_statement>(node.value);
        if (!condition && !branch.else_branch) {
            offer(site, {removal(text, node.span), {}, chinese ? "移除不会执行的 if 分支" : "Remove the unreachable if branch"}, false);
            return;
        }
        const auto kept = tree[condition ? branch.then_branch : *branch.else_branch].span;
        if (!kept.length || kept.offset <= node.span.offset || end_of(kept) > end_of(node.span)) return;
        const auto code = std::string(kept.text(text));
        const auto replacement = code.starts_with('{') ? code : "{ " + code + " }";
        offer(site, {node.span, replacement, chinese ? "只保留会执行的分支" : "Keep only the reachable branch"}, false);
    }

    void analysis::quick_fixes::unreachable_branch(const diagnostic_site& site, node_id statement) {
        // Binding replaces a for constexpr body with copies after the
        // syntax root. Follow the actual statement ID in the reported copy.
        auto starts_at_warning = [&](node_id body) {
            if (const auto* block = std::get_if<block_statement>(&tree[body].value)) {
                if (block->expanded_loop || block->statements.empty()) return false;
                body = block->statements.front();
            }
            return body.index == statement.index;
        };
        const auto end = statement.index < tree.root.index ? tree.root.index : tree.nodes.size();
        for (auto i = statement.index + 1; i < end; ++i) {
            const auto& node = tree.nodes[i];
            const auto* branch = std::get_if<if_statement>(&node.value);
            if (!branch || branch->constant_begin) continue;
            const bool then_dead = starts_at_warning(branch->then_branch);
            if (!then_dead && (!branch->else_branch || !starts_at_warning(*branch->else_branch))) continue;
            const auto dead = tree[then_dead ? branch->then_branch : *branch->else_branch].span;
            if (!dead.length || end_of(dead) > text.size() || has_comment(dead)) return;
            auto test = branch->condition;
            while (const auto* group = std::get_if<parenthesized_expression>(&tree[test].value)) test = group->expression;
            // noexcept never evaluates its operand. Other conditions may
            // have effects even if the compiler knows which arm is taken.
            const bool pure = std::holds_alternative<unevaluated_expression>(tree[test].value) ||
                std::holds_alternative<literal_expression>(tree[test].value) || project.effect_free(index, test);
            if (!pure || has_comment(node.span) || siblings({i}).empty()) {
                offer(site, {dead, "{}", chinese ? "清空不可达分支，保留条件判断" : "Clear unreachable branch and keep the condition"}, false);
            } else {
                simplify_branch(site, {i}, !then_dead);
            }
            return;
        }
    }

    void analysis::quick_fixes::compiler_fix(const binding_diagnostic& issue) {
        if (!issue.span.length || end_of(issue.span) > text.size()) return;
        const diagnostic_site site{issue.span, diagnostic_code(issue), {}};
        if (site.code == "numeric-cast") numeric_conversion(site, issue);
        if (site.code.empty() || unit.syntax.has_errors()) return;
        if (!source.conditional) {
            if (const auto* access = std::get_if<binding_diagnostic::restricted_member>(&issue.detail)) return access_options(site, *access);
            if (const auto* result = std::get_if<binding_diagnostic::inferred_result>(&issue.detail)) return result_annotation(site, result->function);
            if (site.code == "writable-receiver" || site.code == "instance-required") return receiver_options(site, issue.reason);
            if (site.code == "output-argument") return output_argument(site);
            if (site.code == "async-signature") return async_signature(site);
            if (const auto* resource = std::get_if<binding_diagnostic::unreleased_access>(&issue.detail)) return release_options(site, *resource);
            if (const auto* resource = std::get_if<binding_diagnostic::unavailable_resource>(&issue.detail)) return resource_options(site, *resource);
            if (site.code == "duplicate-annotation" || site.code == "invalid-annotation") return annotation_options(site, issue.reason);
            if (site.code == "duplicate-declaration" || site.code == "inheritance" || site.code == "void-parameter" ||
                site.code == "integer-width") return base_options(site, issue.reason);
            if (issue.reason == msg::unknown_type) {
                spelling(site.span, binding_diagnostic::unknown_name::type);
                return declaration_options(site, binding_diagnostic::unknown_name::type);
            }
            if (const auto* param = std::get_if<binding_diagnostic::lambda_parameter>(&issue.detail)) return lambda_type(site, *param);
            if (const auto* arity = std::get_if<binding_diagnostic::lambda_arity>(&issue.detail)) return lambda_parameters(site, *arity);
            if (const auto* condition = std::get_if<binding_diagnostic::constant_condition>(&issue.detail)) return constant_branch(site, *condition);
            if (const auto* op = std::get_if<binding_diagnostic::invalid_operator>(&issue.detail)) return operator_options(site, *op);
            if (const auto* range = std::get_if<binding_diagnostic::index_range>(&issue.detail)) return index_options(site, *range);
            if (const auto* array = std::get_if<binding_diagnostic::array_size>(&issue.detail)) return array_options(site, *array);
            if (const auto* calls = std::get_if<binding_diagnostic::overload_set>(&issue.detail)) return overload_options(site, *calls);
            if (const auto* missing = std::get_if<binding_diagnostic::unimplemented_method>(&issue.detail)) return implement_method(site, missing->method);
            if (const auto* missing = std::get_if<binding_diagnostic::missing_requirement>(&issue.detail)) return implement_requirement(site, missing->header);
            if (const auto* field = std::get_if<binding_diagnostic::field_initialization>(&issue.detail)) return field_options(site, *field, issue.reason);
            if (const auto* effect = std::get_if<binding_diagnostic::function_effect>(&issue.detail)) return effect_options(site, *effect);
        }
        if (const auto* problem = std::get_if<binding_diagnostic::source_problem>(&issue.detail))
            return source_fix(site, *problem);
        if (const auto* name = std::get_if<binding_diagnostic::ambiguous_name>(&issue.detail))
            return qualify_name(site, *name);
        if (const auto* args = std::get_if<binding_diagnostic::argument_list>(&issue.detail))
            return missing_arguments(site, *args);
        if (const auto* expected = std::get_if<binding_diagnostic::expected_value>(&issue.detail))
            return expected_value(site, *expected);
        if (const auto* missing = std::get_if<binding_diagnostic::missing_return>(&issue.detail))
            return missing_return(site, *missing);
        if (const auto* missing = std::get_if<binding_diagnostic::missing_case>(&issue.detail))
            return missing_case(site, *missing);
        if (const auto* method = std::get_if<binding_diagnostic::static_call>(&issue.detail))
            return static_access(site, *method);
        if (const auto* pair = std::get_if<binding_diagnostic::logical_operands>(&issue.detail))
            return logical_operands(site, *pair);
        if (const auto* name = std::get_if<binding_diagnostic::unknown_name>(&issue.detail)) {
            if (*name == binding_diagnostic::unknown_name::value) {
                if (!source.conditional && !unit.syntax.machines.architectures.empty() && register_fixes(site)) return;
                declare_assignment(site, false);
            }
            spelling(issue.span, *name);
            if (!source.conditional) declaration_options(site, *name);
            return;
        }
        if (const auto* labels = std::get_if<binding_diagnostic::argument_names>(&issue.detail)) {
            for (const auto& name : labels->available) {
                if (name.find_first_not_of(identifier_characters) != name.npos) continue;
                if (labels->available.size() <= 5 || one_edit(issue.span.text(text), name))
                    suggest_name({issue.span, "argument-name", {}}, name);
            }
            if (!source.conditional) argument_labels(site);
            return;
        }
        if (const auto* reference = std::get_if<binding_diagnostic::reference_argument>(&issue.detail)) {
            reference_argument(issue.span, reference->required);
            if (reference->alternatives && !source.conditional) borrow_argument(site, *reference->alternatives);
            return;
        }
        if (const auto* conversion = std::get_if<binding_diagnostic::integer_to_boolean>(&issue.detail)) {
            boolean_conversion(issue.span, conversion->expression);
            return expected_value(site, {conversion->expression, type_symbol::boolean});
        }
        if (const auto* ignored = std::get_if<binding_diagnostic::ignored_result>(&issue.detail)) {
            if (ignored->expression.index >= tree.root.index) return;
            const auto& expression = tree[ignored->expression];
            if (expression.unsafe_prefix || expression.move_prefix || expression.ref_prefix) return;
            offer({issue.span, "ignored-result", ignored->expression},
                  {{expression.span.offset, 0}, "discard ", chinese ? "显式丢弃返回值" : "Explicitly discard the result"});
            capture_result(site, ignored->expression);
            return;
        }
        if (source.conditional) return;
        if (const auto* problem = std::get_if<binding_diagnostic::template_deduction>(&issue.detail))
            return deduction_fixes(site, *problem, issue.candidates);
        if (const auto* orders = std::get_if<binding_diagnostic::atomic_order>(&issue.detail))
            return atomic_orders(site, *orders);
        if (const auto* lock = std::get_if<binding_diagnostic::suspended_lock>(&issue.detail))
            return guard_scope(site, *lock);
        if (const auto* result_type = std::get_if<binding_diagnostic::async_result>(&issue.detail))
            return async_return(site, result_type->name);
        if (const auto* await = std::get_if<binding_diagnostic::await_operand>(&issue.detail))
            return await_expression(site, await->expression);
        if (const auto* yield = std::get_if<binding_diagnostic::yield_operand>(&issue.detail))
            return yield_expression(site, *yield);
        if (const auto* transfer = std::get_if<binding_diagnostic::transfer_error>(&issue.detail))
            return transfer_fixes(site, *transfer);
        if (const auto* parameter = std::get_if<binding_diagnostic::value_parameter>(&issue.detail))
            return value_parameter(site, parameter->name);
        if (const auto* borrow = std::get_if<binding_diagnostic::borrow_argument>(&issue.detail))
            return borrow_argument(site, *borrow);
        if (const auto* local = std::get_if<binding_diagnostic::local_reference>(&issue.detail))
            return local_reference(site, local->declaration);
        if (const auto* requirement = std::get_if<binding_diagnostic::input_requirement>(&issue.detail))
            return contract_fixes(site, *requirement);
        if (const auto* choices = std::get_if<binding_diagnostic::integer_choices>(&issue.detail)) {
            for (const auto& operand : *choices) integer_literals(site, operand);
            return;
        }
        if (const auto* reg = std::get_if<binding_diagnostic::register_request>(&issue.detail)) {
            register_fixes(site, reg);
            return;
        }
        if (const auto* native = std::get_if<binding_diagnostic::native_operands>(&issue.detail))
            return native_operands(site, native->instruction);
        if (const auto* feature = std::get_if<binding_diagnostic::feature_argument>(&issue.detail))
            return feature_argument(site, *feature);
        if (const auto* write = std::get_if<binding_diagnostic::register_write>(&issue.detail))
            return write_modes(site, *write);
        if (const auto* method = std::get_if<binding_diagnostic::missing_override>(&issue.detail)) {
            if (method->declaration.index >= tree.root.index) return;
            const auto& node = tree[method->declaration];
            const auto* fn = std::get_if<function_declaration>(&node.value);
            if (!fn || fn->name.offset != issue.span.offset || fn->modifiers.dispatch() || node.span.offset >= fn->name.offset) return;
            offer({issue.span, "missing-override", method->declaration},
                  {{node.span.offset, 0}, "override ", chinese ? "添加 override 修饰符" : "Add override modifier"});
        } else if (const auto* write = std::get_if<binding_diagnostic::readonly_assignment>(&issue.detail)) {
            if (write->declaration.index >= tree.root.index) return;
            const auto& node = tree[write->declaration];
            const auto* decl = std::get_if<variable_declaration>(&node.value);
            if (!decl || decl->keyword != token_kind::val_keyword || decl->requires_constant || decl->iteration_parameter ||
                decl->argument_storage || decl->explicit_alias || decl->name.offset < node.span.offset + 3 ||
                !node.span.text(text).starts_with("val")) return;
            offer({issue.span, "readonly-assignment", write->declaration},
                  {{node.span.offset, 3}, "var", chinese ? "将声明从 val 改为 var" : "Change declaration from val to var"});
            declare_assignment(site, true);
        } else if (const auto* dead = std::get_if<binding_diagnostic::unreachable_code>(&issue.detail)) {
            if (dead->statement.index >= tree.nodes.size()) return;
            if (dead->statement.index >= tree.root.index) return unreachable_branch(site, dead->statement);
            const auto list = siblings(dead->statement, false);
            const auto it = std::ranges::find(list, dead->statement.index, &node_id::index);
            if (it == list.end() || it == list.begin()) return unreachable_branch(site, dead->statement);
            const auto& previous = tree[*std::prev(it)].value;
            if (!std::holds_alternative<return_statement>(previous) && !std::holds_alternative<throw_statement>(previous) &&
                !std::holds_alternative<break_statement>(previous) && !std::holds_alternative<continue_statement>(previous)) return;
            const auto end = end_of(tree[list.back()].span);
            if (end < end_of(issue.span) || end > text.size()) return;
            const source_span tail{issue.span.offset, end - issue.span.offset};
            if (has_comment(tail)) return;
            offer(site, {removal(text, tail), {}, chinese ? "移除块末尾的不可达语句" : "Remove unreachable statements at end of block"}, false);
            const auto transfer = tree[*std::prev(it)].span;
            if (end_of(transfer) >= tail.offset || tree[dead->statement].span.offset != tail.offset) return;
            const auto gap = text.substr(end_of(transfer), tail.offset - end_of(transfer));
            if (gap.find_first_not_of(" \t\r\n;") != text.npos) return;
            const auto code = std::string(tail.text(text)) + std::string(gap) + std::string(transfer.text(text));
            checked_option(site, {{transfer.offset, end - transfer.offset}, code, chinese ? "将不可达语句移到跳转之前" : "Move unreachable statements before the control transfer"});
        } else if (std::holds_alternative<binding_diagnostic::qualified_name>(issue.detail)) {
            shorten_name(issue.span);
        }
    }

    void analysis::quick_fixes::shorten_name(source_span span) {
        const auto path = span.text(text);
        const auto word = short_name(path);
        if (word.empty() || path == word || word.find_first_not_of(identifier_characters) != word.npos ||
            has_comment(span)) return;
        const auto& context = project.context;
        // Only shorten a name already visible with the same identity. Adding
        // a namespace could change lookup for other names in this file.
        if (std::ranges::any_of(unit.symbols, [&](const auto& item) {
            return !std::holds_alternative<function_symbol>(item.value) && item.name == word;
        })) return;
        bool conflict = false;
        const auto full = context.lookup_call(unit.scope, path, conflict);
        const auto local = context.lookup_call(unit.scope, word, conflict);
        if (conflict || full != local) return;
        const auto& types = context.declarations;
        const auto before = types.resolve(unit.scope, path, conflict);
        const auto after = types.resolve(unit.scope, word, conflict);
        if (conflict || before != after || types.named_type(unit.scope, path) != types.named_type(unit.scope, word) ||
            (full == context.functions.end() && before == type_symbol::error)) return;
        offer({span, "qualified-name", {}}, {span, std::string(word), chinese ? "使用短名称" : "Use short name"});
    }

    void analysis::quick_fixes::rename_binding(const diagnostic_site& site, const occurrence& name, bool shadow) {
        const auto old = std::string(site.span.text(text));
        const auto base = shadow ? old : "_" + old;
        auto word = shadow ? base + "2" : base;
        for (unsigned suffix = shadow ? 3 : 2; text.contains(word); ++suffix) {
            if (suffix > 20) return;
            word = base + std::to_string(suffix);
        }
        const json::value next(word);
        auto changes = project.rename(index, name, &next);
        if (changes.is_null()) return;
        const auto title = (chinese ? "重命名为 " : "Rename to ") + word;
        action(site, title, std::move(changes), shadow);
    }

    void analysis::quick_fixes::parameter(const diagnostic_site& site, const occurrence& name, const parameter_symbol& param) {
        const auto& fn = project.context.function_syntax(param.function);
        // Named arguments can be part of a public API. Leave those names intact.
        if (fn.body() && !fn.expression_body && (is_integer(param.type) || is_floating(param.type) ||
            param.type == type_symbol::boolean || is_enum_type(param.type))) {
            const auto body = tree[*fn.body()].span;
            if (body.text(text).starts_with('{')) {
                const auto start = body.offset + 1;
                const auto next = text.find_first_not_of(" \t\r\n", start);
                if (next < end_of(body)) {
                    const auto gap = text.substr(start, next - start);
                    std::string statement = "discard " + std::string(site.span.text(text));
                    if (gap.contains('\n')) {
                        const auto indent = gap.substr(gap.rfind('\n') + 1);
                        if (text[next] == '}') statement.insert(0, "    ");
                        statement += gap.contains("\r\n") ? "\r\n" : "\n";
                        statement += indent;
                    } else {
                        if (gap.empty()) statement.insert(0, " ");
                        statement += "; ";
                    }
                    offer(site, {{next, 0}, std::move(statement), chinese ? "显式忽略此参数" : "Explicitly ignore parameter"});
                }
            }
        }
        if (fn.is_lambda || fn.contracts.file_private || fn.visibility == member_visibility::private_)
            rename_binding(site, name, false);
    }

    void analysis::quick_fixes::remove_function(const diagnostic_site& site) {
        const auto& node = tree[*site.node];
        const auto& fn = std::get<function_declaration>(node.value);
        auto span = node.span;
        if (fn.primitive || !fn.friends.empty() || !fn.patterns.empty()) return;
        if (!span.text(text).starts_with("private")) {
            // Method visibility is parsed before the function node.
            const auto before = text.substr(0, span.offset);
            const auto start = before.find_last_of("\r\n") + 1;
            const auto keyword = before.find_first_not_of(" \t", start);
            if (keyword == text.npos || !before.substr(keyword).starts_with("private") ||
                before.find_first_not_of(" \t", keyword + 7) != text.npos) return;
            span = {keyword, end_of(span) - keyword};
        }
        const auto next = text.find_first_not_of(" \t", span.offset + 7);
        if (next < fn.name.offset && next > span.offset + 7) {
            const auto access = fn.contracts.file_private ? "" : "public ";
            const auto title = chinese ? "公开此函数，作为 API 提供" : "Expose this function as public API";
            checked_option(site, {{span.offset, next - span.offset}, access, title});
        }
        if (!project.documentation_body(index, span).empty() || has_comment(span)) return;
        offer(site, {removal(text, span), {}, chinese ? "删除未使用的私有函数" : "Remove unused private function"}, false);
    }

    std::optional<analysis::quick_fixes::replacement> analysis::quick_fixes::unused_store(node_id statement, node_id input) const {
        const auto span = tree[statement].span;
        const auto& rhs = tree[input];
        const auto* value = unit.expression_for(input);
        if (!value || rhs.unsafe_prefix || rhs.move_prefix || rhs.ref_prefix || rhs.span.offset <= span.offset ||
            end_of(rhs.span) != end_of(span) || has_comment(span) ||
            value->conversion != implicit_conversion::identity || value->transfer != value_transfer::none) return {};
        if (project.effect_free(index, input)) {
            return replacement{removal(text, span), {}, std::holds_alternative<variable_declaration>(tree[statement].value) ?
                (chinese ? "移除未使用的变量" : "Remove unused variable") :
                (chinese ? "移除未使用的赋值" : "Remove unused assignment")};
        }
        if (std::holds_alternative<call_expression>(rhs.value) && unit.binding_for(input) &&
            (is_integer(value->type) || is_floating(value->type) || value->type == type_symbol::boolean)) {
            return replacement{{span.offset, rhs.span.offset - span.offset}, "discard ",
                chinese ? "保留调用并显式丢弃结果" : "Keep the call and discard its result"};
        }
        return {};
    }

    void analysis::quick_fixes::remove_write_only(const diagnostic_site& site, symbol_id variable) {
        const auto& symbol = std::get<variable_symbol>(project.context[variable].value);
        if (!symbol.type || symbol.alias() || symbol.declaration.index >= tree.root.index ||
            (!is_integer(*symbol.type) && !is_floating(*symbol.type) && *symbol.type != type_symbol::boolean)) return;
        const auto& node = tree[symbol.declaration];
        const auto* decl = std::get_if<variable_declaration>(&node.value);
        if (!decl || decl->argument_storage || decl->explicit_alias || decl->iteration_parameter || !node.span.text(text).starts_with("var ")) return;
        const auto block = siblings(symbol.declaration, false);
        if (block.empty()) return;
        const auto first = unused_store(symbol.declaration, decl->initializer);
        if (!first) return;
        json::array edits{edit(*first)};
        bool keep_calls = !first->text.empty();
        auto end = end_of(first->span);
        std::set<std::size_t> handled{symbol.declaration.index};
        for (const auto id : block) {
            const auto* statement = std::get_if<expression_statement>(&tree[id].value);
            if (!statement || statement->discarded) continue;
            const auto* assignment = std::get_if<assignment_expression>(&tree[statement->expression].value);
            if (!assignment || assignment->operation != token_kind::equals || unit.binding_for(assignment->target) != variable ||
                !std::holds_alternative<name_expression>(tree[assignment->target].value)) continue;
            const auto change = unused_store(id, assignment->value);
            if (!change || change->span.offset < end) return;
            handled.insert(assignment->target.index);
            keep_calls |= !change->text.empty();
            edits.emplace_back(edit(*change));
            end = end_of(change->span);
        }
        if (edits.size() < 2) return;
        // A nested write, capture or alias would outlive the declaration.
        bool complete = true;
        visit_uses([&](std::size_t i, symbol_id id) {
            if (id == variable && !handled.contains(i)) complete = false;
        });
        if (!complete) return;
        const auto title = keep_calls ? (chinese ? "移除只写变量及其赋值，保留调用" : "Remove the write-only variable and assignments, keeping calls") :
                                        (chinese ? "移除只写变量及其赋值" : "Remove the write-only variable and its assignments");
        action(site, title, workspace(std::move(edits)), false);
    }

    void analysis::quick_fixes::assignment(const diagnostic_site& site) {
        const auto id = *site.node;
        const auto& node = tree[id];
        if (const auto* decl = std::get_if<variable_declaration>(&node.value)) {
            // A var needs an initializer. Fold an immediately following literal
            // assignment into it only when the declaration keeps the same type.
            if (decl->keyword != token_kind::var_keyword || !node.span.text(text).starts_with("var") ||
                decl->explicit_alias || decl->argument_storage || tree[decl->initializer].unsafe_prefix ||
                !project.effect_free(index, decl->initializer)) return;
            const auto list = siblings(id);
            auto it = std::ranges::find(list, id.index, &node_id::index);
            if (it == list.end() || ++it == list.end()) return;
            const auto* statement = std::get_if<expression_statement>(&tree[*it].value);
            if (!statement || statement->discarded) return;
            const auto* assign = std::get_if<assignment_expression>(&tree[statement->expression].value);
            if (!assign || assign->operation != token_kind::equals || unit.binding_for(assign->target) != unit.binding_for(id) ||
                !std::holds_alternative<name_expression>(tree[assign->target].value) ||
                !std::holds_alternative<literal_expression>(tree[assign->value].value)) return;
            const auto* old = unit.expression_for(decl->initializer);
            const auto* next = unit.expression_for(assign->value);
            if (!old || !next || old->type != next->type || old->scalar != next->scalar ||
                end_of(tree[*it].span) <= site.span.offset) return;
            const source_span both{site.span.offset, end_of(tree[*it].span) - site.span.offset};
            if (!has_comment(both))
                offer(site, {both, std::string(tree[assign->value].span.text(text)),
                    chinese ? "使用下一次赋值直接初始化" : "Initialize with the following value"});
            return;
        }
        const auto* assign = std::get_if<assignment_expression>(&node.value);
        if (!assign || assign->operation != token_kind::equals) return;
        for (std::size_t i = id.index + 1; i < tree.root.index; ++i) {
            const auto* statement = std::get_if<expression_statement>(&tree.nodes[i].value);
            if (!statement || statement->expression.index != id.index) continue;
            if (!statement->discarded && !siblings({i}).empty()) {
                if (const auto change = unused_store({i}, assign->value)) offer(site, *change);
            }
            return;
        }
    }

    void analysis::quick_fixes::individual(const diagnostic_site& site) {
        if (source.conditional) return;
        if (site.code == "deprecated") return deprecated_options(site);
        if (site.code == "no-effect" && site.node) {
            const auto& node = tree[*site.node];
            const auto span = node.span;
            if (!siblings(*site.node).empty() && !has_comment(span))
                offer(site, {removal(text, span), {}, chinese ? "移除无副作用的表达式" : "Remove expression with no effect"});
            if (const auto* statement = std::get_if<expression_statement>(&node.value)) {
                offer(site, {{span.offset, 0}, "discard ", chinese ? "显式忽略表达式的值" : "Explicitly discard the expression value"}, false);
                capture_result(site, statement->expression);
            }
            return;
        }
        if (site.code == "unused-private-function" && site.node) return remove_function(site);
        if (site.code == "unused-assignment" && site.node) return assignment(site);
        if (site.code != "unused-variable" && site.code != "unused-parameter" &&
            site.code != "write-only-variable" && site.code != "shadowing") return;
        const auto* name = source.name_at(site.span.offset);
        if (!name || !name->declaration || name->span.offset != site.span.offset || name->span.length != site.span.length) return;
        const auto* id = std::get_if<symbol_id>(&name->target);
        if (!id || id->file_index != index) return;
        const auto& binding = project.context[*id].value;
        if (const auto* param = std::get_if<parameter_symbol>(&binding)) return parameter(site, *name, *param);
        if (!std::holds_alternative<variable_symbol>(binding)) return;
        if (site.code == "write-only-variable") remove_write_only(site, *id);
        if (site.code == "unused-variable" && site.node) {
            const auto& node = tree[*site.node];
            const auto& decl = std::get<variable_declaration>(node.value);
            if (!decl.explicit_alias && !decl.requires_constant && !decl.iteration_parameter && !siblings(*site.node).empty() &&
                (node.span.text(text).starts_with("val ") || node.span.text(text).starts_with("var "))) {
                if (const auto change = unused_store(*site.node, decl.initializer)) offer(site, *change);
            }
        }
        rename_binding(site, *name, site.code == "shadowing");
    }

    void analysis::diagnostic_actions(json::array& result, std::size_t index, const json::object& request,
                                      std::size_t first, std::size_t last, bool quick, bool fix_all) const {
        if (!diagnostic_sites.contains(index)) diagnostics(index);
        quick_fixes(*this, index, result, request, first, last).collect(quick, fix_all);
    }
} // namespace jvav
