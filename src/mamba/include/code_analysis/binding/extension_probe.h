#pragma once

#include <memory>
#include <span>
#include <string_view>

namespace mamba {
    // A private binding session for speculative member lookup. The sources
    // must outlive the session. No instances or diagnostics escape into the
    // program being edited. Reuse the session for receivers in the same scope.
    class extension_probe {
    public:
        explicit extension_probe(std::span<const std::string_view> sources);
        ~extension_probe();

        // Only reject when the receiver is sufficient to establish failure.
        bool rejects(std::string_view function, std::string_view receiver);

    private:
        struct session;
        std::unique_ptr<session> state;
    };
}
