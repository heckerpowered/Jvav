#pragma once

namespace llvm { class Module; }

namespace mamba {
    struct compilation_context;
    struct llvm_debug_report;

    namespace codegen {
        void specialize_counted_loops(llvm::Module& module, const compilation_context& compilation, llvm_debug_report* report = nullptr);
    }
}
