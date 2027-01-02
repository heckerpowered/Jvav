#pragma once

#include <cstddef>

namespace mamba {
    // The driver sets these budgets before starting analysis workers. Embedded
    // compilers use the defaults. Recursive lookup has separate depth guards.
    struct instance_limits {
        std::size_t total = 8192;
        std::size_t per_template = 256;

        bool reached(std::size_t count, std::size_t family) const {
            return count >= total || family >= per_template;
        }
    };

    inline instance_limits specialization_limits;
}
