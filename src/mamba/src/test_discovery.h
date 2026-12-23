#pragma once

#include <code_analysis/compilation.h>
#include <boost/json/array.hpp>

namespace mamba {
    struct test_suite {
        // Manifest positions are also the dispatch indices in the test binary.
        boost::json::array manifest;
        std::vector<symbol_id> functions;
    };

    test_suite discover_tests(const compilation_context& compilation, std::span<const std::string_view> sources, std::size_t first, std::size_t end);
}
