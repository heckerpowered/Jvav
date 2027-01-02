#pragma once

#include <code_analysis/binding/types.h>
#include <llvm/IR/IRBuilder.h>

namespace llvm { class Constant; class Function; class Module; }

namespace mamba::codegen {
    // Calls inside a linked image pass the local identity in the first word.
    // Keep it first for legacy status writers such as the allocation hooks.
    inline llvm::StructType* status_type(llvm::LLVMContext& context) {
        return llvm::StructType::get(context, {llvm::Type::getInt32Ty(context), llvm::IntegerType::get(context, integer_width(usize_type))});
    }

    inline llvm::Constant* empty_status(llvm::LLVMContext& context) {
        return llvm::Constant::getNullValue(status_type(context));
    }

    inline llvm::Value* make_status(llvm::IRBuilder<>& ir, llvm::Value* code, llvm::Value* payload = nullptr) {
        auto* status = ir.CreateInsertValue(empty_status(ir.getContext()), code, 0);
        return payload ? ir.CreateInsertValue(status, payload, 1) : status;
    }

    llvm::Constant* absent_handle(llvm::Module& module, type_symbol payload);
    void mark_single_exception(llvm::Function& function, type_symbol result, std::int32_t code);
    void lower_exception_abi(llvm::Module& module);
}
