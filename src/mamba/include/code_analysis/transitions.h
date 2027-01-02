#pragma once

#include <map>
#include <span>
#include <string>
#include <string_view>

namespace mamba {
    // Own every expanded buffer for as long as its parser, binding and emission
    // views are live. Unchanged sources continue to point at their input.
    using transition_sources = std::map<std::size_t, std::string>;
    transition_sources lower_transitions(std::span<std::string_view> sources, std::span<const std::string> filenames);
}
