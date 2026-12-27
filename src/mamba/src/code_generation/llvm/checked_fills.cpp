#include <code_generation/llvm/loop_specialization.h>

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Analysis/ScalarEvolution.h>
#include <llvm/Analysis/ScalarEvolutionExpressions.h>
#include <llvm/IR/Dominators.h>
#include <llvm/Transforms/Utils/Local.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>

#include <optional>

namespace mamba::codegen {
    namespace {
#if LLVM_VERSION_MAJOR >= 23
        using conditional_branch = llvm::CondBrInst;
#else
        using conditional_branch = llvm::BranchInst;
#endif

        // A loop may update its bound only on reaching it, as in append
        // after reserve. On the first iteration the bound is the entry
        // value. Prove every update requires the equality edge, and that
        // the induction variable never reaches that entry value.
        bool stays_below(llvm::Loop& loop, conditional_branch& branch, llvm::Value* bound, llvm::Value* index, unsigned equal_edge, llvm::FunctionAnalysisManager& analyses) {
            auto* header = loop.getHeader();
            auto* limit = llvm::dyn_cast<llvm::PHINode>(bound);
            auto* before = loop.getLoopPreheader();
            auto* latch = loop.getLoopLatch();
            if (!limit || limit->getParent() != header || !before || !latch || limit->getNumIncomingValues() != 2) return false;
            auto* initial = llvm::dyn_cast<llvm::ConstantInt>(limit->getIncomingValueForBlock(before));
            auto* update = llvm::dyn_cast<llvm::PHINode>(limit->getIncomingValueForBlock(latch));
            const auto* changed = branch.getSuccessor(equal_edge);
            if (!initial || !update || !loop.contains(update) || update->getParent() != branch.getSuccessor(1 - equal_edge) ||
                update->getParent() == changed || update->getIncomingValueForBlock(header) != limit) return false;
            auto& fn = *header->getParent();
            auto& dom = analyses.getResult<llvm::DominatorTreeAnalysis>(fn);
            const llvm::BasicBlockEdge edge(header, changed);
            for (unsigned i = 0; i < update->getNumIncomingValues(); ++i) {
                if (update->getIncomingValue(i) != limit && !dom.dominates(edge, update->getIncomingBlock(i))) return false;
            }
            auto& evolution = analyses.getResult<llvm::ScalarEvolutionAnalysis>(fn);
            return evolution.getUnsignedRangeMax(evolution.getSCEV(index)).ult(initial->getValue());
        }

        // A cursor can advance or stay put on each iteration. Count all
        // paths, including those reached after a failed operation.
        std::optional<std::uint64_t> cursor_step(llvm::PHINode& cursor, llvm::Value* next) {
            if (next == &cursor) return 0;
            const auto* sum = llvm::dyn_cast<llvm::BinaryOperator>(next);
            if (!sum || sum->getOpcode() != llvm::Instruction::Add || sum->getOperand(0) != &cursor) return std::nullopt;
            const auto* amount = sum->getOperand(1);
            if (const auto* value = llvm::dyn_cast<llvm::ConstantInt>(amount)) return value->getZExtValue();
            if (const auto* bit = llvm::dyn_cast<llvm::ZExtInst>(amount); bit && bit->getSrcTy()->isIntegerTy(1)) return 1;
            return std::nullopt;
        }

