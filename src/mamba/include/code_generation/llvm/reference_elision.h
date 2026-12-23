#pragma once

#include <llvm/IR/PassManager.h>

namespace mamba::codegen {
    // Opaque LLVM pointers do not distinguish owning class slots from raw
    // pointers, or leaf objects from objects with recursive cleanup.
    inline constexpr char class_handle_load[] = "jvav.class_handle_load";
    inline constexpr char leaf_field_replacement[] = "jvav.leaf_field_replacement";

    inline constexpr char finalizable_field[] = "jvav.finalizable_field";
    inline constexpr char plain_field[] = "jvav.plain_field";

    void elide_local_references(llvm::Module& module, llvm::FunctionAnalysisManager& analyses, bool optimize_loops);
}
