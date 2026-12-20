#pragma once

#include <boost/json.hpp>
#include <stdexcept>
#include <code_analysis/lexer/lexer.h>

namespace mamba::clang_ast {
    namespace json = boost::json;

    inline std::string_view field(const json::object& node, const char* key) {
        const auto* value = node.if_contains(key);
        if (!value || !value->is_string()) return {};
        const auto& text = value->as_string();
        return {text.data(), text.size()};
    }

    inline const json::array& children(const json::object& node) {
        static const json::array empty;
        const auto* value = node.if_contains("inner");
        return value && value->is_array() ? value->as_array() : empty;
    }

    inline std::string_view spelling(const json::object& node) {
        const auto* type = node.if_contains("type");
        return type && type->is_object() ? field(type->as_object(), "qualType") : std::string_view{};
    }

    // Filtered Clang dumps contain consecutive top-level JSON documents.
    template<class Visit>
    void parse_dump(std::string_view bytes, Visit visit) {
        json::parse_options options;
        options.max_depth = 512;
        std::string_view input(bytes);
        while (!input.empty()) {
            const auto first = input.find_first_not_of(" \t\r\n");
            if (first == input.npos) break;
            input.remove_prefix(first);
            json::stream_parser parser({}, options);
            boost::system::error_code error;
            const auto read = parser.write_some(input.data(), input.size(), error);
            if (!error && !parser.done()) parser.finish(error);
            if (error || !read) throw std::runtime_error("Clang AST at " + std::to_string(bytes.size() - input.size() + read) + ": " + error.message());
            auto root = parser.release();
            if (root.is_object()) visit(root.as_object());
            input.remove_prefix(read);
        }
    }

    inline bool identifier(std::string_view name) {
        if (name.empty()) return false;
        return std::visit([&](const auto& tokens) {
            return tokens.kinds.size() == 1 && tokens.kinds.front() == token_kind::identifier &&
                   tokens.lengths.front() == name.size();
        }, lex({0, name}));
    }
} // namespace mamba::clang_ast