        // A scoped cursor keeps the vector storage pinned until destruction.
        // Writes through its element pointer cannot modify the cursor object.
        // Prove that every write is either the cursor increment or an access
        // to the corresponding slot. Do not speculate past a callback or exit.
        bool forward_cursor_position(llvm::Loop& loop) {
            auto* before = loop.getLoopPreheader();
            if (!before || loop.getNumBlocks() != 1) return false;
            auto& block = *loop.getHeader();
            const auto& layout = block.getModule()->getDataLayout();
            auto* word = layout.getIntPtrType(block.getContext());
            for (auto& phi : block.phis()) {
                if (phi.getType() != word) continue;
                auto* reload = llvm::dyn_cast_or_null<llvm::LoadInst>(phi.getIncomingValueForBlock(&block));
                if (!reload || reload->getParent() != &block || !reload->isSimple()) continue;
                auto* position = reload->getPointerOperand();
                std::int64_t offset;
                auto* cursor = llvm::dyn_cast<llvm::CallInst>(llvm::GetPointerBaseWithConstantOffset(position, offset, layout));
                if (!cursor || !cursor->getCalledFunction() || !cursor->getCalledFunction()->hasFnAttribute("jvav.vector.cursor") ||
                    !loop.isLoopInvariant(cursor) || !loop.isLoopInvariant(position) || offset <= 0) continue;

                llvm::SmallVector<llvm::LoadInst*, 4> fields;
                llvm::StoreInst* update = nullptr;
                for (auto& op : block) {
                    if (auto* field = llvm::dyn_cast<llvm::LoadInst>(&op)) {
                        if (!field->isSimple()) return false;
                        std::int64_t start;
                        if (llvm::GetPointerBaseWithConstantOffset(field->getPointerOperand(), start, layout) != cursor) continue;
                        if (field == reload) continue;
                        if (!loop.isLoopInvariant(field->getPointerOperand()) || start <= 0 || start >= offset ||
                            layout.getTypeStoreSize(field->getType()) > static_cast<std::uint64_t>(offset - start)) return false;
                        fields.push_back(field);
                        continue;
                    }
                    if (llvm::isa<llvm::CallBase>(op) && !llvm::isa<llvm::IntrinsicInst>(op)) return false;
                    if (!op.mayWriteToMemory()) continue;
                    auto* store = llvm::dyn_cast<llvm::StoreInst>(&op);
                    if (!store || !store->isSimple()) return false;
                    if (store->getPointerOperand() == position) {
                        if (update || !store->comesBefore(reload) || cursor_step(phi, store->getValueOperand()) != 1) return false;
                        update = store;
                        continue;
                    }
                    auto* element = llvm::dyn_cast<llvm::GetElementPtrInst>(store->getPointerOperand());
                    if (!element || element->getNumIndices() != 1 || element->getOperand(1) != &phi ||
                        layout.getTypeAllocSize(element->getSourceElementType()) != layout.getTypeStoreSize(store->getValueOperand()->getType())) return false;
                    auto* data = llvm::dyn_cast<llvm::LoadInst>(element->getPointerOperand());
                    if (!data || !llvm::is_contained(fields, data)) return false;
                }
                if (!update) continue;
                for (auto* field : fields) field->moveBefore(*before, before->getTerminator()->getIterator());
                reload->replaceAllUsesWith(update->getValueOperand());
                reload->eraseFromParent();
                return true;
            }
            return false;
        }

        std::optional<std::uint64_t> maximum_step(llvm::PHINode& cursor, llvm::Value* update) {
            if (auto* choice = llvm::dyn_cast<llvm::SelectInst>(update)) {
                const auto a = cursor_step(cursor, choice->getTrueValue());
                const auto b = cursor_step(cursor, choice->getFalseValue());
                if (a && b) return std::max(*a, *b);
                return std::nullopt;
            }
            if (auto* merge = llvm::dyn_cast<llvm::PHINode>(update); merge && merge->getParent() != cursor.getParent()) {
                std::uint64_t largest = 0;
                for (auto& incoming : merge->incoming_values()) {
                    const auto amount = cursor_step(cursor, incoming);
                    if (!amount) return std::nullopt;
                    largest = std::max(largest, *amount);
                }
                return largest;
            }
            return cursor_step(cursor, update);
        }

