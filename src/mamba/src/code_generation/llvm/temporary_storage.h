#pragma once

#include <llvm/IR/PassManager.h>

namespace mamba::codegen {
    void hoist_borrowed_reads(llvm::Function& function, llvm::FunctionAnalysisManager& analyses);
    void optimize_temporary_storage(llvm::Module& module, llvm::FunctionAnalysisManager& analyses, bool deposit);
}
