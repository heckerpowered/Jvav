#pragma once

#include <language_pack.h>
#include <stdexcept>

namespace llvm {
    class Module;
    class TargetMachine;
    class raw_pwrite_stream;
}

namespace mamba::codegen {
    struct constant_time_rejection : std::invalid_argument {
        using std::invalid_argument::invalid_argument;
    };
    bool optimize_constant_time(llvm::Module& module, bool unroll);
    void check_constant_time_ir(const llvm::Module& module, const language_pack& language);
    void run_object_passes(llvm::Module& module, llvm::TargetMachine& target, llvm::raw_pwrite_stream& output,
                           const language_pack& language);
}
