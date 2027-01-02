#pragma once

namespace llvm { class Module; class TargetMachine; class Triple; }

namespace mamba {
    struct compilation_context;
    namespace codegen {
        void expand_library_instructions(llvm::Module& module, const llvm::TargetMachine& target);
        void link_library_kernels(llvm::Module& module, const compilation_context& compilation, const llvm::Triple& target);
    }
}
