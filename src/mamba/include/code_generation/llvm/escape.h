#pragma once

namespace llvm {
    class CallInst;
    class Module;
    class StructType;
}

namespace mamba::codegen {
    // Must agree with std.detail.native.object_header for shared handles.
    inline constexpr unsigned class_header_words = 4;

    void mark_class_allocation(llvm::CallInst& allocation, llvm::StructType* storage);
    void promote_local_classes(llvm::Module& module);
}
