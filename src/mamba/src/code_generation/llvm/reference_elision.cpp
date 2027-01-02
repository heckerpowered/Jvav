#include <native_abi.h>
#include <code_generation/llvm/reference_elision.h>
#include "exception_abi.h"

#include <limits>
#include <utility>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SetVector.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/ConstantFolding.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/KnownBits.h>
#include <llvm/Transforms/InstCombine/InstCombine.h>
#include <llvm/Transforms/Scalar/ADCE.h>
#include <llvm/Transforms/Scalar/InstSimplifyPass.h>
#include <llvm/Transforms/Scalar/JumpThreading.h>
#include <llvm/Transforms/Scalar/SROA.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>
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
    namespace {
        // A dictionary lookup may copy unaligned words to local scratch
        // storage. Recognize that write only for a nonvolatile operation.
        bool local_effect(const llvm::CallInst& call) {
            if (llvm::isa<llvm::LifetimeIntrinsic, llvm::AssumeInst>(call)) return true;
            auto* target = call.getCalledFunction();
            if (!target || target->isInterposable() || call.arg_empty() ||
                !llvm::isa<llvm::AllocaInst>(call.getArgOperand(0))) return false;
            if (auto* copy = llvm::dyn_cast<llvm::MemIntrinsic>(&call)) return !copy->isVolatile();
            if (target->isDeclaration() || target->arg_empty() || target->getInstructionCount() != 2) return false;
            auto* copy = llvm::dyn_cast<llvm::MemIntrinsic>(&target->getEntryBlock().front());
            return copy && copy->getRawDest() == target->getArg(0) && !copy->isVolatile() && !copy->hasOperandBundles() &&
                llvm::isa_and_nonnull<llvm::ReturnInst>(copy->getNextNode());
        }

        enum class local_writes { slots, scratch, fields };

        bool reads_only(llvm::Function* function, unsigned& budget, const llvm::CallInst* acquire, unsigned depth, local_writes writes) {
            if (!depth || !function || function->isInterposable()) return false;
            if (function->isDeclaration()) return function->getIntrinsicID() == llvm::Intrinsic::trap;
            for (auto& op : llvm::instructions(function)) {
                if (!budget) return false;
                --budget;
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) {
                    if (call == acquire) continue;
                    if (call->hasOperandBundles()) return false;
                    if (writes == local_writes::scratch && local_effect(*call)) continue;
                    if (!reads_only(call->getCalledFunction(), budget, nullptr, depth - 1, writes)) return false;
                } else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(&op)) {
                    if (!load->isSimple()) return false;
                } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&op)) {
                    auto* slot = store->getPointerOperand();
                    if (writes == local_writes::fields) {
                        // Small value constructors initialize fields of a local aggregate.
                        auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(slot);
                        if (field && field->hasAllConstantIndices()) slot = field->getPointerOperand();
                    }
                    if (!store->isSimple() || !llvm::isa<llvm::AllocaInst>(slot)) return false;
                } else if (llvm::isa<llvm::CallBase>(op) || op.mayHaveSideEffects()) return false;
            }
            return true;
        }
    }

    bool read_only_access(llvm::Function* function, unsigned& budget, const llvm::CallInst* acquire) {
        return reads_only(function, budget, acquire, 32, local_writes::slots);
    }

    namespace {
        // Identity comparisons, field accesses and verified non-retaining uses do not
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

        bool counter(llvm::Instruction* op, llvm::Function* helper, llvm::Value* value) {
            auto* call = llvm::dyn_cast_or_null<llvm::CallInst>(op);
            return call && !call->hasOperandBundles() && call->getCalledFunction() == helper && call->arg_size() == 1 && call->getArgOperand(0) == value;
        }

        // Accessing the payload by reference does not transfer ownership. Reject handles
        // that escape, cross suspension points, or flow through another value.
        bool local_array_uses(llvm::CallInst& owner, llvm::Function* retain, llvm::Function* release, llvm::Function* payload, bool promote) {
            bool copied = false;
            for (auto* user : owner.users()) {
                auto* op = llvm::dyn_cast<llvm::Instruction>(user);
                if (counter(op, retain, &owner)) copied = true;
                else if (!counter(op, release, &owner) && !counter(op, payload, &owner)) return false;
            }
            return copied || promote;
        }

        // Zeroed byte storage carries no element destructors. A successful
        // proof below leaves only payload reads and the last drop on each
        // exit. The payload is still zeroed for each iteration.
        unsigned bounded_array_width(llvm::CallInst& owner, unsigned budget) {
            if (!budget || owner.getFunction()->hasFnAttribute("jvav.constant_time")) return 0;
            const auto& layout = owner.getModule()->getDataLayout();
            if (layout.getAllocaAddrSpace() != 0) return 0;
            auto* stride = llvm::dyn_cast<llvm::Constant>(owner.getArgOperand(1));
            if (!stride) return 0;
            auto* bytes = llvm::dyn_cast<llvm::ConstantInt>(llvm::ConstantFoldConstant(stride, layout));
            if (!bytes || !bytes->isOne()) return 0;
            const auto upper = llvm::computeKnownBits(owner.getArgOperand(0), layout).getMaxValue().getLimitedValue();
            if (upper > budget) return 0;
            return llvm::alignTo(std::max(1u, static_cast<unsigned>(upper)), 16u);
        }

        void place_local_array(llvm::CallInst& owner, llvm::Function* payload, unsigned width) {
            auto& entry = owner.getFunction()->getEntryBlock();
            llvm::IRBuilder<> init(&entry, entry.begin());
            auto* slot = init.CreateAlloca(llvm::ArrayType::get(init.getInt8Ty(), width), nullptr, "local.bytes");
            slot->setAlignment(llvm::Align(16));
            llvm::IRBuilder<> at(&owner);
            auto* size = owner.getArgOperand(0);
            // A fixed clear of a small slot avoids a variable-length runtime
            // call. Preserve the logical length, including for empty arrays.
            if (width <= 64 && !llvm::isa<llvm::ConstantInt>(size)) size = llvm::ConstantInt::get(size->getType(), width);
            at.CreateMemSet(slot, at.getInt8(0), size, slot->getAlign());
            while (!owner.use_empty()) {
                auto* call = llvm::cast<llvm::CallInst>(owner.user_back());
                if (call->getCalledFunction() == payload) call->replaceAllUsesWith(slot);
                call->eraseFromParent();
            }
            owner.eraseFromParent();
        }

        // A fresh handle contributes one strong reference. Track only copies
        // of this SSA value, never the object's total reference count. Every
        // edge into a join (including a loop back edge) must agree on depth.
        bool elide_copies(llvm::CallInst& owner, llvm::Function* retain, llvm::Function* release, llvm::Function* payload = nullptr, bool promote = false) {
            if (payload) {
                if (!local_array_uses(owner, retain, release, payload, promote)) return false;
            } else if (!local_uses(owner, retain, release)) return false;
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
                        if (depth) return false;
                        depth = 1;
                        continue;
                    }
                    auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
                    if (!call || call->arg_size() != 1 || call->getArgOperand(0) != &owner || borrows_locally(*call, owner)) continue;
                    if (!depth) return false;
                    if (payload && call->getCalledFunction() == payload) continue;
                    if (call->getCalledFunction() == retain) {
                        ++depth;
                    } else {
                        // Preserve the last release, even on early returns.
                        --depth;
                        if (!depth) continue;
                    }
                    redundant.push_back(call);
                }
                if (llvm::isa<llvm::ReturnInst>(block->getTerminator()) && depth) return false;
                for (auto* next : llvm::successors(block)) {
                    const auto [it, inserted] = incoming.try_emplace(next, depth);
                    if (inserted) pending.push_back(next);
                    else if (it->second != depth) return false;
                }
            }
            for (auto* call : redundant) call->eraseFromParent();
            return true;
        }

        // An address projected from a span may only feed byte loads. Passing
        // it on or returning it could outlive a subsequent rebind of the array.
        bool reads_bytes(llvm::Argument& span) {
            auto load = [](llvm::User* user) {
                auto* op = llvm::dyn_cast<llvm::LoadInst>(user);
                return op && op->isSimple() && op->getType()->isIntegerTy(8);
            };
            for (auto* use : span.users()) {
                auto* field = llvm::dyn_cast<llvm::ExtractValueInst>(use);
                if (!field || field->getNumIndices() != 1) return false;
                if (field->getIndices()[0] == 1) continue;
                if (field->getIndices()[0] != 0 || !field->getType()->isPointerTy()) return false;
                for (auto* address : field->users()) {
                    auto* offset = llvm::dyn_cast<llvm::GetElementPtrInst>(address);
                    if (!load(address) && (!offset || !llvm::all_of(offset->users(), load))) return false;
                }
            }
            return true;
        }

        // Detect a span built from a loaded byte array and consumed immediately
        // by a single read-only operation. No call can rebind the slot while
        // the data is in use. Leave retained views and fallible pins in place.
        void fold_immediate_span(llvm::CallInst& size, llvm::Function* payload, llvm::Function* retain, llvm::Function* release, llvm::FunctionPassManager& scalarize, llvm::FunctionAnalysisManager& analyses) {
            if (size.arg_size() != 1 || size.hasOperandBundles() || !size.hasOneUse()) return;
            auto* array = llvm::dyn_cast<llvm::LoadInst>(size.getArgOperand(0));
            auto* data = size.getPrevNode();
            if (!array || !array->isSimple() || !counter(data, payload, array) || !data->hasOneUse() || !data->getMetadata("jvav.byte_span")) return;
            auto* pin = llvm::dyn_cast_or_null<llvm::CallInst>(data->getPrevNode());
            if (!pin || pin->arg_size() != 2 || pin->getArgOperand(1) != array || pin->hasOperandBundles()) return;
            auto* borrow = pin->getCalledFunction();
            if (!borrow || !borrow->hasLocalLinkage() || borrow->getName() != native_abi::borrow_object) return;
            auto* hold = pin->getPrevNode();
            const bool copied = counter(hold, retain, array);
            if ((copied ? hold->getPrevNode() : hold) != array) return;
            auto* start = llvm::dyn_cast<llvm::InsertValueInst>(size.getNextNode());
            if (!start || !start->hasOneUse() || start->getInsertedValueOperand() != data || start->getNumIndices() != 1 || start->getIndices()[0] != 0) return;
            auto* view = llvm::dyn_cast<llvm::InsertValueInst>(start->getNextNode());
            if (!view || !view->hasOneUse() || view->getAggregateOperand() != start || view->getInsertedValueOperand() != &size ||
                view->getNumIndices() != 1 || view->getIndices()[0] != 1) return;
            auto* end = view->getNextNode();
            const bool released = copied && counter(end, release, array);
            auto* call = llvm::dyn_cast<llvm::CallInst>(released ? end->getNextNode() : end);
            if (!call || call->hasOperandBundles() || call->arg_size() != 1 || call->getArgOperand(0) != view) return;
            auto* reader = call->getCalledFunction();
            if (!reader || reader == size.getFunction() || reader->isDeclaration() || reader->isInterposable() || reader->arg_size() != 1 ||
                reader->getArg(0)->getType() != view->getType() || reader->getInstructionCount() > 192 || reader->getSubprogram() ||
                reader->hasFnAttribute("jvav.constant_time") || reader->hasFnAttribute("jvav.crypto_primitive") ||
                reader->hasFnAttribute(llvm::Attribute::OptimizeNone)) return;
            auto* input = reader->getArg(0);
            if (input->hasOneUse() && llvm::isa<llvm::StoreInst>(*input->user_begin())) scalarize.run(*reader, analyses);
            unsigned budget = 256;
            if (!reads_bytes(*input) || !reads_only(reader, budget, nullptr, 8, local_writes::fields)) return;
            pin->replaceAllUsesWith(pin->getArgOperand(0));
            pin->eraseFromParent();

            // An explicit span construction can keep the temporary array
            // through the result arithmetic. Never cross another memory access.
            if (!copied || released) return;
            auto* drop = call->getNextNode();
            while (llvm::isa<llvm::BinaryOperator, llvm::CastInst, llvm::ExtractValueInst>(drop)) drop = drop->getNextNode();
            if (!counter(drop, release, array)) return;
            drop->eraseFromParent();
            hold->eraseFromParent();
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
            if (!target || !target->hasLocalLinkage() || target->getName() != native_abi::new_zeroed_array) return;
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

        llvm::StringRef handle_policy(const llvm::CallInst& call) {
            const auto* target = call.getCalledFunction();
            if (!target || !target->hasLocalLinkage() || call.hasOperandBundles()) return {};
            const auto policy = target->getFnAttribute("jvav.handle");
            return policy.isValid() ? policy.getValueAsString() : llvm::StringRef{};
        }

        bool payload_access(const llvm::CallInst& call) {
            if (call.arg_size() != 1 || !call.getArgOperand(0)->getType()->isPointerTy()) return false;
            const auto policy = handle_policy(call);
            if (policy == "payload_identity") return call.getType()->isPointerTy();
            return policy == "payload_bytes" && call.getType()->isIntegerTy();
        }

        // The identity projection is injective, including for the null
        // handle. Comparing owners avoids two projections on the fast path.
        void fold_string_identity(llvm::ICmpInst& comparison) {
            if (!comparison.isEquality()) return;
            auto* a = llvm::dyn_cast<llvm::CallInst>(comparison.getOperand(0));
            auto* b = llvm::dyn_cast<llvm::CallInst>(comparison.getOperand(1));
            if (!a || !b || !payload_access(*a) || !payload_access(*b) || a->getCalledFunction() != b->getCalledFunction() ||
                !a->getType()->isPointerTy()) return;
            comparison.setOperand(0, a->getArgOperand(0));
            comparison.setOperand(1, b->getArgOperand(0));
        }

        // An inlined iterator can return a record by value. Split only
        // direct local records whose text fields are actually read. The
        // usual lifetime analysis still has to validate all uses and exits.
        bool reads_local_record(const llvm::CallInst& call, llvm::Function* retain) {
            if (!payload_access(call)) return false;
            auto* load = llvm::dyn_cast<llvm::LoadInst>(call.getArgOperand(0));
            if (!load || !load->isSimple()) return false;
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(llvm::getUnderlyingObject(load->getPointerOperand()));
            if (!slot || !slot->isStaticAlloca() || !slot->getAllocatedType()->isStructTy()) return false;
            for (auto* user : slot->users()) {
                auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                if (store && store->isSimple() && store->getPointerOperand() == slot &&
                    (llvm::isa<llvm::InsertValueInst>(store->getValueOperand()) ||
                     (store->getValueOperand()->getType()->isPointerTy() && counter(store->getPrevNode(), retain, store->getValueOperand())))) return true;
            }
            return false;
        }

        // The two retained edges select a local owner. Its temporary copy
        // can omit retaining only if both originals outlive every use, including
        // cleanup on an exceptional exit. Neither handle can escape its slot.
        void borrow_choice(llvm::PHINode& value, llvm::Function* retain, llvm::Function* release, llvm::Function* size, llvm::Function* payload) {
            if (value.getNumIncomingValues() != 2 || !value.getType()->isPointerTy()) return;
            auto* left = value.getIncomingValue(0);
            auto* right = value.getIncomingValue(1);
            if (left == right) return;
            llvm::Instruction* guards[2];
            for (unsigned i = 0; i != 2; ++i) {
                auto* source = value.getIncomingValue(i);
                auto* edge = value.getIncomingBlock(i);
                if (edge->getSingleSuccessor() != value.getParent() || !llvm::isa<llvm::CallInst, llvm::PHINode>(source)) return;
                bool has_cleanup = false;
                guards[i] = edge->getTerminator()->getPrevNode();
                if (!counter(guards[i], retain, source)) return;
                for (auto* user : source->users()) {
                    if (user == &value || user == guards[i] || llvm::isa<llvm::ICmpInst>(user)) continue;
                    if (!counter(llvm::dyn_cast<llvm::Instruction>(user), release, source)) return;
                    has_cleanup = true;
                }
                if (!has_cleanup) return;
            }
            llvm::SmallPtrSet<llvm::Instruction*, 4> reads;
            llvm::SmallPtrSet<llvm::Instruction*, 4> drops;
            llvm::SmallPtrSet<llvm::Instruction*, 4> copies;
            bool local = true;
            for (auto* user : value.users()) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                if (!call) return;
                if (counter(call, release, &value)) {
                    drops.insert(call);
                    continue;
                }
                reads.insert(call);
                if (counter(call, retain, &value)) {
                    copies.insert(call);
                    continue;
                }
                if (counter(call, size, &value) || counter(call, payload, &value) || payload_access(*call)) continue;
                // An owned argument needs its own acquisition. Preserve that
                // copy and its eventual cleanup by the callee or its result.
                auto* callee = call->getCalledFunction();
                if (!callee || callee->isDeclaration() || callee->isInterposable() || call->hasOperandBundles()) return;
                if (!counter(call->getPrevNode(), retain, &value)) return;
                if (llvm::count(call->args(), &value) != 1) return;
                local = false;
            }
            if (drops.empty()) return;
            if (!local) copies.clear();

            // Track outstanding cleanups. A loop may reselect the same
            // owners after a balanced iteration. Keep paths with different
            // pending cleanups distinct when they merge. Low bits describe
            // the original owners. Each additional local read guard adds one
            // to the depth above those bits. Keep guards that may transfer.
            constexpr unsigned first = 1, second = 2, selected = 4;
            llvm::SmallVector<std::pair<llvm::BasicBlock*, unsigned>> work;
            llvm::DenseMap<llvm::BasicBlock*, unsigned> seen;
            work.emplace_back(value.getParent(), 0);
            unsigned budget = 2048;
            while (!work.empty()) {
                auto [block, live] = work.pop_back_val();
                auto& visits = seen[block];
                if (visits & (1u << live)) continue;
                visits |= 1u << live;
                for (auto& op : *block) {
                    if (!budget--) return;
                    if ((&op == left && (live & first)) || (&op == right && (live & second))) return;
                    if (&op == &value) {
                        if (live && live != (first | second)) return;
                        live = first | second | selected;
                    } else if (drops.contains(&op)) {
                        if (live < selected) return;
                        live -= selected;
                    } else if (reads.contains(&op)) {
                        if (live < selected) return;
                        if (copies.contains(&op)) {
                            live += selected;
                            if (live >= std::numeric_limits<unsigned>::digits) return;
                        }
                    } else if (counter(&op, release, left)) {
                        if (live >= selected) return;
                        live &= ~first;
                    } else if (counter(&op, release, right)) {
                        if (live >= selected) return;
                        live &= ~second;
                    }
                }
                if (live && llvm::isa<llvm::ReturnInst>(block->getTerminator())) return;
                for (auto* next : llvm::successors(block)) work.emplace_back(next, live);
            }
            for (auto* guard : guards) guard->eraseFromParent();
            for (auto* copy : copies) copy->eraseFromParent();
            for (auto* drop : drops) drop->eraseFromParent();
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
                    if (!payload_access(*call) || call->getArgOperand(0) != value || !read_only_access(call->getCalledFunction(), budget)) return;
                    if (call->getType()->isPointerTy()) data = call;
                } else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(op)) {
                    if (!data || !load->isSimple()) return;
                    auto* base = llvm::getUnderlyingObject(load->getPointerOperand());
                    if (auto* part = llvm::dyn_cast<llvm::ExtractValueInst>(base)) base = llvm::FindInsertedValue(part->getAggregateOperand(), part->getIndices());
                    if (base != data) return;
                } else if (llvm::isa<llvm::CallBase>(op) || op->mayReadOrWriteMemory() || op->mayHaveSideEffects()) return;
            }
        }

        // The operation may memoize a result in a private header word.
        // It neither modifies nor retains its borrowed payload. Both parts
        // of the range must originate from the exact owner being protected.
        bool reads_cached_payload(const llvm::CallInst& call, const llvm::LoadInst& owner) {
            if (handle_policy(call) != "cache_read" || call.arg_size() < 2) return false;
            for (unsigned i = 2; i < call.arg_size(); ++i)
                if (!call.getArgOperand(i)->getType()->isIntegerTy()) return false;
            auto* data = llvm::dyn_cast<llvm::CallInst>(call.getArgOperand(0));
            auto* size = llvm::dyn_cast<llvm::CallInst>(call.getArgOperand(1));
            return data && payload_access(*data) && data->getType()->isPointerTy() && data->getArgOperand(0) == &owner &&
                   size && payload_access(*size) && size->getType()->isIntegerTy() && size->getArgOperand(0) == &owner;
        }

        struct reference_operations {
            llvm::Function* retain;
            llvm::Function* release;
            bool native_counters = false;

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

            bool releases_empty_slot(llvm::Instruction* op) const {
                auto* call = llvm::dyn_cast_or_null<llvm::CallInst>(op);
                return call && call->getCalledFunction() == release && release->hasLocalLinkage() && call->arg_size() == 1 &&
                    !call->hasOperandBundles() && always_null(call->getArgOperand(0));
            }

            // A field can acquire its own reference just before its container's
            // guard goes away. Only allow a native counter here, since overflow
            // may require an allocation and user allocators can reenter.
            bool retains_element_before_drop(llvm::CallInst& call, llvm::LoadInst& owner, llvm::CallInst* end) const {
                if (!native_counters || call.getCalledFunction() != retain || !retain->hasLocalLinkage() ||
                    call.hasOperandBundles() || call.arg_size() != 1) return false;
                auto* element = llvm::dyn_cast<llvm::LoadInst>(call.getArgOperand(0));
                if (!element || element == &owner || !element->isSimple() || element->getNextNode() != &call ||
                    !element->getMetadata(class_handle_load)) return false;
                auto* next = call.getNextNode();
                if (releases_empty_slot(next)) next = next->getNextNode();
                return next == end;
            }

            // Permit a nested read-only loop while a text view is active, never a
            // second acquisition or an exit without the matching release.
            bool protected_until(llvm::Instruction* start, llvm::LoadInst& owner, llvm::CallInst* end, llvm::DenseMap<llvm::BasicBlock*, bool>& visited, unsigned& budget, bool text) const {
                auto* block = start->getParent();
                auto [position, inserted] = visited.try_emplace(block, false);
                if (!inserted) return position->second || (text && block != owner.getParent());
                if (text && visited.size() > 256) return false;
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
                        // Successful optional extraction can leave a cleanup
                        // for an empty slot. Releasing null cannot invalidate
                        // the class handle kept alive by the outer slot.
                        if (releases_empty_slot(call)) continue;
                        if (!text && retains_element_before_drop(*call, owner, end)) continue;
                        if (text) {
                            if (call->hasOperandBundles()) return false;
                            if (reads_cached_payload(*call, owner)) continue;
                            if (!local_effect(*call) && !reads_only(target, budget, nullptr, 8, local_writes::scratch)) return false;
                            continue;
                        }
                        // A nonescaping callee may still replace the source
                        // slot through another path. Require read-only effects.
                        if (!target || (!target->hasFnAttribute("jvav.reference_result") && !borrows_locally(*call, owner)) ||
                            !read_only_access(target, budget)) return false;
                    } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(op)) {
                        if (text ? (!store->isSimple() || !llvm::isa<llvm::AllocaInst>(store->getPointerOperand())) : !scalar_field_write(*store)) return false;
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
                        if (call == acquire || payload_access(*call)) continue;
                    } else if (!call || call == acquire || borrows_locally(*call, owner)) continue;
                    if (end || !counter(call, release, &owner)) return;
                    end = call;
                }
                if (!end) return;
                llvm::DenseMap<llvm::BasicBlock*, bool> visited;
                unsigned budget = text ? 4096 : 256;
                if (!protected_until(acquire->getNextNode(), owner, end, visited, budget, text) || !visited.contains(end->getParent())) return;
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

        // A record returned into the caller's slot can take ownership of
        // the constructor arguments. Follow just a straight initialization
        // path, including cold cleanup edges with a constant condition.
        // Limit this early pass to definitions with a use in this module.
        void transfer_result_fields(llvm::Function& fn, llvm::Function* retain, llvm::Function* release) {
            if (fn.use_empty() || fn.arg_empty() || fn.hasFnAttribute("jvav.exception_out")) return;
            const auto* destination = fn.getArg(fn.arg_size() - 1);
            llvm::SmallPtrSet<llvm::Argument*, 4> pending;
            llvm::SmallVector<llvm::CallInst*, 8> counts;
            auto* op = &fn.getEntryBlock().front();
            for (unsigned steps = 0; steps < 192; ++steps) {
                if (llvm::isa<llvm::ReturnInst>(op)) {
                    if (pending.empty())
                        for (auto* call : counts) call->eraseFromParent();
                    return;
                }
                if (unconditional_branch(op)) {
                    op = &op->getSuccessor(0)->front();
                    continue;
                }
                if (conditional_branch(op)) {
                    auto* condition = llvm::dyn_cast<llvm::ConstantInt>(op->getOperand(0));
                    if (!condition) return;
                    op = &op->getSuccessor(condition->isZero() ? 1 : 0)->front();
                    continue;
                }
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(op)) {
                    if (call->arg_size() != 1) return;
                    auto* owner = llvm::dyn_cast<llvm::Argument>(call->getArgOperand(0));
                    if (!owner || !owner->hasNUses(3) || owner->hasAttribute(borrowed_class)) return;
                    if (counter(call, retain, owner)) {
                        auto* write = llvm::dyn_cast_or_null<llvm::StoreInst>(call->getNextNode());
                        if (!write || write->getValueOperand() != owner || !pending.insert(owner).second) return;
                    } else if (!counter(call, release, owner) || !pending.erase(owner)) return;
                    counts.push_back(call);
                } else if (auto* write = llvm::dyn_cast<llvm::StoreInst>(op)) {
                    if (!write->isSimple() || llvm::getUnderlyingObject(write->getPointerOperand()) != destination) return;
                } else if (auto* read = llvm::dyn_cast<llvm::LoadInst>(op)) {
                    // Lowering can leave a discarded read of the result slot
                    // after zero-initialization or after the last field store.
                    if (!read->isSimple() || !read->use_empty() || llvm::getUnderlyingObject(read->getPointerOperand()) != destination) return;
                } else if (op->isTerminator() || op->mayHaveSideEffects() || op->mayReadFromMemory()) return;
                op = op->getNextNode();
            }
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

            // Resetting a distinct local exception slot cannot observe or
            // overwrite any of the references delayed to the accepting edge.
            bool clears_local_status(const llvm::StoreInst& store) const {
                const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(store.getPointerOperand());
                return slot && slot != storage && slot->isStaticAlloca() && store.isSimple() && slot->getAllocatedType() == status_type(store.getContext()) &&
                    store.getValueOperand() == empty_status(store.getContext());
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
                    } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(op)) {
                        if (!clears_local_status(*store)) return false;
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

        // A promoted object's first stores are hidden inside the private
        // initializer. Expose them before scalar replacement so that reads
        // in a loop can use the incoming fields directly.
        bool expand_local_initializers(llvm::Function& function) {
            llvm::SmallVector<llvm::WeakTrackingVH, 4> pending;
            unsigned budget = 96;
            for (auto& op : llvm::instructions(function)) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                auto* target = call ? call->getCalledFunction() : nullptr;
                if (!target || !target->hasLocalLinkage() || !target->hasFnAttribute(local_class_initializer)) continue;
                if (target == &function || !inlineable_accessor(target) || target->getSubprogram() || target->hasOptSize() ||
                    target->hasFnAttribute("jvav.constant_time") || target->hasFnAttribute(llvm::Attribute::Naked) ||
                    call->isNoInline() || call->isMustTailCall() || call->arg_empty()) continue;
                const auto count = target->getInstructionCount();
                if (count > 32 || count > budget) continue;
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(call->getArgOperand(call->arg_size() - 1));
                if (!slot || !slot->isStaticAlloca()) continue;
                pending.push_back(call);
                budget -= count;
            }
            bool changed = false;
            for (auto& site : pending) {
                auto* call = llvm::dyn_cast_or_null<llvm::CallInst>(site);
                if (!call) continue;
                llvm::InlineFunctionInfo info;
                if (llvm::InlineFunction(*call, info).isSuccess()) changed = true;
            }
            return changed;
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

        bool inlineable_record_call(llvm::CallInst& site, llvm::Function& function, llvm::Function* retain, llvm::Function* release, bool field_access = false) {
            auto* callee = site.getCalledFunction();
            return inlineable_accessor(callee) && callee != &function && callee != retain && callee != release &&
                !callee->hasFnAttribute("jvav.constant_time") && !callee->isInterposable() && !callee->isVarArg() &&
                !site.isNoInline() && !site.isMustTailCall() && !site.hasOperandBundles() && callee->getInstructionCount() <= (field_access ? 200u : 100u);
        }

        void expand_record_calls(llvm::Function& function, llvm::SmallVector<llvm::WeakTrackingVH> pending, llvm::FunctionAnalysisManager& analyses, llvm::Function* retain, llvm::Function* release, bool field_access) {
            unsigned budget = 720;
            while (!pending.empty() && budget) {
                auto handle = pending.pop_back_val();
                auto* call = llvm::dyn_cast_or_null<llvm::CallInst>(handle);
                if (!call || !inlineable_record_call(*call, function, retain, release, field_access)) continue;
                unsigned cost = call->getCalledFunction()->getInstructionCount();
                if (!cost || cost > budget) continue;
                llvm::InlineFunctionInfo info;
                if (!llvm::InlineFunction(*call, info).isSuccess()) continue;
                budget -= cost;
                for (auto* inner : info.InlinedCallSites) {
                    auto* nested = llvm::dyn_cast<llvm::CallInst>(inner);
                    if (!nested || !inlineable_record_call(*nested, function, retain, release)) continue;
                    // Keep reads of immutable text visible to borrow_choice.
                    if (field_access && payload_access(*nested)) continue;
                    auto* callee = nested->getCalledFunction();
                    if (callee->hasFnAttribute("jvav.indirect_result") || callee->getInstructionCount() <= 24) pending.push_back(nested);
                }
            }

            llvm::FunctionPassManager simplify;
            simplify.addPass(llvm::SROAPass(llvm::SROAOptions::PreserveCFG));
            simplify.addPass(llvm::InstCombinePass());
            simplify.addPass(llvm::JumpThreadingPass());
            simplify.addPass(llvm::SimplifyCFGPass());
            simplify.addPass(llvm::ADCEPass());
            simplify.addPass(llvm::SimplifyCFGPass());
            analyses.invalidate(function, llvm::PreservedAnalyses::none());
            simplify.run(function, analyses);
        }

        template<class Collect>
        void collect_record_uses(llvm::AllocaInst& slot, Collect collect) {
            for (auto* user : slot.users()) {
                collect(user);
                // Include directly accessed fields and optional payloads.
                auto* part = llvm::dyn_cast<llvm::GetElementPtrInst>(user);
                if (part && part->hasAllConstantIndices())
                    for (auto* use : part->users()) collect(use);
            }
        }

        template<class Check>
        bool try_record_expansion(llvm::Function& function, const llvm::SmallSetVector<llvm::CallInst*, 8>& sites, llvm::FunctionAnalysisManager& analyses, llvm::Function* retain, llvm::Function* release, unsigned& attempts, bool field_access, Check check) {
            if (sites.size() > 12 || function.getInstructionCount() > 1536 ||
                llvm::any_of(function, [](const auto& block) { return block.hasAddressTaken(); })) return false;

            // Inlining only a subset can introduce more counter traffic. Try
            // the bounded expansion on a copy and keep it only on success.
            --attempts;
            llvm::ValueToValueMapTy mapping;
            auto* trial = llvm::CloneFunction(&function, mapping);
            llvm::SmallVector<llvm::WeakTrackingVH> pending;
            for (auto* call : sites) pending.push_back(mapping.lookup(call));
            expand_record_calls(*trial, std::move(pending), analyses, retain, release, field_access);
            const bool folded = trial->getInstructionCount() <= function.getInstructionCount() + 120 && check(mapping);
            analyses.clear(*trial, trial->getName());
            trial->eraseFromParent();
            if (!folded) return false;

            // Keep function identity and caller attributes intact. The
            // ordinary pass below rechecks ownership on the actual IR.
            llvm::SmallVector<llvm::WeakTrackingVH> calls;
            for (auto* call : sites) calls.push_back(call);
            expand_record_calls(function, std::move(calls), analyses, retain, release, field_access);
            return true;
        }

        // A small record returned into a local slot can keep its receiver
        // alive until the record is destroyed. Expose its constructor and
        // cleanup before LLVM expands retain/release into atomic operations.
        // The shape of the calls only selects candidates. The ownership
        // proof is still elide_copies, including all exceptional exits.
        bool expose_scoped_record(llvm::CallInst& make, llvm::FunctionAnalysisManager& analyses, llvm::Function* retain, llvm::Function* release, unsigned& attempts) {
            auto* factory = make.getCalledFunction();
            if (!factory || make.arg_size() < 2 || !factory->hasFnAttribute("jvav.indirect_result") ||
                !factory->getAttributes().hasParamAttr(0, borrowed_class)) return false;
            auto& function = *make.getFunction();
            auto* owner = llvm::dyn_cast<llvm::CallInst>(make.getArgOperand(0));
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(make.getArgOperand(make.arg_size() - 1));
            if (!owner || !owner->getCalledFunction() || !owner->getCalledFunction()->hasFnAttribute("jvav.returns_owned_class") ||
                !slot || !slot->isStaticAlloca() || !analyses.getResult<llvm::LoopAnalysis>(function).getLoopFor(make.getParent())) return false;

            auto eligible = [&](llvm::CallInst& site) { return inlineable_record_call(site, function, retain, release); };
            if (!eligible(make)) return false;
            llvm::SmallSetVector<llvm::CallInst*, 8> sites;
            auto cleanup = [&](llvm::User* user) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                if (call && call->arg_size() == 1 && call->getType()->isVoidTy() && eligible(*call)) sites.insert(call);
            };
            collect_record_uses(*slot, cleanup);
            if (sites.empty()) return false;
            for (auto* use : owner->users()) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(use);
                if (!call) return false;
                if (call == &make || counter(call, release, owner) || borrows_locally(*call, *owner)) continue;
                if (!eligible(*call) || call->arg_empty() || call->getArgOperand(0) != owner ||
                    !call->getCalledFunction()->getAttributes().hasParamAttr(0, borrowed_class)) return false;
                sites.insert(call);
            }
            sites.insert(&make);
            return try_record_expansion(function, sites, analyses, retain, release, attempts, false, [&](const llvm::ValueToValueMapTy& mapping) {
                auto* local = llvm::dyn_cast_or_null<llvm::CallInst>(mapping.lookup(owner));
                return local && local->getCalledFunction() && local->getCalledFunction()->hasFnAttribute("jvav.returns_owned_class") &&
                    elide_copies(*local, retain, release);
            });
        }

        // A constructor can retain a selected owner for the duration of
        // a field read. The trial must prove that the exact retain feeding
        // the constructor can be removed, including on exceptional exits.
        bool expose_record_choice(llvm::CallInst& make, llvm::FunctionAnalysisManager& analyses, llvm::Function* retain, llvm::Function* release, llvm::Function* size, llvm::Function* payload, unsigned& attempts) {
            auto* factory = make.getCalledFunction();
            if (!factory || make.arg_size() < 2 || !factory->hasFnAttribute("jvav.indirect_result")) return false;
            auto* copy = llvm::dyn_cast_or_null<llvm::CallInst>(make.getPrevNode());
            if (!copy || copy->getCalledFunction() != retain || copy->arg_size() != 1) return false;
            auto* value = llvm::dyn_cast<llvm::PHINode>(copy->getArgOperand(0));
            if (!value || value->getNumIncomingValues() != 2 || llvm::count(make.args(), value) != 1) return false;
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(make.getArgOperand(make.arg_size() - 1));
            auto& function = *make.getFunction();
            if (!slot || !slot->isStaticAlloca() || !inlineable_record_call(make, function, retain, release) ||
                !analyses.getResult<llvm::LoopAnalysis>(function).getLoopFor(make.getParent())) return false;
            llvm::SmallSetVector<llvm::CallInst*, 8> sites;
            collect_record_uses(*slot, [&](llvm::User* user) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                if (call && call != &make && inlineable_record_call(*call, function, retain, release, true)) sites.insert(call);
            });
            if (sites.empty()) return false;
            sites.insert(&make);
            return try_record_expansion(function, sites, analyses, retain, release, attempts, true, [&](const llvm::ValueToValueMapTy& mapping) {
                auto* selected = llvm::dyn_cast_or_null<llvm::PHINode>(mapping.lookup(value));
                llvm::WeakTrackingVH guard = mapping.lookup(copy);
                if (!selected || !guard) return false;
                borrow_choice(*selected, retain, release, size, payload);
                return !guard;
            });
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
                // A non-null class parameter accessed through a local reference stays live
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

    void elide_local_references(llvm::Module& module, llvm::FunctionAnalysisManager& analyses, bool optimize_loops) {
        auto* retain = module.getFunction(native_abi::retain);
        auto* release = module.getFunction(native_abi::release);
        if (!retain || !release) return;
        auto* payload = module.getFunction(native_abi::payload);
        auto* size = module.getFunction(native_abi::array_size);
        auto* array = module.getFunction(native_abi::new_zeroed_array);
        const bool local_bytes = array && array->hasFnAttribute("jvav.elidable_storage");
        if (local_bytes) array->removeFnAttr("jvav.elidable_storage");
        unsigned read_budget = 96;
        const bool view_reads = size && payload && size->hasLocalLinkage() && payload->hasLocalLinkage() &&
            read_only_access(size, read_budget) && read_only_access(payload, read_budget);
        llvm::FunctionPassManager promote;
        promote.addPass(llvm::PromotePass());
        // Remove constant failure paths after inlining. Otherwise dead incoming
        // values can hide the size and ownership of a local array at a join.
        llvm::FunctionPassManager initializers;
        initializers.addPass(llvm::SROAPass(llvm::SROAOptions::PreserveCFG));
        initializers.addPass(llvm::SimplifyCFGPass());
        initializers.addPass(llvm::InstCombinePass());
        initializers.addPass(llvm::SimplifyCFGPass());
        llvm::FunctionPassManager scalarize;
        scalarize.addPass(llvm::SROAPass(llvm::SROAOptions::PreserveCFG));
        scalarize.addPass(llvm::SimplifyCFGPass());
        scalarize.addPass(llvm::InstSimplifyPass());
        for (auto& function : module) {
            if (function.isDeclaration() || function.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                function.hasFnAttribute("jvav.crypto_primitive")) continue;
            const bool expand = optimize_loops && !function.hasFnAttribute("jvav.constant_time") && !function.getSubprogram();
            if (expand) {
                if (!function.hasOptSize() && expand_local_initializers(function)) {
                    analyses.invalidate(function, llvm::PreservedAnalyses::none());
                    initializers.run(function, analyses);
                }
                // Promote the local holding a selection before inspecting
                // its constructor uses. Most functions have no such join.
                const bool choices = view_reads && llvm::any_of(llvm::instructions(function), [retain](auto& op) {
                    auto* phi = llvm::dyn_cast<llvm::PHINode>(&op);
                    if (!phi || !phi->getType()->isPointerTy() || phi->getNumIncomingValues() != 2) return false;
                    for (unsigned i = 0; i < 2; ++i) {
                        auto* edge = phi->getIncomingBlock(i);
                        if (!counter(edge->getTerminator()->getPrevNode(), retain, phi->getIncomingValue(i))) return false;
                    }
                    return true;
                });
                if (choices) promote.run(function, analyses);
                // Bound failed trials as well as inlined instructions. Earlier
                // candidates can have uses that keep the record alive.
                unsigned attempts = 2;
                for (auto& op : llvm::instructions(function)) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                    if (!call) continue;
                    if (expose_scoped_record(*call, analyses, retain, release, attempts) || !attempts) break;
                    if (choices && (expose_record_choice(*call, analyses, retain, release, size, payload, attempts) || !attempts)) break;
                }
            }
            if (expand && llvm::any_of(llvm::instructions(function), [retain](auto& op) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                    return call && (reads_local_record(*call, retain) || handle_policy(*call) == "cache_read");
                })) scalarize.run(function, analyses);
            llvm::SmallVector<llvm::CallInst*> owners;
            llvm::SmallVector<llvm::CallInst*, 4> arrays;
            bool has_slots = false;
            llvm::SmallVector<llvm::CallInst*, 4> views;
            bool has_text = false;
            bool has_optional = false;
            bool repeated_retain = false;
            bool has_choice = false;
            for (auto& instruction : llvm::instructions(function)) {
                if (llvm::isa<llvm::LoadInst>(instruction)) {
                    if (instruction.getMetadata(class_handle_load)) has_slots = true;
                    if (instruction.getMetadata(optional_class_load)) has_optional = true;
                }
                auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
                auto* callee = call ? call->getCalledFunction() : nullptr;
                if (callee && callee->hasFnAttribute("jvav.returns_owned_class")) owners.push_back(call);
                if (view_reads && array && callee == array && array->hasLocalLinkage() && call->arg_size() == 2 && !call->hasOperandBundles()) arrays.push_back(call);
                if (call && payload_access(*call)) has_text = true;
                if (view_reads && callee == size) views.push_back(call);
                if (callee == retain && call->arg_size() == 1) {
                    if (counter(call->getPrevNode(), retain, call->getArgOperand(0))) repeated_retain = true;
                    if (optimize_loops && call->getNextNode() == call->getParent()->getTerminator() && call->getParent()->getSingleSuccessor()) has_choice = true;
                }
            }
            if (owners.empty() && arrays.empty() && views.empty() && !has_slots && !has_text && !has_optional && !repeated_retain && !has_choice) continue;
            // Promote the slots left by language-level inlining before LLVM
            // expands the runtime calls into individual counter operations.
            promote.run(function, analyses);
            for (auto* view : views) {
                if (local_bytes && expand) fold_immediate_span(*view, payload, retain, release, scalarize, analyses);
                fold_array_view(*view, payload, retain, release);
                forward_array_size(*view);
            }
            if (repeated_retain) {
                fold_field_initializers(function, retain, release);
                if (function.hasFnAttribute("jvav.indirect_result")) transfer_result_fields(function, retain, release);
            }
            if (view_reads && has_choice && !function.hasFnAttribute("jvav.constant_time")) {
                for (auto& block : function)
                    for (auto& value : block.phis()) borrow_choice(value, retain, release, size, payload);
            }
            for (auto* owner : owners) elide_copies(*owner, retain, release);
            // Bound the total extra stack space in each optimized function.
            unsigned budget = local_bytes && optimize_loops ? 256 : 0;
            for (auto* owner : arrays) {
                const auto width = bounded_array_width(*owner, budget);
                if (elide_copies(*owner, retain, release, payload, width != 0) && width) {
                    place_local_array(*owner, payload, width);
                    budget -= width;
                }
            }
            reference_operations arc{ retain, release, local_bytes && expand };
            if (has_text) {
                llvm::SmallSetVector<llvm::LoadInst*, 16> reads;
                for (auto& op : llvm::instructions(function)) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                    if (!call || !payload_access(*call)) continue;
                    fold_text_guard(*call, retain, release);
                    auto* load = llvm::dyn_cast<llvm::LoadInst>(call->getArgOperand(0));
                    if (load && load->isSimple()) reads.insert(load);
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
            // Let the lifetime analysis see the original accessor uses first.
            if (has_text && optimize_loops) {
                for (auto& op : llvm::instructions(function))
                    if (auto* comparison = llvm::dyn_cast<llvm::ICmpInst>(&op)) fold_string_identity(*comparison);
            }
            analyses.invalidate(function, llvm::PreservedAnalyses::none());
        }
        transfer_replacements(module, analyses, retain, release);
    }
}
