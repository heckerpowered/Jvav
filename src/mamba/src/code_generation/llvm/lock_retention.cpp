#include <code_generation/llvm/lock_retention.h>
#include <code_analysis/parser/syntax_tree.h>

#include <llvm/ADT/SmallVector.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Scalar/EarlyCSE.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>
#include <llvm/Transforms/Utils/Mem2Reg.h>

#include <optional>

namespace mamba::codegen {
    namespace {
        constexpr auto mutex_operation = "jvav.mutex";

        bool eligible(const llvm::Function& function) {
            return !function.isDeclaration() && !function.hasFnAttribute(llvm::Attribute::OptimizeNone) &&
                !function.hasFnAttribute("jvav.crypto_primitive");
        }

        bool is_branch(const llvm::Instruction* terminator) {
#if LLVM_VERSION_MAJOR >= 23
            return llvm::isa<llvm::UncondBrInst, llvm::CondBrInst>(terminator);
#else
            return llvm::isa<llvm::BranchInst>(terminator);
#endif
        }

        bool releases_lock(const llvm::StoreInst& store) {
            const auto* value = llvm::dyn_cast<llvm::ConstantInt>(store.getValueOperand());
            return value && value->getType()->isIntegerTy(32) && value->isZero() &&
                !store.isVolatile() && store.getOrdering() == llvm::AtomicOrdering::Release &&
                store.getSyncScopeID() == llvm::SyncScope::System;
        }

        bool takes_lock(const llvm::AtomicRMWInst& exchange) {
            const auto* value = llvm::dyn_cast<llvm::ConstantInt>(exchange.getValOperand());
            return value && value->getType()->isIntegerTy(32) && value->isOne() &&
                exchange.getOperation() == llvm::AtomicRMWInst::Xchg && !exchange.isVolatile() &&
                exchange.getOrdering() == llvm::AtomicOrdering::Acquire &&
                exchange.getSyncScopeID() == llvm::SyncScope::System;
        }

