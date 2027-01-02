#include <native_abi.h>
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
#include <llvm/IR/InstIterator.h>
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
        // bound and a body containing just the receiver passed by reference and scalar call.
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

        // A fixed-trip loop often reaches us as adjacent calls after unrolling.
        // Share the original kernels with single callers: a wide square can
        // expand to thousands of instructions, so cloning each one is costly.
        struct square_run {
            llvm::CallInst* first;
            unsigned count;
        };

        bool can_batch_square(const llvm::Function& fn) {
            if (!fn.getReturnType()->isVoidTy() || fn.isVarArg() || !fn.hasExactDefinition() || fn.hasComdat() ||
                fn.getCallingConv() != llvm::CallingConv::C || fn.hasPersonalityFn() || fn.getSubprogram() ||
                fn.hasFnAttribute(llvm::Attribute::OptimizeNone) || fn.hasFnAttribute(llvm::Attribute::NoInline) ||
                fn.hasFnAttribute("jvav.constant_time") || fn.hasFnAttribute("jvav.crypto_primitive") || fn.hasFnAttribute(llvm::Attribute::Naked)) return false;
            for (auto& arg : fn.args())
                if (arg.hasPointeeInMemoryValueAttr() || arg.hasNoAliasAttr() || arg.hasInRegAttr() ||
                    arg.hasSExtAttr() || arg.hasZExtAttr() || arg.hasNestAttr() || arg.hasSwiftSelfAttr() || arg.hasSwiftErrorAttr()) return false;
            for (auto& block : fn) {
                if (block.hasAddressTaken()) return false;
                for (auto& op : block) {
                    if (llvm::isa<llvm::AllocaInst>(op) || op.isAtomic() || op.isVolatile()) return false;
                    if (auto* call = llvm::dyn_cast<llvm::CallBase>(&op)) {
                        auto* target = call->getCalledFunction();
                        if (!target || target == &fn || call->hasOperandBundles() || call->isMustTailCall() || call->isConvergent() ||
                            call->hasFnAttr(llvm::Attribute::ReturnsTwice) ||
                            (target->isIntrinsic() && target->getIntrinsicID() != llvm::Intrinsic::trap)) return false;
                    }
                }
            }
            return true;
        }

        llvm::SmallVector<square_run, 4> find_square_runs(llvm::Function& fn) {
            llvm::SmallVector<square_run, 4> runs;
            for (auto& use : fn.uses()) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(use.getUser());
                if (!call || !call->isCallee(&use) || call->getCalledFunction() != &fn || call->hasOperandBundles() || call->isMustTailCall() ||
                    call->getCallingConv() != llvm::CallingConv::C || call->getFunction()->hasFnAttribute("jvav.constant_time") ||
                    call->getFunction()->hasFnAttribute("jvav.crypto_primitive") || call->getFunction()->hasFnAttribute(llvm::Attribute::OptimizeNone)) continue;
                auto* prev = call->getPrevNode();
                if (prev && prev->isIdenticalTo(call)) continue;
                unsigned count = 1;
                for (auto* next = call->getNextNode(); next && next->isIdenticalTo(call); next = next->getNextNode()) ++count;
                if (count > 1) runs.push_back({call, count});
            }
            return runs;
        }

        // Require a closed case with one normal exit. A shared suffix may
        // perform more work, and must not be bypassed on a back edge.
        llvm::BasicBlock* fixed_square_exit(llvm::BasicBlock* start, llvm::BasicBlock* done, llvm::DominatorTree& dom) {
            if (!start->getSinglePredecessor() || !start->phis().empty()) return nullptr;
            llvm::SmallVector<llvm::BasicBlock*, 8> blocks;
            dom.getDescendants(start, blocks);
            llvm::BasicBlock* end = nullptr;
            bool square = false;
            for (auto* block : blocks) {
                for (auto* next : llvm::successors(block)) {
                    if (dom.dominates(start, next)) continue;
                    if (next != done || end || block->getSingleSuccessor() != done) return nullptr;
                    end = block;
                }
                for (auto& op : *block) {
                    if (op.getOpcode() != llvm::Instruction::Mul || op.getOperand(0) != op.getOperand(1) || !op.getType()->isIntegerTy()) continue;
                    const auto bits = op.getType()->getIntegerBitWidth();
                    if (bits >= 1024 && bits <= 8192 && bits % 64 == 0) square = true;
                }
            }
            return square ? end : nullptr;
        }

        // A pure span length guard has the same answer on every iteration.
        // Enter its successful successor directly only after the first check.
        llvm::BasicBlock* skip_invariant_guard(llvm::BasicBlock* start, llvm::BasicBlock* end, llvm::DominatorTree& dom) {
            auto* branch = start->getTerminator();
            if (branch->getNumSuccessors() != 2) return start;
            for (auto& op : *start)
                if (&op != branch && !llvm::isa<llvm::ExtractValueInst, llvm::ICmpInst>(op)) return start;
            for (auto* next : llvm::successors(start))
                if (next->getSinglePredecessor() && next->phis().empty() && dom.dominates(next, end)) return next;
            return start;
        }

        // Keep the original signature for single calls and callers in other
        // modules. The internal entry is only called with a positive count.
        llvm::Function* create_square_batch(llvm::Function& fn, llvm::ArrayRef<square_run> runs) {
            llvm::IRBuilder<> b(fn.getContext());
            llvm::SmallVector<llvm::Type*, 4> types(fn.getFunctionType()->params());
            types.push_back(b.getInt32Ty());
            auto* type = llvm::FunctionType::get(b.getVoidTy(), types, false);
            auto* batch = llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage, fn.getName() + ".repeat", fn.getParent());
            batch->setAttributes(fn.getAttributes());
            batch->splice(batch->begin(), &fn);
            for (auto& op : llvm::instructions(batch))
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op); call && call->isTailCall()) call->setTailCall(false);
            llvm::SmallVector<llvm::Value*, 4> args;
            for (auto& arg : fn.args()) {
                arg.replaceAllUsesWith(batch->getArg(arg.getArgNo()));
                args.push_back(&arg);
            }
            b.SetInsertPoint(llvm::BasicBlock::Create(fn.getContext(), "entry", &fn));
            args.push_back(b.getInt32(1));
            b.CreateCall(batch, args)->setTailCall();
            b.CreateRetVoid();
            for (auto [first, count] : runs) {
                b.SetInsertPoint(first);
                args.assign(first->arg_begin(), first->arg_end());
                args.push_back(b.getInt32(count));
                b.CreateCall(batch, args)->setDebugLoc(first->getDebugLoc());
                auto it = first->getIterator();
                for (unsigned i = 0; i < count; ++i) it = it->eraseFromParent();
            }
            return batch;
        }

        void fuse_square_runs(llvm::Function& fn) {
            auto* dispatch = llvm::dyn_cast<llvm::SwitchInst>(fn.getEntryBlock().getTerminator());
            if (!dispatch || dispatch->getNumCases() > 16) return;
            auto* width = llvm::dyn_cast<llvm::LoadInst>(dispatch->getCondition());
            // Re-entering a case skips only the selector, never a side effect.
            if (width ? !width->hasOneUse() : !llvm::isa<llvm::Argument>(dispatch->getCondition())) return;
            for (auto& op : fn.getEntryBlock())
                if (&op != dispatch && &op != width && !llvm::isa<llvm::GetElementPtrInst, llvm::ExtractValueInst>(op)) return;
            auto runs = find_square_runs(fn);
            if (runs.empty() || !can_batch_square(fn)) return;

            llvm::BasicBlock* done = nullptr;
            for (auto& block : fn) {
                if (!llvm::isa<llvm::ReturnInst>(block.getTerminator())) continue;
                if (done || block.size() != 1) return;
                done = &block;
            }
            if (!done || done->getSinglePredecessor()) return;
            struct arm {
                llvm::ConstantInt* key;
                llvm::BasicBlock* start;
                llvm::BasicBlock* end;
            };
            llvm::SmallVector<arm, 8> arms;
            llvm::DominatorTree dom(fn);
            for (auto item : dispatch->cases()) {
                auto* start = item.getCaseSuccessor();
                if (auto* end = fixed_square_exit(start, done, dom)) arms.push_back({item.getCaseValue(), skip_invariant_guard(start, end, dom), end});
            }
            if (arms.empty()) return;

            auto* batch = create_square_batch(fn, runs);
            llvm::IRBuilder<> b(fn.getContext());
            auto* header = dispatch->getParent();
            auto* entry = llvm::BasicBlock::Create(fn.getContext(), "entry", batch, header);
            auto* finish = llvm::BasicBlock::Create(fn.getContext(), "finish", batch);
            b.SetInsertPoint(finish);
            b.CreateRetVoid();
            b.SetInsertPoint(entry);
            b.CreateBr(header);
            b.SetInsertPoint(header, header->begin());
            auto* remaining = b.CreatePHI(b.getInt32Ty(), 2);
            remaining->addIncoming(batch->getArg(fn.arg_size()), entry);
            // Generic widths must run the full dispatcher on every iteration.
            b.SetInsertPoint(done->getTerminator());
            auto* next = b.CreateSub(remaining, b.getInt32(1));
            remaining->addIncoming(next, done);
            b.CreateCondBr(b.CreateIsNull(next), finish, header);
            done->getTerminator()->eraseFromParent();

            for (auto [key, start, end] : arms) {
                b.SetInsertPoint(start, start->begin());
                auto* count = b.CreatePHI(b.getInt32Ty(), 2);
                count->addIncoming(remaining, start->getSinglePredecessor());
                b.SetInsertPoint(end->getTerminator());
                auto* left = b.CreateSub(count, b.getInt32(1));
                auto* back = width ? llvm::BasicBlock::Create(fn.getContext(), "check.width", batch) : start;
                b.CreateCondBr(b.CreateIsNull(left), finish, back);
                end->getTerminator()->eraseFromParent();
                count->addIncoming(left, width ? back : end);
                if (!width) continue;
                // A store through an alias can change the width. Reload only
                // between iterations and redispatch if it no longer matches.
                b.SetInsertPoint(back);
                auto* current = b.CreateAlignedLoad(width->getType(), width->getPointerOperand(), width->getAlign());
                b.CreateCondBr(b.CreateICmpEQ(current, key), start, header);
                remaining->addIncoming(left, back);
            }
        }
    }

    void fuse_wide_square_runs(llvm::Module& module) {
        for (auto& fn : module)
            if (!fn.isDeclaration()) fuse_square_runs(fn);
    }

    void specialize_counted_loops(llvm::Module& module, const compilation_context& compilation, llvm_debug_report* report) {
        if (llvm::Triple(module.getTargetTriple()).isAArch64()) specialize_byte_copies(module, compilation);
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
