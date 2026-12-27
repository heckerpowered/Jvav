#include <code_generation/llvm/reference_elision.h>
#include "temporary_storage.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/Mem2Reg.h>

namespace mamba::codegen {
    bool borrows_locally(const llvm::CallInst& call, const llvm::Value& handle) {
        auto* target = call.getCalledFunction();
        if (!target || target->isDeclaration() || target->isInterposable() || call.hasOperandBundles()) return false;
        bool found = false;
        for (const auto& arg : call.args()) {
            if (arg.get() != &handle) continue;
            if (!target->getAttributes().hasParamAttr(call.getArgOperandNo(&arg), local_class_borrow)) return false;
            found = true;
        }
        return found;
    }

    // Indexing may call other small accessors for bounds checks. Only
    // accept visible bodies with writes confined to their own stack slots.
    bool read_only_access(llvm::Function* function, unsigned& budget, const llvm::CallInst* acquire) {
        if (!function || function->isInterposable()) return false;
        if (function->isDeclaration()) return function->getIntrinsicID() == llvm::Intrinsic::trap;
        for (auto& op : llvm::instructions(function)) {
            if (!budget) return false;
            --budget;
            if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) {
                if (call != acquire && (call->hasOperandBundles() || !read_only_access(call->getCalledFunction(), budget))) return false;
            } else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(&op)) {
                if (!load->isSimple()) return false;
            } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&op)) {
                if (!store->isSimple() || !llvm::isa<llvm::AllocaInst>(store->getPointerOperand())) return false;
            } else if (llvm::isa<llvm::CallBase>(op) || op.mayHaveSideEffects()) return false;
        }
        return true;
    }

    namespace {
        // Identity comparisons, field accesses and verified borrows do not
        // transfer the receiver's ownership.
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
                if (auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(user); cmp && cmp->isEquality()) continue;
                auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                if (call && borrows_locally(*call, owner)) continue;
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
                    if (!call || call->arg_size() != 1 || call->getArgOperand(0) != &owner || borrows_locally(*call, owner)) continue;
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
            return call && !call->hasOperandBundles() && call->getCalledFunction() == helper && call->arg_size() == 1 && call->getArgOperand(0) == value;
        }

        // Inlined array-to-span accessors may take a temporary reference
        // just to read the payload and length. Leave both the caller's
        // original owner and its final release intact. No other call, memory
        // access or control transfer is allowed inside the pair.
        void fold_array_view(llvm::CallInst& size, llvm::Function* payload, llvm::Function* retain, llvm::Function* release) {
            if (size.arg_size() != 1 || size.hasOperandBundles()) return;
            auto* array = size.getArgOperand(0);
            auto* data = size.getPrevNode();
            if (!counter(data, payload, array)) return;
            auto* acquire = data->getPrevNode();
            if (!counter(acquire, retain, array)) return;
            auto* end = size.getNextNode();
            while (llvm::isa<llvm::InsertValueInst>(end)) end = end->getNextNode();
            if (!counter(end, release, array)) return;
            end->eraseFromParent();
            acquire->eraseFromParent();
        }

        // A successful zeroed array allocation records the requested usize
        // in its immutable header. Only forward the length when the very
        // same SSA handle reaches the read, even across writes to elements.
        void forward_array_size(llvm::CallInst& size) {
            if (size.arg_size() != 1 || size.hasOperandBundles()) return;
            auto* creator = llvm::dyn_cast<llvm::CallInst>(size.getArgOperand(0));
            if (!creator || creator->arg_size() != 2 || creator->hasOperandBundles()) return;
            auto* target = creator->getCalledFunction();
            if (!target || !target->hasLocalLinkage() || target->getName() != "std.detail.native.new_zeroed_array") return;
            auto* count = creator->getArgOperand(0);
            if (count->getType() != size.getType()) return;
            size.replaceAllUsesWith(count);
            size.eraseFromParent();
        }

        // A discarded field initializer can retain twice: once for the field,
        // once for the expression result. The latter is dead immediately after
        // the store. Never cross a release of the former field or a callback.
        void fold_field_initializers(llvm::Function& function, llvm::Function* retain, llvm::Function* release) {
            llvm::SmallVector<llvm::StoreInst*> writes;
            for (auto& op : llvm::instructions(function)) {
                auto* write = llvm::dyn_cast<llvm::StoreInst>(&op);
                if (!write || !write->isSimple() || !write->getValueOperand()->getType()->isPointerTy()) continue;
                auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(write->getPointerOperand());
                if (!field || !field->hasAllConstantIndices() || !llvm::isa<llvm::Argument>(field->getPointerOperand())) continue;
                auto* value = write->getValueOperand();
                auto* acquire = write->getPrevNode();
                if (counter(acquire, retain, value) && counter(acquire->getPrevNode(), retain, value) && counter(write->getNextNode(), release, value))
                    writes.push_back(write);
            }
            for (auto* write : writes) {
                write->getPrevNode()->eraseFromParent();
                write->getNextNode()->eraseFromParent();
            }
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

        // Only the bundled, internal text accessors have this layout. Check
        // their bodies for writes before allowing the borrow to cross them.
        bool text_read(const llvm::CallInst& call) {
            auto* target = call.getCalledFunction();
            if (!target || !target->hasLocalLinkage() || call.hasOperandBundles() || call.arg_size() != 1) return false;
            const auto name = target->getName();
            return name == "std.detail.native.string_data" || name == "std.detail.native.string_bytes";
        }

        // After promotion a local string can be an argument or a phi with
        // many uses. Match one balanced guard at a time. Between the pair
        // allow only reads of this string and the code unit it owns.
        void fold_text_guard(llvm::CallInst& read, llvm::Function* retain, llvm::Function* release) {
            auto* value = read.getArgOperand(0);
            auto* acquire = read.getPrevNode();
            if (!counter(acquire, retain, value)) return;
            unsigned budget = 128;
            llvm::CallInst* data = nullptr;
            for (llvm::Instruction* op = &read; op && budget; op = op->getNextNode()) {
                --budget;
                if (counter(op, release, value)) {
                    op->eraseFromParent();
                    acquire->eraseFromParent();
                    return;
                }
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(op)) {
                    if (!text_read(*call) || call->getArgOperand(0) != value || !read_only_access(call->getCalledFunction(), budget)) return;
                    if (call->getType()->isPointerTy()) data = call;
                } else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(op)) {
                    if (!data || !load->isSimple()) return;
                    auto* base = llvm::getUnderlyingObject(load->getPointerOperand());
                    if (auto* part = llvm::dyn_cast<llvm::ExtractValueInst>(base)) base = llvm::FindInsertedValue(part->getAggregateOperand(), part->getIndices());
                    if (base != data) return;
                } else if (llvm::isa<llvm::CallBase>(op) || op->mayReadOrWriteMemory() || op->mayHaveSideEffects()) return;
            }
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
            bool protected_until(llvm::Instruction* start, llvm::LoadInst& owner, llvm::CallInst* end, llvm::DenseMap<llvm::BasicBlock*, bool>& visited, unsigned& budget, bool text) const {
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
                    if (auto* drop = text ? nullptr : match_leaf_replacement(op, &owner, nullptr)) {
                        // The receiver owns a field and thus cannot itself be
                        // the childless object destroyed by this replacement.
                        op = drop;
                    } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(op)) {
                        auto* target = call->getCalledFunction();
                        if (call->getIntrinsicID() == llvm::Intrinsic::trap && llvm::isa_and_nonnull<llvm::UnreachableInst>(op->getNextNode())) {
                            visited[block] = true;
                            return true;
                        }
                        if (text) {
                            if (!text_read(*call) || call->getArgOperand(0) != &owner || !read_only_access(target, budget)) return false;
                            continue;
                        }
                        if (target == release && call->arg_size() == 1 && always_null(call->getArgOperand(0))) continue;
                        // A nonescaping callee may still replace the source
                        // slot through another path. Require read-only effects.
                        if (!target || (!target->hasFnAttribute("jvav.reference_result") && !borrows_locally(*call, owner)) ||
                            !read_only_access(target, budget)) return false;
                    } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(op)) {
                        if (text || !scalar_field_write(*store)) return false;
                    } else if (llvm::isa<llvm::CallBase>(op) || op->mayHaveSideEffects()) return false;
                }
                if (llvm::succ_empty(block)) return false;
                for (auto* next : llvm::successors(block))
                    if (!protected_until(&next->front(), owner, end, visited, budget, text)) return false;
                visited[block] = true;
                return true;
            }

            void borrow(llvm::LoadInst& owner, bool text = false) const {
                auto* acquire = owner.getNextNode();
                if (!counter(acquire, retain, &owner) || (!text && !local_uses(owner, retain, release))) return;
                llvm::CallInst* end = nullptr;
                for (auto* user : owner.users()) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                    if (text) {
                        if (!call) return;
                        if (call == acquire || text_read(*call)) continue;
                    } else if (!call || call == acquire || borrows_locally(*call, owner)) continue;
                    if (end || !counter(call, release, &owner)) return;
                    end = call;
                }
                if (!end) return;
                llvm::DenseMap<llvm::BasicBlock*, bool> visited;
                unsigned budget = 256;
                if (!protected_until(acquire->getNextNode(), owner, end, visited, budget, text)) return;
                // A back edge after the release must not reach the release
                // again without also executing the matching retain.
                for (const auto& [block, complete] : visited) {
                    if (block == acquire->getParent()) continue;
                    for (auto* pred : llvm::predecessors(block)) {
                        // Inlining a non-returning fallback leaves an isolated
                        // continuation that still branches to the value join.
                        if (!pred->isEntryBlock() && llvm::pred_empty(pred)) continue;
                        if (pred == end->getParent() || !visited.contains(pred)) return;
                    }
                }
                end->eraseFromParent();
                acquire->eraseFromParent();
            }
        };

        // A non-returning fallback (such as "item ?: fastfail()") leaves
        // an orphan edge in the merge. Only collapse an actual single value,
        // never a reachable alternative or a loop-carried owner.
        void fold_absent_fallback(llvm::LoadInst& owner) {
            llvm::SmallVector<llvm::PHINode*> merges;
            for (auto* user : owner.users()) {
                auto* phi = llvm::dyn_cast<llvm::PHINode>(user);
                if (!phi || phi->getNumIncomingValues() != 2) continue;
                unsigned other = phi->getIncomingValue(0) == &owner ? 1 : 0;
                auto* block = phi->getIncomingBlock(other);
                if (!llvm::isa<llvm::PoisonValue>(phi->getIncomingValue(other)) || block->isEntryBlock() || !llvm::pred_empty(block)) continue;
                merges.push_back(phi);
            }
            for (auto* phi : merges) {
                phi->replaceAllUsesWith(&owner);
                phi->eraseFromParent();
            }
        }

        bool inlineable_accessor(llvm::Function* target) {
            return target && !target->isDeclaration() && !target->hasFnAttribute(llvm::Attribute::NoInline) &&
                !target->hasFnAttribute(llvm::Attribute::OptimizeNone) && !target->hasFnAttribute("jvav.crypto_primitive");
        }

        // Match the ownership operations emitted for a complete replacement,
        // independent of how the destination address was computed.
        bool donate_to_slot(llvm::StoreInst& write, llvm::Function* retain, llvm::Function* release) {
            if (!write.isSimple() || !write.getMetadata(nonreentrant_replacement)) return false;
            auto* value = write.getValueOperand();
            auto* acquire = write.getPrevNode();
            if (!counter(acquire, retain, value)) return false;
            auto* old = llvm::dyn_cast_or_null<llvm::LoadInst>(acquire->getPrevNode());
            if (!old || !old->isSimple() || old->getPointerOperand() != write.getPointerOperand()) return false;
            auto* drop = write.getNextNode();
            if (!counter(drop, release, old) || !counter(drop->getNextNode(), release, value)) return false;
            drop->getNextNode()->eraseFromParent();
            acquire->eraseFromParent();
            return true;
        }

        bool unconditional_branch(llvm::Instruction* op) {
#if LLVM_VERSION_MAJOR >= 23
            return llvm::isa<llvm::UncondBrInst>(op);
#else
            return llvm::isa<llvm::BranchInst>(op) && op->getNumSuccessors() == 1;
#endif
        }

        bool conditional_branch(llvm::Instruction* op) {
#if LLVM_VERSION_MAJOR >= 23
            return llvm::isa<llvm::CondBrInst>(op);
#else
            return llvm::isa<llvm::BranchInst>(op) && op->getNumSuccessors() == 2;
#endif
        }

        // An inlined by-value call can reject a record by inspecting only
        // scalar fields. Sink the temporary's retains to the accepting edge
        // when every other path drops the same slots without using them.
        class guarded_record_copy {
            struct field {
                int64_t offset;
                llvm::CallInst* retain;
                llvm::CallInst* release = nullptr;
            };

            const llvm::DataLayout& layout;
            llvm::Function* retain;
            llvm::Function* release;
            llvm::AllocaInst* storage = nullptr;
            llvm::SmallVector<field, 4> fields;
            llvm::SmallPtrSet<llvm::BasicBlock*, 32> visited;
            llvm::SmallPtrSet<llvm::BasicBlock*, 32> checked;
            llvm::BasicBlock* accepted = nullptr;
            static constexpr unsigned max_steps = 128;
            unsigned steps = 0;

            bool add_field(llvm::CallInst& call) {
                auto* store = llvm::dyn_cast_or_null<llvm::StoreInst>(call.getNextNode());
                if (!store || !store->isSimple() || !counter(&call, retain, store->getValueOperand())) return false;
                int64_t offset;
                auto* base = llvm::GetPointerBaseWithConstantOffset(store->getPointerOperand(), offset, layout);
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(base);
                if (!slot || !slot->getAllocatedType()->isStructTy() || (storage && storage != slot)) return false;
                if (offset < 0 || offset % layout.getPointerSize()) return false;
                for (const auto& member : fields)
                    if (member.offset == offset) return false;
                storage = slot;
                fields.push_back({ offset, &call });
                return true;
            }

            bool match_drop(llvm::BasicBlock* block) {
                if (!block->getSinglePredecessor()) return false;
                auto* op = &block->front();
                // Promotion can leave an unconditionally armed drop flag.
                if (conditional_branch(op) && op->getOperand(0) == llvm::ConstantInt::getTrue(op->getContext())) {
                    block = op->getSuccessor(0);
                    if (!block->getSinglePredecessor()) return false;
                    op = &block->front();
                }
                for (auto& member : llvm::reverse(fields)) {
                    while (llvm::isa<llvm::GetElementPtrInst>(op)) op = op->getNextNode();
                    auto* read = llvm::dyn_cast<llvm::LoadInst>(op);
                    if (!read || !read->isSimple() || !read->getType()->isPointerTy()) return false;
                    int64_t offset;
                    if (llvm::GetPointerBaseWithConstantOffset(read->getPointerOperand(), offset, layout) != storage || offset != member.offset) return false;
                    auto* clear = llvm::dyn_cast<llvm::StoreInst>(read->getNextNode());
                    if (!clear || !clear->isSimple() || !llvm::isa<llvm::ConstantPointerNull>(clear->getValueOperand()) ||
                        clear->getPointerOperand() != read->getPointerOperand() || !counter(clear->getNextNode(), release, read)) return false;
                    member.release = llvm::cast<llvm::CallInst>(clear->getNextNode());
                    op = member.release->getNextNode();
                }
                return true;
            }

            bool simple_read(const llvm::LoadInst& load) const {
                if (!load.isSimple()) return false;
                auto* pointer = load.getPointerOperand();
                for (unsigned i = 0; i < 3; ++i) {
                    if (pointer == storage) return true;
                    auto* address = llvm::dyn_cast<llvm::GetElementPtrInst>(pointer);
                    if (!address || !address->hasAllConstantIndices()) return false;
                    if (address->getMetadata(plain_field) || address->getMetadata(finalizable_field)) return true;
                    pointer = address->getPointerOperand();
                }
                return false;
            }

            // All paths must converge on a single decision. Allow joins of
            // already proven paths, but reject loops, calls and writes.
            bool guard(llvm::Instruction* op) {
                auto* block = op->getParent();
                if (!visited.insert(block).second) return checked.contains(block);
                for (; !op->isTerminator(); op = op->getNextNode()) {
                    if (++steps > max_steps) return false;
                    if (auto* load = llvm::dyn_cast<llvm::LoadInst>(op)) {
                        if (!simple_read(*load)) return false;
                    } else if (llvm::isa<llvm::CallBase>(op) || op->mayReadOrWriteMemory() || op->mayHaveSideEffects()) return false;
                }
                if (++steps > max_steps || (!unconditional_branch(op) && !conditional_branch(op))) return false;
                if (!accepted && conditional_branch(op)) {
                    for (unsigned edge = 0; edge < 2; ++edge) {
                        auto* next = op->getSuccessor(edge);
                        if (next->getSinglePredecessor() != block || !match_drop(op->getSuccessor(1 - edge))) continue;
                        accepted = next;
                        checked.insert(block);
                        return true;
                    }
                }
                for (auto* child : llvm::successors(block))
                    if (!guard(&child->front())) return false;
                checked.insert(block);
                return true;
            }

        public:
            guarded_record_copy(llvm::Function* retain, llvm::Function* release) : layout(retain->getParent()->getDataLayout()), retain(retain), release(release) {}

            void delay(llvm::CallInst& first) {
                if (!add_field(first)) return;
                auto* op = first.getNextNode()->getNextNode();
                while (++steps <= max_steps) {
                    if (auto* call = llvm::dyn_cast<llvm::CallInst>(op)) {
                        if (!add_field(*call)) return;
                        op = call->getNextNode()->getNextNode();
                    } else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(op); load && simple_read(*load)) op = load->getNextNode();
                    else if (llvm::isa<llvm::GetElementPtrInst>(op)) op = op->getNextNode();
                    else break;
                }
                if (!guard(op) || !accepted || visited.contains(accepted)) return;
                for (auto* block : visited)
                    if (block != first.getParent())
                        for (auto* parent : llvm::predecessors(block))
                            if (!visited.contains(parent)) return;
                auto insert = accepted->getFirstInsertionPt();
                for (auto& member : fields) {
                    member.retain->moveBefore(*accepted, insert);
                    member.release->eraseFromParent();
                }
            }
        };

        void delay_record_copies(llvm::Function& function, llvm::Function* retain, llvm::Function* release) {
            if (!retain->hasLocalLinkage() || !release->hasLocalLinkage()) return;
            llvm::SmallVector<llvm::CallInst*> candidates;
            for (auto& op : llvm::instructions(function)) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                if (call && call->getCalledFunction() == retain && llvm::isa<llvm::StoreInst>(call->getNextNode())) candidates.push_back(call);
            }
            for (auto* candidate : candidates) guarded_record_copy(retain, release).delay(*candidate);
        }

        // On every normal return the input must have reached the same
        // owning store. Reject other effects, joins after the write, loops
        // through the write, and any release capable of reentering the caller.
        bool consumes_into_slot(llvm::Function& fn, llvm::StoreInst& write) {
            if (!inlineable_accessor(&fn) || fn.isInterposable() || !fn.getReturnType()->isVoidTy()) return false;
            auto* input = llvm::dyn_cast<llvm::Argument>(write.getValueOperand());
            if (!input || !input->hasOneUse() || input->hasAttribute(borrowed_class)) return false;
            auto* drop = write.getNextNode();
            auto* block = write.getParent();
            unsigned budget = 192;
            for (auto* op = drop->getNextNode(); !llvm::isa<llvm::ReturnInst>(op);) {
                if (!unconditional_branch(op) || !budget) return false;
                --budget;
                block = op->getSuccessor(0);
                if (!block->getSinglePredecessor()) return false;
                op = &block->front();
            }
            for (auto& op : llvm::instructions(fn)) {
                if (!budget) return false;
                --budget;
                if (&op == &write || &op == drop) continue;
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) {
                    if (call->hasOperandBundles() || !read_only_access(call->getCalledFunction(), budget)) return false;
                } else if (llvm::isa<llvm::ReturnInst>(op)) {
                    if (op.getParent() != block) return false;
                } else if (llvm::isa<llvm::CallBase>(op) || op.mayHaveSideEffects()) return false;
            }
            return true;
        }

        // Between publication and the local's last release only reads may
        // intervene. Every traversed edge must be private to this interval.
        void donate_local(llvm::CallInst& call, unsigned argument, llvm::Function* retain, llvm::Function* release) {
            auto* value = call.getArgOperand(argument);
            auto* acquire = call.getPrevNode();
            if (!counter(acquire, retain, value)) return;
            unsigned budget = 256;
            for (auto* op = call.getNextNode(); op && budget; --budget) {
                if (counter(op, release, value)) {
                    acquire->eraseFromParent();
                    op->eraseFromParent();
                    return;
                }
                if (unconditional_branch(op)) {
                    if (!op->getSuccessor(0)->getSinglePredecessor()) return;
                    op = &op->getSuccessor(0)->front();
                    continue;
                }
                if (auto* read = llvm::dyn_cast<llvm::CallInst>(op)) {
                    if (read->hasOperandBundles() || !read_only_access(read->getCalledFunction(), budget)) return;
                    if (!budget) return;
                } else if (op->isTerminator() || llvm::isa<llvm::CallBase>(op) || op->mayHaveSideEffects()) return;
                op = op->getNextNode();
            }
        }

        void transfer_replacements(llvm::Module& module, llvm::FunctionAnalysisManager& analyses, llvm::Function* retain, llvm::Function* release) {
            llvm::SmallVector<std::pair<llvm::Function*, unsigned>> consumers;
            for (auto& fn : module) {
                if (!inlineable_accessor(&fn)) continue;
                if (!llvm::any_of(llvm::instructions(fn), [](const auto& op) { return op.getMetadata(nonreentrant_replacement); })) continue;
                llvm::FunctionPassManager promote;
                promote.addPass(llvm::PromotePass());
                promote.run(fn, analyses);
                llvm::SmallVector<llvm::StoreInst*> writes;
                for (auto& op : llvm::instructions(fn))
                    if (auto* write = llvm::dyn_cast<llvm::StoreInst>(&op); write && write->getMetadata(nonreentrant_replacement)) writes.push_back(write);
                for (auto* write : writes) {
                    if (!donate_to_slot(*write, retain, release)) continue;
                    if (consumes_into_slot(fn, *write))
                        consumers.emplace_back(&fn, llvm::cast<llvm::Argument>(write->getValueOperand())->getArgNo());
                }
                analyses.invalidate(fn, llvm::PreservedAnalyses::none());
            }
            for (auto [fn, argument] : consumers) {
                for (auto* user : llvm::make_early_inc_range(fn->users())) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                    if (!call || call->getCalledFunction() != fn || call->hasOperandBundles() ||
                        !inlineable_accessor(call->getFunction()) || call->arg_size() != fn->arg_size()) continue;
                    donate_local(*call, argument, retain, release);
                    analyses.invalidate(*call->getFunction(), llvm::PreservedAnalyses::none());
                }
                if (fn->getInstructionCount() <= 64) fn->addFnAttr(llvm::Attribute::AlwaysInline);
                else fn->addFnAttr(llvm::Attribute::InlineHint);
            }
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
                if (!read_only_access(target, remaining)) continue;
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
        void hoist_receiver_fields(llvm::Loop& loop, const reference_operations& arc, bool private_slots = false) {
            auto* preheader = loop.getLoopPreheader();
            if (!preheader) return;
            llvm::SmallVector<llvm::LoadInst*> reads;
            for (auto* block : loop.blocks()) {
                for (auto* op = &block->front(); op; op = op->getNextNode()) {
                    if (auto* drop = arc.match_leaf_replacement(op, nullptr, nullptr)) {
                        if (!plain_class_field(llvm::cast<llvm::LoadInst>(op)->getPointerOperand())) return;
                        op = drop;
                    } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(op)) {
                        if (private_slots && call->getIntrinsicID() == llvm::Intrinsic::trap) continue;
                        if (call->getCalledFunction() == arc.release && call->arg_size() == 1 && always_null(call->getArgOperand(0))) continue;
                        return;
                    } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(op)) {
                        if (private_slots && store->getMetadata("jvav.borrowed_slot")) continue;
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
                // A non-null class parameter with a local borrow stays live
                // for the whole call. Only move field loads, never a trap or
                // the indirect read from a potentially empty buffer.
                auto* arg = llvm::cast<llvm::Argument>(field->getPointerOperand());
                if (accessed.lookup(arg) != field->getSourceElementType() &&
                    !(private_slots && arg->getParent()->getAttributes().hasParamAttr(arg->getArgNo(), local_class_borrow))) continue;
                if (loop.contains(field)) field->moveBefore(*preheader, insert);
                load->moveBefore(*preheader, insert);
            }
        }
    }

    void hoist_borrowed_reads(llvm::Function& function, llvm::FunctionAnalysisManager& analyses) {
        auto* module = function.getParent();
        reference_operations arc{module->getFunction("std.detail.native.retain"), module->getFunction("std.detail.native.release")};
        if (!arc.retain || !arc.release) return;
        if (expand_accessors(function, analyses.getResult<llvm::LoopAnalysis>(function))) {
            analyses.invalidate(function, llvm::PreservedAnalyses::none());
            llvm::FunctionPassManager promote;
            promote.addPass(llvm::PromotePass());
            promote.run(function, analyses);
        }
        for (auto* loop : analyses.getResult<llvm::LoopAnalysis>(function).getLoopsInPreorder())
            if (loop->isInnermost()) hoist_receiver_fields(*loop, arc, true);
    }

    void elide_local_references(llvm::Module& module, llvm::FunctionAnalysisManager& analyses, bool optimize_loops) {
        auto* retain = module.getFunction("std.detail.native.retain");
        auto* release = module.getFunction("std.detail.native.release");
        if (!retain || !release) return;
        auto* payload = module.getFunction("std.detail.native.payload");
        auto* size = module.getFunction("std.detail.native.array_size");
        unsigned read_budget = 96;
        const bool view_reads = size && payload && size->hasLocalLinkage() && payload->hasLocalLinkage() &&
            read_only_access(size, read_budget) && read_only_access(payload, read_budget);
        llvm::FunctionPassManager promote;
        promote.addPass(llvm::PromotePass());
        for (auto& function : module) {
            if (function.isDeclaration() || function.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                function.hasFnAttribute("jvav.crypto_primitive")) continue;
            llvm::SmallVector<llvm::CallInst*> owners;
            bool has_slots = false;
            llvm::SmallVector<llvm::CallInst*, 4> views;
            bool has_text = false;
            bool has_optional = false;
            bool repeated_retain = false;
            for (auto& instruction : llvm::instructions(function)) {
                if (llvm::isa<llvm::LoadInst>(instruction)) {
                    if (instruction.getMetadata(class_handle_load)) has_slots = true;
                    if (instruction.getMetadata(optional_class_load)) has_optional = true;
                }
                auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
                auto* callee = call ? call->getCalledFunction() : nullptr;
                if (callee && callee->hasFnAttribute("jvav.returns_owned_class")) owners.push_back(call);
                if (call && text_read(*call)) has_text = true;
                if (view_reads && callee == size) views.push_back(call);
                if (callee == retain && call->arg_size() == 1 && counter(call->getPrevNode(), retain, call->getArgOperand(0))) repeated_retain = true;
            }
            if (owners.empty() && views.empty() && !has_slots && !has_text && !has_optional && !repeated_retain) continue;
            // Promote the slots left by language-level inlining before LLVM
            // expands the runtime calls into individual counter operations.
            promote.run(function, analyses);
            for (auto* view : views) {
                fold_array_view(*view, payload, retain, release);
                forward_array_size(*view);
            }
            if (repeated_retain) fold_field_initializers(function, retain, release);
            for (auto* owner : owners) elide_copies(*owner, retain, release);
            reference_operations arc{ retain, release };
            if (has_text) {
                llvm::SmallVector<llvm::LoadInst*> reads;
                for (auto& op : llvm::instructions(function)) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                    if (!call || !text_read(*call)) continue;
                    fold_text_guard(*call, retain, release);
                    auto* load = llvm::dyn_cast<llvm::LoadInst>(call->getArgOperand(0));
                    if (load && load->isSimple()) reads.push_back(load);
                }
                for (auto* load : reads) arc.borrow(*load, true);
            }
            if (has_optional) {
                llvm::SmallVector<llvm::LoadInst*> reads;
                for (auto& op : llvm::instructions(function)) {
                    auto* load = llvm::dyn_cast<llvm::LoadInst>(&op);
                    if (load && load->isSimple() && load->getMetadata(optional_class_load)) reads.push_back(load);
                }
                for (auto* load : llvm::reverse(reads)) {
                    fold_absent_fallback(*load);
                    arc.borrow(*load);
                }
            }
            if (has_slots) {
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
            if (optimize_loops && has_slots) delay_record_copies(function, retain, release);
            analyses.invalidate(function, llvm::PreservedAnalyses::none());
        }
        transfer_replacements(module, analyses, retain, release);
    }
}
