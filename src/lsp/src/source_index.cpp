#include <library_roles.h>
#include <analysis.h>
#include <code_analysis/lexer/lexer.h>
#include <code_analysis/standard_library.h>

#include <algorithm>

namespace jvav {
    unsigned source_targets(std::string_view text) {
        unsigned mask = 0;
        for (unsigned i = 0; i < mamba::source_target_count; ++i)
            if (mamba::source_enabled(text, static_cast<mamba::source_target>(i))) mask |= 1u << i;
        return mask;
    }

    // Use the lexer so comments, strings and methods cannot split a project.
    std::shared_ptr<const source_index> index_source(std::string_view text, std::optional<unsigned> targets) {
        auto result = std::make_shared<source_index>();
        result->scope = mamba::source_scope(text);
        result->targets = targets ? *targets : source_targets(text);
        // Mirror the implicit dependency added by standard_library_for.
        result->default_hash = text.contains(mamba::library_roles::default_hash) && text.contains("default");
        const bool entry = result->scope.name.empty() && text.contains("main");
        std::visit([&](const auto& tokens) {
            using enum mamba::token_kind;
            const auto spelling = [&](std::size_t i) { return text.substr(tokens.starts[i], tokens.lengths[i]); };
            // A qualified use can reach a bundled declaration without an
            // import. Follow tokens so spaces and comments are harmless.
            if (text.contains("std")) {
                for (std::size_t i = 0; i + 2 < tokens.kinds.size(); ++i) {
                    if (tokens.kinds[i] != identifier || spelling(i) != "std") continue;
                    if (i && tokens.kinds[i - 1] == namespace_keyword) continue;
                    const bool directive = i && tokens.kinds[i - 1] == import_keyword;
                    const bool rooted = i >= 2 && tokens.kinds[i - 2] == colon && tokens.kinds[i - 1] == colon &&
                        tokens.starts[i - 2] + 1 == tokens.starts[i - 1];
                    std::string path = "std";
                    for (auto j = i + 1; j + 1 < tokens.kinds.size() && tokens.kinds[j] == dot && tokens.kinds[j + 1] == identifier; j += 2) {
                        if (rooted && (j + 3 >= tokens.kinds.size() || tokens.kinds[j + 2] != dot || tokens.kinds[j + 3] != identifier))
                            result->rooted_modules.insert(path);
                        path += '.';
                        path += spelling(j + 1);
                        if (!directive) result->qualified_namespaces.insert(path);
                    }
                    // Recovery accepts a misplaced import after a declaration.
                    // The initial scope scan stops earlier. Keep the exact
                    // provider for diagnostics without importing its parents.
                    if (directive && !std::ranges::contains(result->scope.imports, path)) result->qualified_namespaces.insert(path);
                }
            }
            // Index a superset of importable names in the existing lexer
            // pass. Parameters, comments, strings and ordinary block bodies
            // never contribute names. Extern blocks can export nested
            // declarations, so keep their providers.
            if (!result->scope.name.empty()) result->preview_names.emplace();
            if (std::ranges::any_of(result->scope.imports, [](const auto& name) { return name.starts_with("std."); }))
                result->import_uses.emplace();
            std::size_t depth = 0, parentheses = 0, directive_end = 0;
            auto parameter = tokens.kinds.size();
            // Closed literal argument lists cannot substitute a consumer's
            // record into a provider template. Stop at the first expression.
            const auto literal_call = [&](std::size_t next) {
                if (next >= tokens.kinds.size() || tokens.kinds[next] != open_parenthesis) return false;
                if (next + 1 < tokens.kinds.size() && tokens.kinds[next + 1] == close_parenthesis) return true;
                for (auto j = next + 1; j + 1 < tokens.kinds.size(); j += 2) {
                    const auto value = tokens.kinds[j];
                    if (value != number && value != wide_number && value != floating_number && value != true_keyword &&
                        value != false_keyword && value != string_literal && value != character_literal) break;
                    if (tokens.kinds[j + 1] == close_parenthesis) return true;
                    if (tokens.kinds[j + 1] != comma) break;
                }
                return false;
            };
            for (std::size_t i = 0; i < tokens.kinds.size(); ++i) {
                const auto kind = tokens.kinds[i];
                if (kind == identifier && i + 1 < tokens.kinds.size() && tokens.kinds[i + 1] == dot &&
                    (!i || (tokens.kinds[i - 1] != dot && tokens.kinds[i - 1] != namespace_keyword && tokens.kinds[i - 1] != import_keyword))) {
                    std::string path(spelling(i));
                    for (auto j = i + 1; j + 1 < tokens.kinds.size() && tokens.kinds[j] == dot && tokens.kinds[j + 1] == identifier; j += 2) {
                        result->preview_qualifiers.insert(path);
                        path += '.';
                        path += spelling(j + 1);
                    }
                }
                if (kind == pure_keyword || kind == isolated_keyword || kind == noalloc_keyword || kind == noexcept_keyword)
                    result->needs_effect_trace = true;
                // Only walk the simple prefix of a function's parameter list.
                // In an expression the same colon can introduce a named argument.
                if (kind == open_parenthesis && i >= 2 && tokens.kinds[i - 2] == function_keyword && tokens.kinds[i - 1] == identifier)
                    parameter = i + 1;
                if (kind == identifier && i >= directive_end && result->import_uses) {
                    using role = source_index::import_use::role;
                    auto use = role::name;
                    const auto previous = i ? tokens.kinds[i - 1] : bad_token;
                    if (previous == var_keyword || previous == val_keyword || previous == function_keyword || previous == struct_keyword || previous == enum_keyword)
                        use = role::declaration;
                    else if (i == parameter && i + 1 < tokens.kinds.size() && tokens.kinds[i + 1] == colon) use = role::declaration;
                    else if (i >= 3 && tokens.kinds[i - 1] == colon && tokens.kinds[i - 2] == identifier && i + 1 < tokens.kinds.size()) {
                        const auto next = tokens.kinds[i + 1];
                        if (i - 2 == parameter && (next == close_parenthesis || next == comma)) {
                            use = role::type_name;
                            if (next == comma) parameter = i + 2;
                        } else if (next == equals && (tokens.kinds[i - 3] == var_keyword || tokens.kinds[i - 3] == val_keyword)) {
                            // A repeated type before its factory adds no call.
                            // A conversion from an unrelated initializer might.
                            auto init = i + 2;
                            if (init < tokens.kinds.size() && tokens.kinds[init] == try_keyword) ++init;
                            if (init + 1 < tokens.kinds.size() && tokens.kinds[init] == identifier && spelling(init) == spelling(i) && tokens.kinds[init + 1] == dot)
                                use = role::type_name;
                        }
                    } else if (i && tokens.kinds[i - 1] == dot) {
                        use = role::member;
                        if (i + 1 < tokens.kinds.size()) {
                            const auto next = tokens.kinds[i + 1];
                            if (next == close_parenthesis || next == close_bracket || next == close_brace || next == comma || next == semicolon || next == return_keyword || next == dot)
                                use = role::member_value;
                        }
                    }
                    if (i >= 2 && tokens.kinds[i - 2] == close_parenthesis && tokens.kinds[i - 1] == colon &&
                        i + 1 < tokens.kinds.size() && tokens.kinds[i + 1] == less) use = role::result_type;
                    if (use == role::name && literal_call(i + 1)) use = role::literal_call;
                    result->import_uses->push_back({{tokens.starts[i], tokens.lengths[i]}, use});
                }
                if (kind == open_brace) ++depth;
                if (kind == close_brace && depth) --depth;
                if (depth) continue;
                if (kind == open_parenthesis) ++parentheses;
                if (kind == close_parenthesis && parentheses) --parentheses;
                // Namespace components and the return type after a parameter
                // list aren't exported names. Counting e.g. "int" here can
                // pull every provider into a single-letter completion.
                if (kind == namespace_keyword || kind == import_keyword) {
                    directive_end = i + 1;
                    while (directive_end < tokens.kinds.size() && tokens.kinds[directive_end] == identifier) {
                        ++directive_end;
                        if (directive_end == tokens.kinds.size() || tokens.kinds[directive_end] != dot) break;
                        ++directive_end;
                    }
                }
                if (kind == identifier && i >= directive_end && !parentheses && result->preview_names) {
                    const bool return_type = i >= 2 && tokens.kinds[i - 1] == colon && tokens.kinds[i - 2] == close_parenthesis;
                    if (!return_type) result->preview_names->push_back({tokens.starts[i], tokens.lengths[i]});
                }
                if (i + 1 == tokens.kinds.size()) break;
                // An extern block groups free functions inside braces.
                if (kind == extern_keyword && !result->scope.name.empty()) {
                    result->open_receiver = true;
                    result->preview_names.reset();
                }
                if (kind == struct_keyword || kind == enum_keyword || kind == consteval_keyword ||
                    (kind == identifier && (spelling(i) == "class" || spelling(i) == "using" || spelling(i) == "distinct" ||
                                            spelling(i) == "concept" || spelling(i) == "interface"))) result->declares_types = true;
                const bool getter = kind == val_keyword && i + 2 < tokens.kinds.size() &&
                    (tokens.kinds[i + 2] == dot || tokens.kinds[i + 2] == less);
                if (kind != function_keyword && !getter) continue;
                const auto name = spelling(i + 1);
                if (!getter && entry && tokens.kinds[i + 1] == identifier && name == "main") result->entry_point = true;
                for (auto j = i + 1; j < tokens.kinds.size(); ++j) {
                    const auto part = tokens.kinds[j];
                    if (part == open_parenthesis) {
                        // A free function with a first argument can also be
                        // called through a dot, even before its import.
                        if (!result->scope.name.empty() && j + 1 < tokens.kinds.size() && tokens.kinds[j + 1] != close_parenthesis)
                            result->open_receiver = true;
                        break;
                    }
                    if (part == open_brace || part == function_keyword) break;
                    if (part != dot) continue;
                    result->extensions = true;
                    // Built-in types and generic receivers need no import
                    // to appear in an otherwise empty editor.
                    if (mamba::lookup_type(name) != mamba::type_symbol::error) result->open_receiver = true;
                    if (j + 2 < tokens.kinds.size() && tokens.kinds[j + 2] == less) {
                        for (auto k = j + 3; k < tokens.kinds.size() && tokens.kinds[k] != open_parenthesis && tokens.kinds[k] != greater; ++k) {
                            if (tokens.kinds[k] == identifier && spelling(k) == name) result->open_receiver = true;
                        }
                    }
                    break;
                }
            }
            if (depth || parentheses) result->preview_names.reset();
        }, mamba::lex({ 0, text }));
        return result;
    }
} // namespace jvav
