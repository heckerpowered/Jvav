#include "selection.h"

#include <code_generation/llvm/reference_elision.h>
#include <llvm/Analysis/CFG.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/TargetTransformInfo.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PatternMatch.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/Local.h>
#include <llvm/Transforms/Utils/LoopUtils.h>

namespace mamba::codegen {
    namespace {
        using namespace llvm::PatternMatch;
        using llvm::BasicBlock;
        using llvm::Instruction;
        using llvm::PHINode;
        using llvm::Value;
        using Builder = llvm::IRBuilder<>;

        Value* condition(BasicBlock* block) {
#if LLVM_VERSION_MAJOR >= 23
            auto* branch = llvm::dyn_cast<llvm::CondBrInst>(block->getTerminator());
#else
            auto* branch = llvm::dyn_cast<llvm::BranchInst>(block->getTerminator());
#endif
            return branch && block->getTerminator()->getNumSuccessors() == 2 ? branch->getCondition() : nullptr;
        }

        struct traversal {
            PHINode* index = nullptr;
            Value* limit = nullptr;

            bool inspect(llvm::Loop& loop) {
                auto* pre = loop.getLoopPreheader();
                auto* latch = loop.getLoopLatch();
                auto* header = loop.getHeader();
                auto* test = llvm::dyn_cast_or_null<llvm::ICmpInst>(condition(header));
                if (!pre || !latch || !test || test->getPredicate() != llvm::ICmpInst::ICMP_SLT) return false;
                index = llvm::dyn_cast<PHINode>(test->getOperand(0));
                limit = test->getOperand(1);
                return index && index->getParent() == header && index->getNumIncomingValues() == 2 &&
                    loop.isLoopInvariant(limit) && match(index->getIncomingValueForBlock(pre), m_Zero()) &&
                    match(index->getIncomingValueForBlock(latch), m_c_Add(m_Specific(index), m_One()));
            }
        };

        // In the low bits of a wrapping affine expression, multiplying by
        // an odd number permutes the residues of every power-of-two period.
        // The inverse doubles its number of correct low bits at each step.
        struct progression {
            Value* offset = nullptr;
            Value* mask = nullptr;
            llvm::ConstantInt* scale = nullptr;
            bool wrapped = false;

            bool inspect(llvm::Loop& loop, traversal range, Value* address, Value* predicate) {
                auto* test = llvm::dyn_cast<llvm::ICmpInst>(predicate);
                if (!test || test->getPredicate() != llvm::ICmpInst::ICMP_EQ ||
                    !match(test->getOperand(1), m_Zero()) ||
                    !match(test->getOperand(0), m_c_And(m_Specific(address), m_Value(mask))) || !loop.isLoopInvariant(mask)) return false;
                Value* expr = address;
                if (expr != range.index) {
                    if (!match(address, m_c_And(m_Value(expr), m_Sub(m_Specific(range.limit), m_One())))) return false;
                    wrapped = true;
                }
                auto* type = llvm::cast<llvm::IntegerType>(range.index->getType());
                offset = llvm::ConstantInt::get(type, 0);
                scale = llvm::ConstantInt::get(type, 1);
                if (expr == range.index) return true;
                Value* term;
                if (match(expr, m_Add(m_Value(term), m_Value(offset)))) {
                    if (loop.isLoopInvariant(term)) std::swap(offset, term);
                    if (!loop.isLoopInvariant(offset)) return false;
                    expr = term;
                }
                return expr == range.index || match(expr, m_c_Mul(m_Specific(range.index), m_ConstantInt(scale)));
            }

            Value* low_mask(Builder& b, Value* n, Value* bits) const {
                return wrapped ? b.CreateAnd(bits, b.CreateSub(n, llvm::ConstantInt::get(n->getType(), 1))) : bits;
            }

            Value* complete_periods(Builder& b, Value* n, Value* low) const {
                auto* zero = llvm::ConstantInt::get(n->getType(), 0);
                auto* step = b.CreateAdd(low, llvm::ConstantInt::get(n->getType(), 1));
                auto* contiguous = b.CreateICmpEQ(b.CreateAnd(low, step), zero);
                auto* aligned = b.CreateICmpEQ(b.CreateAnd(n, low), zero);
                return b.CreateAnd(contiguous, aligned, "whole.periods");
            }

            Value* cardinality(Builder& b, Value* n, Value* low) const {
                // Mask the shift even on the rejected path (all bits set).
                auto* shift = b.CreateUnaryIntrinsic(llvm::Intrinsic::ctpop, low);
                auto* width = llvm::ConstantInt::get(n->getType(), n->getType()->getIntegerBitWidth());
                return b.CreateLShr(n, b.CreateURem(shift, width), "selection.size");
            }

            llvm::ConstantInt* inverse(Builder& b) const {
                auto a = scale->getValue();
                auto inverse = a;
                for (unsigned bits = 1; bits < a.getBitWidth(); bits *= 2)
                    inverse *= 2 - a * inverse;
                return llvm::ConstantInt::get(b.getContext(), inverse);
            }

            Value* first(Builder& b, Value* low) const {
                auto* phase = b.CreateMul(offset, b.CreateNeg(inverse(b)));
                return b.CreateAnd(phase, low, "selection.first");
            }

            Value* address(Builder& b, Value* i, Value* n, unsigned lanes) const {
                auto broadcast = [&](Value* v) -> Value* { return lanes == 1 ? v : b.CreateVectorSplat(lanes, v); };
                auto* result = b.CreateAdd(b.CreateMul(i, broadcast(scale)), broadcast(offset));
                if (wrapped) result = b.CreateAnd(result, broadcast(b.CreateSub(n, llvm::ConstantInt::get(n->getType(), 1))));
                return result;
            }
        };

        bool trap_only(BasicBlock* block) {
            if (block->size() != 2 || !llvm::isa<llvm::UnreachableInst>(block->getTerminator())) return false;
            auto* call = llvm::dyn_cast<llvm::CallInst>(&block->front());
            return call && call->getIntrinsicID() == llvm::Intrinsic::trap;
        }

        // A selected iteration has exactly one input load and one private
        // output store. All other effects, early exits and unmatched live-outs
        // prevent rebuilding the iteration from its induction variables.
        struct selection {
            traversal range;
            progression series;
            bool affine = false;
            Value* data = nullptr;
            Value* slots = nullptr;
            PHINode* used = nullptr;
            llvm::SmallVector<PHINode*> counters;
            llvm::SmallVector<Value*> lengths;
            llvm::SmallVector<Value*> busy;
            BasicBlock* exit = nullptr;

