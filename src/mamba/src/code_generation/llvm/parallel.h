#pragma once

#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/STLFunctionalExtras.h>

#include <vector>

namespace llvm { class Module; class ModuleSummaryIndex; }

namespace mamba { struct llvm_observer; enum class llvm_optimization; }

namespace mamba::codegen {
    using module_bytes = llvm::SmallVector<char, 0>;
    using partition_action = llvm::function_ref<void(unsigned index, llvm::Module&, module_bytes&)>;
    using optimize_action = llvm::function_ref<void(unsigned index, llvm::Module&)>;
    using object_action = llvm::function_ref<void(unsigned index, llvm::Module&, module_bytes&, const llvm::ModuleSummaryIndex*)>;

    enum class partition_output { ir, object, native };

    // A single worker retains the original pipeline without a bitcode round trip.
    unsigned partition_count(const llvm::Module& module, partition_output output);

    // Reassemble optimized IR in the original context before global analysis.
    void optimize_partitions(llvm::Module& module, unsigned count, optimize_action optimize);

    bool thin_lto_enabled(llvm_optimization optimization);

    // Consumes a closed executable module. Each worker owns its IR and returns
    // one object. Objects are linked in partition order, regardless of timing.
    std::vector<module_bytes> emit_partitions(llvm::Module& module, unsigned count, object_action emit);

    // Keep each worker's module alive across the summary exchange.
    std::vector<module_bytes> emit_native_partitions(llvm::Module& module, unsigned count, llvm_observer* progress, optimize_action prelink, object_action emit);
}
