#pragma once

namespace llvm { class Module; }

namespace mamba::codegen {
    void lower_exception_abi(llvm::Module& module);
}
