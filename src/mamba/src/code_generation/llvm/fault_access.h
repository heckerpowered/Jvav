#pragma once

#include <language_pack.h>

namespace llvm { class Triple; class Module; class Function; }
namespace mamba { struct compilation_context; struct fault_access_plan; }

namespace mamba::codegen {
    // Identifies the compiler's out-of-line replacement for llvm.trap.
    inline constexpr char fatal_trap_attribute[] = "jvav.fatal_trap";

    bool uses_kernel_faults(const llvm::Triple& target);
    llvm::Function* native_fault_decoder(llvm::Module& module, const compilation_context& compilation, const fault_access_plan& faults);
    void lower_fault_transfers(llvm::Module& module, const language_pack& language, bool hosted);
}
