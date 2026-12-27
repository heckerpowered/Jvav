#include "vector_storage.h"

#include <code_generation/llvm/reference_elision.h>

#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/TargetTransformInfo.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PatternMatch.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/Mem2Reg.h>

#include <cstdint>
#include <string>

namespace mamba::codegen {
    namespace {
#if LLVM_VERSION_MAJOR >= 23
        using conditional_branch = llvm::CondBrInst;
        using direct_branch = llvm::UncondBrInst;
#else
        using conditional_branch = llvm::BranchInst;
        using direct_branch = llvm::BranchInst;
#endif

        // The buffer and length tags only describe reads. Stores keep the
        // common header tag so they invalidate every compatible view.
        struct storage_tags {
            llvm::MDNode* header;
            llvm::MDNode* elements;
            llvm::MDNode* buffer;
            llvm::MDNode* length;

            storage_tags(llvm::LLVMContext& context, unsigned width) {
                llvm::MDBuilder metadata(context);
                auto* root = metadata.createTBAARoot("Jvav vector storage");
                auto* object = metadata.createTBAAScalarTypeNode("vector header", root);
                auto tag = [&](llvm::MDNode* type) { return metadata.createTBAAStructTagNode(type, type, 0); };
                header = tag(object);
                elements = tag(metadata.createTBAAScalarTypeNode("integer elements", root));
                buffer = tag(metadata.createTBAAScalarTypeNode("integer buffer " + std::to_string(width), object));
                length = tag(metadata.createTBAAScalarTypeNode("vector length", object));
            }
        };

        // A borrowed element can alias any other element, including itself.
        // Only separate the object's fields from integer accesses proven to
        // originate at this.data. Keep unrelated loads and stores untyped.
        void describe_vector(llvm::Function& function, unsigned field_index, unsigned width) {
            // construct_at on these types is a single store. Expose the
            // destination while its span and its owner are still visible.
            llvm::SmallVector<llvm::CallInst*, 2> constructs;
            for (auto& instruction : llvm::instructions(function)) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
                auto* callee = call ? call->getCalledFunction() : nullptr;
                if (callee && callee->getName().starts_with("std.memory.allocator.allocator$construct_at$") &&
                    callee->getInstructionCount() == 2 && llvm::isa<llvm::StoreInst>(callee->getEntryBlock().front()) &&
                    !callee->isInterposable() && !callee->hasFnAttribute(llvm::Attribute::NoInline) && !call->isNoInline())
                    constructs.push_back(call);
            }
            for (auto* call : constructs) {
                llvm::InlineFunctionInfo info;
                (void)llvm::InlineFunction(*call, info);
            }
            const storage_tags tags(function.getContext(), width);
            auto receiver_field = [&](llvm::Value* address) -> llvm::GetElementPtrInst* {
                auto* slot = llvm::dyn_cast<llvm::GetElementPtrInst>(address);
                if (!slot || !slot->getMetadata(finalizable_field) || slot->getNumIndices() != 2 ||
                    slot->getPointerOperand() != function.getArg(0)) return nullptr;
                return slot;
            };
            for (auto& instruction : llvm::instructions(function)) {
                auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
                auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
                if ((!load && !store) || instruction.getMetadata(llvm::LLVMContext::MD_tbaa)) continue;
                auto* address = load ? load->getPointerOperand() : store->getPointerOperand();
                if (auto* slot = receiver_field(address)) {
                    instruction.setMetadata(llvm::LLVMContext::MD_tbaa, tags.header);
                    if (!load || !load->isSimple()) continue;
                    auto* index = llvm::dyn_cast<llvm::ConstantInt>(slot->getOperand(2));
                    if (index && index->equalsInt(field_index + 1) && load->getType()->isIntegerTy(64))
                        load->setMetadata(llvm::LLVMContext::MD_tbaa, tags.length);
                    if (!load->getType()->isPointerTy()) continue;
                    auto* type = llvm::dyn_cast<llvm::StructType>(slot->getSourceElementType());
                    if (!index || !index->equalsInt(field_index) || !type || field_index + 1 >= type->getNumElements()) continue;
                    const auto& layout = function.getDataLayout();
                    auto* fields = layout.getStructLayout(type);
                    const auto distance = fields->getElementOffset(field_index + 1) - fields->getElementOffset(field_index);
                    if (distance == layout.getPointerSize() && type->getElementType(field_index + 1)->isIntegerTy(64))
                        load->setMetadata(llvm::LLVMContext::MD_tbaa, tags.buffer);
                    continue;
                }
                if (!(load ? load->getType() : store->getValueOperand()->getType())->isIntegerTy()) continue;
                auto* base = llvm::getUnderlyingObject(address);
                if (auto* part = llvm::dyn_cast<llvm::ExtractValueInst>(base)) base = llvm::FindInsertedValue(part->getAggregateOperand(), part->getIndices());
                auto* buffer = llvm::dyn_cast_or_null<llvm::LoadInst>(base);
                auto* slot = buffer ? receiver_field(buffer->getPointerOperand()) : nullptr;
                auto* index = slot ? llvm::dyn_cast<llvm::ConstantInt>(slot->getOperand(2)) : nullptr;
                if (index && index->equalsInt(field_index)) instruction.setMetadata(llvm::LLVMContext::MD_tbaa, tags.elements);
            }
        }

