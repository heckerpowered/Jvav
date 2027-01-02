#pragma once

#include <llvm/IR/PassManager.h>

namespace llvm {
    class CallInst;
    class Function;
    class Value;
}

namespace mamba::codegen {
    // Opaque LLVM pointers do not distinguish owning class slots from raw
    // pointers, or leaf objects from objects with recursive cleanup.
    inline constexpr char class_handle_load[] = "jvav.class_handle_load";
    // Nullable handles also own references, but cannot carry the layout
    // and non-null assumptions used by container optimizations.
    inline constexpr char optional_class_load[] = "jvav.optional_class_load";
    inline constexpr char nonreentrant_replacement[] = "jvav.nonreentrant_replacement";
    inline constexpr char leaf_field_replacement[] = "jvav.leaf_field_replacement";

    inline constexpr char finalizable_field[] = "jvav.finalizable_field";
    inline constexpr char plain_field[] = "jvav.plain_field";
    // The final argument initializes storage supplied by the caller.
    inline constexpr char local_class_initializer[] = "jvav.local_initializer";

    // The ABI keeps the incoming handle alive. Only the second marker also
    // proves that the body never publishes it or inspects its header.
    inline constexpr char borrowed_class[] = "jvav.borrowed_class";
    inline constexpr char local_class_borrow[] = "jvav.local_class_borrow";

    bool read_only_access(llvm::Function* function, unsigned& budget, const llvm::CallInst* acquire = nullptr);
    bool borrows_locally(const llvm::CallInst& call, const llvm::Value& handle);
    void infer_container_borrows(llvm::Module& module);
    void elide_local_references(llvm::Module& module, llvm::FunctionAnalysisManager& analyses, bool optimize_loops);
}
