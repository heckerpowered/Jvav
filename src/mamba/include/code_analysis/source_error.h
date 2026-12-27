#pragma once

#include <code_analysis/parser/syntax_tree.h>
#include <stdexcept>

namespace mamba {
    // A target constraint may surface during storage analysis or encoding.
    // Keep its location for the same diagnostics as binding.
    struct source_error : std::runtime_error {
        std::size_t file_index;
        source_span span;

        source_error(std::size_t file_index, source_span span, const std::string& message) :
            std::runtime_error(message), file_index(file_index), span(span) {}
    };
} // namespace mamba