        bool cursor_in_range(llvm::Loop& loop, llvm::ICmpInst& check, llvm::FunctionAnalysisManager& analyses) {
            if (check.getPredicate() != llvm::CmpInst::ICMP_ULT) return false;
            auto* cursor = llvm::dyn_cast<llvm::PHINode>(check.getOperand(0));
            const auto* limit = llvm::dyn_cast<llvm::ConstantInt>(check.getOperand(1));
            if (!cursor || !limit || limit->getBitWidth() > 64 || cursor->getParent() != loop.getHeader() || cursor->getNumIncomingValues() != 2) return false;
            auto* before = loop.getLoopPreheader();
            auto* latch = loop.getLoopLatch();
            if (!before || !latch) return false;
            const auto* start = llvm::dyn_cast<llvm::ConstantInt>(cursor->getIncomingValueForBlock(before));
            if (!start || start->getValue().uge(limit->getValue())) return false;
            const auto step = maximum_step(*cursor, cursor->getIncomingValueForBlock(latch));
            if (!step || *step == 0) return false;
            auto& evolution = analyses.getResult<llvm::ScalarEvolutionAnalysis>(*check.getFunction());
            const auto* backedges = llvm::dyn_cast<llvm::SCEVConstant>(evolution.getConstantMaxBackedgeTakenCount(&loop));
            if (!backedges || backedges->getAPInt().getActiveBits() > 64) return false;
            // At header visit k, cursor <= start + k * step. Divide first
            // so neither the proof nor the cursor can wrap before the check.
            return backedges->getAPInt().getZExtValue() <= (limit->getZExtValue() - 1 - start->getZExtValue()) / *step;
        }

        struct fill_store {
            llvm::GetElementPtrInst* address;
            unsigned stride;
            unsigned byte;
        };

        struct checked_fill {
            llvm::PHINode* index;
            llvm::Instruction* next;
            llvm::Value* bound;
            conditional_branch* backedge;
            llvm::SmallVector<llvm::LoadInst*, 12> reads;
            llvm::SmallVector<fill_store, 2> writes;
            llvm::SmallVector<std::pair<llvm::Value*, llvm::Value*>, 2> checks;
        };

        // Only a constant byte or an all-zero scalar can be repeated with memset.
        bool match_store(llvm::StoreInst& store, checked_fill& fill, const llvm::DataLayout& layout) {
            auto* address = llvm::dyn_cast<llvm::GetElementPtrInst>(store.getPointerOperand());
            auto* value = llvm::dyn_cast<llvm::Constant>(store.getValueOperand());
            if (!store.isSimple() || !address || address->getNumIndices() != 1 ||
                address->getPointerAddressSpace() != 0 || !value || fill.writes.size() >= 2) return false;
            auto* type = value->getType();
            if (!type->isIntegerTy(8) && !type->isIntegerTy(32) && !type->isIntegerTy(64) &&
                !type->isFloatTy() && !type->isDoubleTy()) return false;
            unsigned byte = 0;
            if (!value->isNullValue()) {
                if (!llvm::isa<llvm::ConstantInt>(value) || !type->isIntegerTy(8)) return false;
                byte = llvm::cast<llvm::ConstantInt>(value)->getZExtValue();
            }
            const auto stride = layout.getTypeStoreSize(type).getFixedValue();
            if (layout.getTypeAllocSize(address->getSourceElementType()) != stride) return false;
            for (const auto& [index, limit] : fill.checks) {
                if (index != address->getOperand(1)) continue;
                fill.writes.push_back({address, static_cast<unsigned>(stride), byte});
                return true;
            }
            return false;
        }

        llvm::BasicBlock* checked_successor(llvm::BasicBlock* block, llvm::Loop& loop,
                                            const llvm::SmallPtrSetImpl<llvm::Value*>& varying, checked_fill& fill) {
            auto* branch = llvm::dyn_cast<conditional_branch>(block->getTerminator());
            if (!branch || branch->getNumSuccessors() != 2) return nullptr;
            unsigned success = loop.contains(branch->getSuccessor(0)) ? 0 : 1;
            if (!loop.contains(branch->getSuccessor(success))) return nullptr;
            auto* failure = branch->getSuccessor(1 - success);
            auto* trap = llvm::dyn_cast<llvm::IntrinsicInst>(&failure->front());
            if (failure->size() != 2 || !trap || trap->getIntrinsicID() != llvm::Intrinsic::trap ||
                !llvm::isa<llvm::UnreachableInst>(failure->back())) return nullptr;
            if (varying.contains(branch->getCondition())) {
                auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
                if (!cmp) return nullptr;
                auto pred = success == 0 ? cmp->getPredicate() : cmp->getInversePredicate();
                auto* index = cmp->getOperand(0);
                auto* limit = cmp->getOperand(1);
                if (pred == llvm::ICmpInst::ICMP_UGT) std::swap(index, limit);
                else if (pred != llvm::ICmpInst::ICMP_ULT) return nullptr;
                if (!varying.contains(index) || !llvm::isa<llvm::SExtInst>(index) || varying.contains(limit)) return nullptr;
                fill.checks.emplace_back(index, limit);
            }
            return branch->getSuccessor(success);
        }

