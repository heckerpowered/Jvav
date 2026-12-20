#pragma once

namespace llvm { class Module; }

namespace mamba {
    struct compilation_context;

    namespace codegen {
        void specialize_counted_loops(llvm::Module& module, const compilation_context& compilation);
    }
}