            bool inspect(llvm::Loop& loop, llvm::StoreInst* store) {
                if (!loop.isInnermost() || !range.inspect(loop) || range.limit->getType()->getIntegerBitWidth() < 8 || loop.getNumBlocks() > 20) return false;
                auto* header = loop.getHeader();
                auto* pre = loop.getLoopPreheader();
                auto* latch = loop.getLoopLatch();
                auto* test = header->getTerminator()->getSuccessor(0);
                exit = header->getTerminator()->getSuccessor(1);
                if (loop.contains(exit) || exit->getSinglePredecessor() != header || !exit->phis().empty() ||
                    !condition(test) || latch->getSingleSuccessor() != header) return false;
                auto* hit = test->getTerminator()->getSuccessor(0);
                auto* join = test->getTerminator()->getSuccessor(1);
                auto* commit = store->getParent();
                if (test == header || commit == header || test == commit || !loop.contains(test) || !loop.contains(join) || commit->getSingleSuccessor() != join ||
                    join->getSingleSuccessor() != latch || join == commit || !store->isSimple()) return false;

                auto* read = llvm::dyn_cast<llvm::LoadInst>(store->getValueOperand());
                auto* out = llvm::dyn_cast<llvm::GetElementPtrInst>(store->getPointerOperand());
                if (!read || !read->isSimple() || !read->getMetadata("jvav.initialized_range") || read->getParent() != commit ||
                    !out || out->getNumIndices() != 1 || !out->getSourceElementType()->isPointerTy()) return false;
                auto* in = llvm::dyn_cast<llvm::GetElementPtrInst>(read->getPointerOperand());
                if (!in || in->getNumIndices() != 1 || !in->getSourceElementType()->isPointerTy()) return false;
                slots = out->getPointerOperand();
                data = in->getPointerOperand();
                used = llvm::dyn_cast<PHINode>(out->getOperand(1));
                auto* receiver = llvm::dyn_cast<llvm::LoadInst>(data);
                auto* field = receiver ? llvm::dyn_cast<llvm::GetElementPtrInst>(receiver->getPointerOperand()) : nullptr;
                if (!field || !field->getMetadata(finalizable_field) || !loop.isLoopInvariant(data) || !loop.isLoopInvariant(slots) ||
                    !used || used->getParent() != header || used == range.index) return false;
                auto* index = in->getOperand(1);
                auto* narrow = index;
                if (auto* cast = llvm::dyn_cast<llvm::CastInst>(index)) {
                    if (!llvm::isa<llvm::SExtInst, llvm::ZExtInst>(cast)) return false;
                    narrow = cast->getOperand(0);
                }
                if (index->getType() != used->getType() || narrow->getType() != range.index->getType()) return false;
                affine = series.inspect(loop, range, narrow, condition(test));

                // Only bypass checks whose success follows from an invariant
                // receiver state and a sufficient length for the entire range.
                for (unsigned hops = 0; hit != commit; ++hops) {
                    if (hops >= loop.getNumBlocks() || !loop.contains(hit) || hit == header || hit == join || hit == latch) return false;
                    if (auto* next = hit->getSingleSuccessor()) {
                        hit = next;
                        continue;
                    }
                    auto* check = condition(hit);
                    if (!check) return false;
                    auto* yes = hit->getTerminator()->getSuccessor(0);
                    auto* no = hit->getTerminator()->getSuccessor(1);
                    bool fail = trap_only(yes);
                    if (!fail && !trap_only(no)) return false;
                    if (fail && loop.isLoopInvariant(check)) busy.push_back(check);
                    else {
                        auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(check);
                        if (!cmp || cmp->getOperand(0) != index || !loop.isLoopInvariant(cmp->getOperand(1)) ||
                            cmp->getPredicate() != (fail ? llvm::ICmpInst::ICMP_UGE : llvm::ICmpInst::ICMP_ULT)) return false;
                        lengths.push_back(cmp->getOperand(1));
                    }
                    hit = fail ? no : yes;
                }
                if (lengths.empty()) return false;
                for (auto& phi : header->phis()) {
                    if (&phi == range.index) continue;
                    if (!phi.getType()->isIntegerTy() || !match(phi.getIncomingValueForBlock(pre), m_Zero())) return false;
                    auto* update = llvm::dyn_cast<PHINode>(phi.getIncomingValueForBlock(latch));
                    if (!update || update->getParent() != join || update->getNumIncomingValues() != 2 ||
                        update->getIncomingValueForBlock(test) != &phi ||
                        !match(update->getIncomingValueForBlock(commit), m_c_Add(m_Specific(&phi), m_One()))) return false;
                    counters.push_back(&phi);
                }
                for (auto* block : loop.blocks()) {
                    for (auto& inst : *block) {
                        if (&inst == read || &inst == store) continue;
                        if (llvm::isa<llvm::CallBase>(inst) || inst.mayReadOrWriteMemory() || inst.mayHaveSideEffects()) return false;
                        if (llvm::is_contained(counters, &inst)) continue;
                        for (auto* user : inst.users())
                            if (!loop.contains(llvm::cast<Instruction>(user)->getParent())) return false;
                    }
                }
                return true;
            }
        };

        llvm::StoreInst* private_write(llvm::Function& fn) {
            llvm::StoreInst* result = nullptr;
            for (auto& op : llvm::instructions(fn)) {
                if (!op.getMetadata("jvav.borrowed_slot")) continue;
                if (result) return nullptr;
                result = llvm::cast<llvm::StoreInst>(&op);
            }
            return result;
        }

        // A field is known clear only if every normal return ends in a
        // direct store of false to that field. Stop at any other effect.
        bool clears_field(llvm::Function& method, llvm::GetElementPtrInst& field) {
            bool returned = false;
            for (auto& block : method) {
                if (!llvm::isa<llvm::ReturnInst>(block.getTerminator())) continue;
                auto* op = block.getTerminator();
                unsigned budget = 16;
                while (!op->mayWriteToMemory()) {
                    if (!budget--) return false;
                    if (auto* prev = op->getPrevNode()) op = prev;
                    else if (auto* pred = op->getParent()->getSinglePredecessor()) op = pred->getTerminator();
                    else return false;
                }
                auto* store = llvm::dyn_cast<llvm::StoreInst>(op);
                if (!store || !store->isSimple() || !match(store->getValueOperand(), m_Zero())) return false;
                auto* dest = llvm::dyn_cast<llvm::GetElementPtrInst>(store->getPointerOperand());
                if (!dest || dest->getPointerOperand() != method.getArg(0) || dest->getSourceElementType() != field.getSourceElementType() ||
                    dest->getNumIndices() != 2 || !match(dest->getOperand(1), m_Zero()) ||
                    dest->getOperand(2) != field.getOperand(2)) return false;
                returned = true;
            }
            return returned;
        }

