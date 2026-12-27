#pragma once

#include <code_analysis/binding/types.h>

namespace llvm { class Constant; class Function; class Module; }

namespace mamba::codegen {
    llvm::Constant* absent_handle(llvm::Module& module, type_symbol payload);
    void mark_single_exception(llvm::Function& function, type_symbol result, std::int32_t code);
    void lower_exception_abi(llvm::Module& module);
}
