#pragma once

#include <code_analysis/binding/allocation.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/TargetParser/Triple.h>

namespace mamba::codegen {
    // The shared class allocator uses serialized, page-sized allocations.
    // Resource and page replacements retain their original request stream.
    inline bool supports_class_pages(const compilation_context& compilation, const llvm::Module& module) {
        const llvm::Triple target(module.getTargetTriple());
        return (target.isMacOSX() || (target.isOSLinux() && !target.isAndroid()) || target.isOSWindows()) &&
            !module.getModuleFlag("jvav.driver") && module.getDataLayout().getPointerSize() == 8 && detail::uses_native_heap(compilation);
    }

    // Distinct source types can have identical LLVM storage. Use the
    // module-local symbol only to associate accesses with allocation sites.
    inline void mark_class_family(llvm::Instruction& instruction, type_symbol type) {
        auto& context = instruction.getContext();
        auto* tag = llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), static_cast<std::size_t>(type));
        instruction.setMetadata("jvav.class_family", llvm::MDNode::get(context, llvm::ConstantAsMetadata::get(tag)));
    }

    void infer_class_placement(llvm::Module& module);

    inline void mark_count_layout(llvm::LoadInst& load, bool side) {
        auto& context = load.getContext();
        auto* tag = llvm::ConstantInt::get(llvm::Type::getInt1Ty(context), side);
        load.setMetadata("jvav.count_layout", llvm::MDNode::get(context, llvm::ConstantAsMetadata::get(tag)));
    }

    // A side handle is one byte before its aligned data. The byte is never
    // read and may overlap a previous slot. Keep the natural offsets of all
    // fields so escape analysis can still substitute a bare payload.
    inline bool use_side_counts(const llvm::DataLayout& layout, llvm::StructType* payload, std::size_t references) {
        const auto bytes = layout.getTypeAllocSize(payload).getFixedValue();
        if (references < 2 || references > 8 || bytes > 128 || bytes % 8 || layout.getABITypeAlign(payload).value() != 8) return false;
        auto* packed = llvm::StructType::get(payload->getContext(), payload->elements(), true);
        return layout.getTypeAllocSize(packed) == layout.getTypeAllocSize(payload);
    }
}