        // Track a fresh receiver through a full, unconditional fill and
        // read-only calls. Reject publication and any other mutating call.
        bool filled(llvm::CallInst& site, Value* receiver, Value* n, unsigned length_field, const selection& plan, llvm::Argument* source) {
            auto* create = llvm::dyn_cast<llvm::CallInst>(receiver);
            if (!create || !create->getCalledFunction() || !create->getCalledFunction()->hasFnAttribute("jvav.vector.empty")) return false;
            llvm::CallInst* append = nullptr;
            llvm::SmallVector<llvm::CallInst*> reserves;
            llvm::DominatorTree dom(*site.getFunction());
            unsigned budget = 1024;
            for (auto* user : create->users()) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                auto* fn = call ? call->getCalledFunction() : nullptr;
                if (!fn || call->arg_empty() || call->getArgOperand(0) != receiver || call->hasOperandBundles()) return false;
                if (call == &site) continue;
                if (fn->hasFnAttribute("jvav.vector.reserve")) {
                    reserves.push_back(call);
                    continue;
                }
                if (fn->hasFnAttribute("jvav.bounded_append")) {
                    unsigned field;
                    if (append || !fn->hasFnAttribute("jvav.vector.append") ||
                        fn->getFnAttribute("jvav.vector.append").getValueAsString().getAsInteger(10, field) ||
                        field != length_field || call->getArgOperand(1) == receiver) return false;
                    append = call;
                } else if (fn->getName() == "std.detail.native.release" && !llvm::isPotentiallyReachable(call, &site)) continue;
                else if (!fn->getReturnType()->isIntegerTy() || !read_only_access(fn, budget)) return false;
            }
            if (!append) return false;
            llvm::LoopInfo loops(dom);
            auto* loop = loops.getLoopFor(append->getParent());
            traversal fill;
            if (!loop || !loop->isInnermost() || !fill.inspect(*loop) || fill.limit != n || loop->contains(create) ||
                loop->getExitingBlock() != loop->getHeader() || !dom.dominates(loop->getHeader(), site.getParent()) ||
                loop->contains(&site) || !dom.dominates(append->getParent(), loop->getLoopLatch())) return false;
            // Positive trips reach the append before the consumer. Only
            // reservations that precede the fill can be ignored here.
            for (auto* reserve : reserves)
                if (!dom.dominates(reserve->getParent(), loop->getLoopPreheader())) return false;
            for (auto* flag : plan.busy) {
                auto* load = llvm::dyn_cast<llvm::LoadInst>(flag);
                auto* field = load ? llvm::dyn_cast<llvm::GetElementPtrInst>(load->getPointerOperand()) : nullptr;
                if (!field || field->getPointerOperand() != source || field->getNumIndices() != 2 ||
                    !match(field->getOperand(1), m_Zero()) || !clears_field(*append->getCalledFunction(), *field)) return false;
            }
            return !loop->contains(loop->getHeader()->getTerminator()->getSuccessor(1));
        }

        bool known_extent(llvm::Function& fn, const selection& plan, llvm::CallInst* call = nullptr) {
            if (!call) {
                if (!fn.hasLocalLinkage() || !fn.hasOneUse()) return false;
                call = llvm::dyn_cast<llvm::CallInst>(*fn.user_begin());
            }
            auto* n = llvm::dyn_cast<llvm::Argument>(plan.range.limit);
            if (!call || call->getCalledFunction() != &fn || !n) return false;
            llvm::Argument* receiver = nullptr;
            unsigned index = 0;
            for (auto* length : plan.lengths) {
                auto* load = llvm::dyn_cast<llvm::LoadInst>(length);
                auto* field = load ? llvm::dyn_cast<llvm::GetElementPtrInst>(load->getPointerOperand()) : nullptr;
                if (!field || !field->getMetadata(finalizable_field) || field->getNumIndices() != 2 ||
                    !match(field->getOperand(1), m_Zero())) return false;
                auto* arg = llvm::dyn_cast<llvm::Argument>(field->getPointerOperand());
                auto* member = llvm::dyn_cast<llvm::ConstantInt>(field->getOperand(2));
                if (!arg || !member || (receiver && (receiver != arg || !member->equalsInt(index)))) return false;
                receiver = arg;
                index = member->getZExtValue();
            }
            return receiver && filled(*call, call->getArgOperand(receiver->getArgNo()), call->getArgOperand(n->getArgNo()), index, plan, receiver);
        }

        // Used bits agree on every incoming edge. Truncation also preserves
        // the language's wrap semantics for narrower user counters.
        void merge_counters(llvm::Loop& loop, const selection& plan) {
            Builder b(&*loop.getHeader()->getFirstInsertionPt());
            for (auto* counter : plan.counters) {
                if (counter == plan.used || counter->getType()->getIntegerBitWidth() > plan.used->getType()->getIntegerBitWidth()) continue;
                auto* count = b.CreateTruncOrBitCast(plan.used, counter->getType());
                counter->replaceUsesWithIf(count, [&](llvm::Use& use) {
                    return !loop.contains(llvm::cast<Instruction>(use.getUser()));
                });
            }
        }

        // Fill every bit below the highest set bit. ctlz(0) is the
        // word width, which cannot be used directly as a shift count.
        Value* span_mask(Builder& b, Value* bits) {
            auto* zeros = b.CreateBinaryIntrinsic(llvm::Intrinsic::ctlz, bits, b.getFalse());
            auto* zero = llvm::ConstantInt::get(bits->getType(), 0);
            auto* shift = b.CreateSelect(b.CreateIsNull(bits), zero, zeros);
            return b.CreateLShr(b.CreateSExt(b.CreateIsNotNull(bits), bits->getType()), shift);
        }

        struct residue_domain {
            Value* span;
            Value* free;
            Value* whole;
            Value* digits;

            residue_domain(Builder& b, Value* n, Value* low) {
                span = span_mask(b, low);
                free = b.CreateXor(span, low);
                whole = b.CreateIsNull(b.CreateAnd(n, span), "selection.whole");
                digits = b.CreateUnaryIntrinsic(llvm::Intrinsic::ctpop, free);
            }

            Value* matches(Builder& b, unsigned count) const {
                return b.CreateAnd(whole, b.CreateICmpEQ(digits, llvm::ConstantInt::get(digits->getType(), count)));
            }

            // Enumerate the free bits in address space, then invert the
            // affine map and sort in traversal order, including wraparound.
            llvm::SmallVector<Value*, 4> residues(Builder& b, const progression& series, unsigned count) const {
                llvm::SmallVector<Value*, 4> positions;
                Value* x = llvm::ConstantInt::get(span->getType(), 0);
                auto* inverse = series.inverse(b);
                for (unsigned i = 0; i < count; ++i) {
                    positions.push_back(b.CreateAnd(b.CreateMul(b.CreateSub(x, series.offset), inverse), span));
                    x = b.CreateAnd(b.CreateSub(x, free), free);
                }
                auto order = [&](unsigned i, unsigned j) {
                    auto* left = positions[i];
                    auto* right = positions[j];
                    positions[i] = b.CreateBinaryIntrinsic(llvm::Intrinsic::umin, left, right);
                    positions[j] = b.CreateBinaryIntrinsic(llvm::Intrinsic::umax, left, right);
                };
                order(0, 1);
                if (count == 4) {
                    order(2, 3);
                    order(0, 2);
                    order(1, 3);
                    order(1, 2);
                }
                return positions;
            }
        };

