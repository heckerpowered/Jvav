#include <code_generation/llvm/emitter.h>

#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallVector.h>

namespace mamba::codegen {
    namespace {
        bool reads_slot(llvm::Value* value, llvm::Value* slot, llvm::Instruction* before) {
            auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
            return load && load->isSimple() && load->getPointerOperand() == slot && load->getNextNode() == before;
        }

        // At a match, try or fallback join, an arm may already have constructed
        // its result in the caller's slot. Only store on the remaining paths.
        void forward_join(llvm::StoreInst& store, llvm::PHINode& result) {
            if (!result.hasOneUse() || result.getNextNode() != &store) return;
            auto* slot = store.getPointerOperand();
            auto* local = llvm::dyn_cast<llvm::AllocaInst>(slot);
            const bool available_on_entry = llvm::isa<llvm::Argument>(slot) || (local && local->isStaticAlloca());
            llvm::SmallVector<llvm::LoadInst*> unused;
            for (unsigned i = 0; i < result.getNumIncomingValues(); ++i) {
                auto* branch = llvm::dyn_cast<llvm::BranchInst>(result.getIncomingBlock(i)->getTerminator());
                if (!branch || !branch->isUnconditional()) return;
                auto* value = result.getIncomingValue(i);
                if (reads_slot(value, slot, branch)) unused.push_back(llvm::cast<llvm::LoadInst>(value));
                else if (!available_on_entry) return;
            }
            if (unused.empty()) return;
            for (unsigned i = 0; i < result.getNumIncomingValues(); ++i) {
                auto* end = result.getIncomingBlock(i)->getTerminator();
                auto* value = result.getIncomingValue(i);
                if (!reads_slot(value, slot, end)) llvm::IRBuilder<>(end).CreateAlignedStore(value, slot, store.getAlign());
            }
            store.eraseFromParent();
            result.eraseFromParent();
            for (auto* value : unused)
                if (value->use_empty()) value->eraseFromParent();
        }

        void remove_writebacks(llvm::Function& function) {
            llvm::SmallVector<llvm::StoreInst*> stores;
            for (auto& block : function) {
                for (auto& op : llvm::make_early_inc_range(block)) {
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&op)) {
                        if (store->isSimple() && store->getValueOperand()->getType()->isAggregateType()) stores.push_back(store);
                    } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) {
                        // The compiler-generated construct_at only relocates
                        // its indirect argument. Argument evaluation stays put.
                        auto* target = call->getCalledFunction();
                        if (target && target->hasFnAttribute("jvav.relocate") && !target->isInterposable() &&
                            call->getType()->isVoidTy() && call->arg_size() == 3 &&
                            call->getArgOperand(1) == call->getArgOperand(2) && !call->hasOperandBundles() && !call->isMustTailCall())
                            call->eraseFromParent();
                    }
                }
            }
            for (auto* store : stores) {
                auto* value = store->getValueOperand();
                if (reads_slot(value, store->getPointerOperand(), store)) {
                    store->eraseFromParent();
                    if (value->use_empty()) llvm::cast<llvm::LoadInst>(value)->eraseFromParent();
                } else if (auto* result = llvm::dyn_cast<llvm::PHINode>(value)) forward_join(*store, *result);
            }
        }

        bool eligible(const llvm::Function& function) {
            return !function.isDeclaration() && !function.getSubprogram() && !function.hasFnAttribute(llvm::Attribute::OptimizeNone) &&
                !function.hasFnAttribute("jvav.crypto_primitive");
        }

    }

    void forward_result_storage(llvm::Module& module) {
        for (auto& function : module)
            if (eligible(function)) remove_writebacks(function);
    }
}
