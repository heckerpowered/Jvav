#pragma once

#include <llvm/IR/PassManager.h>

namespace llvm {
    class Function;
    class Module;
}

namespace mamba {
    struct function_contracts;

    namespace codegen {
        void mark_mutex_operations(llvm::Function& function, const function_contracts& contracts);
        void canonicalize_lock_operations(llvm::Module& module, llvm::FunctionAnalysisManager& analyses);
        void retain_adjacent_locks(llvm::Module& module);
    }
}
