#pragma once

#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/IR/Instructions.h>

namespace mamba::codegen {
    // The caller owns the factory/destructor proofs. This pass proves
    // exclusive construction, reader provenance and the publication interval.
    bool close_sequence(llvm::CallInst& create, llvm::Type* cell, llvm::function_ref<bool(llvm::CallInst&)> fresh, llvm::function_ref<bool(llvm::GetElementPtrInst&)> field, llvm::function_ref<llvm::Function*()> finalizer, llvm::function_ref<void(llvm::Instruction&, llvm::Value*)> replace);
}
