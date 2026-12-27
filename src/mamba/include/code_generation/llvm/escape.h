#pragma once

namespace llvm {
    class CallInst;
    class Constant;
    class Function;
    class LoadInst;
    class Module;
    class StructType;
}

namespace mamba::codegen {
    // A single LLVM element holds the entire prefix, regardless of its size.
    inline constexpr unsigned class_header_fields = 1;

    inline constexpr unsigned class_finalizer_index = 4;
    inline constexpr unsigned class_dispatch_index = 5;

    void mark_class_allocation(llvm::CallInst& allocation, llvm::StructType* storage, llvm::Function* destructor = nullptr);
    void mark_constructed_class(llvm::CallInst& object, llvm::Constant* descriptor, llvm::StructType* storage);
    void mark_virtual_method(llvm::LoadInst& target, unsigned slot);
    void promote_local_classes(llvm::Module& module, bool group_arrays, bool promote_children);
}
