#pragma once

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/PassManager.h>

namespace llvm {
    class Loop;
}

namespace mamba::codegen {
    struct selection_mapping {
        llvm::Function* function = nullptr;
        llvm::Value* enabled = nullptr;
    };

    // A reduced reservation is legal only for a private, unobservable
    // buffer and a count that is exact for every invocation in the loop.
    llvm::Value* selection_capacity(llvm::IRBuilder<>& builder, llvm::Value* original, llvm::CallInst& site, llvm::Loop& loop, llvm::Function& variant, selection_mapping& mapping);
    void optimize_selections(llvm::Module& module, llvm::FunctionAnalysisManager& analyses, bool deposit);
}