        enum class strategy { checked_range, periodic, compact, packed };

        // Earlier LLVM interfaces omit the alignment on compress stores.
        bool supports_packing(const auto& target, llvm::FixedVectorType* vector) {
            if (!target.isLegalMaskedGather(vector, llvm::Align(1))) return false;
            if constexpr (requires { target.isLegalMaskedCompressStore(vector, llvm::Align(1)); })
                return target.isLegalMaskedCompressStore(vector, llvm::Align(1));
            else if constexpr (requires { target.isLegalMaskedCompressStore(vector); })
                return target.isLegalMaskedCompressStore(vector);
            else return false;
        }

        void pack(auto& b, Value* items, Value* dest, Value* mask) {
            if constexpr (requires { b.CreateMaskedCompressStore(items, dest, llvm::Align(1), mask); })
                b.CreateMaskedCompressStore(items, dest, llvm::Align(1), mask);
            else b.CreateMaskedCompressStore(items, dest, mask);
        }

        // The original loop remains the failure path. Only enter a new
        // version with a positive trip count and a readable source range.
        struct versions {
            llvm::Loop& loop;
            const selection& plan;
            llvm::Function& fn;
            BasicBlock* fallback;
            BasicBlock* dispatch;
            PHINode* size;
            Value* low;
            Value* period;
            Value* exact;

            BasicBlock* block(const char* name) const {
                return BasicBlock::Create(fn.getContext(), name, &fn, plan.exit);
            }

            versions(llvm::Loop& source, const selection& shape, bool proven)
                : loop(source), plan(shape), fn(*loop.getHeader()->getParent()) {
                auto* pre = loop.getLoopPreheader();
                fallback = BasicBlock::Create(fn.getContext(), "selection.checked", &fn, loop.getHeader());
                Builder(fallback).CreateBr(loop.getHeader());
                loop.getHeader()->replacePhiUsesWith(pre, fallback);
                auto* n = plan.range.limit;
                Builder before(pre->getTerminator());
                auto* valid = before.CreateICmpSGT(n, llvm::ConstantInt::get(n->getType(), 0));
                if (!proven) {
                    for (auto* busy : plan.busy) valid = before.CreateAnd(valid, before.CreateNot(busy));
                    auto* extent = before.CreateZExtOrTrunc(n, plan.used->getType());
                    for (auto* length : plan.lengths)
                        valid = before.CreateAnd(valid, before.CreateICmpUGE(length, extent));
                }
                dispatch = block("selection.range");
                before.CreateCondBr(valid, dispatch, fallback);
                pre->getTerminator()->eraseFromParent();

                Builder join(&plan.exit->front());
                size = join.CreatePHI(plan.used->getType(), 4, "selected");
                for (auto* counter : plan.counters) {
                    auto* merged = join.CreateZExtOrTrunc(size, counter->getType());
                    counter->replaceUsesWithIf(merged, [&](llvm::Use& use) {
                        return !loop.contains(llvm::cast<Instruction>(use.getUser()));
                    });
                }
                size->addIncoming(plan.used, loop.getHeader());
                Builder b(dispatch);
                low = plan.series.low_mask(b, n, plan.series.mask);
                period = plan.series.complete_periods(b, n, low);
                exact = plan.series.cardinality(b, n, low);
            }

            BasicBlock* alternative(const char* name, Value* enabled) {
                auto* start = block(name);
                Builder route(dispatch);
                dispatch = block("selection.other");
                route.CreateCondBr(enabled, start, dispatch);
                return start;
            }

            void copy(Builder& b, Value* pos, Value* rank) const {
                auto* ptr = b.getPtrTy();
                auto* address = plan.series.address(b, pos, plan.range.limit, 1);
                auto* src = b.CreateGEP(ptr, plan.data, address);
                auto* dest = b.CreateGEP(ptr, plan.slots, b.CreateZExtOrTrunc(rank, plan.used->getType()));
                b.CreateAlignedStore(b.CreateAlignedLoad(ptr, src, llvm::Align(1)), dest, llvm::Align(1));
            }

            // The rank counts committed slots. A complete period has an
            // exact cardinality, so no speculative tail store is needed.
            void hits(Builder& b, unsigned group, auto emit) {
                auto* start = b.GetInsertBlock();
                auto* body = block("selection.hits");
                auto* type = exact->getType();
                b.CreateBr(body);
                b.SetInsertPoint(body);
                auto* rank = b.CreatePHI(type, 2);
                rank->addIncoming(llvm::ConstantInt::get(type, 0), start);
                emit(rank, start, body);
                auto* next = b.CreateAdd(rank, llvm::ConstantInt::get(type, group));
                rank->addIncoming(next, body);
                size->addIncoming(b.CreateZExtOrTrunc(exact, plan.used->getType()), body);
                b.CreateCondBr(b.CreateICmpULT(next, exact), body, plan.exit);
            }

            void unroll(const residue_domain& domain, unsigned digits) {
                Builder route(dispatch);
                Builder b(alternative("selection.residues", domain.matches(route, digits)));
                unsigned count = 1u << digits;
                auto offsets = domain.residues(b, plan.series, count);
                auto* type = low->getType();
                auto* step = b.CreateAdd(domain.span, llvm::ConstantInt::get(type, 1));
                hits(b, count, [&](Value* rank, BasicBlock* start, BasicBlock* body) {
                    auto* base = b.CreatePHI(type, 2);
                    base->addIncoming(llvm::ConstantInt::get(type, 0), start);
                    base->addIncoming(b.CreateAdd(base, step), body);
                    for (unsigned j = 0; j < count; ++j)
                        copy(b, b.CreateAdd(base, offsets[j]), b.CreateAdd(rank, llvm::ConstantInt::get(type, j)));
                });
            }

