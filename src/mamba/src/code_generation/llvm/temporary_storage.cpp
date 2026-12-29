#include "temporary_storage.h"
#include "selection.h"
#include <code_generation/llvm/reference_elision.h>

#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PatternMatch.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/Mem2Reg.h>
#include <llvm/Transforms/Utils/Local.h>

namespace mamba::codegen {
    namespace {
        using namespace llvm::PatternMatch;

        // A replaceable allocator may observe each operation, even when
        // the value never leaves its caller. Require the bound native pair.
        bool calls_native_pool(const llvm::Function& operation, llvm::StringRef attribute) {
            for (auto& inst : llvm::instructions(operation)) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&inst);
                auto* target = call ? call->getCalledFunction() : nullptr;
                if (target && !target->isDeclaration() && !target->isInterposable() && target->hasFnAttribute(attribute)) return true;
            }
            return false;
        }

        bool scalar_accesses_only(llvm::CallInst& address, unsigned width) {
            for (auto* use : address.users()) {
                if (auto* read = llvm::dyn_cast<llvm::LoadInst>(use)) {
                    if (!read->isSimple() || !read->getType()->isIntegerTy(width)) return false;
                } else if (auto* write = llvm::dyn_cast<llvm::StoreInst>(use)) {
                    if (!write->isSimple() || write->getPointerOperand() != &address || !write->getValueOperand()->getType()->isIntegerTy(width)) return false;
                } else return false;
            }
            return true;
        }

        // A local indirect<integer> can keep a private slot on the stack
        // if its address is only used for ordinary scalar reads and writes.
        // Copies still receive independent storage, including copies that escape.
        struct local_indirect {
            llvm::CallInst* initialize = nullptr;
            llvm::SmallVector<llvm::CallInst*, 2> drops;
            unsigned width = 0;

            bool inspect(llvm::AllocaInst& owner) {
                if (!owner.isStaticAlloca() || owner.isArrayAllocation() || owner.getAddressSpace() != 0) return false;
                for (auto* user : owner.users()) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                    auto* op = call ? call->getCalledFunction() : nullptr;
                    if (!op || op->isDeclaration() || op->isInterposable() || call->hasOperandBundles() ||
                        call->isMustTailCall() || !op->hasFnAttribute("jvav.indirect")) return false;
                    unsigned bits;
                    if (op->getFnAttribute("jvav.indirect").getValueAsString().getAsInteger(10, bits) || (width && width != bits)) return false;
                    width = bits;
                    auto name = op->getName();
                    if (name.starts_with("std.memory.indirect$$deinit$")) {
                        if (!calls_native_pool(*op, "jvav.pool.release")) return false;
                        drops.push_back(call);
                    } else if (name.starts_with("std.memory.$operator_deref$")) {
                        if (!scalar_accesses_only(*call, width)) return false;
                    } else {
                        const bool copy = name.starts_with("std.memory.indirect$$copy$");
                        if (!copy && !name.starts_with("std.memory.indirect$$constructor$")) return false;
                        if (call->arg_size() != 2 || !call->getType()->isVoidTy()) return false;
                        if (copy && call->getArgOperand(0) == &owner && call->getArgOperand(1) != &owner) continue;
                        if (initialize || call->getArgOperand(1) != &owner) return false;
                        auto* input = call->getArgOperand(0)->getType();
                        if (copy ? !input->isPointerTy() : !input->isIntegerTy(width)) return false;
                        if (!calls_native_pool(*op, "jvav.pool.allocate")) return false;
                        initialize = call;
                    }
                }
                return initialize && !drops.empty();
            }

            void lower() const {
                llvm::IRBuilder<> b(initialize);
                auto* type = b.getIntNTy(width);
                auto* source = initialize->getArgOperand(0);
                if (source->getType()->isPointerTy()) {
                    auto* data = b.CreateAlignedLoad(b.getPtrTy(), source, llvm::Align(1));
                    source = b.CreateAlignedLoad(type, data, llvm::Align(1));
                }
                llvm::IRBuilder<> entry(&*initialize->getFunction()->getEntryBlock().getFirstInsertionPt());
                auto* slot = entry.CreateAlloca(type, nullptr, "indirect.value");
                b.CreateStore(source, slot);
                b.CreateAlignedStore(slot, initialize->getArgOperand(1), llvm::Align(1));
                initialize->eraseFromParent();
                for (auto* drop : drops) drop->eraseFromParent();
            }
        };

        bool promote_indirect_values(llvm::Function& fn) {
            llvm::SmallVector<local_indirect, 4> values;
            for (auto& inst : fn.getEntryBlock()) {
                auto* local = llvm::dyn_cast<llvm::AllocaInst>(&inst);
                if (!local || !local->getAllocatedType()->isStructTy()) continue;
                local_indirect plan;
                if (plan.inspect(*local)) values.push_back(std::move(plan));
                // Cap the extra stack space before scalar replacement at 256 bytes.
                if (values.size() == 32) break;
            }
            for (auto& value : values) value.lower();
            return !values.empty();
        }

        struct pool_operations {
            llvm::Function* allocate = nullptr;
            llvm::Function* release = nullptr;
        };

        struct buffer {
            llvm::CallInst* allocation;
            llvm::CallInst* release;
        };

        // The loan proof already excludes publication, callbacks and element
        // destruction. Restrict scalar replacement to the smaller interface
        // that cannot observe the object's identity, revision or capacity.
        struct temporary {
            llvm::CallInst* reserve = nullptr;
            llvm::CallInst* drop = nullptr;
            llvm::GetElementPtrInst* reset = nullptr;
            llvm::SmallVector<llvm::CallInst*> writes;
            llvm::SmallVector<llvm::CallInst*> reads;

            bool inspect(llvm::CallInst& create, llvm::StringRef pool) {
                for (auto* use : create.users()) {
                    if (auto* address = llvm::dyn_cast<llvm::GetElementPtrInst>(use)) {
                        if (reset || !address->hasOneUse()) return false;
                        auto* clear = llvm::dyn_cast<llvm::StoreInst>(*address->user_begin());
                        if (!clear || !clear->getMetadata("jvav.borrow_end")) return false;
                        reset = address;
                        continue;
                    }
                    auto* call = llvm::dyn_cast<llvm::CallInst>(use);
                    if (!call || call->hasOperandBundles() || call->arg_empty() || call->getArgOperand(0) != &create) return false;
                    auto* op = call->getCalledFunction();
                    if (!op || op->isInterposable()) return false;
                    if (op->getName() == "std.detail.native.release") {
                        if (drop || call->arg_size() != 1) return false;
                        drop = call;
                        continue;
                    }
                    if (call->arg_size() != 2 || !op->hasFnAttribute("jvav.vector.pool") ||
                        op->getFnAttribute("jvav.vector.pool").getValueAsString() != pool) return false;
                    if (op->hasFnAttribute("jvav.vector.reserve")) {
                        if (reserve || call->getParent() != create.getParent()) return false;
                        reserve = call;
                    } else if (op->hasFnAttribute("jvav.bounded_append") && call->getMetadata("jvav.contained_borrow")) {
                        if (!call->getArgOperand(1)->getType()->isPointerTy()) return false;
                        writes.push_back(call);
                    } else if (op->hasFnAttribute("jvav.vector.get")) reads.push_back(call);
                    else return false;
                }
                if (!reserve || !drop || !reset || writes.empty()) return false;
                for (auto* write : writes)
                    if (write->getParent() == reserve->getParent() && write->comesBefore(reserve)) return false;
                for (auto* read : reads)
                    if (read->getParent() == reserve->getParent() && read->comesBefore(reserve)) return false;
                return true;
            }

            buffer lower(llvm::CallInst& create, pool_operations pool) const {
                auto& entry = create.getFunction()->getEntryBlock();
                llvm::IRBuilder<> local(&*entry.getFirstInsertionPt());
                auto* count = reserve->getArgOperand(1);
                auto* word = count->getType();
                auto* length = local.CreateAlloca(word, nullptr, "slots.used");
                // Keep the original typed calls, including zero length, checked
                // byte multiplication, alignment and allocation failure.
                auto* receiver = local.CreateAlloca(local.getInt8Ty(), nullptr, "slots.pool");
                llvm::IRBuilder<> begin(reserve);
                auto* slots = begin.CreateCall(pool.allocate, {receiver, count}, "slots");
                begin.CreateStore(llvm::Constant::getNullValue(word), length);
                for (auto* write : writes) {
                    llvm::IRBuilder<> b(write);
                    auto* i = b.CreateLoad(word, length);
                    auto* dest = b.CreateGEP(b.getPtrTy(), slots, i);
                    auto* store = b.CreateStore(write->getArgOperand(1), dest);
                    store->setMetadata("jvav.borrowed_slot", llvm::MDNode::get(b.getContext(), {}));
                    b.CreateStore(b.CreateAdd(i, llvm::ConstantInt::get(word, 1)), length);
                    write->eraseFromParent();
                }
                for (auto* read : reads) {
                    llvm::IRBuilder<> b(read);
                    auto* i = read->getArgOperand(1);
                    auto* invalid = b.CreateICmpUGE(i, b.CreateLoad(word, length));
                    auto* failure = llvm::SplitBlockAndInsertIfThen(invalid, read, true);
                    llvm::IRBuilder<>(failure).CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
                    b.SetInsertPoint(read);
                    llvm::cast<llvm::Instruction>(invalid)->setMetadata("jvav.slots_check", llvm::MDNode::get(b.getContext(), {}));
                    read->replaceAllUsesWith(b.CreateGEP(b.getPtrTy(), slots, i));
                    read->eraseFromParent();
                }
                auto* release = llvm::IRBuilder<>(drop).CreateCall(pool.release, {receiver, slots, count});
                llvm::cast<llvm::Instruction>(*reset->user_begin())->eraseFromParent();
                reset->eraseFromParent();
                drop->eraseFromParent();
                reserve->eraseFromParent();
                create.eraseFromParent();
                return {slots, release};
            }
        };

        // Prove equality modulo the narrower counter's width. Pair incoming
        // edges by predecessor so a skipped append must skip both advances.
        bool equal_low_bits(llvm::Value* a, llvm::Value* b, unsigned width,
            llvm::SmallVectorImpl<std::pair<llvm::Value*, llvm::Value*>>& seen) {
            if (a == b) return true;
            if (seen.size() >= 32) return false;
            const auto pair = std::pair{a, b};
            if (llvm::is_contained(seen, pair)) return true;
            seen.push_back(pair);
            if (auto* l = llvm::dyn_cast<llvm::ConstantInt>(a)) {
                auto* r = llvm::dyn_cast<llvm::ConstantInt>(b);
                return r && l->getValue().zextOrTrunc(width) == r->getValue().zextOrTrunc(width);
            }
            auto* p = llvm::dyn_cast<llvm::PHINode>(a);
            auto* q = llvm::dyn_cast<llvm::PHINode>(b);
            if (p && q && p->getParent() == q->getParent()) {
                for (unsigned i = 0; i < p->getNumIncomingValues(); ++i) {
                    auto* other = q->getIncomingValueForBlock(p->getIncomingBlock(i));
                    if (!other || !equal_low_bits(p->getIncomingValue(i), other, width, seen)) return false;
                }
                return true;
            }
            llvm::Value *x, *y;
            return match(a, m_c_Add(m_Value(x), m_One())) && match(b, m_c_Add(m_Value(y), m_One())) &&
                equal_low_bits(x, y, width, seen);
        }

        // The true edge of a zero-based unit-stride loop establishes a
        // positive limit even for signed counters. The latch cannot wrap.
        bool positive_on_entry(llvm::Loop& loop, llvm::Value* bound, llvm::BasicBlock* access, const llvm::DominatorTree& dom) {
            auto* header = loop.getHeader();
            auto* pre = loop.getLoopPreheader();
            auto* latch = loop.getLoopLatch();
            auto* end = header->getTerminator();
            if (!pre || !latch || !loop.isLoopInvariant(bound) || end->getNumSuccessors() != 2) return false;
#if LLVM_VERSION_MAJOR >= 23
            if (!llvm::isa<llvm::CondBrInst>(end)) return false;
#else
            if (!llvm::isa<llvm::BranchInst>(end)) return false;
#endif
            auto* test = llvm::dyn_cast<llvm::ICmpInst>(end->getOperand(0));
            if (!test || test->getOperand(1) != bound || (test->getPredicate() != llvm::ICmpInst::ICMP_SLT &&
                test->getPredicate() != llvm::ICmpInst::ICMP_ULT)) return false;
            auto* counter = llvm::dyn_cast<llvm::PHINode>(test->getOperand(0));
            if (!counter || counter->getParent() != header || counter->getNumIncomingValues() != 2 ||
                !match(counter->getIncomingValueForBlock(pre), m_Zero()) ||
                !match(counter->getIncomingValueForBlock(latch), m_c_Add(m_Specific(counter), m_One()))) return false;
            llvm::BasicBlockEdge entered(header, end->getSuccessor(0));
            return dom.dominates(entered, access) && dom.dominates(entered, latch);
        }

        void simplify_masked_reads(llvm::Function& fn, llvm::FunctionAnalysisManager& analyses) {
            auto& dom = analyses.getResult<llvm::DominatorTreeAnalysis>(fn);
            auto& loops = analyses.getResult<llvm::LoopAnalysis>(fn);
            llvm::SmallVector<llvm::Instruction*> checks;
            for (auto& block : fn) {
                auto* end = block.getTerminator();
                if (end->getNumSuccessors() != 2) continue;
                auto* guard = llvm::dyn_cast<llvm::ICmpInst>(end->getOperand(0));
                if (!guard || !guard->getMetadata("jvav.slots_check") || guard->getPredicate() != llvm::ICmpInst::ICMP_UGE) continue;
                auto* loop = loops.getLoopFor(&block);
                if (!loop || !loop->isInnermost()) continue;
                auto* index = guard->getOperand(0);
                auto* length = guard->getOperand(1);
                if (llvm::isa<llvm::SExtInst, llvm::ZExtInst>(index)) index = llvm::cast<llvm::CastInst>(index)->getOperand(0);
                llvm::Value* count;
                if (!match(index, m_c_And(m_Value(), m_Add(m_Value(count), m_AllOnes()))) &&
                    !match(index, m_c_And(m_Value(), m_Sub(m_Value(count), m_One())))) continue;
                if (!positive_on_entry(*loop, count, &block, dom)) continue;
                if (llvm::isa<llvm::SExtInst>(guard->getOperand(0)) &&
                    llvm::cast<llvm::ICmpInst>(loop->getHeader()->getTerminator()->getOperand(0))->isUnsigned()) continue;
                llvm::SmallVector<std::pair<llvm::Value*, llvm::Value*>> pairs;
                if (!equal_low_bits(count, length, count->getType()->getIntegerBitWidth(), pairs)) continue;
                checks.push_back(end);
            }
            for (auto* end : checks) {
                end->setOperand(0, llvm::ConstantInt::getFalse(fn.getContext()));
                llvm::ConstantFoldTerminator(end->getParent(), true);
            }
        }

        void promote(llvm::Function& fn, llvm::FunctionAnalysisManager& analyses) {
            analyses.invalidate(fn, llvm::PreservedAnalyses::none());
            llvm::FunctionPassManager passes;
            passes.addPass(llvm::PromotePass());
            passes.run(fn, analyses);
        }

        // A private alternative receives storage from the caller. The public
        // entry still performs both operations. No identity, element or
        // allocator state from a previous invocation may be observed.
        bool replayable(llvm::Function& fn, buffer pair) {
            if (fn.isVarArg() || fn.cannotDuplicate() || fn.isInterposable() || fn.getSubprogram() || fn.getInstructionCount() > 384 ||
                !fn.getReturnType()->isIntegerTy() || fn.hasFnAttribute(llvm::Attribute::NoInline)) return false;
            unsigned budget = 1024;
            for (auto& inst : llvm::instructions(fn)) {
                if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
                    if (ret->getParent() != pair.release->getParent()) return false;
                } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
                    if (call == pair.allocation || call == pair.release) continue;
                    if (call->hasOperandBundles() || !read_only_access(call->getCalledFunction(), budget)) return false;
                } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
                    if (!store->isSimple() || !store->getMetadata("jvav.borrowed_slot")) return false;
                } else if (llvm::isa<llvm::CallBase>(inst) || inst.mayHaveSideEffects()) return false;
            }
            // A precondition or early return before the original request
            // must never acquire storage speculatively.
            for (auto* block = &fn.getEntryBlock();;) {
                if (block == pair.allocation->getParent()) return true;
                if (block->getTerminator()->getNumSuccessors() != 1 || !budget--) return false;
                block = block->getTerminator()->getSuccessor(0);
            }
        }

        llvm::Function* with_storage(llvm::Function& original, buffer pair) {
            auto* type = original.getFunctionType();
            llvm::SmallVector<llvm::Type*> args(type->params());
            args.push_back(pair.allocation->getType());
            auto* signature = llvm::FunctionType::get(type->getReturnType(), args, false);
            auto* local = llvm::Function::Create(signature, llvm::GlobalValue::InternalLinkage,
                original.getName() + ".with_storage", original.getParent());
            llvm::ValueToValueMapTy mapping;
            for (auto& arg : original.args()) mapping[&arg] = local->getArg(arg.getArgNo());
            llvm::SmallVector<llvm::ReturnInst*> returns;
            llvm::CloneFunctionInto(local, &original, mapping, llvm::CloneFunctionChangeType::LocalChangesOnly, returns);
            local->setDSOLocal(true);
            local->setComdat(nullptr);
            auto* slots = local->getArg(original.arg_size());
            slots->setName("slots");
            slots->addAttr(llvm::Attribute::NoAlias);
            auto* count = pair.allocation->getArgOperand(1);
            if (auto* cast = llvm::dyn_cast<llvm::CastInst>(count)) count = cast->getOperand(0);
            if (auto* n = llvm::dyn_cast<llvm::Argument>(count))
                slots->addAttr(llvm::Attribute::get(local->getContext(), "jvav.capacity", std::to_string(n->getArgNo())));
            auto* request = llvm::cast<llvm::Instruction>(mapping.lookup(pair.allocation));
            llvm::cast<llvm::Instruction>(mapping.lookup(pair.release))->eraseFromParent();
            request->replaceAllUsesWith(slots);
            request->eraseFromParent();
            return local;
        }

        void bypass_storage(llvm::CallInst& site, selection_mapping mapping) {
            llvm::Instruction *direct, *buffered;
            llvm::SplitBlockAndInsertIfThenElse(mapping.enabled, &site, &direct, &buffered);
            llvm::IRBuilder<> b(direct);
            llvm::SmallVector<llvm::Value*> args(site.args());
            args.push_back(llvm::ConstantPointerNull::get(b.getPtrTy()));
            auto* call = b.CreateCall(mapping.function, args);
            call->setCallingConv(site.getCallingConv());
            call->setAttributes(site.getAttributes());
            auto* join = site.getParent();
            site.moveBefore(*buffered->getParent(), buffered->getIterator());
            b.SetInsertPoint(&join->front());
            auto* result = b.CreatePHI(site.getType(), 2);
            site.replaceAllUsesWith(result);
            result->addIncoming(call, direct->getParent());
            result->addIncoming(&site, buffered->getParent());
        }

        bool reuse_storage(llvm::CallInst& site, buffer pair, llvm::Function*& variant, llvm::Loop& loop) {
            auto* before = loop.getLoopPreheader();
            auto* exit = loop.getExitBlock();
            if (!before || !exit || !exit->getSinglePredecessor() || !loop.isInnermost() ||
                site.hasOperandBundles() || site.isConvergent() || site.isTailCall() || site.isNoInline()) return false;
            auto* bound = pair.allocation->getArgOperand(1);
            auto* cast = llvm::dyn_cast<llvm::CastInst>(bound);
            if (cast && !llvm::isa<llvm::ZExtInst, llvm::SExtInst>(cast)) return false;
            auto* source = cast ? cast->getOperand(0) : bound;
            if (auto* parameter = llvm::dyn_cast<llvm::Argument>(source)) {
                source = site.getArgOperand(parameter->getArgNo());
                if (!loop.isLoopInvariant(source)) return false;
            } else if (!llvm::isa<llvm::ConstantInt>(source)) return false;

            unsigned budget = 1024;
            for (auto* block : loop.blocks()) {
                if (llvm::succ_empty(block)) return false;
                for (auto& op : *block) {
                    if (&op == &site) continue;
                    if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) {
                        if (call->hasOperandBundles() || !read_only_access(call->getCalledFunction(), budget)) return false;
                    } else if (llvm::isa<llvm::CallBase>(op) || op.mayHaveSideEffects()) return false;
                }
            }

            // Lazy first use handles zero trips and conditional calls. Loop
            // invariance makes the count at cleanup the original request.
            if (!variant) variant = with_storage(*site.getCalledFunction(), pair);
            llvm::IRBuilder<> entry(&*site.getFunction()->getEntryBlock().getFirstInsertionPt());
            auto* pool = entry.CreateAlloca(entry.getInt8Ty(), nullptr, "loop.pool");
            auto* saved = entry.CreateAlloca(entry.getPtrTy(), nullptr, "loop.slots");
            llvm::IRBuilder<> init(before->getTerminator());
            init.CreateStore(llvm::ConstantPointerNull::get(init.getPtrTy()), saved);
            auto* count = cast ? init.CreateCast(cast->getOpcode(), source, bound->getType()) : source;
            selection_mapping mapping;
            count = selection_capacity(init, count, site, loop, *variant, mapping);
            if (mapping.function) bypass_storage(site, mapping);
            llvm::IRBuilder<> first(&site);
            auto* empty = first.CreateIsNull(first.CreateLoad(first.getPtrTy(), saved));
            llvm::IRBuilder<> acquire(llvm::SplitBlockAndInsertIfThen(empty, &site, false));
            auto* slots = acquire.CreateCall(pair.allocation->getCalledFunction(), {pool, count});
            acquire.CreateStore(slots, saved);
            llvm::IRBuilder<> call(&site);
            llvm::SmallVector<llvm::Value*> args(site.args());
            args.push_back(call.CreateLoad(call.getPtrTy(), saved));
            auto* replace = call.CreateCall(variant, args);
            replace->setCallingConv(site.getCallingConv());
            replace->setAttributes(site.getAttributes());
            site.replaceAllUsesWith(replace);
            site.eraseFromParent();

            auto* point = &*exit->getFirstInsertionPt();
            llvm::IRBuilder<> after(point);
            auto* live = after.CreateLoad(after.getPtrTy(), saved);
            llvm::IRBuilder<> cleanup(llvm::SplitBlockAndInsertIfThen(after.CreateIsNotNull(live), point, false));
            cleanup.CreateCall(pair.release->getCalledFunction(), {pool, live, count});
            return true;
        }

        void reuse_in_callers(llvm::Function& fn, buffer pair, llvm::FunctionAnalysisManager& analyses) {
            if (!replayable(fn, pair)) return;
            llvm::Function* variant = nullptr;
            llvm::SmallVector<llvm::CallInst*> sites;
            for (auto* user : fn.users()) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                if (call && call->getCalledFunction() == &fn && call->getFunction() != &fn) sites.push_back(call);
            }
            for (auto* site : sites) {
                auto& caller = *site->getFunction();
                if (caller.getSubprogram() || caller.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                    caller.hasFnAttribute("jvav.crypto_primitive")) continue;
                if (!analyses.getResult<llvm::LoopAnalysis>(caller).getLoopFor(site->getParent())) continue;
                promote(caller, analyses);
                auto* loop = analyses.getResult<llvm::LoopAnalysis>(caller).getLoopFor(site->getParent());
                if (loop && reuse_storage(*site, pair, variant, *loop)) promote(caller, analyses);
            }
        }
    }

    void optimize_temporary_storage(llvm::Module& module, llvm::FunctionAnalysisManager& analyses, bool deposit) {
        bool has_indirect = false;
        llvm::StringMap<pool_operations> pools;
        for (auto& fn : module) {
            if (fn.isDeclaration() || fn.isInterposable()) continue;
            has_indirect |= fn.hasFnAttribute("jvav.indirect");
            if (fn.hasFnAttribute("jvav.pool.allocate"))
                pools[fn.getFnAttribute("jvav.pool.allocate").getValueAsString()].allocate = &fn;
            if (fn.hasFnAttribute("jvav.pool.release"))
                pools[fn.getFnAttribute("jvav.pool.release").getValueAsString()].release = &fn;
        }
        if (pools.empty()) return;
        llvm::SmallVector<std::pair<llvm::Function*, buffer>> candidates;
        for (auto& fn : module) {
            if (fn.isDeclaration() || fn.getSubprogram() || fn.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                fn.hasFnAttribute("jvav.crypto_primitive")) continue;
            if (has_indirect && !fn.hasFnAttribute("jvav.constant_time") && promote_indirect_values(fn))
                analyses.invalidate(fn, llvm::PreservedAnalyses::none());
            llvm::SmallVector<llvm::CallInst*> targets;
            for (auto& op : llvm::instructions(fn)) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                auto* callee = call ? call->getCalledFunction() : nullptr;
                if (callee && callee->hasFnAttribute("jvav.vector.empty") && callee->hasFnAttribute("jvav.vector.pool") &&
                    !callee->isInterposable() && !call->hasOperandBundles()) targets.push_back(call);
            }
            llvm::SmallVector<buffer> buffers;
            for (auto* create : targets) {
                const auto id = create->getCalledFunction()->getFnAttribute("jvav.vector.pool").getValueAsString();
                const auto pool = pools.lookup(id);
                temporary temp;
                if (!pool.allocate || !pool.release || !temp.inspect(*create, id)) continue;
                buffers.push_back(temp.lower(*create, pool));
            }
            if (buffers.empty()) continue;
            promote(fn, analyses);
            simplify_masked_reads(fn, analyses);
            analyses.invalidate(fn, llvm::PreservedAnalyses::none());
            // Only the bundled indexed read guarantees initialized slots
            // across the entire visible range, including skipped indices.
            for (auto& op : llvm::instructions(fn)) {
                auto* load = llvm::dyn_cast<llvm::LoadInst>(&op);
                if (!load || !load->getMetadata(class_handle_load)) continue;
                auto* call = llvm::dyn_cast<llvm::CallInst>(load->getPointerOperand());
                if (call && call->getCalledFunction() && call->getCalledFunction()->hasFnAttribute("jvav.vector.get"))
                    load->setMetadata("jvav.initialized_range", llvm::MDNode::get(fn.getContext(), {}));
            }
            hoist_borrowed_reads(fn, analyses);
            analyses.invalidate(fn, llvm::PreservedAnalyses::none());
            if (buffers.size() == 1) candidates.emplace_back(&fn, buffers.front());
        }
        for (auto [fn, pair] : candidates) reuse_in_callers(*fn, pair, analyses);
        optimize_selections(module, analyses, deposit);
    }
}
