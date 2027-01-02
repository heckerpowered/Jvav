#pragma once

#include <code_analysis/parser/syntax_tree.h>

#include <span>
#include <string_view>

namespace mamba {
    // An empty result spelling borrows the receiver's view, preserving its encoding.
    struct text_member {
        std::string_view name;
        instruction_kind instruction;
        std::string_view result;
        std::string_view description;
        std::string_view parameters = "()";
        std::span<const std::string_view> indices{};
    };

    inline constexpr std::string_view boundary_indices[]{ "index" };
    inline constexpr std::string_view slice_indices[]{ "first", "end" };
    inline constexpr text_member text_members[]{
        { "size", instruction_kind::text_size, "usize", "Returns the number of code units in constant time. A single character can occupy multiple code units." },
        { "byte_size", instruction_kind::text_bytes, "usize", "Returns the number of bytes occupied by the encoded text." },
        { "empty", instruction_kind::text_empty, "bool", "Returns `true` if the text contains no code units." },
        { "as_bytes", instruction_kind::text_as_bytes, "span<view byte>", "Returns a view of the encoded bytes in native byte order. Import std.memory to use the span." },
        { "code_units", instruction_kind::text_units, {}, "Returns a view of all code units without copying the text." },
        { "is_boundary", instruction_kind::text_boundary, "bool", "Returns `true` if `index` starts a Unicode scalar or equals the length in code units.", "(index: usize)", boundary_indices },
        { "slice", instruction_kind::text_slice, {}, "Returns a view from `first` up to but excluding `end`. Both code unit offsets must be Unicode scalar boundaries.", "(first: usize, end: usize)", slice_indices }
    };

    constexpr const text_member* find_text_member(std::string_view name) {
        for (const auto& member : text_members)
            if (member.name == name) return &member;
        return nullptr;
    }
}
