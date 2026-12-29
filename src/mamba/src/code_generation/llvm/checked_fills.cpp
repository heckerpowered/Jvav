#include <code_generation/llvm/loop_specialization.h>

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Analysis/ScalarEvolution.h>
#include <llvm/Analysis/ScalarEvolutionExpressions.h>
#include <llvm/IR/Dominators.h>
#include <llvm/Transforms/Scalar/LICM.h>
#include <llvm/Transforms/Scalar/LoopPassManager.h>
#include <llvm/Transforms/Scalar/LoopRotation.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/Local.h>
#include <llvm/Transforms/Utils/LoopUtils.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PatternMatch.h>

#include <numeric>
#include <optional>

namespace mamba::codegen {
    namespace {
#if LLVM_VERSION_MAJOR >= 23
        using conditional_branch = llvm::CondBrInst;
        using direct_branch = llvm::UncondBrInst;
#else
        using conditional_branch = llvm::BranchInst;
        using direct_branch = llvm::BranchInst;
#endif

        // If the header chooses the idle path, nothing except the counter
        // changes on the back edge. The condition is then the same for every
        // remaining iteration. The active path can still change it freely.
        bool skip_idle_iterations(llvm::Loop& loop, llvm::FunctionAnalysisManager& analyses) {
            auto* head = loop.getHeader();
            auto* latch = loop.getLoopLatch();
            if (!latch || head == latch || head->size() > 32 || latch->size() != 3) return false;
            auto* first = llvm::dyn_cast<conditional_branch>(head->getTerminator());
            auto* last = llvm::dyn_cast<conditional_branch>(latch->getTerminator());
            if (!first || !last || first->getNumSuccessors() != 2 || last->getNumSuccessors() != 2) return false;
            const unsigned idle = first->getSuccessor(0) == latch ? 0 : 1;
            if (first->getSuccessor(idle) != latch || first->getSuccessor(1 - idle) == latch) return false;
            const unsigned done = last->getSuccessor(0) == head ? 1 : 0;
            auto* exit = last->getSuccessor(done);
            if (loop.contains(exit) || !exit->phis().empty()) return false;
            auto* test = llvm::dyn_cast<llvm::ICmpInst>(last->getCondition());
            auto* counter = loop.getCanonicalInductionVariable();
            if (!test || !counter || test->getParent() != latch ||
                test->getPredicate() != (done == 0 ? llvm::CmpInst::ICMP_EQ : llvm::CmpInst::ICMP_NE) ||
                test->getOperand(0) != &latch->front() || test->getOperand(0) != counter->getIncomingValueForBlock(latch)) return false;
            auto* limit = llvm::dyn_cast<llvm::ConstantInt>(test->getOperand(1));
            if (!limit || !limit->getValue().isStrictlyPositive()) return false;

            // Only allow ordinary reads and deterministic scalar expressions.
            // Operands defined in the header precede their users except PHIs.
            llvm::SmallPtrSet<llvm::Value*, 8> varying;
            for (auto& op : *head) {
                if (&op == first) break;
                if (&op == counter) {
                    varying.insert(counter);
                    continue;
                }
                if (auto* read = llvm::dyn_cast<llvm::LoadInst>(&op)) {
                    if (!read->isSimple() || varying.contains(read->getPointerOperand())) return false;
                } else if (auto* call = llvm::dyn_cast<llvm::IntrinsicInst>(&op)) {
                    if (call->getIntrinsicID() != llvm::Intrinsic::umin && call->getIntrinsicID() != llvm::Intrinsic::umax) return false;
                } else if (!llvm::isa<llvm::BinaryOperator, llvm::CastInst, llvm::CmpInst, llvm::GetElementPtrInst,
                                      llvm::SelectInst, llvm::ExtractValueInst>(op)) return false;
                for (auto& arg : op.operands()) {
                    if (varying.contains(arg.get())) varying.insert(&op);
                }
            }
            if (varying.contains(first->getCondition())) return false;
            auto& dom = analyses.getResult<llvm::DominatorTreeAnalysis>(*head->getParent());
            if (!loop.isLCSSAForm(dom, false)) return false;
            first->setSuccessor(idle, exit);
            return true;
        }