        // Only the two fields of the same live vector establish a readable
        // range. Reject merged control flow or a possible mutation between
        // either read and entry, even if the loads dominate the loop.
        bool stable_range(llvm::BasicBlock* entry, llvm::LoadInst* data, llvm::LoadInst* count, unsigned width, const llvm::DataLayout& layout) {
            if (!data || !count || !data->isSimple() || !count->isSimple() ||
                !data->getType()->isPointerTy() || !count->getType()->isIntegerTy(64)) return false;
            const storage_tags tags(data->getContext(), width);
            if (data->getMetadata(llvm::LLVMContext::MD_tbaa) != tags.buffer ||
                count->getMetadata(llvm::LLVMContext::MD_tbaa) != tags.length) return false;
            // The authenticated layout places the usize length immediately
            // after the native pointer. CSE may merge equivalent length reads.
            std::int64_t start = 0, length = 0;
            auto* owner = llvm::GetPointerBaseWithConstantOffset(data->getPointerOperand(), start, layout);
            auto* other = llvm::GetPointerBaseWithConstantOffset(count->getPointerOperand(), length, layout);
            if (owner != other || start < 0 || length < start || length - start != layout.getPointerSize()) return false;
            bool buffer_seen = false, size_seen = false;
            auto* cursor = entry->getTerminator();
            for (unsigned i = 0; cursor && i < 24; ++i) {
                if (cursor->mayWriteToMemory() || llvm::isa<llvm::CallBase, llvm::FenceInst>(cursor) || cursor->isAtomic() || cursor->isVolatile()) return false;
                buffer_seen |= cursor == data;
                size_seen |= cursor == count;
                if (buffer_seen && size_seen) return true;
                if (auto* previous = cursor->getPrevNode()) cursor = previous;
                else if (auto* block = cursor->getParent()->getSinglePredecessor()) cursor = block->getTerminator();
                else return false;
            }
            return false;
        }

        struct search {
            llvm::BasicBlock* entry;
            llvm::PHINode* index;
            llvm::LoadInst* count;
            llvm::LoadInst* data;
            llvm::Value* key;
            llvm::CmpInst::Predicate match;
        };

