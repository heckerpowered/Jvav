#pragma once

#include <llvm/ADT/SetVector.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/IntrinsicInst.h>

namespace mamba::codegen {
    // A connected set of private arrays and the objects their slots can hold.
    // Nothing is rewritten until escape analysis accepts every source and use.
    class class_arrays {
        struct row {
            llvm::Value* storage;
            unsigned length;
            llvm::SmallVector<llvm::Value*> initial;
            llvm::SmallVector<llvm::Instruction*> addresses;
            llvm::SmallVector<llvm::CallInst*> lengths;
            llvm::SmallVector<llvm::CallInst*> guards;
            llvm::SmallVector<llvm::CallInst*> drops;
            llvm::SmallVector<llvm::MemSetInst*> zeroes;
            llvm::CallInst* payload = nullptr;
        };

        llvm::SmallSetVector<llvm::Value*, 8> arrays;
        llvm::SmallVector<row, 2> rows;
        llvm::SmallVector<llvm::StoreInst*> stores;
        llvm::SmallVector<llvm::CallInst*> operations;
        unsigned mutable_slots = 0;

        bool add_address(row& array, llvm::Instruction& address);
        bool add_fixed(llvm::AllocaInst& storage);
        bool add_dynamic(llvm::CallInst& storage);
        unsigned count_bytes() const;
        unsigned live_bound() const;
        bool follow_slot(llvm::Value* slot);

    public:
        llvm::SmallSetVector<llvm::CallInst*, 8> objects;
        llvm::SmallSetVector<llvm::LoadInst*, 8> loads;

        bool collect(llvm::CallInst& first);
        bool plan_destruction();
        unsigned table_bytes(bool finalizable) const;
        // Loop allocations reuse identities after the last private drop.
        llvm::StructType* batch_type(llvm::Type* cell) const;
        void lower_batch(llvm::Instruction& pool, llvm::StructType& shape, llvm::Function* destructor, llvm::function_ref<void(llvm::Instruction&, llvm::Value*)> replace);
        void lower(llvm::AllocaInst& pool, llvm::Function* destructor, llvm::function_ref<void(llvm::LoadInst&, llvm::Value*)> replace);
    };
}
