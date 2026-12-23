#include <code_generation/llvm/reference_elision.h>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/Mem2Reg.h>

namespace mamba::codegen {
    namespace {
        // Do not follow aliases, transfers to another function or stores of the
        // handle. Field loads and stores leave ownership of the receiver intact.
        bool local_uses(llvm::Instruction& owner, llvm::Function* retain, llvm::Function* release) {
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

        bool counter(llvm::Instruction* op, llvm::Function* helper, llvm::Value* value) {
            auto* call = llvm::dyn_cast_or_null<llvm::CallInst>(op);
            return call && call->getCalledFunction() == helper && call->arg_size() == 1 && call->getArgOperand(0) == value;
        }

        bool scalar_field_write(llvm::StoreInst& store) {
            auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(store.getPointerOperand());
            if (!field || !field->getSourceElementType()->isStructTy() || !field->hasAllConstantIndices()) return false;
            auto* type = store.getValueOperand()->getType();
            return store.isSimple() && field->getResultElementType() == type && (type->isIntegerTy() || type->isFloatingPointTy());
        }

        // A promoted, disarmed local can come back around a loop through
        // several phis. A single non-null incoming owner rules out this proof.
        bool always_null(llvm::Value* value) {
            llvm::SmallVector<llvm::Value*> pending{ value };
            llvm::SmallPtrSet<llvm::Value*, 8> seen;
            bool initialized = false;
            while (!pending.empty()) {
                auto* next = pending.pop_back_val();
                if (llvm::isa<llvm::ConstantPointerNull>(next)) {
                    initialized = true;
                    continue;
                }
                auto* phi = llvm::dyn_cast<llvm::PHINode>(next);
                if (!phi || seen.size() >= 32) return false;
                if (!seen.insert(phi).second) continue;
                for (auto& input : phi->incoming_values()) pending.push_back(input.get());
            }
            return initialized;
        }

        // Indexing may call other small accessors for bounds checks. Only
        // accept visible bodies with writes confined to their own stack slots.
        bool reads_only(llvm::Function* function, unsigned& budget) {
            if (!function || function->isInterposable()) return false;
            if (function->isDeclaration()) return function->getIntrinsicID() == llvm::Intrinsic::trap;
            for (auto& op : llvm::instructions(function)) {
                if (!budget) return false;
                --budget;
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) {
                    if (!reads_only(call->getCalledFunction(), budget)) return false;
                } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&op)) {
                    if (!store->isSimple() || !llvm::isa<llvm::AllocaInst>(store->getPointerOperand())) return false;
                } else if (llvm::isa<llvm::CallBase>(op) || op.mayHaveSideEffects()) return false;
            }
            return true;
        }

        struct reference_operations {
            llvm::Function* retain;
            llvm::Function* release;

            // Match the complete owning write. The displaced class has no
            // children or finalizer, so its release cannot re-enter the store.
            llvm::Instruction* match_leaf_replacement(llvm::Instruction* op, llvm::Value* receiver, llvm::Value* replacement) const {
                auto* prior = llvm::dyn_cast_or_null<llvm::LoadInst>(op);
                if (!prior || !prior->isSimple() || !prior->getType()->isPointerTy()) return nullptr;
                auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(prior->getPointerOperand());
                if (!field || (receiver && field->getPointerOperand() != receiver)) return nullptr;
                auto* acquire = prior->getNextNode();
                auto* write = llvm::dyn_cast_or_null<llvm::StoreInst>(acquire->getNextNode());
                if (!write || !write->isSimple() || !write->getMetadata(leaf_field_replacement) || write->getPointerOperand() != field) return nullptr;
                auto* value = write->getValueOperand();
                if ((replacement && value != replacement) || !counter(acquire, retain, value)) return nullptr;
                auto* drop = write->getNextNode();
                return counter(drop, release, prior) ? drop : nullptr;
            }

            void fold_assignment(llvm::LoadInst& value) const {
                auto* temporary = value.getNextNode();
                if (!counter(temporary, retain, &value)) return;
                auto* drop = match_leaf_replacement(temporary->getNextNode(), nullptr, &value);
                if (!drop || !counter(drop->getNextNode(), release, &value)) return;
                // Keep the field's own retain before publishing the new value.
                drop->getNextNode()->eraseFromParent();
                temporary->eraseFromParent();
            }

            // Each iteration must discharge its own borrow. Re-entering an
            // unfinished block, leaving the function or exhausting the search
            // budget keeps the original protection.
            bool protected_until(llvm::Instruction* start, llvm::LoadInst& owner, llvm::CallInst* end, llvm::DenseMap<llvm::BasicBlock*, bool>& visited, unsigned& budget) const {
                auto* block = start->getParent();
                auto [position, inserted] = visited.try_emplace(block, false);
                if (!inserted) return position->second;
                for (auto* op = start; op; op = op->getNextNode()) {
                    if (!budget) return false;
                    --budget;
                    if (op == end) {
                        visited[block] = true;
                        return true;
                    }
                    if (auto* drop = match_leaf_replacement(op, &owner, nullptr)) {
                        // The receiver owns a field and thus cannot itself be
                        // the childless object destroyed by this replacement.
                        op = drop;
                    } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(op)) {
                        auto* target = call->getCalledFunction();
                        if (target == release && call->arg_size() == 1 && always_null(call->getArgOperand(0))) continue;
                        if (!target || !target->hasFnAttribute("jvav.reference_result") || !reads_only(target, budget)) return false;
                    } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(op)) {
                        if (!scalar_field_write(*store)) return false;
                    } else if (llvm::isa<llvm::CallBase>(op) || op->mayHaveSideEffects()) return false;
                }
                if (llvm::succ_empty(block)) return false;
                for (auto* next : llvm::successors(block))
                    if (!protected_until(&next->front(), owner, end, visited, budget)) return false;
                visited[block] = true;
                return true;
            }

            void borrow(llvm::LoadInst& owner) const {
                auto* acquire = owner.getNextNode();
                if (!counter(acquire, retain, &owner) || !local_uses(owner, retain, release)) return;
                llvm::CallInst* end = nullptr;
                for (auto* user : owner.users()) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                    if (!call || call == acquire) continue;
                    if (end || call->getCalledFunction() != release) return;
                    end = call;
                }
                if (!end) return;
                llvm::DenseMap<llvm::BasicBlock*, bool> visited;
                unsigned budget = 256;
                if (!protected_until(acquire->getNextNode(), owner, end, visited, budget)) return;
                // A back edge after the release must not reach the release
                // again without also executing the matching retain.
                for (const auto& [block, complete] : visited) {
                    if (block == acquire->getParent()) continue;
                    for (auto* pred : llvm::predecessors(block))
                        if (pred == end->getParent() || !visited.contains(pred)) return;
                }
                end->eraseFromParent();
                acquire->eraseFromParent();
            }
        };

        bool inlineable_accessor(llvm::Function* target) {
            return target && !target->isDeclaration() && !target->hasFnAttribute(llvm::Attribute::NoInline) &&
                !target->hasFnAttribute(llvm::Attribute::OptimizeNone) && !target->hasFnAttribute("jvav.crypto_primitive");
        }

        // Expose small checked accessors while the ARC operations are still
        // recognizable. Limit expansion to indexed loops over class arguments.
        bool expand_accessors(llvm::Function& function, llvm::LoopInfo& loops) {
            llvm::SmallVector<llvm::WeakTrackingVH> calls;
            unsigned budget = 320;
            bool indexed = false;
            for (auto& op : llvm::instructions(function)) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                if (!call || call->isNoInline() || call->arg_empty() || !loops.getLoopFor(call->getParent())) continue;
                auto* receiver = llvm::dyn_cast<llvm::Argument>(call->getArgOperand(0));
                auto* target = call->getCalledFunction();
                if (!receiver || !receiver->getType()->isPointerTy() || !inlineable_accessor(target)) continue;
                auto remaining = budget;
                if (!reads_only(target, remaining)) continue;
                if (!llvm::any_of(llvm::instructions(target), [](const auto& inst) { return inst.getMetadata(finalizable_field); })) continue;
                budget = remaining;
                indexed |= target->hasFnAttribute("jvav.reference_result");
                calls.push_back(call);
            }
            if (!indexed) return false;
            bool changed = false;
            while (!calls.empty()) {
                auto site = calls.pop_back_val();
                auto* call = llvm::dyn_cast_or_null<llvm::CallInst>(site);
                if (!call || call->isNoInline() || !inlineable_accessor(call->getCalledFunction())) continue;
                llvm::InlineFunctionInfo info;
                if (!llvm::InlineFunction(*call, info).isSuccess()) continue;
                changed = true;
                for (auto* nested : info.InlinedCallSites) calls.push_back(nested);
            }
            return changed;
        }

        bool plain_class_field(llvm::Value* address) {
            auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(address);
            return field && field->getMetadata(plain_field);
        }

        // A finalizable class and a plain class cannot be the same allocation.
        // All levels of an inheritance hierarchy use the finalizable layout.
        // Reject unknown effects, including writes through raw pointers and
        // releases that could run user code or destroy the receiver.
        void hoist_receiver_fields(llvm::Loop& loop, const reference_operations& arc) {
            auto* preheader = loop.getLoopPreheader();
            if (!preheader) return;
            llvm::SmallVector<llvm::LoadInst*> reads;
            for (auto* block : loop.blocks()) {
                for (auto* op = &block->front(); op; op = op->getNextNode()) {
                    if (auto* drop = arc.match_leaf_replacement(op, nullptr, nullptr)) {
                        if (!plain_class_field(llvm::cast<llvm::LoadInst>(op)->getPointerOperand())) return;
                        op = drop;
                    } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(op)) {
                        if (call->getCalledFunction() == arc.release && call->arg_size() == 1 && always_null(call->getArgOperand(0))) continue;
                        return;
                    } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(op)) {
                        if (!scalar_field_write(*store) || !plain_class_field(store->getPointerOperand())) return;
                    } else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(op)) {
                        if (!load->isSimple()) return;
                        auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(load->getPointerOperand());
                        if (field && field->getMetadata(finalizable_field) && llvm::isa<llvm::Argument>(field->getPointerOperand()) &&
                            field->hasAllConstantIndices() && field->getResultElementType() == load->getType()) reads.push_back(load);
                    } else if (llvm::isa<llvm::CallBase>(op) || op->mayHaveSideEffects()) return;
                }
            }

            // A load in the header establishes that the entire receiver is
            // addressable even on an empty traversal. Never speculate access
            // to an argument only used conditionally inside the loop.
            llvm::DenseMap<llvm::Value*, llvm::Type*> accessed;
            for (auto* load : reads) {
                if (load->getParent() != loop.getHeader()) continue;
                auto* field = llvm::cast<llvm::GetElementPtrInst>(load->getPointerOperand());
                accessed[field->getPointerOperand()] = field->getSourceElementType();
            }
            auto insert = preheader->getTerminator()->getIterator();
            for (auto* load : reads) {
                auto* field = llvm::cast<llvm::GetElementPtrInst>(load->getPointerOperand());
                if (accessed.lookup(field->getPointerOperand()) != field->getSourceElementType()) continue;
                if (loop.contains(field)) field->moveBefore(*preheader, insert);
                load->moveBefore(*preheader, insert);
            }
        }
    }

    void elide_local_references(llvm::Module& module, llvm::FunctionAnalysisManager& analyses, bool optimize_loops) {
        auto* retain = module.getFunction("std.detail.native.retain");
        auto* release = module.getFunction("std.detail.native.release");
        if (!retain || !release) return;
        llvm::FunctionPassManager promote;
        promote.addPass(llvm::PromotePass());
        for (auto& function : module) {
            if (function.isDeclaration() || function.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                function.hasFnAttribute("jvav.crypto_primitive")) continue;
            llvm::SmallVector<llvm::CallInst*> owners;
            bool has_slots = false;
            for (auto& instruction : llvm::instructions(function)) {
                if (llvm::isa<llvm::LoadInst>(instruction) && instruction.getMetadata(class_handle_load)) has_slots = true;
                auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
                auto* callee = call ? call->getCalledFunction() : nullptr;
                if (callee && callee->hasFnAttribute("jvav.returns_owned_class")) owners.push_back(call);
            }
            if (owners.empty() && !has_slots) continue;
            // Promote the slots left by language-level inlining before LLVM
            // expands the runtime calls into individual counter operations.
            promote.run(function, analyses);
            for (auto* owner : owners) elide_copies(*owner, retain, release);
            if (has_slots) {
                reference_operations arc{ retain, release };
                llvm::SmallVector<llvm::LoadInst*> slots;
                for (auto& op : llvm::instructions(function)) {
                    auto* load = llvm::dyn_cast<llvm::LoadInst>(&op);
                    if (load && load->isSimple() && load->getMetadata(class_handle_load)) slots.push_back(load);
                }
                for (auto* slot : slots) arc.fold_assignment(*slot);
                // Drop inner expression guards before checking their receivers.
                for (auto* slot : llvm::reverse(slots)) arc.borrow(*slot);
                if (optimize_loops && expand_accessors(function, analyses.getResult<llvm::LoopAnalysis>(function))) {
                    analyses.invalidate(function, llvm::PreservedAnalyses::none());
                    promote.run(function, analyses);
                    auto& loops = analyses.getResult<llvm::LoopAnalysis>(function);
                    for (auto* loop : loops.getLoopsInPreorder())
                        if (loop->isInnermost()) hoist_receiver_fields(*loop, arc);
                }
            }
            analyses.invalidate(function, llvm::PreservedAnalyses::none());
        }
    }
}
