#pragma once

#include <llvm/IR/PassManager.h>

namespace llvm { class Module; }

namespace mamba {
    struct compilation_context;
    struct llvm_debug_report;

    namespace codegen {
        void fuse_wide_square_runs(llvm::Module& module);
        void specialize_counted_loops(llvm::Module& module, const compilation_context& compilation, llvm_debug_report* report = nullptr);
        void split_local_record_arrays(llvm::Module& module, llvm::FunctionAnalysisManager& analyses);
        void vectorize_record_blocks(llvm::Module& module, llvm::FunctionAnalysisManager& analyses);
        struct simplify_bound_updates : llvm::PassInfoMixin<simplify_bound_updates> {
            llvm::PreservedAnalyses run(llvm::Function& function, llvm::FunctionAnalysisManager& analyses);
        };

        void optimize_checked_fills(llvm::Module& module, llvm::FunctionAnalysisManager& analyses);
    }
}