        // Match the entire scalar loop. The body must perform a single
        // ordinary load and a comparison, with no callbacks or extra exits.
        bool match_search(llvm::Loop& loop, const llvm::DataLayout& layout, search& plan) {
            auto* entry = loop.getLoopPreheader();
            auto* head = loop.getHeader();
            auto* latch = loop.getLoopLatch();
            if (!entry || !llvm::isa<direct_branch>(entry->getTerminator()) || entry->getTerminator()->getNumSuccessors() != 1 ||
                !latch || loop.getNumBlocks() != (latch == head ? 1u : 2u)) return false;
            if (latch == head ? head->size() != 8 : head->size() != 5 || latch->size() != 3) return false;
            auto* found = llvm::dyn_cast<conditional_branch>(head->getTerminator());
            auto* done = llvm::dyn_cast<conditional_branch>(latch->getTerminator());
            if (!found || !done || found->getNumSuccessors() != 2 || done->getNumSuccessors() != 2) return false;
            const unsigned miss = found->getSuccessor(0) == latch ? 0 : 1;
            const unsigned again = done->getSuccessor(0) == head ? 0 : 1;
            if (found->getSuccessor(miss) != latch || loop.contains(found->getSuccessor(1 - miss)) ||
                done->getSuccessor(again) != head || loop.contains(done->getSuccessor(1 - again))) return false;
            auto* index = llvm::dyn_cast<llvm::PHINode>(&head->front());
            if (!index || !index->getType()->isIntegerTy(64) || index->getNumIncomingValues() != 2 ||
                !llvm::PatternMatch::match(index->getIncomingValueForBlock(entry), llvm::PatternMatch::m_Zero())) return false;
            auto* next = llvm::dyn_cast<llvm::BinaryOperator>(index->getIncomingValueForBlock(latch));
            llvm::Value* condition = found->getCondition();
            llvm::Value* limit = done->getCondition();
            if (latch == head) {
                // SimplifyCFG can combine both exits into a short-circuit
                // test. Still require exactly the same comparisons.
                using namespace llvm::PatternMatch;
                auto* combined = llvm::dyn_cast<llvm::Instruction>(condition);
                if (!combined || combined->getParent() != head) return false;
                auto cmp = m_Value(condition);
                auto bound = m_Value(limit);
                if (again ? !match(combined, m_LogicalOr(cmp, bound)) : !match(combined, m_LogicalAnd(cmp, bound))) return false;
                if (auto* first = llvm::dyn_cast<llvm::ICmpInst>(condition); first && first->getOperand(0) == next)
                    std::swap(condition, limit);
            }
            auto* end = llvm::dyn_cast<llvm::ICmpInst>(limit);
            if (!next || next->getParent() != latch || next->getOpcode() != llvm::Instruction::Add || next->getOperand(0) != index ||
                !llvm::PatternMatch::match(next->getOperand(1), llvm::PatternMatch::m_One()) || !end || end->getParent() != latch ||
                end->getPredicate() != (again ? llvm::CmpInst::ICMP_EQ : llvm::CmpInst::ICMP_NE) || end->getOperand(0) != next) return false;
            auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(condition);
            if (!cmp || cmp->getParent() != head) return false;
            const unsigned side = loop.isLoopInvariant(cmp->getOperand(0)) ? 1 : 0;
            auto* item = llvm::dyn_cast<llvm::LoadInst>(cmp->getOperand(side));
            auto* key = cmp->getOperand(1 - side);
            if (!item || item->getParent() != head || !item->isSimple() || !item->getType()->isIntegerTy() || !loop.isLoopInvariant(key)) return false;
            auto* slot = llvm::dyn_cast<llvm::GetElementPtrInst>(item->getPointerOperand());
            const auto width = item->getType()->getIntegerBitWidth();
            if (!slot || slot->getParent() != head || slot->getNumIndices() != 1 || slot->getOperand(1) != index ||
                (width != 8 && width != 16 && width != 32 && width != 64) || layout.getTypeAllocSize(slot->getSourceElementType()) != width / 8) return false;
            auto* data = llvm::dyn_cast<llvm::LoadInst>(slot->getPointerOperand());
            auto* count = llvm::dyn_cast<llvm::LoadInst>(end->getOperand(1));
            if (!stable_range(entry, data, count, width, layout)) return false;
            auto predicate = side ? cmp->getSwappedPredicate() : cmp->getPredicate();
            if (!miss) predicate = llvm::CmpInst::getInversePredicate(predicate);
            plan = {entry, index, count, data, key, predicate};
            return true;
        }