            void bitmap(const residue_domain& domain) {
                Builder route(dispatch);
                auto* type = low->getType();
                auto* zero = llvm::ConstantInt::get(type, 0);
                auto* one = llvm::ConstantInt::get(type, 1);
                auto* small = route.CreateICmpULT(domain.span, llvm::ConstantInt::get(type, 64));
                auto* start = alternative("selection.bitmap", route.CreateAnd(domain.whole, small));
                Builder b(start);
                auto* step = b.CreateAdd(domain.span, one);
                auto* build = block("selection.pattern");
                auto* ready = block("selection.ready");
                b.CreateBr(build);
                b.SetInsertPoint(build);
                auto* i = b.CreatePHI(type, 2);
                auto* bits = b.CreatePHI(b.getInt64Ty(), 2);
                i->addIncoming(zero, start);
                bits->addIncoming(b.getInt64(0), start);
                auto* address = plan.series.address(b, i, plan.range.limit, 1);
                auto* hit = b.CreateIsNull(b.CreateAnd(address, low));
                auto* pattern = b.CreateOr(bits, b.CreateShl(b.CreateZExt(hit, b.getInt64Ty()), b.CreateZExtOrTrunc(i, b.getInt64Ty())));
                auto* next = b.CreateAdd(i, one);
                i->addIncoming(next, build);
                bits->addIncoming(pattern, build);
                b.CreateCondBr(b.CreateICmpULT(next, step), build, ready);
                b.SetInsertPoint(ready);
                hits(b, 1, [&](Value* rank, BasicBlock* entry, BasicBlock* body) {
                    auto* pending = b.CreatePHI(b.getInt64Ty(), 2);
                    auto* base = b.CreatePHI(type, 2);
                    pending->addIncoming(pattern, entry);
                    base->addIncoming(zero, entry);
                    auto* offset = b.CreateBinaryIntrinsic(llvm::Intrinsic::cttz, pending, b.getFalse());
                    copy(b, b.CreateAdd(base, b.CreateZExtOrTrunc(offset, type)), rank);
                    auto* remaining = b.CreateAnd(pending, b.CreateSub(pending, b.getInt64(1)));
                    auto* done = b.CreateIsNull(remaining);
                    pending->addIncoming(b.CreateSelect(done, pattern, remaining), body);
                    base->addIncoming(b.CreateAdd(base, b.CreateSelect(done, step, zero)), body);
                });
            }

            // For a unit step modulo the period, advance through just
            // the permitted bit patterns, starting at the phase boundary.
            void enumerate(const residue_domain& domain, bool deposit) {
                Builder route(dispatch);
                auto* type = low->getType();
                auto* one = llvm::ConstantInt::get(type, 1);
                const auto& series = plan.series;
                bool backwards = series.scale->getValue()[1];
                auto* direction = backwards ? route.CreateNeg(one) : one;
                auto* unit = route.CreateIsNull(route.CreateAnd(domain.span, route.CreateXor(series.scale, direction)));
                Builder b(alternative("selection.enumerate", route.CreateAnd(domain.whole, unit)));
                auto* allowed = b.CreateNot(low);
                auto advance = [&](Value* x) {
                    auto* next = backwards ? b.CreateSub(x, one) : b.CreateAdd(b.CreateOr(x, low), one);
                    return b.CreateAnd(next, allowed);
                };
                auto* bound = backwards ? series.offset : b.CreateSub(series.offset, one);
                auto* floor = b.CreateAnd(b.CreateOr(bound, span_mask(b, b.CreateAnd(bound, low))), allowed);
                auto* first = backwards ? floor : advance(floor);
#if LLVM_VERSION_MAJOR >= 23
                auto* compressed = deposit ? b.CreateBinaryIntrinsic(llvm::Intrinsic::pext, first, allowed) : nullptr;
#endif
                hits(b, 1, [&](Value* rank, BasicBlock* start, BasicBlock* body) {
                    Value* x;
#if LLVM_VERSION_MAJOR >= 23
                    if (compressed) {
                        auto* index = backwards ? b.CreateSub(compressed, rank) : b.CreateAdd(compressed, rank);
                        x = b.CreateBinaryIntrinsic(llvm::Intrinsic::pdep, index, allowed);
                    } else
#endif
                    {
                        auto* value = b.CreatePHI(type, 2);
                        value->addIncoming(first, start);
                        value->addIncoming(advance(value), body);
                        x = value;
                    }
                    auto* pos = backwards ? b.CreateSub(series.offset, x) : b.CreateSub(x, series.offset);
                    copy(b, pos, rank);
                });
            }

            void sparse(bool deposit) {
                Builder b(dispatch);
                auto* n = plan.range.limit;
                residue_domain domain(b, n, low);
                unroll(domain, 1);
                unroll(domain, 2);
                enumerate(domain, deposit && (low->getType()->isIntegerTy(32) || low->getType()->isIntegerTy(64)));
                bitmap(domain);
                b.SetInsertPoint(dispatch);
                auto* prefix = b.CreateAnd(low, b.CreateNot(b.CreateAdd(low, llvm::ConstantInt::get(n->getType(), 1))));
                auto* aligned = b.CreateIsNull(b.CreateAnd(n, prefix));
                path(strategy::checked_range, b.CreateAnd(aligned, b.CreateIsNotNull(prefix)), prefix);
            }

            void path(strategy kind, Value* enabled = nullptr, Value* prefix = nullptr) {
                bool regular = kind == strategy::periodic;
                unsigned lanes = kind == strategy::packed ? 4 : 1;
                const char* name = regular ? "selection.stride" : prefix ? "selection.partial" : "selection.dense";
                auto* start = enabled ? alternative(name, enabled) : block(name);
                if (!enabled) {
                    Builder(dispatch).CreateBr(start);
                    dispatch = nullptr;
                }
                Builder b(start);
                auto* n = plan.range.limit;
                auto* type = n->getType();
                auto* zero = llvm::ConstantInt::get(type, 0);
                auto* one = llvm::ConstantInt::get(type, 1);
                auto* skip = regular ? low : prefix;
                auto* step = skip ? b.CreateAdd(skip, one) : nullptr;
                auto* first = skip ? plan.series.first(b, skip) : nullptr;
                auto* limit = prefix ? plan.series.cardinality(b, n, prefix) : regular ? exact : n;
                auto* body = block("selection.copy");
                b.CreateBr(body);
                b.SetInsertPoint(body);
                auto* i = b.CreatePHI(type, 2);
                i->addIncoming(zero, start);
                auto* count = regular ? i : b.CreatePHI(type, 2);
                if (!regular) count->addIncoming(zero, start);
                Value* pos = skip ? b.CreateAdd(first, b.CreateMul(i, step)) : i;
                if (lanes > 1) {
                    auto* laneType = llvm::FixedVectorType::get(type, lanes);
                    pos = b.CreateAdd(b.CreateVectorSplat(lanes, pos), b.CreateStepVector(laneType));
                }
                auto* address = plan.series.address(b, pos, n, lanes);
                auto* ptr = b.getPtrTy();
                auto* word = plan.used->getType();
                auto* dest = b.CreateGEP(ptr, plan.slots, b.CreateZExtOrTrunc(count, word));
                Value* take = nullptr;
                if (!regular) {
                    auto* bits = lanes == 1 ? plan.series.mask : b.CreateVectorSplat(lanes, plan.series.mask);
                    take = b.CreateIsNull(b.CreateAnd(address, bits));
                }
                auto* src = b.CreateGEP(ptr, plan.data, address);
                Value* next_count = nullptr;
                if (lanes > 1) {
                    auto* items = b.CreateMaskedGather(llvm::FixedVectorType::get(ptr, lanes), src, llvm::Align(1), take);
                    pack(b, items, dest, take);
                    auto* bits = b.CreateBitCast(take, b.getIntNTy(lanes));
                    next_count = b.CreateAdd(count, b.CreateZExt(b.CreateUnaryIntrinsic(llvm::Intrinsic::ctpop, bits), type));
                } else {
                    auto* hit = body;
                    BasicBlock* join = nullptr;
                    if (kind == strategy::checked_range) {
                        hit = block("selection.hit");
                        join = block("selection.advance");
                        b.CreateCondBr(take, hit, join);
                        b.SetInsertPoint(hit);
                    }
                    auto* item = b.CreateAlignedLoad(ptr, src, llvm::Align(1));
                    b.CreateAlignedStore(item, dest, llvm::Align(1));
                    if (join) {
                        auto* more = b.CreateAdd(count, one);
                        b.CreateBr(join);
                        b.SetInsertPoint(join);
                        auto* merged = b.CreatePHI(type, 2);
                        merged->addIncoming(more, hit);
                        merged->addIncoming(count, body);
                        next_count = merged;
                    } else if (!regular) {
                        // The unused tail is private. At most i elements
                        // have been committed before writing candidate i.
                        next_count = b.CreateAdd(count, b.CreateZExt(take, type));
                    }
                }
                auto* next = b.CreateAdd(i, llvm::ConstantInt::get(type, lanes));
                i->addIncoming(next, b.GetInsertBlock());
                if (!regular) count->addIncoming(next_count, b.GetInsertBlock());
                size->addIncoming(b.CreateZExtOrTrunc(regular ? exact : next_count, word), b.GetInsertBlock());
                b.CreateCondBr(b.CreateICmpULT(next, limit), body, plan.exit);
            }
        };