        bool has_lock_sequence(llvm::Function& function) {
            unsigned acquisitions = 0;
            bool release = false;
            for (auto& op : llvm::instructions(function)) {
                if (auto* exchange = llvm::dyn_cast<llvm::AtomicRMWInst>(&op)) {
                    if (takes_lock(*exchange)) ++acquisitions;
                } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&op)) {
                    if (releases_lock(*store)) release = true;
                }
                if (acquisitions >= 2 && release) return true;
            }
            return false;
        }

        // An earlier spin may carry induction variables from an outer loop.
        // Only the spin that we remove must be free of PHIs.
        llvm::AtomicRMWInst* spin_exchange(llvm::BasicBlock& loop) {
            auto* first = &loop.front();
            while (llvm::isa<llvm::PHINode>(first)) first = first->getNextNode();
            return llvm::dyn_cast<llvm::AtomicRMWInst>(first);
        }

        // Match the entire retry loop. A try-lock, a wait callback, a ticket
        // check or any other use of the old word rules out this transformation.
        llvm::BasicBlock* acquired_successor(llvm::AtomicRMWInst* exchange) {
            if (!exchange || !takes_lock(*exchange) || !exchange->hasOneUse()) return nullptr;
            auto* loop = exchange->getParent();
            auto* test = llvm::dyn_cast<llvm::ICmpInst>(exchange->getNextNode());
            if (!test || !test->isEquality() || !test->hasOneUse() || test->getOperand(0) != exchange) return nullptr;
            if (test->getNextNode() != loop->getTerminator()) return nullptr;
            auto* expected = llvm::dyn_cast<llvm::ConstantInt>(test->getOperand(1));
            if (!expected || !expected->isZero()) return nullptr;
#if LLVM_VERSION_MAJOR >= 23
            auto* branch = llvm::dyn_cast<llvm::CondBrInst>(loop->getTerminator());
            if (!branch || branch->getCondition() != test) return nullptr;
#else
            auto* branch = llvm::dyn_cast<llvm::BranchInst>(loop->getTerminator());
            if (!branch || !branch->isConditional() || branch->getCondition() != test) return nullptr;
#endif
            const unsigned success = test->getPredicate() == llvm::ICmpInst::ICMP_EQ ? 0 : 1;
            if (branch->getSuccessor(1 - success) != loop || branch->getSuccessor(success) == loop) return nullptr;
            return branch->getSuccessor(success);
        }

        // Require an earlier acquisition in this iteration. In particular a
        // release followed by a retry inside an indefinite loop must not turn
        // into a single acquisition outside the loop.
        bool acquired_in_iteration(llvm::StoreInst& release, const llvm::DominatorTree& dominators) {
            for (auto* node = dominators.getNode(release.getParent()); node; node = node->getIDom()) {
                auto* block = node->getBlock();
                auto* exchange = spin_exchange(*block);
                if (acquired_successor(exchange))
                    return exchange->getPointerOperand() == release.getPointerOperand() && exchange->getMetadata(mutex_operation);
                for (auto* pred : llvm::predecessors(block))
                    if (dominators.dominates(block, pred)) return false;
            }
            return false;
        }

        // Without an ownership contract, accept a private word only when the
        // preceding successful spin is the sole entry to this critical section
        // and the word cannot escape or be changed by another operation in it.
        bool acquired_locally(llvm::StoreInst& release) {
            auto* word = llvm::dyn_cast<llvm::GlobalVariable>(release.getPointerOperand());
            if (!word || !word->hasLocalLinkage() || !word->getValueType()->isIntegerTy(32)) return false;
            auto* block = release.getParent();
            auto* before = block->getSinglePredecessor();
            if (!before) return false;
            auto* exchange = spin_exchange(*before);
            if (acquired_successor(exchange) != block || exchange->getPointerOperand() != word) return false;
            for (auto* user : word->users()) {
                auto* op = llvm::dyn_cast<llvm::Instruction>(user);
                if (!op || op->getFunction() != release.getFunction()) return false;
                if (op == &release) continue;
                if (op->getParent() == block) return false;
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(op)) {
                    if (!releases_lock(*store)) return false;
                } else {
                    auto* spin = spin_exchange(*op->getParent());
                    if (spin != op || !acquired_successor(spin)) return false;
                }
            }
            return true;
        }

        struct lock_pair {
            llvm::StoreInst* release;
            unsigned relock_edge;
            llvm::BasicBlock* spin;
            llvm::BasicBlock* acquired;
        };

        void retain(const lock_pair& pair) {
            auto* from = pair.release->getParent();
            auto* branch = from->getTerminator();
            if (branch->getNumSuccessors() == 1) {
                pair.release->eraseFromParent();
            } else {
                // A short-circuit failure still owes the original unlock.
                const unsigned exit = 1 - pair.relock_edge;
                auto* next = branch->getSuccessor(exit);
                auto* unlock = llvm::BasicBlock::Create(from->getContext(), "unlock", from->getParent(), next);
                branch->setSuccessor(exit, unlock);
                next->replacePhiUsesWith(from, unlock);
                pair.release->moveBefore(*unlock, unlock->end());
                llvm::IRBuilder<>(unlock).CreateBr(next);
            }

            // Keep the block so PHIs in the acquired successor retain their
            // incoming edge. No instruction in the retry loop has outside uses.
            while (!pair.spin->empty()) pair.spin->back().eraseFromParent();
            llvm::IRBuilder<>(pair.spin).CreateBr(pair.acquired);
        }

        void collect_pairs(llvm::Function& function, llvm::SmallVectorImpl<lock_pair>& pairs) {
            std::optional<llvm::DominatorTree> dominators;
            for (auto& from : function) {
                auto* branch = from.getTerminator();
                if (!is_branch(branch)) continue;
                auto* release = llvm::dyn_cast_or_null<llvm::StoreInst>(branch->getPrevNode());
                if (!release || !releases_lock(*release)) continue;
                if (llvm::isa<llvm::UndefValue>(release->getPointerOperand())) continue;
                for (unsigned edge = 0; edge < branch->getNumSuccessors(); ++edge) {
                    auto* spin = branch->getSuccessor(edge);
                    // Loop simplification may insert an empty preheader on
                    // the successful edge of a short-circuit expression.
                    if (spin->size() == 1 && spin->getSinglePredecessor() == &from &&
                        is_branch(spin->getTerminator()) && spin->getSingleSuccessor())
                        spin = spin->getSingleSuccessor();
                    if (spin == &from || !spin->hasNPredecessors(2) || spin->hasAddressTaken()) continue;
                    auto* exchange = llvm::dyn_cast<llvm::AtomicRMWInst>(&spin->front());
                    auto* acquired = acquired_successor(exchange);
                    if (!acquired || acquired == &from) continue;
                    if (exchange->getPointerOperand() != release->getPointerOperand()) continue;
                    if (release->getMetadata(mutex_operation) && exchange->getMetadata(mutex_operation)) {
                        if (!dominators) dominators.emplace(function);
                        if (!acquired_in_iteration(*release, *dominators)) continue;
                    } else if (!acquired_locally(*release)) {
                        continue;
                    }
                    pairs.push_back({release, edge, spin, acquired});
                    break;
                }
            }
        }
    }

    // Preserve the ownership effect through inlining without relying on the
    // function name. Multiple atomic operations make the association ambiguous.
    void mark_mutex_operations(llvm::Function& function, const function_contracts& contracts) {
        const auto& clauses = contracts.ownership;
        const bool acquire = clauses.size() == 1 && clauses.front().effect == ownership_effect::acquire;
        const bool release = clauses.size() == 2 && clauses.front().parameter == clauses.back().parameter &&
            (clauses.front().effect == ownership_effect::require || clauses.front().effect == ownership_effect::unsafe_require) &&
            clauses.back().effect == ownership_effect::release;
        if (!acquire && !release) return;
        llvm::Instruction* atomic = nullptr;
        for (auto& instruction : llvm::instructions(function)) {
            if (!instruction.isAtomic()) continue;
            if (atomic) return;
            atomic = &instruction;
        }
        if (!atomic) return;
        if (acquire && !llvm::isa<llvm::AtomicRMWInst>(atomic)) return;
        if (release && !llvm::isa<llvm::StoreInst>(atomic)) return;
        atomic->setMetadata(mutex_operation, llvm::MDNode::get(function.getContext(), {}));
    }

    // Without LLVM's default pipeline, explicit inline expansion leaves a
    // separate stack slot per parameter and empty blocks on the retry edge.
    // Only normalize functions that could contain a pair of critical sections.
    void canonicalize_lock_operations(llvm::Module& module, llvm::FunctionAnalysisManager& analyses) {
        llvm::FunctionPassManager canonicalize;
        canonicalize.addPass(llvm::PromotePass());
        canonicalize.addPass(llvm::EarlyCSEPass());
        canonicalize.addPass(llvm::SimplifyCFGPass());
        for (auto& function : module) {
            if (eligible(function) && has_lock_sequence(function)) canonicalize.run(function, analyses);
        }
    }

    void retain_adjacent_locks(llvm::Module& module) {
        llvm::SmallVector<lock_pair, 4> pairs;
        for (auto& function : module) {
            if (!eligible(function)) continue;
            pairs.clear();
            collect_pairs(function, pairs);
            for (const auto& pair : pairs) retain(pair);
        }
    }
}
