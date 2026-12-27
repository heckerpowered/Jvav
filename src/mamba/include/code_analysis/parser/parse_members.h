#pragma once

#include <code_analysis/parser/parser.h>

#include <functional>
#include <optional>

namespace mamba::detail {
    // The view covers all nodes so far. Each member appends a contiguous
    // postorder range ending at its root. The view expires on return.
    // Files can overlap, members of one file cannot.
    using member_consumer = std::function<void(std::size_t, node_id, std::span<const syntax_node>)>;

    // Each chunk is observed once in source order before the parser consumes it.
    using chunk_consumer = std::function<void(std::size_t, const lexed_chunk&)>;
    // Keep all bodies by default. A provider can omit independent bodies,
    // while a completion probe must also retain the body at its byte offset.
    struct member_bodies {
        bool declarations_only = false;
        std::optional<std::size_t> completion_offset{};
    };
    std::vector<parse_result> parse_members(std::span<const std::string_view> sources, lexer_options options, const member_consumer& on_member, const language_pack& language, const chunk_consumer& on_chunk = {}, const std::function<member_bodies(std::size_t)>& bodies = {});
} // namespace mamba::detail