        // Keep a reduction in its own function when an outer loop would
        // duplicate two traversals and increase the live induction state.
        void tune_reads(llvm::Function& fn, llvm::LoopInfo& loops, Value* slots) {
            for (auto* loop : loops.getLoopsInPreorder()) {
                if (!loop->isInnermost() || loop->getNumBlocks() > 6 || loop->getLoopID()) continue;
                bool indirect = false;
                bool simple = true;
                unsigned cost = 0;
                for (auto* block : loop->blocks()) {
                    for (auto& op : *block) {
                        if (++cost > 32 || op.mayHaveSideEffects() || llvm::isa<llvm::CallBase>(op)) simple = false;
                        auto* load = llvm::dyn_cast<llvm::LoadInst>(&op);
                        auto* field = load ? llvm::dyn_cast<llvm::GetElementPtrInst>(load->getPointerOperand()) : nullptr;
                        auto* handle = field ? llvm::dyn_cast<llvm::LoadInst>(field->getPointerOperand()) : nullptr;
                        auto* element = handle ? llvm::dyn_cast<llvm::GetElementPtrInst>(handle->getPointerOperand()) : nullptr;
                        if (element && element->getPointerOperand() == slots && handle->getMetadata(class_handle_load)) indirect = true;
                    }
                }
                if (!simple || !indirect) continue;
                if (fn.hasLocalLinkage() && fn.hasOneUse() && !fn.hasFnAttribute(llvm::Attribute::AlwaysInline) &&
                    loops.getLoopsInPreorder().size() > 1 && fn.getInstructionCount() + cost * 3 > 96)
                    fn.addFnAttr(llvm::Attribute::NoInline);
                if (cost * 4 <= 112) llvm::addStringMetadataToLoop(loop, "llvm.loop.unroll.count", 4);
            }
        }

        bool odd_stride(const selection& plan) {
            return plan.series.scale->getValue()[0];
        }

        bool same_request(const selection& plan, Value* size) {
            if (auto* cast = llvm::dyn_cast<llvm::CastInst>(size)) {
                if (!llvm::isa<llvm::ZExtInst, llvm::SExtInst>(cast)) return false;
                size = cast->getOperand(0);
            }
            return size == plan.range.limit;
        }

        // Evaluate only the coefficients in the preheader. Use wrapping
        // arithmetic in the original type and bound work on shared DAGs.
        struct affine_rank {
            Value* initial = nullptr;
            Value* stride = nullptr;

            bool derive(Builder& pre, llvm::Loop& loop, Value* index, Value* expr, unsigned& budget) {
                if (!budget) return false;
                --budget;
                auto* type = index->getType();
                if (expr == index) {
                    initial = llvm::ConstantInt::get(type, 0);
                    stride = llvm::ConstantInt::get(type, 1);
                    return true;
                }
                if (loop.isLoopInvariant(expr)) {
                    initial = expr;
                    stride = llvm::ConstantInt::get(type, 0);
                    return true;
                }
                auto* op = llvm::dyn_cast<llvm::BinaryOperator>(expr);
                if (!op) return false;
                auto code = op->getOpcode();
                auto* left = op->getOperand(0);
                auto* right = op->getOperand(1);
                if (code == Instruction::Add || code == Instruction::Sub) {
                    affine_rank other;
                    if (!derive(pre, loop, index, left, budget) || !other.derive(pre, loop, index, right, budget)) return false;
                    initial = pre.CreateBinOp(code, initial, other.initial);
                    stride = pre.CreateBinOp(code, stride, other.stride);
                    return true;
                }
                if (code != Instruction::Mul && code != Instruction::Shl) return false;
                if (code == Instruction::Mul && loop.isLoopInvariant(left)) std::swap(left, right);
                if (!loop.isLoopInvariant(right) || !derive(pre, loop, index, left, budget)) return false;
                initial = pre.CreateBinOp(code, initial, right);
                stride = pre.CreateBinOp(code, stride, right);
                return true;
            }
        };

        struct selected_addresses {
            Value* start;
            Value* step;
            Value* delta;

            Value* at(Builder& b, Value* rank) const {
                auto* base = b.CreateMul(b.CreateLShr(rank, 1), step);
                auto* extra = b.CreateSelect(b.CreateTrunc(rank, b.getInt1Ty()), delta, llvm::ConstantInt::get(rank->getType(), 0));
                return b.CreateAdd(b.CreateAdd(base, start), extra);
            }