        // Walk the sole successful path. Track all values that vary with the
        // counter. In particular, a load must never depend on that counter.
        bool match_fill(llvm::Loop& loop, checked_fill& fill, const llvm::DataLayout& layout) {
            auto* latch = loop.getLoopLatch();
            if (!latch || !loop.isInnermost() || loop.getNumBlocks() > 8) return false;
            fill.index = loop.getCanonicalInductionVariable();
            fill.backedge = llvm::dyn_cast<conditional_branch>(latch->getTerminator());
            if (!fill.index || !fill.index->getType()->isIntegerTy(32) || !fill.backedge ||
                fill.backedge->getNumSuccessors() != 2 || fill.backedge->getSuccessor(0) != loop.getHeader() ||
                loop.contains(fill.backedge->getSuccessor(1))) return false;
            fill.next = llvm::cast<llvm::Instruction>(fill.index->getIncomingValueForBlock(latch));
            auto* test = llvm::dyn_cast<llvm::ICmpInst>(fill.backedge->getCondition());
            if (!test || test->getPredicate() != llvm::ICmpInst::ICMP_SLT || test->getOperand(0) != fill.next ||
                !test->hasOneUse() || !fill.next->hasNUses(2)) return false;
            fill.bound = test->getOperand(1);
            llvm::SmallPtrSet<llvm::Value*, 16> varying{fill.index, fill.next, test};
            auto* block = loop.getHeader();
            for (unsigned i = 0; i < loop.getNumBlocks(); ++i) {
                for (auto& op : *block) {
                    if (&op != fill.bound && llvm::any_of(op.users(), [&](auto* u) {
                        return !loop.contains(llvm::cast<llvm::Instruction>(u));
                    })) return false;
                    if (op.isTerminator() || &op == fill.index || &op == fill.next || &op == test) continue;
                    if (auto* phi = llvm::dyn_cast<llvm::PHINode>(&op)) {
                        if (block != loop.getHeader() || phi->getIncomingValueForBlock(latch) != fill.bound) return false;
                        continue;
                    }
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&op)) {
                        if (!match_store(*store, fill, layout)) return false;
                        continue;
                    }
                    if (!llvm::any_of(op.operands(), [&](auto& use) { return varying.contains(use.get()); })) {
                        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(&op)) {
                            if (!load->isSimple() || load->getPointerAddressSpace() != 0 || fill.reads.size() >= 12 ||
                                !load->getType()->isIntOrPtrTy() || layout.getTypeStoreSize(load->getType()) > 8) return false;
                            fill.reads.push_back(load);
                        } else if (!llvm::isa<llvm::GetElementPtrInst, llvm::ICmpInst>(op) &&
                                   op.getOpcode() != llvm::Instruction::Add && op.getOpcode() != llvm::Instruction::Mul)
                            return false;
                        continue;
                    }
                    // The only varying expression allowed is sign_extend(base + i).
                    if (op.getOpcode() == llvm::Instruction::Add) {
                        if ((op.getOperand(0) != fill.index || varying.contains(op.getOperand(1))) &&
                            (op.getOperand(1) != fill.index || varying.contains(op.getOperand(0)))) return false;
                    } else if (llvm::isa<llvm::SExtInst>(op)) {
                        if (!op.getType()->isIntegerTy(64) || !op.getOperand(0)->getType()->isIntegerTy(32)) return false;
                    } else if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&op)) {
                        if (varying.contains(gep->getPointerOperand()) || !gep->hasOneUse() ||
                            !llvm::isa<llvm::StoreInst>(*gep->user_begin())) return false;
                    } else if (auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(&op)) {
                        if (!cmp->hasOneUse() || *cmp->user_begin() != block->getTerminator()) return false;
                    } else return false;
                    varying.insert(&op);
                }
                if (block == latch)
                    return !fill.writes.empty() && !varying.contains(fill.bound) && i + 1 == loop.getNumBlocks();

                block = checked_successor(block, loop, varying, fill);
                if (!block) return false;
            }
            return false;
        }

        // Execute the first iteration normally, including its traps. A checked
        // tail can be filled in bulk only if none of the stores (including the
        // first) can change any of the loads that determine the next iteration.
        void emit_fill(checked_fill& fill, const llvm::DataLayout& layout) {
            auto* latch = fill.backedge->getParent();
            auto* header = fill.index->getParent();
            auto* join = latch->splitBasicBlock(fill.backedge->getIterator(), "fill.continue");
            latch->getTerminator()->eraseFromParent();
            auto& context = latch->getContext();
            auto* guard = llvm::BasicBlock::Create(context, "fill.check", latch->getParent(), join);
            auto* fast = llvm::BasicBlock::Create(context, "fill.tail", latch->getParent(), join);
            llvm::IRBuilder<> b(latch);
            // Amortize the range checks over at least sixteen elements. A
            // failed guard falls back once, without retrying on each iteration.
            b.CreateCondBr(b.CreateAnd(b.CreateICmpEQ(fill.index, b.getInt32(0)),
                                       b.CreateICmpSGE(fill.bound, b.getInt32(16))), guard, join);

            b.SetInsertPoint(guard);
            auto* count = b.CreateZExt(fill.bound, b.getInt64Ty());
            auto* remaining = b.CreateSub(count, b.getInt64(1));
            llvm::Value* safe = b.getTrue();
            for (auto& phi : header->phis()) {
                if (&phi != fill.index)
                    safe = b.CreateAnd(safe, b.CreateICmpEQ(b.CreateFreeze(&phi), fill.bound));
            }
            for (const auto& [index, limit] : fill.checks) {
                // Check the original signed addition as well as the unsigned
                // length comparison. Widen before computing the final index.
                auto* last = b.CreateAdd(index, remaining);
                safe = b.CreateAnd(safe, b.CreateICmpSGE(index, b.getInt64(0)));
                safe = b.CreateAnd(safe, b.CreateICmpULE(last, b.getInt64(INT32_MAX)));
                safe = b.CreateAnd(safe, b.CreateICmpULT(last, limit));
            }
            llvm::SmallVector<std::pair<llvm::Value*, llvm::Value*>, 14> ranges;
            for (auto* load : fill.reads)
                ranges.emplace_back(b.CreatePtrToInt(load->getPointerOperand(), b.getInt64Ty()),
                                    b.getInt64(layout.getTypeStoreSize(load->getType()).getFixedValue()));
            for (const auto& write : fill.writes) {
                auto* start = b.CreatePtrToInt(write.address, b.getInt64Ty());
                auto* bytes = b.CreateMul(count, b.getInt64(write.stride));
                // Two unsigned distances avoid overflowing an end pointer.
                for (auto [other, size] : ranges) {
                    safe = b.CreateAnd(safe, b.CreateICmpUGE(b.CreateSub(start, other), size));
                    safe = b.CreateAnd(safe, b.CreateICmpUGE(b.CreateSub(other, start), bytes));
                }
                ranges.emplace_back(start, bytes);
            }
            b.CreateCondBr(safe, fast, join);
            b.SetInsertPoint(fast);
            for (const auto& write : fill.writes) {
                auto* tail = b.CreateGEP(b.getInt8Ty(), write.address, b.getInt64(write.stride));
                b.CreateMemSet(tail, b.getInt8(write.byte), b.CreateMul(remaining, b.getInt64(write.stride)), llvm::Align(1));
            }
            b.CreateBr(join);
            b.SetInsertPoint(fill.backedge);
            auto* repeat = b.CreatePHI(b.getInt1Ty(), 3);
            repeat->addIncoming(fill.backedge->getCondition(), latch);
            repeat->addIncoming(b.getTrue(), guard);
            repeat->addIncoming(b.getFalse(), fast);
            fill.backedge->setCondition(repeat);
        }
    }

    llvm::PreservedAnalyses simplify_bound_updates::run(llvm::Function& fn, llvm::FunctionAnalysisManager& analyses) {
        if (fn.getSubprogram() || fn.hasFnAttribute(llvm::Attribute::OptimizeNone) || fn.hasFnAttribute("jvav.crypto_primitive"))
            return llvm::PreservedAnalyses::all();
        llvm::SmallVector<std::pair<conditional_branch*, bool>, 2> folds;
        llvm::SmallVector<llvm::ICmpInst*, 4> checks;
        for (auto* loop : analyses.getResult<llvm::LoopAnalysis>(fn).getLoopsInPreorder()) {
            for (auto& instruction : *loop->getHeader()) {
                if (auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(&instruction); cmp && cursor_in_range(*loop, *cmp, analyses)) checks.push_back(cmp);
            }
            auto* branch = llvm::dyn_cast<conditional_branch>(loop->getHeader()->getTerminator());
            if (!branch || branch->getNumSuccessors() != 2) continue;
            auto* check = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
            if (!check || !check->isEquality() || !check->getOperand(0)->getType()->isIntegerTy()) continue;
            const unsigned equal_edge = check->getPredicate() == llvm::CmpInst::ICMP_EQ ? 0 : 1;
            for (unsigned i = 0; i != 2; ++i) {
                if (!stays_below(*loop, *branch, check->getOperand(i), check->getOperand(1 - i), equal_edge, analyses)) continue;
                folds.emplace_back(branch, equal_edge != 0);
                break;
            }
        }
        if (folds.empty() && checks.empty()) {
            bool changed = false;
            for (auto* loop : analyses.getResult<llvm::LoopAnalysis>(fn).getLoopsInPreorder())
                changed |= forward_cursor_position(*loop);
            return changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all();
        }
        llvm::SmallPtrSet<llvm::BasicBlock*, 4> changed;
        for (auto* check : checks) {
            changed.insert(check->getParent());
            check->replaceAllUsesWith(llvm::ConstantInt::getTrue(fn.getContext()));
        }
        for (auto [branch, condition] : folds) {
            branch->setCondition(llvm::ConstantInt::getBool(fn.getContext(), condition));
            llvm::ConstantFoldTerminator(branch->getParent(), true);
        }
        for (auto* block : changed) {
            llvm::SimplifyInstructionsInBlock(block);
            llvm::ConstantFoldTerminator(block, true);
        }
        llvm::removeUnreachableBlocks(fn);
        return llvm::PreservedAnalyses::none();
    }

    void optimize_checked_fills(llvm::Module& module, llvm::FunctionAnalysisManager& analyses) {
        const auto& layout = module.getDataLayout();
        if (layout.getPointerSizeInBits() != 64 || layout.isNonIntegralAddressSpace(0)) return;
        if (auto* fn = module.getFunction("memset"); fn && !fn->isDeclaration()) return;
        for (auto& fn : module) {
            if (fn.isDeclaration() || fn.getSubprogram() || fn.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                fn.hasFnAttribute("jvav.crypto_primitive")) continue;
            llvm::SmallVector<checked_fill, 2> fills;
            for (auto* loop : analyses.getResult<llvm::LoopAnalysis>(fn).getLoopsInPreorder()) {
                checked_fill fill;
                if (match_fill(*loop, fill, layout)) fills.push_back(std::move(fill));
            }
            for (auto& fill : fills) emit_fill(fill, layout);
            if (!fills.empty()) analyses.invalidate(fn, llvm::PreservedAnalyses::none());
        }
    }
}
