#include <analysis.h>
#include <code_analysis/lexer/lexer.h>
#include <code_analysis/standard_library.h>

namespace jvav {
    unsigned source_targets(std::string_view text) {
        unsigned mask = 0;
        for (unsigned i = 0; i <= static_cast<unsigned>(mamba::source_target::vulkan); ++i)
            if (mamba::source_enabled(text, static_cast<mamba::source_target>(i))) mask |= 1u << i;
        return mask;
    }

    // Use the lexer so comments, strings and methods cannot split a project.
    std::shared_ptr<const source_index> index_source(std::string_view text) {
        auto result = std::make_shared<source_index>();
        result->scope = mamba::source_scope(text);
        result->targets = source_targets(text);
        // standard_library_for implicitly imports std.utility for default hash_code.
        result->default_hash = text.contains("hash_code") && text.contains("default");
        const bool entry = result->scope.name.empty() && text.contains("main");
        std::visit([&](const auto& tokens) {
            using enum mamba::token_kind;
            const auto spelling = [&](std::size_t i) { return text.substr(tokens.starts[i], tokens.lengths[i]); };
            // A qualified use can reach a bundled declaration without an
            // import. Follow tokens so spaces and comments are harmless.
            if (text.contains("std")) {
                for (std::size_t i = 0; i + 2 < tokens.kinds.size(); ++i) {
                    if (tokens.kinds[i] != identifier || spelling(i) != "std") continue;
                    std::string path = "std";
                    for (auto j = i + 1; j + 1 < tokens.kinds.size() && tokens.kinds[j] == dot && tokens.kinds[j + 1] == identifier; j += 2) {
                        path += '.';
                        path += spelling(j + 1);
                        result->qualified_namespaces.insert(path);
                    }
                }
            }
            std::size_t depth = 0;
            for (std::size_t i = 0; i + 1 < tokens.kinds.size(); ++i) {
                const auto kind = tokens.kinds[i];
                if (kind == open_brace) ++depth;
                if (kind == close_brace && depth) --depth;
                if (depth) continue;
                // An extern block groups free functions inside braces.
                if (kind == extern_keyword && !result->scope.name.empty()) result->open_receiver = true;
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
                if (result->open_receiver && result->declares_types && (!entry || result->entry_point)) break;
            }
        }, mamba::lex({ 0, text }));
        return result;
    }
} // namespace jvav