            // Two hits per period give address(k) = start + k*S + (k&1)*D,
            // with S half the period step and D = delta-S. For k = a*i+b
            // the correction only depends on the parity of i.
            Value* compose(Builder& b, llvm::Loop& loop, traversal read, Value* rank, Value* exact, bool can_wrap, bool& needs_power_of_two) const {
                auto* type = rank->getType();
                if (read.index->getType() != type) return at(b, rank);
                Value* raw;
                bool masked = match(rank, m_c_And(m_Value(raw), m_Sub(m_Specific(exact), m_One())));
                if (masked && !can_wrap) return at(b, rank);
                Builder pre(loop.getLoopPreheader()->getTerminator());
                affine_rank form;
                unsigned budget = 32;
                if (!form.derive(pre, loop, read.index, masked ? raw : rank, budget)) return at(b, rank);

                // exact * S = n * writer_scale modulo the integer width.
                // Dropping whole turns of the rank preserves the final
                // address only when '& (n-1)' is modular reduction.
                needs_power_of_two = masked;
                auto* half = pre.CreateLShr(step, 1);
                auto* correction = pre.CreateSub(delta, half);
                auto* first = pre.CreateAdd(start, pre.CreateMul(form.initial, half));
                auto* increment = pre.CreateMul(form.stride, half);
                auto* zero = llvm::ConstantInt::get(type, 0);
                auto* even = pre.CreateSelect(pre.CreateTrunc(form.initial, pre.getInt1Ty()), correction, zero);
                auto* odd = pre.CreateSelect(pre.CreateTrunc(pre.CreateXor(form.initial, form.stride), pre.getInt1Ty()), correction, zero);
                auto* base = b.CreateAdd(first, b.CreateMul(read.index, increment));
                auto* extra = b.CreateSelect(b.CreateTrunc(read.index, b.getInt1Ty()), odd, even);
                return b.CreateAdd(base, extra, "selection.composed");
            }
        };

        // Replayable callers have no intervening writes. A single consumer
        // may therefore read the input handle at the selected rank, without
        // observing either the identity or the lifetime of temporary slots.
        bool remap_reader(llvm::Function& fn, bool allow_wrap, Value*& guard) {
            llvm::DominatorTree dom(fn);
            llvm::LoopInfo loops(dom);
            auto* store = private_write(fn);
            auto* writer = store ? loops.getLoopFor(store->getParent()) : nullptr;
            selection plan;
            if (!writer || writer->getParentLoop() || !plan.inspect(*writer, store) || !plan.affine ||
                plan.slots != fn.getArg(fn.arg_size() - 1)) return false;
            llvm::GetElementPtrInst* access = nullptr;
            for (auto* user : plan.slots->users()) {
                if (user == store->getPointerOperand()) continue;
                auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user);
                if (access || !gep || !gep->hasOneUse() || gep->getNumIndices() != 1 || !gep->getSourceElementType()->isPointerTy()) return false;
                auto* load = llvm::dyn_cast<llvm::LoadInst>(*gep->user_begin());
                if (!load || !load->isSimple() || !load->getMetadata(class_handle_load) || !dom.dominates(plan.exit, gep->getParent())) return false;
                access = gep;
            }
            if (!access) return false;
            auto* reader = loops.getLoopFor(access->getParent());
            traversal read;
            if (!reader || reader->getParentLoop() || !reader->isInnermost() || !read.inspect(*reader) ||
                !llvm::is_contained(plan.counters, read.limit)) return false;
            auto* pre = writer->getLoopPreheader();
            Builder b(pre->getTerminator());
            auto* n = plan.range.limit;
            auto* low = plan.series.low_mask(b, n, plan.series.mask);
            residue_domain domain(b, n, low);
            auto offsets = domain.residues(b, plan.series, 2);
            // Distribute the affine map over the period and its two
            // offsets before the loop. Apply the wrapping mask only at
            // the end since n need not be a power of two.
            auto* period = b.CreateAdd(domain.span, llvm::ConstantInt::get(n->getType(), 1));
            auto* step = b.CreateMul(period, plan.series.scale);
            auto* start = b.CreateAdd(b.CreateMul(offsets[0], plan.series.scale), plan.series.offset);
            auto* delta = b.CreateMul(b.CreateSub(offsets[1], offsets[0]), plan.series.scale);
            auto* exact = plan.series.cardinality(b, n, low);
            for (auto* counter : plan.counters) {
                auto* count = b.CreateZExtOrTrunc(exact, counter->getType());
                counter->replaceUsesWithIf(count, [&](llvm::Use& use) {
                    return !writer->contains(llvm::cast<Instruction>(use.getUser()));
                });
            }

