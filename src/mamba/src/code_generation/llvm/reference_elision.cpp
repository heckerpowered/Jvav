#include <code_generation/llvm/reference_elision.h>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/Mem2Reg.h>

namespace mamba::codegen {
    namespace {
        // Do not follow aliases, transfers to another function or stores of the
        // handle. Field loads and stores leave ownership of the receiver intact.
        bool local_uses(llvm::CallInst& owner, llvm::Function* retain, llvm::Function* release) {
            bool copied = false;
            for (auto* user : owner.users()) {
                if (auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
                    for (auto* access : field->users()) {
                        if (llvm::isa<llvm::LoadInst>(access)) continue;
                        auto* store = llvm::dyn_cast<llvm::StoreInst>(access);
                        if (!store || store->getValueOperand() == field) return false;
                    }
                    continue;
                }
                auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                if (!call || call->arg_size() != 1 || call->getArgOperand(0) != &owner) return false;
                if (call->getCalledFunction() == retain) copied = true;
                else if (call->getCalledFunction() != release) return false;
            }
            return copied;
        }

        // A class result contributes one strong reference. Track only copies
        // of this SSA value, never the object's total reference count. Every
        // edge into a join (including a loop back edge) must agree on depth.
        void elide_copies(llvm::CallInst& owner, llvm::Function* retain, llvm::Function* release) {
            if (!local_uses(owner, retain, release)) return;
            llvm::SmallVector<llvm::CallInst*> redundant;
            llvm::DenseMap<llvm::BasicBlock*, unsigned> incoming;
            auto* entry = &owner.getFunction()->getEntryBlock();
            llvm::SmallVector<llvm::BasicBlock*> pending{ entry };
            incoming[entry] = 0;
            while (!pending.empty()) {
                auto* block = pending.pop_back_val();
                auto depth = incoming.lookup(block);
                for (auto& instruction : *block) {
                    if (&instruction == &owner) {
                        if (depth) return;
                        depth = 1;
                        continue;
                    }
                    auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
                    if (!call || call->arg_size() != 1 || call->getArgOperand(0) != &owner) continue;
                    if (!depth) return;
                    if (call->getCalledFunction() == retain) {
                        ++depth;
                    } else {
                        // Preserve the last release, even on early returns.
                        --depth;
                        if (!depth) continue;
                    }
                    redundant.push_back(call);
                }
                if (llvm::isa<llvm::ReturnInst>(block->getTerminator()) && depth) return;
                for (auto* next : llvm::successors(block)) {
                    const auto [it, inserted] = incoming.try_emplace(next, depth);
                    if (inserted) pending.push_back(next);
                    else if (it->second != depth) return;
                }
            }
            for (auto* call : redundant) call->eraseFromParent();
        }
    }

    void elide_local_references(llvm::Module& module, llvm::FunctionAnalysisManager& analyses) {
        auto* retain = module.getFunction("std.detail.native.retain");
        auto* release = module.getFunction("std.detail.native.release");
        if (!retain || !release) return;
        llvm::FunctionPassManager promote;
        promote.addPass(llvm::PromotePass());
        for (auto& function : module) {
            if (function.isDeclaration() || function.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                function.hasFnAttribute("jvav.crypto_primitive")) continue;
            llvm::SmallVector<llvm::CallInst*> owners;
            for (auto& instruction : llvm::instructions(function)) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
                auto* callee = call ? call->getCalledFunction() : nullptr;
                if (callee && callee->hasFnAttribute("jvav.returns_owned_class")) owners.push_back(call);
            }
            if (owners.empty()) continue;
            // Promote the slots left by language-level inlining before LLVM
            // expands the runtime calls into individual counter operations.
            promote.run(function, analyses);
            for (auto* owner : owners) elide_copies(*owner, retain, release);
            analyses.invalidate(function, llvm::PreservedAnalyses::none());
        }
    }
}
