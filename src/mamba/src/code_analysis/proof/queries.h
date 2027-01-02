#pragma once

namespace mamba {
    struct compilation_context;

    namespace proof {
        // Rebuild proof diagnostics from the final bound revision.
        void explain_queries(compilation_context& context);
    }
}
