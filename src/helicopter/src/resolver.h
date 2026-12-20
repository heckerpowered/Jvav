#pragma once

#include "helicopter.h"

namespace jvav::helicopter {
    project load(const fs::path& root, const std::string& emit, const std::string* candidate = nullptr);
    void edit(project& item, const request& options);
    resolution resolve(project root, const request& options);
}
