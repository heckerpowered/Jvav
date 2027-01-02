#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace jvav::word {
    struct status { std::string_view domain, member; };
    // Darwin bootstrap ABI. Status order matches the runtime's one-based codes.
    inline constexpr status statuses[] = {
        {"file", "invalid_path"}, {"file", "open_failed"},
        {"file", "read_failed"}, {"file", "invalid_encoding"},
        {"file", "write_failed"}, {"file", "rename_failed"},
        {"file", "not_regular"}, {"file", "already_exists"},
        {"file", "not_found"}, {"file", "close_failed"},
        {"process", "start_failed"}, {"process", "wait_failed"},
        {"process", "invalid_argument"}, {"arguments", "invalid_utf8"},
        {"arguments", "unavailable"}, {"uuid", "random_failed"}
    };

    // A pack of evaluated word operands is expanded at the call site. The
    // assembly API only emits instructions, so an expansion cannot rebind or
    // evaluate an argument. The adapter selects the destination independently
    // of the layouts of the values being printed.
    enum class sink { standard, channel, buffer, text };
    struct output {
        std::string_view adapter;
        sink target;
        bool newline;
    };
    inline constexpr output outputs[] = {
        {"print",       sink::standard, false}, {"println",     sink::standard, true},
        {"print_to",    sink::channel,  false}, {"println_to",  sink::channel,  true},
        {"append",      sink::buffer,   false}, {"append_line", sink::buffer,   true},
        {"format",      sink::text,     false}
    };

    template<class Code, class Layout>
    std::optional<std::string> expand(Code& code, std::string_view adapter, std::span<const std::string> args, Layout layout) {
        if (adapter == "indirect_write" && args.size() == 2) {
            auto fd = layout(0) == "indirect_descriptor" ? code.op("load", args[0]) : args[0];
            return code.runtime("write_all", fd + " " + args[1]);
        }
        const bool read = adapter == "indexed_get" || adapter == "lookup_get";
        const bool write = adapter == "indexed_set" || adapter == "lookup_set";
        if ((read && args.size() == 2) || (write && args.size() == 3)) {
            const auto pair = args[0] + " " + args[1];
            const auto address = adapter == "lookup_get" || adapter == "lookup_set" ?
                code.runtime("lookup", pair + (write ? " 1" : " 0")) : code.runtime("at", pair);
            if (read) return code.runtime("unwrap", address);
            code.line("store " + address + " " + args[2]);
            return args[2];
        }
        for (const auto& out : outputs) {
            if (adapter != out.adapter) continue;
            const bool destination = out.target == sink::channel || out.target == sink::buffer;
            if (destination && args.empty()) return {};
            const auto buffer = out.target == sink::buffer ? args[0] : code.runtime("alloc", "24");
            std::string fd = "1";
            if (out.target == sink::channel) {
                if (layout(0) == "descriptor") fd = args[0];
                else if (layout(0) == "indirect_descriptor") fd = code.op("load", args[0]);
                else return {};
            }
            for (std::size_t i = destination; i < args.size(); ++i) {
                const auto kind = layout(i);
                auto value = args[i];
                if (kind == "char8") code.runtime("ch", buffer + " " + value);
                else if (kind == "int" || kind == "uint64")
                    code.runtime("decimal", buffer + " " + value + (kind == "int" ? " 1" : " 0"));
                else {
                    if (kind == "bool") value = code.op("choose", value + " @.true @.false");
                    else if (kind != "text") return {};
                    code.runtime("append", buffer + " " + value);
                }
            }
            if (out.newline) code.runtime("ch", buffer + " 10");
            if (out.target == sink::text) return buffer;
            if (out.target == sink::buffer) return "1";
            return code.runtime("write", fd + " " + buffer);
        }
        return {};
    }
}
