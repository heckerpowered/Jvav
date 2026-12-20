#pragma once

#include <llvm/IR/PassManager.h>

namespace mamba::codegen {
    void elide_local_references(llvm::Module& module, llvm::FunctionAnalysisManager& analyses);
}
