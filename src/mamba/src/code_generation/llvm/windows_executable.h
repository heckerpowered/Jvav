#pragma once

#include <code_analysis/compilation.h>
#include <llvm/ADT/ArrayRef.h>
#include <llvm/IR/Module.h>

namespace mamba::codegen {
    void prepare_windows_executable(llvm::Module& module, const language_pack& language);
    void link_windows_executable(llvm::ArrayRef<char> object, std::string_view output,
        std::span<const std::string> libraries, const language_pack& language);
}
