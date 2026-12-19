#pragma once

#include <language_pack.h>

namespace llvm {
    class Module;
    class TargetMachine;
    class raw_pwrite_stream;
}

namespace mamba::codegen {
    void check_constant_time_ir(const llvm::Module& module, const language_pack& language);
    void run_object_passes(llvm::Module& module, llvm::TargetMachine& target, llvm::raw_pwrite_stream& output,
                           const language_pack& language);
}
