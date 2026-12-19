#pragma once

#include <boost/json.hpp>
#include <string_view>

namespace jvav {
    boost::json::value instruction_completions(std::string_view prefix);
} // namespace jvav