            // Keep the consumer's bounds checks and its original order,
            // even for repeated, permuted or partial reads.
            b.SetInsertPoint(access);
            auto* rank = access->getOperand(1);
            if (auto* cast = llvm::dyn_cast<llvm::CastInst>(rank); cast && cast->getSrcTy() == n->getType() &&
                llvm::isa<llvm::SExtInst, llvm::ZExtInst>(cast)) rank = cast->getOperand(0);
            rank = b.CreateZExtOrTrunc(rank, n->getType());
            selected_addresses addresses{start, step, delta};
            bool needs_power_of_two = false;
            auto* address = addresses.compose(b, *reader, read, rank, exact, allow_wrap && plan.series.wrapped, needs_power_of_two);
            if (needs_power_of_two) guard = n;
            auto* index = plan.series.low_mask(b, n, address);
            access->setOperand(0, plan.data);
            access->setOperand(1, b.CreateZExtOrTrunc(index, access->getOperand(1)->getType()));
            if (!reader->getLoopID() && reader->getNumBlocks() <= 6 && reader->getNumBackEdges() == 1)
                llvm::addStringMetadataToLoop(reader, "llvm.loop.unroll.count", 4);
            writer->getHeader()->removePredecessor(pre, true);
            pre->getTerminator()->setSuccessor(0, plan.exit);
            llvm::removeUnreachableBlocks(fn);
            return true;
        }

        llvm::Function* mapped_reader(llvm::Function& variant, bool allow_wrap = true) {
            llvm::ValueToValueMapTy mapping;
            auto* mapped = llvm::CloneFunction(&variant, mapping);
            Value* guard = nullptr;
            if (!remap_reader(*mapped, allow_wrap, guard)) {
                mapped->eraseFromParent();
                return nullptr;
            }
            // The caller already proves a positive extent. Keep the
            // original rank mapping for other lengths, once per call.
            if (guard) {
                auto* fallback = mapped_reader(variant, false);
                if (!fallback) {
                    mapped->eraseFromParent();
                    return nullptr;
                }
                auto* entry = &mapped->getEntryBlock();
                auto* test = BasicBlock::Create(mapped->getContext(), "selection.wrap", mapped, entry);
                auto* other = BasicBlock::Create(mapped->getContext(), "selection.masked", mapped, entry);
                Builder b(test);
                auto* less = b.CreateSub(guard, llvm::ConstantInt::get(guard->getType(), 1));
                b.CreateCondBr(b.CreateIsNull(b.CreateAnd(guard, less)), entry, other);
                b.SetInsertPoint(other);
                llvm::SmallVector<Value*> args;
                for (auto& arg : mapped->args()) args.push_back(&arg);
                b.CreateRet(b.CreateCall(fallback, args));
            }
            mapped->setName(variant.getName() + ".mapped");
            return mapped;
        }

        Value* reduced_capacity(Builder& b, const selection& plan, Value* original, Value* n, Value* mask, selection_mapping* mapping = nullptr) {
            auto* low = plan.series.low_mask(b, n, mask);
            residue_domain domain(b, n, low);
            // A dense one-bit mask may still use a speculative tail store.
            auto* many = b.CreateIsNotNull(b.CreateAnd(low, b.CreateSub(low, llvm::ConstantInt::get(n->getType(), 1))));
            auto* valid = b.CreateAnd(domain.whole, b.CreateOr(b.CreateIsNull(domain.free), many));
            auto* word = original->getType();
            auto bytes = b.GetInsertBlock()->getModule()->getDataLayout().getPointerSize();
            auto* limit = llvm::ConstantInt::get(word, llvm::APInt::getSignedMaxValue(word->getIntegerBitWidth()).udiv(bytes));
            valid = b.CreateAnd(valid, b.CreateICmpSGT(n, llvm::ConstantInt::get(n->getType(), 0)));
            valid = b.CreateAnd(valid, b.CreateICmpULE(original, limit));
            if (mapping && mapping->function) mapping->enabled = b.CreateAnd(valid, domain.matches(b, 1));
            auto* exact = b.CreateZExtOrTrunc(plan.series.cardinality(b, n, low), word);
            return b.CreateSelect(valid, exact, original, "selection.capacity");
        }

        void shrink_local(const selection& plan, llvm::CallInst& allocation) {
            auto* n = plan.range.limit;
            auto* mask = plan.series.mask;
            if (!llvm::isa<llvm::Argument, llvm::ConstantInt>(n) || !llvm::isa<llvm::Argument, llvm::ConstantInt>(mask)) return;
            auto* original = allocation.getArgOperand(1);
            llvm::CallInst* release = nullptr;
            for (auto* user : allocation.users()) {
                if (llvm::isa<llvm::GetElementPtrInst>(user)) continue;
                auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                if (!call || !call->getCalledFunction() || !call->getCalledFunction()->hasFnAttribute("jvav.pool.release") ||
                    call->arg_size() != 3 || call->getArgOperand(2) != original || release) return;
                release = call;
            }
            if (!release) return;
            Builder b(&allocation);
            auto* count = reduced_capacity(b, plan, original, n, mask);
            allocation.setArgOperand(1, count);
            release->setArgOperand(2, count);
        }
    }

    Value* selection_capacity(Builder& b, Value* original, llvm::CallInst& site, llvm::Loop& loop, llvm::Function& variant, selection_mapping& mapping) {
        auto& fn = *site.getCalledFunction();
        auto* store = private_write(fn);
        if (!store) return original;
        llvm::DominatorTree dom(fn);
        llvm::LoopInfo loops(dom);
        auto* writer = loops.getLoopFor(store->getParent());
        selection plan;
        if (!writer || !plan.inspect(*writer, store) || !plan.affine || !odd_stride(plan)) return original;
        auto* allocation = llvm::dyn_cast<llvm::CallInst>(plan.slots);
        if (!allocation || !allocation->getCalledFunction() || !allocation->getCalledFunction()->hasFnAttribute("jvav.pool.allocate") ||
            !same_request(plan, allocation->getArgOperand(1))) return original;
        auto* bound = llvm::dyn_cast<llvm::Argument>(plan.range.limit);
        if (!bound) return original;
        auto* n = site.getArgOperand(bound->getArgNo());
        Value* mask = plan.series.mask;
        if (auto* arg = llvm::dyn_cast<llvm::Argument>(mask)) mask = site.getArgOperand(arg->getArgNo());
        else if (!llvm::isa<llvm::ConstantInt>(mask)) return original;
        if (!loop.isLoopInvariant(mask)) {
            auto* op = llvm::dyn_cast<llvm::BinaryOperator>(mask);
            if (!op || (op->getOpcode() != Instruction::Add && op->getOpcode() != Instruction::Sub) ||
                !loop.isLoopInvariant(op->getOperand(0)) || !loop.isLoopInvariant(op->getOperand(1))) return original;
            mask = b.CreateBinOp(op->getOpcode(), op->getOperand(0), op->getOperand(1));
        }
        if (known_extent(fn, plan, &site)) mapping.function = mapped_reader(variant);
        return reduced_capacity(b, plan, original, n, mask, &mapping);
    }

    void optimize_selections(llvm::Module& module, llvm::FunctionAnalysisManager& analyses, bool deposit) {
        for (auto& fn : module) {
            if (fn.isDeclaration() || fn.getSubprogram() || fn.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                fn.hasFnAttribute("jvav.crypto_primitive")) continue;
            auto* store = private_write(fn);
            if (!store) continue;
            auto& loops = analyses.getResult<llvm::LoopAnalysis>(fn);
            auto* writer = loops.getLoopFor(store->getParent());
            selection plan;
            if (!writer || !plan.inspect(*writer, store)) continue;
            if (!plan.affine) {
                merge_counters(*writer, plan);
                analyses.invalidate(fn, llvm::PreservedAnalyses::none());
                continue;
            }
            tune_reads(fn, loops, plan.slots);
            const bool proven = known_extent(fn, plan);
            const bool periodic = odd_stride(plan);
            // Speculative tail writes require the entire input extent.
            // A smaller periodic reservation takes only the stride path.
            bool reserved = false;
            if (auto* allocation = llvm::dyn_cast<llvm::CallInst>(plan.slots)) {
                reserved = allocation->getCalledFunction() && allocation->getCalledFunction()->hasFnAttribute("jvav.pool.allocate") &&
                    same_request(plan, allocation->getArgOperand(1));
                if (reserved && periodic) shrink_local(plan, *allocation);
            }
            if (auto* arg = llvm::dyn_cast<llvm::Argument>(plan.slots)) {
                auto capacity = fn.getAttributes().getParamAttr(arg->getArgNo(), "jvav.capacity");
                unsigned index;
                reserved = capacity.isValid() && !capacity.getValueAsString().getAsInteger(10, index) &&
                    index < fn.arg_size() && fn.getArg(index) == plan.range.limit;
            }
            auto& target = analyses.getResult<llvm::TargetIRAnalysis>(fn);
            auto* vector = llvm::FixedVectorType::get(plan.data->getType(), 4);
            const bool packed = reserved && supports_packing(target, vector);
            versions paths(*writer, plan, proven);
            if (periodic) {
                paths.path(strategy::periodic, paths.period);
                paths.sparse(deposit);
            }
            if (packed) {
                Builder b(paths.dispatch);
                auto* n = plan.range.limit;
                paths.path(strategy::packed, b.CreateIsNull(b.CreateAnd(n, llvm::ConstantInt::get(n->getType(), 3))));
            }
            if (reserved) {
                // A single effective bit is a dense candidate. For sparser
                // filters keep the branch to avoid loading rejected slots.
                Builder b(paths.dispatch);
                auto* less = b.CreateSub(paths.low, llvm::ConstantInt::get(paths.low->getType(), 1));
                paths.path(strategy::compact, b.CreateIsNull(b.CreateAnd(paths.low, less)));
            }
            paths.path(strategy::checked_range);
            analyses.invalidate(fn, llvm::PreservedAnalyses::none());
        }
    }
}
