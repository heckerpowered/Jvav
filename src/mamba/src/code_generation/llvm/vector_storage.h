#pragma once

#include <llvm/IR/PassManager.h>

namespace mamba::codegen {
    inline constexpr char integer_vector_storage[] = "jvav.vector.storage";
    inline constexpr char integer_vector_width[] = "jvav.vector.width";

    void mark_vector_storage(llvm::Module& module, llvm::FunctionAnalysisManager& analyses);
    void vectorize_integer_searches(llvm::Module& module, llvm::FunctionAnalysisManager& analyses);
}
