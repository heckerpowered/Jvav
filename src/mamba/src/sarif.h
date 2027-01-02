#pragma once

#include <code_analysis/compilation.h>

#include <algorithm>
#include <filesystem>
#include <set>
#include <utility>
#include <boost/json.hpp>
#include <boost/nowide/utf/convert.hpp>

// Consume the same resolved locations as the terminal printer while their
// source buffers are still alive (including temporary build script sources).
class sarif_report {
    using object = boost::json::object;
    using array = boost::json::array;
    std::set<std::string> rules;
    array results;
    bool errors = false;

    static std::string artifact_uri(const char* path) {
        namespace fs = std::filesystem;
        auto file = fs::path(path).lexically_normal();
        if (file.is_absolute()) {
            const auto relative = file.lexically_relative(fs::current_path());
            if (!relative.empty() && *relative.begin() != "..") file = relative;
        }
        const auto bytes = file.generic_u8string();
        std::string uri;
        if (file.is_absolute()) {
            uri = "file://";
            if (!bytes.starts_with(u8'/')) uri += '/';
        }
        constexpr char hex[] = "0123456789ABCDEF";
        for (const unsigned char c : bytes) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                std::string_view("-._~/").contains(c) || (c == ':' && file.is_absolute())) {
                uri += c;
            } else {
                uri += '%';
                uri += hex[c >> 4];
                uri += hex[c & 15];
            }
        }
        return uri;
    }

    static object location(const char* path, std::string_view source, const mamba::compilation_unit_result& file, mamba::source_span span) {
        const auto& starts = file.syntax.lexical.line_starts;
        auto position = [&](std::size_t offset) {
            const auto next = std::upper_bound(starts.begin(), starts.end(), offset);
            const auto prefix = source.substr(*(next - 1), offset - *(next - 1));
            std::size_t column = 1;
            auto cursor = prefix.begin();
            while (cursor != prefix.end()) {
                const auto ch = boost::nowide::utf::utf_traits<char>::decode(cursor, prefix.end());
                column += ch > 0xffff && ch <= 0x10ffff ? 2 : 1;
            }
            return std::pair{next - starts.begin(), column};
        };
        const auto start = std::min(span.offset, source.size());
        const auto [line, column] = position(start);
        object region{{"startLine", line}, {"startColumn", column}};
        if (span.length && start < source.size()) {
            const auto [end_line, end_column] = position(start + std::min(span.length, source.size() - start));
            region["endLine"] = end_line;
            region["endColumn"] = end_column;
        }
        object artifact{{"uri", artifact_uri(path)}};
        return {{"physicalLocation", object{{"artifactLocation", std::move(artifact)}, {"region", std::move(region)}}}};
    }

    static object message(std::string_view text) {
        // A lexer diagnostic can quote malformed input. JSON must still be UTF-8.
        return {{"text", boost::nowide::utf::convert_string<char>(text.data(), text.data() + text.size())}};
    }

public:
    const std::filesystem::path output;

    explicit sarif_report(std::filesystem::path path) : output(path.empty() ? std::filesystem::path("-") : std::move(path)) {}

    bool has_errors() const { return errors; }

    void add(const char* path, std::string_view source, const mamba::compilation_unit_result& file, mamba::diagnostic_view diagnostic, std::string_view code) {
        using enum mamba::diagnostic_severity;
        if (diagnostic.severity == error) errors = true;
        const auto level = diagnostic.severity == error ? "error" : diagnostic.severity == warning ? "warning" : "note";
        const auto id = code.empty() ? std::string("mamba-") + level : std::string(code);
        rules.insert(id);
        results.emplace_back(object{
            {"ruleId", id}, {"level", level}, {"message", message(diagnostic.description)},
            {"locations", array{location(path, source, file, diagnostic.span)}}
        });
    }

    void note(const char* path, std::string_view source, const mamba::compilation_unit_result& file, mamba::source_span span, std::string_view text) {
        auto& related = results.back().as_object()["relatedLocations"];
        if (related.is_null()) related.emplace_array();
        auto item = location(path, source, file, span);
        item["id"] = related.as_array().size() + 1;
        item["message"] = message(text);
        related.as_array().push_back(std::move(item));
    }

    std::string serialize() && {
        array descriptors;
        for (const auto& id : rules) descriptors.emplace_back(object{{"id", id}});
        object driver{{"name", "Mamba"}, {"rules", std::move(descriptors)}};
        object run{{"tool", object{{"driver", std::move(driver)}}}, {"columnKind", "utf16CodeUnits"}, {"results", std::move(results)}};
        return boost::json::serialize(object{
            {"$schema", "https://json.schemastore.org/sarif-2.1.0.json"},
            {"version", "2.1.0"}, {"runs", array{std::move(run)}}
        }) + "\n";
    }
};
