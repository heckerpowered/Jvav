#include <analysis.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    analysis::import_insertion analysis::import_point(std::size_t index) const {
        const auto& syntax = context.files[index].syntax;
        const auto& tree = syntax.tree;
        const std::string_view text = *files[index].text;
        const std::string newline = text.contains("\r\n") ? "\r\n" : "\n";
        std::size_t end = 0;
        for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
            if (!std::holds_alternative<namespace_directive>(tree[node].value)) break;
            end = tree[node].span.offset + tree[node].span.length;
        }
        if (!end) {
            std::size_t start = text.starts_with("\xef\xbb\xbf") ? 3 : 0;
            // A target selector is effective only on the first line.
            if (text.substr(start).starts_with("// jvav:target ") && syntax.lexical.line_starts.size() > 1)
                start = syntax.lexical.line_starts[1];
            return { range(index, { start, 0 }), {}, newline };
        }

        // Keep a directive's trailing comment on its line, including a block
        // comment whose closing delimiter is on a later line.
        auto skip_spaces = [&](std::size_t offset) {
            return std::min(text.size(), text.find_first_not_of(" \t", offset));
        };
        end = skip_spaces(end);
        const bool terminated = end < text.size() && text[end] == ';';
        if (terminated) end = skip_spaces(end + 1);
        for (const auto& comment : syntax.lexical.comments) {
            if (comment.offset < end) continue;
            if (comment.offset != end) break;
            end = skip_spaces(end + comment.length);
        }
        std::string after = terminated ? ";" : "";
        if (end < text.size() && text[end] != '\r' && text[end] != '\n') after += newline;
        return { range(index, { end, 0 }), newline, after };
    }

    json::object analysis::import_insertion::text_edit(std::string_view space) const {
        return {{"range", range}, {"newText", before + "import " + std::string(space) + after}};
    }

    void analysis::import_insertion::attach(json::object& item, std::string_view space, std::optional<std::size_t> origin) const {
        if (format == encoding::pattern) {
            item["jvavImport"] = space;
            return;
        }
        // Break equal prefix scores in favor of names already in scope.
        if (!item.contains("sortText")) item["sortText"] = "~" + std::string(item.at("label").as_string());
        if (origin) {
            item["jvavImport"] = *origin;
            return;
        }
        if (!item.contains("labelDetails")) item["labelDetails"] = json::object{};
        item.at("labelDetails").as_object()["description"] = space;
        item["additionalTextEdits"] = json::array{text_edit(space)};
    }

    json::value analysis::import_insertion::finish(json::array items, bool incomplete) const {
        // Both array and CompletionList responses carry their own edit site.
        if (format == encoding::pattern && !items.empty())
            items.front().as_object()["jvavImportEdit"] = json::object{{"range", range}, {"prefix", before + "import "}, {"suffix", after}};
        if (incomplete) return json::object{{"isIncomplete", true}, {"items", std::move(items)}};
        return items;
    }

    std::optional<source_span> analysis::import_fix_name(std::size_t index, std::size_t first, std::size_t last) const {
        const auto& file = files[index];
        const std::string_view text = *file.text;
        // A missing function may be underlined as an entire qualified call.
        auto selected = text.substr(first, last - first);
        if (selected.ends_with("()")) selected.remove_suffix(2);
        if (const auto dot = selected.rfind('.'); dot != selected.npos) {
            auto qualifier = selected.substr(0, dot);
            while (!qualifier.empty()) {
                const auto part = qualifier.substr(0, qualifier.find('.'));
                if (part.empty() || part.find_first_not_of(identifier_characters) != part.npos) return {};
                qualifier.remove_prefix(std::min(part.size() + 1, qualifier.size()));
            }
            first += dot + 1;
        }
        const auto start = text.substr(0, first).find_last_not_of(identifier_characters) + 1;
        const auto end = std::min(text.size(), text.find_first_not_of(identifier_characters, first));
        if (start == end || (last > end && text.substr(end, last - end) != "()")) return {};
        const auto* hit = file.name_at(start);
        if (hit) {
            const auto* type = std::get_if<type_symbol>(&hit->target);
            const auto* member = std::get_if<member_access>(&hit->target);
            const bool unresolved = (type && *type == type_symbol::error) || (member && !member->member);
            if (!unresolved && !std::holds_alternative<instruction_use>(hit->target)) return {};
        }
        return source_span{start, end - start};
    }

    std::span<const library_name> library_page::named(std::string_view name) const {
        const auto last = std::ranges::partition_point(names, [](const auto& entry) { return !entry.instruction; });
        const auto rows = std::ranges::equal_range(names.begin(), last, name, {}, [&](const library_name& entry) {
            return labels.substr(entry.label, entry.length);
        });
        return {rows.begin(), rows.end()};
    }

    bool analysis::unbound_name(const documents& sources, std::string_view word, bool functions_only) const {
        for (const auto& [path, input] : sources) {
            const auto& page = input.completions;
            if (!input.index_only || input.link_imports || !page.target) continue;
            for (const auto& row : page.named(word)) {
                if (!(row.targets & page.target) || (functions_only && row.kind != 3)) continue;
                if (!std::ranges::binary_search(files, path, {}, &file::uri)) return true;
            }
        }
        return false;
    }

    // The parser can recover an unfinished "name." as a type lookup.
    // No amount of binding can supply static members when neither the
    // workspace nor the catalog declares that type or namespace.
    bool analysis::unknown_receiver(const documents& sources, const std::string& uri, const json::value& params, std::string_view name) const {
        if (name.empty() || name.contains('.') || name.starts_with("__") || native_namespace(name)) return false;
        const auto found = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (found == files.end() || found->uri != uri || found->text != sources.at(uri).text()) return false;
        const auto prefix = text_before_cursor(*found->text, params);
        const auto dot = prefix.find_last_not_of(identifier_characters);
        if (dot == prefix.npos || dot < name.size() || !prefix.substr(0, dot).ends_with(name)) return false;
        const auto index = static_cast<std::size_t>(found - files.begin());
        if (std::ranges::none_of(context.files[index].binding_diagnostics, [&](const auto& issue) {
            const auto* target = std::get_if<binding_diagnostic::unknown_name>(&issue.detail);
            return target && *target == binding_diagnostic::unknown_name::type && issue.span.offset == dot - name.size() && issue.span.length == name.size();
        })) return false;
        auto matches = [&](const auto& entry) { return short_name(entry.first) == name; };
        if (std::ranges::any_of(context.declarations.types, matches) || std::ranges::any_of(record_templates, matches)) return false;
        for (const auto& [path, source] : sources) {
            if (source.index) {
                const std::string_view space = source.index->scope.name;
                if (short_name(space) == name || space.substr(0, space.find('.')) == name) return false;
            }
            const auto& page = source.completions;
            for (const auto& entry : page.named(name)) {
                if ((page.target & entry.targets) && entry.kind != 3 && entry.kind != 21) return false;
            }
        }
        return true;
    }

    bool analysis::needs_library_signature(const json::value& params, const documents& sources) const {
        const std::string_view uri = params.at("textDocument").at("uri").as_string();
        const auto found = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (found == files.end() || found->uri != uri) return true;
        const std::size_t index = found - files.begin();
        ensure_occurrences(index);
        // A parenthesis may also introduce a condition or subexpression.
        std::string_view word;
        arguments_at(index, byte_offset(index, params.at("position")), true, &word);
        return !word.empty() && unbound_name(sources, word, true);
    }

    std::optional<json::array> analysis::catalog_actions(const json::value& params, const documents& sources, const language_pack& language, bool members) const {
        const auto trigger = params.try_at_pointer("/context/triggerKind");
        const auto diagnostics = params.try_at_pointer("/context/diagnostics");
        const bool automatic = trigger && *trigger == 2;
        auto all_report = [&](std::string_view expected) {
            if (!diagnostics || !diagnostics->is_array() || diagnostics->as_array().empty()) return false;
            return std::ranges::all_of(diagnostics->as_array(), [&](const auto& issue) {
                const auto code = issue.try_at_pointer("/code");
                return code && code->is_string() && std::string_view(code->as_string()) == expected;
            });
        };
        // Explicit rewrites can inspect callers anywhere in the workspace.
        // A quick fix restricted to an unresolved identifier is local.
        const auto only = params.try_at_pointer("/context/only");
        const bool unknown = only && only->is_array() && only->as_array().size() == 1 && only->as_array().front() == "quickfix" &&
            all_report("unknown-name");
        if (!automatic && !unknown && !all_report("unused-import")) return {};
        const std::string_view uri = params.at("textDocument").at("uri").as_string();
        const auto found = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (found == files.end() || found->uri != uri) return {};
        const std::size_t index = found - files.begin();
        ensure_occurrences(index);
        const auto& requested = params.at("range");
        const auto first = byte_offset(index, requested.at("start"));
        const auto last = byte_offset(index, requested.at("end"));
        const std::string_view text = *found->text;
        const auto line = text.rfind('\n', first ? first - 1 : 0) + 1;
        const auto start = text.find_first_not_of(" \t", line);
        if (start != text.npos && text.substr(start).starts_with("import") && start + 6 < text.size() && std::string_view(" \t").contains(text[start + 6])) {
            // Spelling corrections for unknown namespaces require every provider.
            if (diagnostics && diagnostics->is_array() && std::ranges::any_of(diagnostics->as_array(), [](const auto& issue) {
                const auto code = issue.try_at_pointer("/code");
                return code && *code == "unknown-name";
            })) return {};
            return code_actions(index, params);
        }
        const auto candidate = import_fix_name(index, first, last);
        if (!candidate) return code_actions(index, params);
        const auto word = candidate->text(text);
        if (word.starts_with("__")) return {};
        const bool member = candidate->offset && text[candidate->offset - 1] == '.';
        if (!members && member) return {};
        if (!unbound_name(sources, word, false)) return code_actions(index, params);
        if (member || (!automatic && !unknown)) return {};
        // The lightbulb asks on each edit. Exact names are uncapped by the
        // completion preview, including all alternative import namespaces.
        const json::value query = json::object{{"position", range(index, *candidate).at("end")}};
        auto choices = startup_completion(sources, found->uri, query, language);
        if (!choices || choices->pending_headers) return {};
        // Match the live binder's ordering across same-name header constants.
        std::erase_if(choices->imports, [&](const auto& item) { return item.item->at("label").as_string() != word; });
        std::ranges::stable_sort(choices->imports, {}, [](const auto& candidate) {
            const std::string_view space = candidate.space;
            return std::pair{space.contains(' '), space};
        });
        auto suggestions = choices->complete(query);
        if (!suggestions) return {};
        return code_actions(index, params, &*suggestions);
    }

    void analysis::suggest_import_fixes(json::array& result, std::size_t index, std::size_t first, std::size_t last, const json::value* suggestions) const {
        const auto candidate = import_fix_name(index, first, last);
        if (!candidate) return;
        const auto& file = files[index];
        const std::string_view text = *file.text;
        const auto start = candidate->offset;
        const auto end = start + candidate->length;
        const auto word = candidate->text(text);
        // The completion lookup already knows which declarations are visible
        // at this position and which target can accept an instruction.
        json::value bound;
        if (!suggestions) bound = completions(index, end, {}, nullptr, nullptr, false, word);
        const auto& choices = suggestions ? *suggestions : bound;
        const auto& items = choices.is_array() ? choices.as_array() : choices.at("items").as_array();
        std::set<std::string> titles;
        for (const auto& value : items) {
            const auto& item = value.as_object();
            const std::string_view name = item.at("label").as_string();
            const auto* replacement = item.if_contains("textEdit");
            const auto* imports = item.if_contains("additionalTextEdits");
            const auto* filter = item.if_contains("filterText");
            const bool rewrite = word.starts_with("__") && replacement && filter && filter->as_string() == word;
            if (!rewrite && (!imports || name != word)) continue;
            std::string title;
            json::array changes;
            if (rewrite) {
                title = "Use " + std::string(name);
                changes.push_back(*replacement);
            }
            if (imports) {
                title += rewrite ? " and import " : "Import ";
                title += item.at("labelDetails").at("description").as_string();
                for (const auto& edit : imports->as_array()) changes.push_back(edit);
            }
            if (!titles.insert(title).second) continue;
            json::object edits{ { file.uri, std::move(changes) } };
            result.push_back(json::object{ { "title", title }, { "kind", "quickfix" },
                { "edit", json::object{ { "changes", std::move(edits) } } } });
            if (!imports || rewrite || (start && text[start - 1] == '.')) continue;
            const std::string_view space = item.at("labelDetails").at("description").as_string();
            const auto path = qualify(space, word);
            if (!value.try_at_pointer("/data/library") && !context.functions.contains(path) && !context.constants.contains(path) && !context.declarations.types.contains(path) &&
                !std::ranges::binary_search(indexed_constants(), path, {}, &indexed_constant::path)) continue;
            const auto qualified = (instructions.chinese ? "使用完整名称 " : "Use qualified name ") + path;
            if (!titles.insert(qualified).second) continue;
            json::object replace{{"range", range(index, {start, end - start})}, {"newText", path}};
            json::object by_file{{file.uri, json::array{std::move(replace)}}};
            result.emplace_back(json::object{{"title", qualified}, {"kind", "quickfix"},
                {"edit", json::object{{"changes", std::move(by_file)}}}});
        }
    }
} // namespace jvav