        bool index_check(llvm::Value* condition, llvm::Value*& index, llvm::Value*& size) {
            auto* test = llvm::dyn_cast<llvm::ICmpInst>(condition);
            if (!test || !test->getOperand(0)->getType()->isIntegerTy()) return false;
            index = test->getOperand(0);
            auto* bound = test->getOperand(1);
            if (test->getPredicate() == llvm::CmpInst::ICMP_UGT) std::swap(index, bound);
            else if (test->getPredicate() != llvm::CmpInst::ICMP_ULT) return false;
            if (size && size != bound) return false;
            size = bound;
            return true;
        }

        llvm::ConstantInt* mask_limit(llvm::Value* index, llvm::BasicBlock* header) {
            if (auto* wide = llvm::dyn_cast<llvm::ZExtInst>(index)) index = wide->getOperand(0);
            auto* mask = llvm::dyn_cast<llvm::BinaryOperator>(index);
            if (!mask || mask->getParent() != header || mask->getOpcode() != llvm::Instruction::And) return nullptr;
            return llvm::dyn_cast<llvm::ConstantInt>(mask->getOperand(1));
        }

        // A masked index has a tight unsigned upper bound. When the entire
        // range fits, run a straight-line loop. Preserve the original checks
        // for shorter inputs, even when their actual indices happen to fit.
        bool specialize_masked_access(llvm::Loop& loop, llvm::FunctionAnalysisManager& analyses) {
            if (loop.getNumBlocks() != 2) return false;
            auto* header = loop.getHeader();
            auto* entry = loop.getLoopPreheader();
            auto* latch = loop.getLoopLatch();
            if (!entry || !latch || header == latch || header->size() + latch->size() > 32 ||
                !llvm::isa<direct_branch>(entry->getTerminator()) || !entry->getSingleSuccessor() ||
                latch->getSinglePredecessor() != header) return false;
            auto* branch = llvm::dyn_cast<conditional_branch>(header->getTerminator());
            auto* end = llvm::dyn_cast<conditional_branch>(latch->getTerminator());
            if (!branch || !end || branch->getNumSuccessors() != 2 || end->getNumSuccessors() != 2 ||
                branch->getMetadata("jvav.mask.checked")) return false;
            using namespace llvm::PatternMatch;
            llvm::Value* first = branch->getCondition();
            llvm::Value* second = nullptr;
            llvm::Value *a, *b;
            if (match(first, m_LogicalAnd(m_Value(a), m_Value(b)))) {
                first = a;
                second = b;
            }

            // Both operands are below the same invariant bound on the
            // successful edge. A store is safe to clone, but never to hoist
            // above either check. Leave the original loop as the fallback.
            llvm::Value* size = nullptr;
            llvm::Value* index = nullptr;
            if (!index_check(first, index, size)) return false;
            llvm::Value* other = nullptr;
            if (second && !index_check(second, other, size)) return false;
            if (!loop.isLoopInvariant(size) || llvm::isa<llvm::Constant>(size) || branch->getSuccessor(0) != latch) return false;
            auto* failure = branch->getSuccessor(1);
            auto* trap = llvm::dyn_cast<llvm::IntrinsicInst>(&failure->front());
            if (!trap || trap->getIntrinsicID() != llvm::Intrinsic::trap || !llvm::isa_and_nonnull<llvm::UnreachableInst>(trap->getNextNode())) return false;
            auto* exit = end->getSuccessor(end->getSuccessor(0) == header ? 1 : 0);
            if (loop.contains(exit) || exit == failure || header->hasAddressTaken() || latch->hasAddressTaken()) return false;
            auto* last = mask_limit(index, header);
            if (!last && other) {
                last = mask_limit(other, header);
                other = index;
            }
            if (!last || last->isZero()) return false;
            auto upper = last->getValue().zextOrTrunc(size->getType()->getIntegerBitWidth());
            // The other index runs from zero until the successful latch
            // reaches an exact count. Never infer that count from a trap.
            if (other) {
                auto* counter = loop.getCanonicalInductionVariable();
                auto* limit = llvm::dyn_cast<llvm::ICmpInst>(end->getCondition());
                if (!counter || !limit || !limit->isEquality() || !other->getType()->isIntegerTy()) return false;
                if (auto* wide = llvm::dyn_cast<llvm::ZExtInst>(other)) other = wide->getOperand(0);
                if (other != counter || limit->getOperand(0) != counter->getIncomingValueForBlock(latch)) return false;
                if (end->getSuccessor(limit->getPredicate() == llvm::ICmpInst::ICMP_EQ ? 0 : 1) != exit) return false;
                auto* count = llvm::dyn_cast<llvm::ConstantInt>(limit->getOperand(1));
                if (!count || count->isZero()) return false;
                auto maximum = (count->getValue() - 1).zextOrTrunc(upper.getBitWidth());
                if (maximum.ugt(upper)) upper = maximum;
            }
            bool reads = false;
            for (auto* block : loop.blocks()) {
                for (auto& op : *block) {
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&op)) {
                        if (!store->isSimple() || !other || block != latch) return false;
                        continue;
                    }
                    if (llvm::isa<llvm::CallBase>(op) || op.mayHaveSideEffects() || op.mayWriteToMemory()) return false;
                    if (auto* load = llvm::dyn_cast<llvm::LoadInst>(&op)) {
                        if (!load->isSimple()) return false;
                        reads = true;
                    }
                }
            }
            if (!reads) return false;
            auto& fn = *header->getParent();
            auto& dom = analyses.getResult<llvm::DominatorTreeAnalysis>(fn);
            llvm::formLCSSA(loop, dom, &analyses.getResult<llvm::LoopAnalysis>(fn), nullptr);
            llvm::ValueToValueMapTy values;
            auto* fast = llvm::CloneBasicBlock(header, values, ".bounded", &fn);
            auto* body = llvm::CloneBasicBlock(latch, values, ".bounded", &fn);
            values[header] = fast;
            values[latch] = body;
            llvm::remapInstructionsInBlocks({fast, body}, values);
            for (auto& phi : exit->phis()) {
                auto* value = phi.getIncomingValueForBlock(latch);
                llvm::Value* mapped = values.lookup(value);
                phi.addIncoming(mapped ? mapped : value, body);
            }
            // Leave the shorter-range version alone on the executable pass.
            branch->setMetadata("jvav.mask.checked", llvm::MDNode::get(fn.getContext(), {}));
            auto* checked = fast->getTerminator();
            llvm::IRBuilder<>(checked).CreateBr(body);
            checked->eraseFromParent();
            auto* before = entry->getTerminator();
            llvm::IRBuilder<> ir(before);
            ir.CreateCondBr(ir.CreateICmpUGT(size, ir.getInt(upper)), fast, header);
            before->eraseFromParent();
            fast->moveBefore(header);
            body->moveAfter(fast);
            llvm::MergeBlockIntoPredecessor(body);
            return true;
        }

        // Return the equality test only when reaching the limit exits the loop.
        llvm::ICmpInst* exit_test(conditional_branch* branch, llvm::BasicBlock* exit) {
            if (!branch || branch->getNumSuccessors() != 2) return nullptr;
            auto* test = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
            if (!test || !test->isEquality()) return nullptr;
            const unsigned equal_edge = test->getPredicate() == llvm::CmpInst::ICMP_EQ ? 0 : 1;
            return branch->getSuccessor(equal_edge) == exit ? test : nullptr;
        }

        // Both counters advance exactly one step on every back edge.
        llvm::PHINode* incremented_counter(llvm::Value* value, llvm::BasicBlock* head, llvm::BasicBlock* body) {
            auto* step = llvm::dyn_cast<llvm::BinaryOperator>(value);
            if (!step || step->getOpcode() != llvm::Instruction::Add || !llvm::PatternMatch::match(step->getOperand(1), llvm::PatternMatch::m_One())) return nullptr;
            auto* phi = llvm::dyn_cast<llvm::PHINode>(step->getOperand(0));
            if (!phi || phi->getParent() != head || phi->getNumIncomingValues() != 2 || phi->getIncomingValueForBlock(body) != step) return nullptr;
            return phi;
        }

        // A bounded cursor may stop before consuming an item or just after
        // advancing. Combine the limits only if entering the header once
        // more repeats no work and delivers the very same exit values.
        bool merge_counted_exits(llvm::Loop& loop, llvm::FunctionAnalysisManager& analyses) {
            if (loop.getNumBlocks() != 2) return false;
            auto* head = loop.getHeader();
            auto* body = loop.getLoopLatch();
            auto* entry = loop.getLoopPredecessor();
            auto* exit = loop.getUniqueExitBlock();
            if (!entry || !exit || !body || body == head || body->getSinglePredecessor() != head) return false;
            if (!llvm::isa<conditional_branch, direct_branch>(entry->getTerminator())) return false;
            auto* first = llvm::dyn_cast<conditional_branch>(head->getTerminator());
            auto* last = llvm::dyn_cast<conditional_branch>(body->getTerminator());
            auto* top = exit_test(first, exit);
            auto* bottom = exit_test(last, exit);
            if (!bottom || !first || first->getNumSuccessors() != 2) return false;
            const bool ordered = !top;
            if (ordered) {
                if (head->getParent()->hasFnAttribute("jvav.constant_time") || head->getParent()->hasOptSize()) return false;
                top = llvm::dyn_cast<llvm::ICmpInst>(first->getCondition());
                if (!top || top->getPredicate() != (first->getSuccessor(0) == body ? llvm::CmpInst::ICMP_ULT : llvm::CmpInst::ICMP_UGE)) return false;
            }
            if (!top->hasOneUse() || top != &*head->getFirstNonPHIIt() || top->getNextNode() != first) return false;
            auto* counter = llvm::dyn_cast<llvm::PHINode>(top->getOperand(0));
            auto* count = incremented_counter(bottom->getOperand(0), head, body);
            if (!counter || !count || !counter->getType()->isIntegerTy() || counter->getParent() != head || counter->getNumIncomingValues() != 2) return false;
            if (!loop.isLoopInvariant(top->getOperand(1)) || !loop.isLoopInvariant(bottom->getOperand(1))) return false;
            if (ordered) {
                // The cursor can start in the middle. A second counter starting
                // at zero imposes a limit on the number of elements consumed.
                auto* bound = llvm::dyn_cast<llvm::ConstantInt>(bottom->getOperand(1));
                if (!bound || bound->isZero() || !bound->getValue().isIntN(counter->getType()->getIntegerBitWidth()) ||
                    !llvm::PatternMatch::match(count->getIncomingValueForBlock(entry), llvm::PatternMatch::m_Zero()) ||
                    incremented_counter(counter->getIncomingValueForBlock(body), head, body) != counter) return false;
                // Merging tests the advanced position even when the body limit
                // ends the loop. Unsigned addition cannot wrap under cursor < end.
                // Reject a signed no-wrap promise on this potentially unused step.
                if (llvm::cast<llvm::BinaryOperator>(counter->getIncomingValueForBlock(body))->hasNoSignedWrap()) return false;
            } else if (count != counter) return false;
            // Reject any use outside the loop which bypasses the exit PHIs.
            auto& dom = analyses.getResult<llvm::DominatorTreeAnalysis>(*head->getParent());
            if (!loop.isLCSSAForm(dom, false)) return false;
            for (auto& phi : exit->phis()) {
                auto* value = phi.getIncomingValueForBlock(head);
                if (auto* carried = llvm::dyn_cast<llvm::PHINode>(value); carried && carried->getParent() == head)
                    value = carried->getIncomingValueForBlock(body);
                if (value != phi.getIncomingValueForBlock(body)) return false;
            }

            // Compare unsigned distances modulo the counter width. A zero
            // distance at the bottom means a full cycle. Freeze inputs before
            // duplicating them, since the bottom test might never execute.
            llvm::IRBuilder<> prep(entry->getTerminator());
            auto* start = prep.CreateFreeze(counter->getIncomingValueForBlock(entry));
            counter->setIncomingValueForBlock(entry, start);
            auto* a = prep.CreateFreeze(top->getOperand(1));
            llvm::Value* limit;
            if (ordered) {
                auto* steps = prep.CreateZExtOrTrunc(bottom->getOperand(1), start->getType());
                // Clamp only when a is ahead of start by more than steps.
                // The selected sum cannot wrap, even at usize.max_value.
                auto* clamp = prep.CreateAnd(prep.CreateICmpULT(start, a), prep.CreateICmpUGT(prep.CreateSub(a, start), steps));
                limit = prep.CreateSelect(clamp, prep.CreateAdd(start, steps), a);
            } else {
                auto* b = prep.CreateFreeze(bottom->getOperand(1));
                auto* before = prep.CreateSub(a, start);
                auto* after = prep.CreateSub(b, start);
                auto* earlier = prep.CreateAnd(prep.CreateIsNotNull(after), prep.CreateICmpULT(after, before));
                limit = prep.CreateSelect(earlier, b, a);
            }
            llvm::IRBuilder<> guard(first);
            first->setCondition(guard.CreateICmp(top->getPredicate(), counter, limit));
            top->eraseFromParent();
            last->setCondition(guard.getInt1(last->getSuccessor(0) == head));
            llvm::ConstantFoldTerminator(body, true);
            if (ordered) {
                auto& fn = *head->getParent();
                // Combining the exits leaves a header test and a single
                // back edge. Rotate before vectorization to expose the new
                // iteration count and the loop-invariant slot pointer.
                analyses.invalidate(fn, llvm::PreservedAnalyses::none());
                llvm::FunctionPassManager canonicalize;
                canonicalize.addPass(llvm::createFunctionToLoopPassAdaptor(llvm::LoopRotatePass()));
                canonicalize.addPass(llvm::createFunctionToLoopPassAdaptor(llvm::LICMPass(llvm::LICMOptions()), true));
                canonicalize.run(fn, analyses);
            }
            return true;
        }

        // A fresh array may be zeroed only on the allocator's reuse path.
        // If the next operation copies over that entire range, the fill
        // has no reader. Check the incoming destination on this edge only.
        bool overwritten(llvm::MemSetInst& fill) {
            if (fill.isVolatile() || fill.hasOperandBundles()) return false;
            auto* block = fill.getParent();
            auto* op = fill.getNextNode();
            if (auto* jump = llvm::dyn_cast<direct_branch>(op); jump && jump->getNumSuccessors() == 1) {
                if (block == jump->getSuccessor(0)) return false;
                op = &*jump->getSuccessor(0)->getFirstNonPHIIt();
            }
            while (llvm::isa<llvm::ExtractValueInst, llvm::GetElementPtrInst, llvm::CastInst>(op)) op = op->getNextNode();
            auto* copy = llvm::dyn_cast<llvm::MemCpyInst>(op);
            if (!copy || !copy->getMetadata("jvav.disjoint_copy") || copy->isVolatile() || copy->hasOperandBundles()) return false;
            auto incoming = [&](llvm::Value* value) {
                auto* phi = llvm::dyn_cast<llvm::PHINode>(value);
                if (phi && block != copy->getParent() && phi->getParent() == copy->getParent()) return phi->getIncomingValueForBlock(block);
                return value;
            };
            return fill.getRawDest() == incoming(copy->getRawDest()) && fill.getLength() == incoming(copy->getLength());
        }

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

        // Factor the common unit out of a sum of scaled, zero-extended
        // integers. For example, adding hours and minutes in nanoseconds
        // can accumulate in minutes, with just one wide product at the end.
        // Require a bound on the entire sum before narrowing any arithmetic.
        struct scaled_sum {
            struct term { llvm::Value* input; std::uint64_t scale; };
            llvm::PHINode* sum;
            llvm::BinaryOperator* last;
            llvm::BasicBlock* before;
            llvm::BasicBlock* exit;
            llvm::SmallVector<term, 4> terms;
            std::uint64_t unit;
            std::uint64_t offset;
        };

        // A fixed contribution a + b*i has sum n*a + n*(n-1)/2*b.
        // Both inputs and the result use the original modulo-2^64 arithmetic.
        std::optional<std::uint64_t> affine_sum(const llvm::SCEV* expression, llvm::Loop& loop, std::uint64_t n) {
            if (auto* c = llvm::dyn_cast<llvm::SCEVConstant>(expression)) return n * c->getAPInt().getZExtValue();
            auto* series = llvm::dyn_cast<llvm::SCEVAddRecExpr>(expression);
            if (!series || !series->isAffine() || series->getLoop() != &loop) return std::nullopt;
            auto* first = llvm::dyn_cast<llvm::SCEVConstant>(series->getOperand(0));
            auto* step = llvm::dyn_cast<llvm::SCEVConstant>(series->getOperand(1));
            if (!first || !step) return std::nullopt;
            // The trip count is at most UINT32_MAX, so the product fits before division.
            return n * first->getAPInt().getZExtValue() + (n * (n - 1) / 2) * step->getAPInt().getZExtValue();
        }

        std::optional<scaled_sum> match_scaled_sum(llvm::Loop& loop, llvm::PHINode& sum, llvm::FunctionAnalysisManager& analyses) {
            using namespace llvm::PatternMatch;
            auto* block = loop.getHeader();
            if (!sum.getType()->isIntegerTy(64) || !sum.hasOneUse() || sum.getNumIncomingValues() != 2) return std::nullopt;
            if (!llvm::isa<conditional_branch>(block->getTerminator())) return std::nullopt;
            auto* before = loop.getLoopPreheader();
            auto* exit = loop.getExitBlock();
            if (!before || !exit || exit->getSinglePredecessor() != block || !match(sum.getIncomingValueForBlock(before), m_Zero())) return std::nullopt;
            auto* last = llvm::dyn_cast<llvm::BinaryOperator>(sum.getIncomingValueForBlock(block));
            if (!last || last->getParent() != block || last->getOpcode() != llvm::Instruction::Add || last->hasOneUse()) return std::nullopt;
            for (auto* user : last->users()) {
                auto* op = llvm::dyn_cast<llvm::Instruction>(user);
                if (user != &sum && (!op || op->getParent() != exit || llvm::isa<llvm::PHINode>(op))) return std::nullopt;
            }

            auto& evolution = analyses.getResult<llvm::ScalarEvolutionAnalysis>(*block->getParent());
            const auto trips = evolution.getSmallConstantTripCount(&loop);
            if (trips < 2) return std::nullopt;
            llvm::SmallVector<scaled_sum::term, 4> terms;
            llvm::SmallVector<llvm::Value*, 8> pending{ last };
            std::uint64_t unit = 0, offset = 0;
            unsigned additions = 0;
            bool carried = false;
            while (!pending.empty()) {
                auto* node = pending.pop_back_val();
                if (node == &sum) {
                    if (carried) return std::nullopt;
                    carried = true;
                    continue;
                }
                llvm::Value* a;
                llvm::Value* b;
                if ((node == last || node->hasOneUse()) && match(node, m_Add(m_Value(a), m_Value(b)))) {
                    if (++additions > 8) return std::nullopt;
                    pending.push_back(a);
                    pending.push_back(b);
                    continue;
                }
                if (auto value = affine_sum(evolution.getSCEV(node), loop, trips)) {
                    offset += *value;
                    continue;
                }
                llvm::Value* input;
                llvm::ConstantInt* scale;
                if (!match(node, m_OneUse(m_Mul(m_ZExt(m_Value(input)), m_ConstantInt(scale)))) ||
                    scale->isZero() || !input->getType()->isIntegerTy() || input->getType()->getIntegerBitWidth() > 32) return std::nullopt;
                terms.push_back({input, scale->getZExtValue()});
                unit = std::gcd(unit, terms.back().scale);
            }
            if (!carried || additions < 2 || terms.empty() || unit == 1) return std::nullopt;
            // Compute a per-iteration budget by division. Even a rejected
            // coefficient or range must not overflow the proof itself.
            std::uint64_t available = UINT32_MAX / trips;
            for (auto& term : terms) {
                term.scale /= unit;
                const auto bound = evolution.getUnsignedRangeMax(evolution.getSCEV(term.input)).getZExtValue();
                if (term.scale > UINT32_MAX || bound > available / term.scale) return std::nullopt;
                available -= bound * term.scale;
            }

            return scaled_sum{ &sum, last, before, exit, std::move(terms), unit, offset };
        }

        void narrow_scaled_sum(const scaled_sum& match) {
            const auto& [sum, last, before, exit, terms, unit, offset] = match;
            auto* block = sum->getParent();
            // Only the final sum reaches the exit. Its product can still
            // wrap modulo 2^64 just as the original additions did.
            llvm::IRBuilder<> b(sum);
            auto* partial = b.CreatePHI(b.getInt32Ty(), 2, "scaled.sum");
            partial->addIncoming(b.getInt32(0), before);
            b.SetInsertPoint(last);
            llvm::Value* total = partial;
            for (const auto& term : terms) {
                auto* factor = b.CreateZExtOrTrunc(term.input, b.getInt32Ty());
                total = b.CreateAdd(total, b.CreateMul(factor, b.getInt32(term.scale)));
            }
            partial->addIncoming(total, block);
            b.SetInsertPoint(exit, exit->getFirstInsertionPt());
            auto* result = b.CreateMul(b.CreateZExt(total, b.getInt64Ty()), b.getInt64(unit));
            if (offset) result = b.CreateAdd(result, b.getInt64(offset));
            sum->replaceAllUsesWith(b.getInt64(0));
            sum->eraseFromParent();
            last->replaceAllUsesWith(result);
            llvm::RecursivelyDeleteTriviallyDeadInstructions(last);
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
            llvm::SmallVector<scaled_sum, 2> sums;
            for (auto* loop : analyses.getResult<llvm::LoopAnalysis>(fn).getLoopsInPreorder()) {
                if (!fn.hasFnAttribute("jvav.constant_time") && !fn.hasOptSize() && specialize_masked_access(*loop, analyses))
                    return llvm::PreservedAnalyses::none();
                if (!fn.hasFnAttribute("jvav.constant_time") && skip_idle_iterations(*loop, analyses))
                    return llvm::PreservedAnalyses::none();
                if (merge_counted_exits(*loop, analyses)) return llvm::PreservedAnalyses::none();
                if (loop->getNumBlocks() != 1 || fn.hasFnAttribute("jvav.constant_time")) continue;
                for (auto& phi : loop->getHeader()->phis())
                    if (auto plan = match_scaled_sum(*loop, phi, analyses)) sums.push_back(std::move(*plan));
            }
            // Finish all ScalarEvolution queries before replacing any loop values.
            for (const auto& plan : sums) narrow_scaled_sum(plan);
            if (!sums.empty()) return llvm::PreservedAnalyses::none();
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
            llvm::SmallVector<llvm::MemSetInst*, 2> redundant;
            for (auto& block : fn) {
                for (auto& op : block) {
                    if (auto* fill = llvm::dyn_cast<llvm::MemSetInst>(&op); fill && overwritten(*fill)) redundant.push_back(fill);
                }
            }
            for (auto* fill : redundant) fill->eraseFromParent();
            if (!fills.empty() || !redundant.empty()) analyses.invalidate(fn, llvm::PreservedAnalyses::none());
        }
    }
}
