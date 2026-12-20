#include <code_generation/llvm/loop_specialization.h>
#include <code_analysis/compilation.h>

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>

namespace mamba::codegen {
    namespace {
        bool branches_on(llvm::Instruction* end, llvm::Value* condition) {
#if LLVM_VERSION_MAJOR >= 23
            auto* branch = llvm::dyn_cast<llvm::CondBrInst>(end);
            return branch && branch->getCondition() == condition;
#else
            auto* branch = llvm::dyn_cast<llvm::BranchInst>(end);
            return branch && branch->isConditional() && branch->getCondition() == condition;
#endif
        }

        // Accept only a single induction variable, a signed exclusive upper
        // bound and a body containing just the retained receiver and scalar call.
        // A checked call must advance on success. Keep its failure edge intact.
        llvm::PHINode* consecutive_loop(llvm::CallInst& call, llvm::Function* factory, llvm::Function* retain) {
            auto* body = call.getParent();
            auto* header = body->getSinglePredecessor();
            auto* receiver = llvm::dyn_cast<llvm::CallInst>(call.getArgOperand(0));
            auto* index = llvm::dyn_cast<llvm::PHINode>(call.getArgOperand(1));
            if (!receiver || receiver->getCalledFunction() != factory || !header || !index) return nullptr;
            if (index->getParent() != header || index->getNumIncomingValues() != 2 || &header->front() != index) return nullptr;
            auto* test = llvm::dyn_cast<llvm::ICmpInst>(index->getNextNode());
            if (!test || test->getPredicate() != llvm::ICmpInst::ICMP_SLT || test->getOperand(0) != index ||
                test->getNextNode() != header->getTerminator() || !branches_on(header->getTerminator(), test) ||
                header->getTerminator()->getSuccessor(0) != body) return nullptr;
            auto* copy = llvm::dyn_cast<llvm::CallInst>(&body->front());
            if (!copy || copy->getCalledFunction() != retain || copy->arg_size() != 1 || copy->getArgOperand(0) != receiver ||
                copy->getNextNode() != &call || call.getNextNode() != body->getTerminator()) return nullptr;
            if (call.use_empty()) {
                if (!body->getSingleSuccessor()) return nullptr;
            } else if (!call.hasOneUse() || !branches_on(body->getTerminator(), &call)) return nullptr;
            auto* latch = body->getTerminator()->getSuccessor(0);
            while (latch->size() == 1 && latch->getSinglePredecessor() && latch->getSingleSuccessor())
                latch = latch->getSingleSuccessor();
            if (!latch->getSinglePredecessor() || latch->getSingleSuccessor() != header || latch->size() != 2) return nullptr;
            auto* step = llvm::dyn_cast<llvm::BinaryOperator>(&latch->front());
            if (!step || step->getOpcode() != llvm::Instruction::Add || step->getOperand(0) != index ||
                step->getOperand(1) != llvm::ConstantInt::get(index->getType(), 1) ||
                index->getIncomingValueForBlock(latch) != step) return nullptr;
            return index;
        }

        // A batch consumes a prefix of [index, limit). Declining the batch
        // runs the original call, including its exact failure and cleanup edges.
        void insert_batch(llvm::CallInst& call, llvm::PHINode& index, llvm::Function& hook) {
            auto* header = index.getParent();
            auto* scalar = call.getParent();
            auto* limit = llvm::cast<llvm::ICmpInst>(index.getNextNode())->getOperand(1);
            auto* batch = llvm::BasicBlock::Create(call.getContext(), "loop.batch", call.getFunction(), scalar);
            header->getTerminator()->setSuccessor(0, batch);
            llvm::IRBuilder<> b(batch);
            auto* receiver = call.getArgOperand(0);
            auto* copy = llvm::cast<llvm::CallInst>(&scalar->front());
            b.CreateCall(copy->getCalledFunction(), { receiver });
            auto* next = b.CreateCall(&hook, { receiver, &index, limit });
            next->setAttributes(hook.getAttributes());
            // An invalid result cannot be retried after observable effects.
            auto* valid = llvm::BasicBlock::Create(call.getContext(), "loop.resume", call.getFunction(), scalar);
            auto* invalid = llvm::BasicBlock::Create(call.getContext(), "loop.invalid", call.getFunction(), scalar);
            b.CreateCondBr(b.CreateAnd(b.CreateICmpSGE(next, &index), b.CreateICmpSLE(next, limit)), valid, invalid);
            b.SetInsertPoint(invalid);
            b.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
            b.CreateUnreachable();
            b.SetInsertPoint(valid);
            index.addIncoming(next, valid);
            b.CreateCondBr(b.CreateICmpEQ(next, &index), scalar, header);
        }

        void promote_locals(llvm::Function& function) {
            llvm::SmallVector<llvm::AllocaInst*> slots;
            for (auto& instruction : function.getEntryBlock()) {
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
                if (slot && llvm::isAllocaPromotable(slot)) slots.push_back(slot);
            }
            llvm::DominatorTree tree(function);
            llvm::PromoteMemToReg(slots, tree);
        }
    }

    void specialize_counted_loops(llvm::Module& module, const compilation_context& compilation) {
        auto* retain = module.getFunction("std.detail.native.retain");
        if (!retain) return;
        llvm::SmallPtrSet<llvm::Function*, 8> promoted;
        for (const auto& rule : compilation.loop_specializations) {
            auto* target = module.getFunction(compilation.runtime_name(rule.operation, 0));
            auto* factory = module.getFunction(compilation.runtime_name(rule.factory, 0));
            auto* hook = module.getFunction(compilation.runtime_name(rule.batch, 0));
            if (!target || target->isDeclaration() || !factory || !hook || hook->isDeclaration()) continue;
            llvm::SmallVector<llvm::CallInst*> calls;
            for (auto* user : target->users()) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                if (!call || call->getCalledFunction() != target || call->arg_size() != 2) continue;
                auto* fn = call->getFunction();
                if (fn == hook || fn->hasFnAttribute(llvm::Attribute::OptimizeNone) || fn->hasFnAttribute("jvav.crypto_primitive")) continue;
                calls.push_back(call);
            }
            for (auto* call : calls) {
                if (promoted.insert(call->getFunction()).second) promote_locals(*call->getFunction());
                if (auto* index = consecutive_loop(*call, factory, retain)) insert_batch(*call, *index, *hook);
            }
        }
    }
}
