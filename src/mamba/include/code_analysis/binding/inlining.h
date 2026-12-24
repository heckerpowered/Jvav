#pragma once

#include <code_analysis/compilation.h>

namespace mamba::detail {
    void plan_inlining(compilation_context& context, std::span<const symbol_id> definitions);
} // namespace mamba::detail
