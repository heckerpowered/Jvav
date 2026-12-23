#pragma once

#include <llvm/ADT/ArrayRef.h>

namespace llvm {
    class ArrayType;
    class DataLayout;
    class TargetTransformInfo;
}

namespace mamba::codegen {
    // One access to a shared index in a basic block. A field is counted once
    // even when a read-modify-write emits several address computations.
    struct array_access {
        unsigned fields;
        bool sequential;
        double visits;
        double dense_visits;
    };

    // Width is the number of consecutive values of each grouped field.
    // One preserves AoS, the array length gives SoA. Other fields are columns.
    struct record_layout {
        unsigned width;
        unsigned grouped;
    };

    record_layout choose_record_layout(llvm::ArrayType* array, const llvm::DataLayout& layout, const llvm::TargetTransformInfo& target, llvm::ArrayRef<array_access> accesses);
}
