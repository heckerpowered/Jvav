#pragma once

#include "c_headers.h"

#include <memory>

namespace mamba {
    struct objc_environment;
    struct objc_bindings {
        c_header_index declarations;
        std::string adapter;
        std::set<std::string> frameworks;
    };

    std::string objc_framework_directory();
    std::shared_ptr<objc_environment> read_objc_headers(std::span<const std::string> includes, std::span<const std::string> flags, const language_pack& language);
    objc_bindings bind_objc_headers(const objc_environment& environment, std::span<const std::string_view> sources, bool editor);
}