        // A negative block test can advance by two 128-bit vectors. On
        // a hit or a short tail the original loop still selects the first
        // matching element and performs its normal return or cleanup.
        void skip_misses(const search& plan) {
            auto* head = plan.index->getParent();
            auto* fn = head->getParent();
            auto& context = fn->getContext();
            auto* check = llvm::BasicBlock::Create(context, "search.check", fn, head);
            auto* block = llvm::BasicBlock::Create(context, "search.block", fn, head);
            auto* resume = llvm::BasicBlock::Create(context, "search.scalar", fn, head);
            llvm::IRBuilder<> b(plan.entry->getTerminator());
            auto* scalar = plan.key->getType();
            const auto lanes = 256 / scalar->getIntegerBitWidth();
            auto* keys = b.CreateVectorSplat(lanes, plan.key);
            plan.entry->getTerminator()->setSuccessor(0, check);
            b.SetInsertPoint(check);
            auto* pos = b.CreatePHI(plan.index->getType(), 2);
            pos->addIncoming(b.getInt64(0), plan.entry);
            b.CreateCondBr(b.CreateICmpUGT(b.CreateSub(plan.count, pos), b.getInt64(lanes)), block, resume);
            b.SetInsertPoint(block);
            auto* address = b.CreateGEP(scalar, plan.data, pos);
            auto* values = b.CreateAlignedLoad(keys->getType(), address, llvm::Align(1));
            auto* hit = b.CreateOrReduce(b.CreateICmp(plan.match, b.CreateFreeze(values), keys));
            pos->addIncoming(b.CreateAdd(pos, b.getInt64(lanes)), block);
            b.CreateCondBr(hit, resume, check);
            b.SetInsertPoint(resume);
            b.CreateBr(head);
            const auto initial = plan.index->getBasicBlockIndex(plan.entry);
            plan.index->setIncomingBlock(initial, resume);
            plan.index->setIncomingValue(initial, pos);
        }
    }

    void mark_vector_storage(llvm::Module& module, llvm::FunctionAnalysisManager& analyses) {
        llvm::FunctionPassManager promote;
        promote.addPass(llvm::PromotePass());
        for (auto& fn : module) {
            if (fn.isDeclaration() || !fn.hasFnAttribute(integer_vector_storage) || !fn.hasFnAttribute(integer_vector_width) ||
                fn.getSubprogram() || fn.hasFnAttribute(llvm::Attribute::OptimizeNone) || fn.hasFnAttribute("jvav.crypto_primitive")) continue;
            unsigned field = 0, width = 0;
            if (fn.getFnAttribute(integer_vector_storage).getValueAsString().getAsInteger(10, field) ||
                fn.getFnAttribute(integer_vector_width).getValueAsString().getAsInteger(10, width)) continue;
            promote.run(fn, analyses);
            describe_vector(fn, field, width);
            analyses.invalidate(fn, llvm::PreservedAnalyses::none());
        }
    }

    void vectorize_integer_searches(llvm::Module& module, llvm::FunctionAnalysisManager& analyses) {
        for (auto& fn : module) {
            if (fn.isDeclaration() || fn.getSubprogram() || fn.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                fn.hasFnAttribute("jvav.crypto_primitive")) continue;
            llvm::SmallVector<search, 2> searches;
            for (auto* loop : analyses.getResult<llvm::LoopAnalysis>(fn).getLoopsInPreorder()) {
                search plan;
                if (match_search(*loop, module.getDataLayout(), plan)) searches.push_back(plan);
            }
            if (searches.empty()) continue;
            auto& target = analyses.getResult<llvm::TargetIRAnalysis>(fn);
            if (target.getRegisterBitWidth(llvm::TargetTransformInfo::RGK_FixedWidthVector).getKnownMinValue() < 128) continue;
            for (const auto& plan : searches) skip_misses(plan);
            analyses.invalidate(fn, llvm::PreservedAnalyses::none());
        }
    }
}
