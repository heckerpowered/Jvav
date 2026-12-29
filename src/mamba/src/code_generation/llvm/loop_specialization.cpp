#include <code_generation/llvm/loop_specialization.h>
#include <code_generation/llvm/debug_info.h>
#include <code_generation/llvm/reference_elision.h>
#include <code_analysis/compilation.h>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SetVector.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PatternMatch.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/Local.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>

#include <algorithm>
#include <bit>
#include <cstdint>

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
        // bound and a body containing just the borrowed receiver and scalar call.
        // A checked call must advance on success. Keep its failure edge intact.
        llvm::PHINode* consecutive_loop(llvm::CallInst& call, llvm::Function* factory) {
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
            if (&body->front() != &call || call.getNextNode() != body->getTerminator()) return nullptr;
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

        llvm::DominatorTree promote_locals(llvm::Function& function) {
            llvm::SmallVector<llvm::AllocaInst*> slots;
            for (auto& instruction : function.getEntryBlock()) {
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
                if (slot && llvm::isAllocaPromotable(slot)) slots.push_back(slot);
            }
            llvm::DominatorTree tree(function);
            llvm::PromoteMemToReg(slots, tree);
            return tree;
        }

        // A canonical loop with an exclusive, positive upper bound visits
        // its body at least once. Require a single exit before moving work.
        std::uint64_t fixed_iterations(llvm::Loop& loop, llvm::DominatorTree& dom) {
            auto* entry = loop.getLoopPreheader();
            auto* exit = loop.getExitBlock();
            auto* header = loop.getHeader();
            auto* counter = loop.getCanonicalInductionVariable();
            if (!entry || !exit || !counter || !loop.isInnermost() || exit->getSinglePredecessor() != header || !dom.isReachableFromEntry(header)) return 0;
            auto* branch = header->getTerminator();
            if (branch->getNumSuccessors() != 2 || branch->getSuccessor(1) != exit || !loop.contains(branch->getSuccessor(0))) return 0;
            auto* test = llvm::dyn_cast<llvm::ICmpInst>(branch->getOperand(0));
            if (!test || !branches_on(branch, test) || test->getOperand(0) != counter || (test->getPredicate() != llvm::ICmpInst::ICMP_SLT && test->getPredicate() != llvm::ICmpInst::ICMP_ULT)) return 0;
            auto* bound = llvm::dyn_cast<llvm::ConstantInt>(test->getOperand(1));
            if (!bound || (test->isSigned() && bound->isNegative())) return 0;
            const auto count = bound->getLimitedValue();
            // Match geometric growth. Even after rounding capacity up, the
            // byte count for 1..8-byte integers must fit a 64-bit signed offset.
            if (count < 2 || count > (std::uint64_t{1} << 59)) return 0;
            return count;
        }

        // One unconditional push followed by one pop restores the size.
        // Only primitive values and the default allocator are marked, so
        // neither operation can invoke user code or shrink the buffer.
        llvm::CallInst* balanced_push(llvm::Loop& loop, llvm::DominatorTree& dom) {
            llvm::CallInst *push = nullptr, *pop = nullptr;
            for (auto* block : loop.blocks()) {
                if (block != loop.getHeader() && !block->getSingleSuccessor()) return nullptr;
                for (auto& op : *block) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                    if (!call) {
                        if (op.mayReadOrWriteMemory() || op.mayHaveSideEffects()) return nullptr;
                        continue;
                    }
                    auto* target = call->getCalledFunction();
                    if (!target || target->isDeclaration() || target->isInterposable() || call->hasOperandBundles() || block == loop.getHeader()) return nullptr;
                    if (!push && target->hasFnAttribute("jvav.deque.push") && call->arg_size() == 2 && call->getType()->isVoidTy()) push = call;
                    else if (!pop && target->hasFnAttribute("jvav.deque.pop") && call->arg_size() == 1) pop = call;
                    else return nullptr;
                }
            }
            if (!push || !pop || !dom.dominates(push, pop) || !loop.isLoopInvariant(push->getArgOperand(0)) ||
                push->getArgOperand(0) != pop->getArgOperand(0) || push->getArgOperand(1)->getType() != pop->getType()) return nullptr;
            if (push->getCalledFunction()->getFnAttribute("jvav.deque.push").getValueAsString() !=
                pop->getCalledFunction()->getFnAttribute("jvav.deque.pop").getValueAsString()) return nullptr;
            return push;
        }

        llvm::Function* clone_loop_method(llvm::Function* method, llvm::ValueToValueMapTy& map, llvm::StringRef suffix) {
            auto* inner = llvm::CloneFunction(method, map);
            inner->setLinkage(llvm::GlobalValue::InternalLinkage);
            inner->setDSOLocal(true);
            inner->setComdat(nullptr);
            inner->setName(method->getName() + suffix);
            return inner;
        }

        // Visiting every bit of a prefix exactly once allows each full word to
        // be updated once. A rotation modulo a power of two is also a bijection.
        bool bit_permutation(llvm::Loop& loop, llvm::Value* index, llvm::Value* counter, std::uint64_t count) {
            using namespace llvm::PatternMatch;
            if (index == counter) return true;
            llvm::Value *shift, *sum;
            if (!std::has_single_bit(count) || !match(index, m_c_And(m_Value(sum), m_SpecificInt(count - 1))) ||
                !match(sum, m_c_Add(m_Specific(counter), m_Value(shift)))) return false;
            if (auto* cast = llvm::dyn_cast<llvm::CastInst>(shift)) shift = cast->getOperand(0);
            return loop.isLoopInvariant(shift);
        }

        // The bundled bit set never resizes. The constructor proves that
        // all selected indices are valid. Keep the original bound and the
        // final index, and replace the single-bit mask in a private copy.
        using bit_methods = llvm::DenseMap<std::pair<llvm::Function*, std::uint64_t>, llvm::Function*>;
        void update_bit_words(llvm::Loop& loop, llvm::CallInst* update, std::uint64_t count, bit_methods& words) {
            auto* counter = loop.getCanonicalInductionVariable();
            if (!counter->getType()->isIntegerTy(64) || !llvm::hasSingleElement(loop.getHeader()->phis())) return;
            auto* bits = llvm::dyn_cast<llvm::CallInst>(update->getArgOperand(0));
            auto* create = bits ? bits->getCalledFunction() : nullptr;
            if (!create || !create->hasFnAttribute("jvav.bits.create") || create->isInterposable() || create->isDeclaration() || bits->hasOperandBundles()) return;
            auto* length = llvm::dyn_cast<llvm::ConstantInt>(bits->getArgOperand(0));
            if (!length || length->getZExtValue() < count || !bit_permutation(loop, update->getArgOperand(1), counter, count)) return;
            auto* step = llvm::dyn_cast<llvm::BinaryOperator>(counter->getIncomingValueForBlock(loop.getLoopLatch()));
            if (!step || step->getOpcode() != llvm::Instruction::Add || step->getOperand(0) != counter || !step->hasOneUse()) return;
            auto* method = update->getCalledFunction();
            if (method->arg_size() != 2 || update->isNoInline() || method->hasFnAttribute(llvm::Attribute::NoInline) || method->getSubprogram()) return;
            const auto tail = count % 32;
            const auto last = count - tail;
            // All word-aligned prefixes share one copy of the method.
            auto*& variant = words[{method, tail ? count : 0}];
            if (!variant) {
                promote_locals(*method);
                auto* entry = &method->getEntryBlock();
                if (entry->size() == 1 && entry->getSingleSuccessor()) entry = entry->getSingleSuccessor();
                auto* mask = llvm::dyn_cast<llvm::CallInst>(&entry->front());
                auto* target = mask ? mask->getCalledFunction() : nullptr;
                if (!target || !target->hasFnAttribute("jvav.bits.mask") || target->isInterposable() || target->isDeclaration() ||
                    mask->arg_size() != 2 || !mask->getType()->isIntegerTy(32) || mask->hasOperandBundles() ||
                    mask->getArgOperand(0) != method->getArg(0) || mask->getArgOperand(1) != method->getArg(1)) return;
                llvm::ValueToValueMapTy map;
                variant = clone_loop_method(method, map, ".word");
                variant->removeFnAttr("jvav.bits.update");
                auto* check = llvm::cast<llvm::CallInst>(map.lookup(mask));
                llvm::IRBuilder<> ir(check);
                llvm::Value* value = ir.getInt32(~std::uint32_t{0});
                if (tail) {
                    auto* low = ir.getInt32((std::uint32_t{1} << tail) - 1);
                    value = ir.CreateSelect(ir.CreateICmpEQ(variant->getArg(1), ir.getInt64(last)), low, value);
                }
                check->replaceAllUsesWith(value);
                check->eraseFromParent();
            }
            llvm::IRBuilder<> ir(step);
            llvm::Value* advance = ir.getInt64(32);
            if (tail) advance = ir.CreateSelect(ir.CreateICmpEQ(counter, ir.getInt64(last)), ir.getInt64(tail), advance);
            step->setOperand(1, advance);
            update->setArgOperand(1, counter);
            update->setCalledFunction(variant);
        }

        // Keep make_room on the first entry, including its reentrancy
        // check. A private clone preserves the ordinary push for callers
        // that might change capacity between iterations.
        void prepare_deque(llvm::CallInst& push, llvm::Instruction* entry, llvm::DenseMap<llvm::Function*, llvm::Function*>& bounded) {
            auto* method = push.getCalledFunction();
            if (push.isNoInline() || method->arg_size() != 2) return;
            if (method->hasFnAttribute(llvm::Attribute::NoInline) || method->hasFnAttribute(llvm::Attribute::OptimizeNone) || method->getSubprogram()) return;
            promote_locals(*method);
            auto* first = &method->getEntryBlock();
            if (first->size() == 1 && first->getSingleSuccessor()) {
                first = first->getSingleSuccessor();
                if (!first->getSinglePredecessor()) return;
            }
            auto* check = llvm::dyn_cast<llvm::CallInst>(&first->front());
            auto* target = check ? check->getCalledFunction() : nullptr;
            if (!target || target->isDeclaration() || target->isInterposable() || !target->hasFnAttribute("jvav.deque.prepare") || check->arg_size() != 1 || check->hasOperandBundles() ||
                check->getArgOperand(0) != method->getArg(0) || !check->getType()->isVoidTy() ||
                target->getFnAttribute("jvav.deque.prepare").getValueAsString() != method->getFnAttribute("jvav.deque.push").getValueAsString()) return;
            auto*& inner = bounded[method];
            if (!inner) {
                llvm::ValueToValueMapTy map;
                inner = clone_loop_method(method, map, ".bounded");
                inner->removeFnAttr("jvav.deque.push");
                inner->removeFnAttr("jvav.fill.append");
                llvm::cast<llvm::CallInst>(map.lookup(check))->eraseFromParent();
            }
            auto* prepare = llvm::IRBuilder<>(entry).CreateCall(target, {push.getArgOperand(0)});
            prepare->setCallingConv(check->getCallingConv());
            prepare->setAttributes(check->getAttributes());
            push.setCalledFunction(inner);
        }

        // Match a single unconditional write. A bit update must be the
        // loop's only observable operation. Appends can also forward
        // selected reads when filling a new integer collection.
        llvm::CallInst* counted_write(llvm::Loop& loop, llvm::DominatorTree& dom, llvm::SmallVectorImpl<llvm::CallInst*>& reads) {
            auto* entry = loop.getLoopPreheader();
            auto* header = loop.getHeader();
            auto* exit = loop.getExitBlock();
            llvm::CallInst* append = nullptr;
            for (auto* block : loop.blocks()) {
                if (block != header && !block->getSingleSuccessor()) return nullptr;
                for (auto& op : *block) {
                    if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) {
                        auto* target = call->getCalledFunction();
                        if (block == header || !target || target->isDeclaration() || target->isInterposable() || call->hasOperandBundles()) return nullptr;
                        if (call->arg_size() == 1 && (target->hasFnAttribute("jvav.fill.last") || target->hasFnAttribute("jvav.fill.size"))) {
                            reads.push_back(call);
                            continue;
                        }
                        if (append || (!target->hasFnAttribute("jvav.fill.append") && !target->hasFnAttribute("jvav.bits.update")) || call->arg_size() != 2 || !call->getType()->isVoidTy() ||
                            !call->getArgOperand(1)->getType()->isIntegerTy()) return nullptr;
                        append = call;
                    } else if (op.mayReadOrWriteMemory() || op.mayHaveSideEffects()) return nullptr;
                }
            }
            if (!append) return nullptr;
            if (append->getCalledFunction()->hasFnAttribute("jvav.bits.update")) return reads.empty() ? append : nullptr;
            auto* empty = llvm::dyn_cast<llvm::CallInst>(append->getArgOperand(0));
            if (!empty || empty->getParent() != entry || !empty->arg_empty() || empty->hasOperandBundles()) return nullptr;
            auto* constructor = empty->getCalledFunction();
            if (!constructor || constructor->isInterposable() || !constructor->hasFnAttribute("jvav.fill.empty") ||
                constructor->getFnAttribute("jvav.fill.empty").getValueAsString() != append->getCalledFunction()->getFnAttribute("jvav.fill.append").getValueAsString()) return nullptr;
            // With one unconditional append, the last value and length are
            // known. Never forward a top/back call before the first push.
            const auto key = constructor->getFnAttribute("jvav.fill.empty").getValueAsString();
            for (auto* read : reads) {
                auto* fn = read->getCalledFunction();
                if (read->getArgOperand(0) != empty || !dom.dominates(append, read)) return nullptr;
                if (fn->hasFnAttribute("jvav.fill.last")) {
                    if (fn->getFnAttribute("jvav.fill.last").getValueAsString() != key || read->getType() != append->getArgOperand(1)->getType()) return nullptr;
                } else if (fn->getFnAttribute("jvav.fill.size").getValueAsString() != key || !read->getType()->isIntegerTy(64)) return nullptr;
            }
            // No alias, observation of capacity or other use of this instance
            // before the complete fill.
            for (auto* user : empty->users()) {
                if (user == append || llvm::is_contained(reads, user)) continue;
                auto* use = llvm::dyn_cast<llvm::Instruction>(user);
                if (!use || !dom.dominates(exit, use->getParent())) return nullptr;
            }
            return append;
        }

        // Identify the bundled push_back branch whose sole purpose is to grow.
        llvm::Instruction* growth_guard(llvm::Function& append) {
            for (auto& block : append) {
                auto* branch = block.getTerminator();
                if (branch->getNumSuccessors() != 2) continue;
                auto* test = llvm::dyn_cast<llvm::ICmpInst>(branch->getOperand(0));
                if (!test || !branches_on(branch, test) || test->getPredicate() != llvm::ICmpInst::ICMP_EQ) continue;
                auto* body = branch->getSuccessor(0);
                if (body->getSinglePredecessor() != &block || body->getSingleSuccessor() != branch->getSuccessor(1)) continue;
                for (auto& op : *body) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                    auto* target = call ? call->getCalledFunction() : nullptr;
                    if (target && target->hasFnAttribute("jvav.fill.grow") &&
                        target->getFnAttribute("jvav.fill.grow").getValueAsString() == append.getFnAttribute("jvav.fill.append").getValueAsString()) return branch;
                }
            }
            return nullptr;
        }

        // Integer collections with the default allocator have no owned
        // fields to reorder. Read the concrete layout from the emitted method
        // so no header byte offsets or platform alignment are assumed.
        struct fill_layout {
            llvm::StructType* type = nullptr;
            unsigned data = 0, length = 0, revision = 0;
            bool resolve(llvm::Function& reserve, llvm::Type* element) {
                auto read = [&](llvm::StringRef name, unsigned& index) {
                    return reserve.hasFnAttribute(name) && !reserve.getFnAttribute(name).getValueAsString().getAsInteger(10, index);
                };
                unsigned width = 0;
                if (!read("jvav.fill.width", width) || !element->isIntegerTy(width) ||
                    !read("jvav.fill.data", data) || !read("jvav.fill.length", length) || !read("jvav.fill.revision", revision)) return false;
                promote_locals(reserve);
                for (auto& block : reserve) for (auto& op : block) {
                    auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(&op);
                    if (!field || field->getPointerOperand() != reserve.getArg(0) || !field->getMetadata(finalizable_field)) continue;
                    type = llvm::dyn_cast<llvm::StructType>(field->getSourceElementType());
                    return type && std::max({data, length, revision}) < type->getNumElements() && type->getElementType(data)->isPointerTy() &&
                        type->getElementType(length)->isIntegerTy(64) && type->getElementType(revision)->isIntegerTy(64);
                }
                return false;
            }
        };

        // A fresh adapter owns a single immutable backing collection. Follow
        // only an exact forwarding call. Copy its field address from the IR to
        // keep the storage layout (including class headers) out of this pass.
        llvm::CallInst* forwarding_append(llvm::Function& fn) {
            promote_locals(fn);
            auto* block = &fn.getEntryBlock();
            llvm::SmallVector<llvm::Instruction*, 4> ops;
            for (;;) {
                if (block->size() > 4 || ops.size() > 3) return nullptr;
                for (auto& op : *block) if (!op.isTerminator()) ops.push_back(&op);
                if (llvm::isa<llvm::ReturnInst>(block->getTerminator())) break;
                block = block->getSingleSuccessor();
                if (!block || !block->getSinglePredecessor()) return nullptr;
            }
            if (ops.size() != 3) return nullptr;
            auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(ops[0]);
            auto* storage = llvm::dyn_cast<llvm::LoadInst>(ops[1]);
            auto* call = llvm::dyn_cast<llvm::CallInst>(ops[2]);
            if (!field || !field->getMetadata(plain_field) || !field->hasAllConstantIndices() || field->getPointerOperand() != fn.getArg(0) ||
                !storage || !storage->isSimple() || storage->getPointerOperand() != field ||
                !call || call->arg_size() != 2 || call->getArgOperand(0) != storage || call->getArgOperand(1) != fn.getArg(1) ||
                call->hasOperandBundles() || call->getCallingConv() != fn.getCallingConv()) return nullptr;
            auto* target = call->getCalledFunction();
            if (!target || target->isDeclaration() || target->isInterposable() || target->getFunctionType() != fn.getFunctionType() ||
                !target->hasFnAttribute("jvav.fill.append") || target->hasFnAttribute("jvav.fill.adapter")) return nullptr;
            return call;
        }

        void bound_vector_append(llvm::Loop& loop, llvm::CallInst* append, llvm::Instruction* guard, llvm::Function* size, std::uint64_t count) {
            // The capacity test is false on every iteration. Share the
            // bounded method with loops that reserve explicitly.
            auto* proof = guard->getMetadata("jvav.field.guard");
            if (!proof) {
                proof = llvm::MDNode::getDistinct(append->getContext(), {});
                guard->setMetadata("jvav.field.guard", proof);
            }
            append->setMetadata("jvav.field.guard", proof);
            // The allocation can obscure the length from alias analysis.
            // Restore the exact count proved on this unique exit.
            if (size) {
                llvm::IRBuilder<> ir(&*loop.getExitBlock()->getFirstInsertionPt());
                auto* length = ir.CreateCall(size, {append->getArgOperand(0)});
                length->setCallingConv(size->getCallingConv());
                length->addParamAttr(0, llvm::Attribute::get(ir.getContext(), borrowed_class));
                ir.CreateAssumption(ir.CreateICmpEQ(length, ir.getInt64(count)));
            }
        }

        void forward_fill_reads(llvm::Loop& loop, llvm::Value* item, llvm::ArrayRef<llvm::CallInst*> reads) {
            for (auto* read : reads) {
                llvm::Value* value = item;
                if (read->getCalledFunction()->hasFnAttribute("jvav.fill.size")) {
                    llvm::IRBuilder<> ir(read);
                    auto* index = ir.CreateZExtOrTrunc(loop.getCanonicalInductionVariable(), ir.getInt64Ty());
                    value = ir.CreateAdd(index, ir.getInt64(1));
                }
                read->replaceAllUsesWith(value);
                read->eraseFromParent();
            }
        }

        // After forwarding the reads there may be no consumer of the
        // buffer. The empty collection still follows its usual lifetime.
        bool unobserved_fill(llvm::CallInst* append) {
            for (auto* user : append->getArgOperand(0)->users()) {
                if (user == append) continue;
                auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                auto* target = call ? call->getCalledFunction() : nullptr;
                if (!target || !target->isDeclaration() || target->getName() != "std.detail.native.release" ||
                    call->arg_size() != 1 || call->hasOperandBundles() || !call->getType()->isVoidTy()) return false;
            }
            return true;
        }

        void specialize_collection_loops(llvm::Module& module) {
            if (module.getDataLayout().getPointerSize() != 8 || module.getModuleFlag("jvav.driver")) return;
            llvm::DenseMap<llvm::StringRef, llvm::Function*> reservations, sizes;
            llvm::DenseMap<llvm::Function*, llvm::Function*> bounded;
            bit_methods words;
            llvm::SmallSetVector<llvm::Function*, 16> callers;
            for (auto& fn : module) {
                if (fn.isDeclaration() || fn.isInterposable()) continue;
                if (fn.hasFnAttribute("jvav.fill.size") && fn.arg_size() == 1 && fn.getReturnType()->isIntegerTy(64))
                    sizes[fn.getFnAttribute("jvav.fill.size").getValueAsString()] = &fn;
                if (fn.hasFnAttribute("jvav.fill.reserve") && fn.arg_size() == 2 && fn.getReturnType()->isVoidTy() && fn.getArg(1)->getType()->isIntegerTy(64))
                    reservations[fn.getFnAttribute("jvav.fill.reserve").getValueAsString()] = &fn;
                if (!fn.hasFnAttribute("jvav.bits.update") && !fn.hasFnAttribute("jvav.deque.pop") && (!fn.hasFnAttribute("jvav.fill.empty") || !fn.arg_empty())) continue;
                for (auto* user : fn.users())
                    if (auto* call = llvm::dyn_cast<llvm::CallInst>(user)) callers.insert(call->getFunction());
            }

            for (auto* fn : callers) {
                if (fn->getSubprogram() || fn->hasFnAttribute(llvm::Attribute::OptimizeNone) || fn->hasFnAttribute("jvav.constant_time") || fn->hasFnAttribute("jvav.crypto_primitive")) continue;
                auto dom = promote_locals(*fn);
                llvm::LoopInfo loops(dom);
                for (auto* loop : loops.getLoopsInPreorder()) {
                    const auto count = fixed_iterations(*loop, dom);
                    if (!count) continue;
                    llvm::SmallVector<llvm::CallInst*, 2> reads;
                    auto* append = counted_write(*loop, dom, reads);
                    if (!append) {
                        if (auto* push = balanced_push(*loop, dom)) prepare_deque(*push, loop->getLoopPreheader()->getTerminator(), bounded);
                        continue;
                    }
                    auto* target = append->getCalledFunction();
                    if (target->hasFnAttribute("jvav.bits.update")) {
                        update_bit_words(*loop, append, count, words);
                        continue;
                    }
                    llvm::CallInst* forwarded = nullptr;
                    if (target->hasFnAttribute("jvav.fill.adapter")) {
                        forwarded = forwarding_append(*target);
                        if (!forwarded) continue;
                        target = forwarded->getCalledFunction();
                    }
                    const auto type = target->getFnAttribute("jvav.fill.append").getValueAsString();
                    auto* reserve = reservations.lookup(type);
                    auto* item = append->getArgOperand(1);
                    if (!reserve || reserve->getArg(0)->getType() != append->getArgOperand(0)->getType()) continue;
                    // Direct vector fills benefit from the usual bounded
                    // push_back specialization, including for tiny loops.
                    auto* guard = forwarded ? nullptr : growth_guard(*target);
                    fill_layout layout;
                    if (!guard && !layout.resolve(*reserve, item->getType())) continue;
                    forward_fill_reads(*loop, item, reads);
                    if (unobserved_fill(append)) {
                        append->eraseFromParent();
                        continue;
                    }
                    llvm::IRBuilder<> ir(loop->getLoopPreheader()->getTerminator());
                    auto* owner = append->getArgOperand(0);
                    if (forwarded) {
                        auto* source = llvm::cast<llvm::LoadInst>(forwarded->getArgOperand(0));
                        auto* field = llvm::cast<llvm::GetElementPtrInst>(source->getPointerOperand())->clone();
                        field->setOperand(0, owner);
                        owner = ir.CreateAlignedLoad(source->getType(), ir.Insert(field), source->getAlign());
                    }
                    auto* call = ir.CreateCall(reserve, {owner, ir.getInt64(std::bit_ceil(count))});
                    call->setCallingConv(reserve->getCallingConv());
                    call->addParamAttr(0, llvm::Attribute::get(module.getContext(), borrowed_class));
                    if (guard) {
                        bound_vector_append(*loop, append, guard, sizes.lookup(type), count);
                        continue;
                    }
                    // A fresh vector or deque starts at physical slot zero. No call can
                    // observe a partially filled buffer. Publish its exact size
                    // and revision once, on the sole exit of the loop.
                    auto* base = ir.CreateAlignedLoad(ir.getPtrTy(), ir.CreateStructGEP(layout.type, owner, layout.data), llvm::Align(1));
                    ir.SetInsertPoint(append);
                    auto* index = ir.CreateZExtOrTrunc(loop->getCanonicalInductionVariable(), ir.getInt64Ty());
                    ir.CreateAlignedStore(item, ir.CreateInBoundsGEP(item->getType(), base, index), llvm::Align(1));
                    append->eraseFromParent();
                    ir.SetInsertPoint(&*loop->getExitBlock()->getFirstInsertionPt());
                    ir.CreateAlignedStore(ir.getInt64(count), ir.CreateStructGEP(layout.type, owner, layout.length), llvm::Align(1));
                    ir.CreateAlignedStore(ir.getInt64(count), ir.CreateStructGEP(layout.type, owner, layout.revision), llvm::Align(1));
                }
            }
        }

        // Match the complete scalar loop after promoting its local index. Bounds
        // alone do not establish that the body just copies ordinary bytes.
        bool byte_copy_loop(llvm::Function& function) {
            using namespace llvm::PatternMatch;
            if (function.arg_size() != 3 || !function.getReturnType()->isVoidTy() ||
                !function.getArg(2)->getType()->isIntegerTy(64)) return false;
            auto* entry = &function.getEntryBlock();
            auto* init = entry->getSingleSuccessor();
            if (!init || entry->size() != 1 || init->size() != 1) return false;
            auto* header = init->getSingleSuccessor();
            if (!header || header->size() != 3) return false;
            auto* index = llvm::dyn_cast<llvm::PHINode>(&header->front());
            if (!index || index->getNumIncomingValues() != 2) return false;
            auto* test = llvm::dyn_cast<llvm::ICmpInst>(index->getNextNode());
            if (!match(index->getIncomingValueForBlock(init), m_Zero()) || !test || test->getPredicate() != llvm::ICmpInst::ICMP_ULT ||
                test->getOperand(0) != index || test->getOperand(1) != function.getArg(2) ||
                !branches_on(header->getTerminator(), test)) return false;
            auto* body = header->getTerminator()->getSuccessor(0);
            auto* exit = header->getTerminator()->getSuccessor(1);
            auto* done = exit->getSingleSuccessor();
            if (exit->size() != 1 || !done || done->size() != 1 || !llvm::isa<llvm::ReturnInst>(done->front())) return false;
            auto* latch = body->getSingleSuccessor();
            if (body->size() != 5 || !latch || latch->size() != 2 || latch->getSingleSuccessor() != header) return false;
            auto* step = index->getIncomingValueForBlock(latch);
            if (step != &latch->front() || !match(step, m_Add(m_Specific(index), m_One()))) return false;
            auto* store = llvm::dyn_cast<llvm::StoreInst>(body->getTerminator()->getPrevNode());
            if (!store || !store->isSimple()) return false;
            auto* load = llvm::dyn_cast<llvm::LoadInst>(store->getValueOperand());
            if (!load || !load->isSimple() || !load->getType()->isIntegerTy(8) || load->getParent() != body) return false;
            auto indexed = [&](llvm::Value* ptr, unsigned arg) {
                auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(ptr);
                return gep && gep->getParent() == body && gep->getSourceElementType()->isIntegerTy(8) &&
                    gep->getPointerOperand() == function.getArg(arg) && gep->getNumIndices() == 1 && gep->getOperand(1) == index;
            };
            return indexed(store->getPointerOperand(), 0) && indexed(load->getPointerOperand(), 1);
        }

        // Each block stays within both ranges. The first and last blocks
        // may cover the same bytes, which is safe only for disjoint ranges.
        // memcpy.inline requires a constant size and cannot call a host library.
        void emit_byte_copy(llvm::Function& function) {
            auto* dst = function.getArg(0);
            auto* src = function.getArg(1);
            auto* count = function.getArg(2);
            auto* entry = &function.getEntryBlock();
            entry->getTerminator()->eraseFromParent();
            llvm::IRBuilder<> b(entry);
            auto block = [&](const char* name) { return llvm::BasicBlock::Create(function.getContext(), name, &function); };
            auto copy = [&](llvm::Value* offset, unsigned size) {
                auto* to = b.CreateGEP(b.getInt8Ty(), dst, offset);
                auto* from = b.CreateGEP(b.getInt8Ty(), src, offset);
                b.CreateMemCpyInline(to, llvm::Align(1), from, llvm::Align(1), b.getInt64(size));
            };
            constexpr unsigned block_size = 64;
            constexpr unsigned store_alignment = 32;
            auto* large = block("copy.large");
            auto* small = block("copy.small");
            b.CreateCondBr(b.CreateICmpUGE(count, b.getInt64(block_size)), large, small);
            b.SetInsertPoint(large);
            // Cover the initial misalignment, then keep paired vector stores
            // on 32-byte boundaries. The source may have any alignment.
            copy(b.getInt64(0), store_alignment);
            auto* low = b.CreateAnd(b.CreatePtrToInt(dst, count->getType()), b.getInt64(store_alignment - 1));
            auto* first = b.CreateSub(b.getInt64(store_alignment), low);
            auto* last = b.CreateSub(count, b.getInt64(block_size));
            auto* loop = block("copy.loop");
            auto* tail = block("copy.tail");
            b.CreateCondBr(b.CreateICmpULT(first, last), loop, tail);
            b.SetInsertPoint(loop);
            auto* offset = b.CreatePHI(count->getType(), 2);
            offset->addIncoming(first, large);
            copy(offset, block_size);
            auto* next = b.CreateAdd(offset, b.getInt64(block_size));
            offset->addIncoming(next, loop);
            b.CreateCondBr(b.CreateICmpULT(next, last), loop, tail);
            b.SetInsertPoint(tail);
            copy(last, block_size);
            b.CreateRetVoid();

            b.SetInsertPoint(small);
            // For width <= count < 2 * width the two ends cover the entire copy.
            for (unsigned width = block_size / 2; width; width /= 2) {
                auto* pair = block("copy.ends");
                auto* shorter = block("copy.shorter");
                b.CreateCondBr(b.CreateICmpUGE(count, b.getInt64(width)), pair, shorter);
                b.SetInsertPoint(pair);
                copy(b.getInt64(0), width);
                if (width != 1) copy(b.CreateSub(count, b.getInt64(width)), width);
                b.CreateRetVoid();
                b.SetInsertPoint(shorter);
            }
            b.CreateRetVoid();
            llvm::removeUnreachableBlocks(function);
        }

        void specialize_byte_copies(llvm::Module& module, const compilation_context& compilation) {
            // The memory checker requires separation between a writable range
            // and a different parameter's readable range at every safe call.
            for (const auto& [name, id] : compilation.functions) {
                const auto& signature = std::get<function_symbol>(compilation[id].value);
                const auto& syntax = compilation.function_syntax(id);
                if (!syntax.unsafe_call || syntax.contracts.constant_time || signature.parameters.size() != 3) continue;
                const auto& ranges = signature.inferred.memory.empty() ? syntax.contracts.memory : signature.inferred.memory;
                if (!std::ranges::contains(ranges, memory_requirement{ 0, instruction_kind::writable, std::size_t{ 2 } }) ||
                    !std::ranges::contains(ranges, memory_requirement{ 1, instruction_kind::readable, std::size_t{ 2 } })) continue;
                for (auto instance : compilation.runtime_instances(id)) {
                    auto* function = module.getFunction(compilation.runtime_name(id, instance));
                    if (!function || function->isDeclaration() || function->hasFnAttribute(llvm::Attribute::OptimizeNone)) continue;
                    promote_locals(*function);
                    if (byte_copy_loop(*function)) emit_byte_copy(*function);
                }
            }
        }
    }

    void specialize_counted_loops(llvm::Module& module, const compilation_context& compilation, llvm_debug_report* report) {
        if (llvm::Triple(module.getTargetTriple()).isAArch64()) specialize_byte_copies(module, compilation);
        if (compilation.vector_source) specialize_collection_loops(module);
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
                if (auto* index = consecutive_loop(*call, factory)) {
                    insert_batch(*call, *index, *hook);
                    if (report) record_optimization(*report, call->getDebugLoc(), llvm_debug_change::optimized);
                }
            }
        }
    }
}
