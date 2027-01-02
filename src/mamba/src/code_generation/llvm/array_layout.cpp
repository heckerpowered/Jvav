#include <code_generation/llvm/loop_specialization.h>
#include "array_layout_cost.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/MapVector.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/BlockFrequencyInfo.h>
#include <llvm/Analysis/BranchProbabilityInfo.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/ScalarEvolutionExpressions.h>
#include <llvm/Analysis/TargetTransformInfo.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/Local.h>
#include <llvm/Transforms/Utils/LoopUtils.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>
#include <llvm/Transforms/Vectorize/SLPVectorizer.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <utility>
#include <vector>

namespace mamba::codegen {
    namespace {
        using gep = llvm::GetElementPtrInst;

        // Avoid splitting short arrays or expanding a single store into many stores.
        constexpr unsigned minimum_length = 16;
        constexpr unsigned maximum_fields = 16;
        constexpr auto block_layout = "jvav.aosoa";

        bool candidate(llvm::AllocaInst& slot) {
            auto* array = llvm::dyn_cast<llvm::ArrayType>(slot.getAllocatedType());
            if (!array || array->getNumElements() < minimum_length || slot.isArrayAllocation() || !slot.isStaticAlloca()) return false;
            auto* record = llvm::dyn_cast<llvm::StructType>(array->getElementType());
            if (!record || record->isPacked() || record->getNumElements() < 2 || record->getNumElements() > maximum_fields) return false;
            return llvm::all_of(record->elements(), [](llvm::Type* field) {
                return field->isFloatTy() || field->isDoubleTy() || field->isIntegerTy(8) || field->isIntegerTy(16) ||
                    field->isIntegerTy(32) || field->isIntegerTy(64);
            });
        }

        bool scalar_access(llvm::User* user, llvm::Type* type, llvm::Align alignment) {
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user))
                return load->isSimple() && load->getType() == type && load->getAlign() <= alignment;
            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                return store->isSimple() && store->getValueOperand()->getType() == type && store->getAlign() <= alignment;
            return false;
        }

        // Preserve the relative frequency of conditional blocks. Replace LLVM's
        // estimated loop multiplier with a proven trip count where available.
        array_access estimate_access(llvm::BasicBlock* block, llvm::Loop* loop, unsigned fields, bool sequential, unsigned length, llvm::ScalarEvolution& evolution, const llvm::BlockFrequencyInfo& frequencies, const llvm::BranchProbabilityInfo& branches) {
            auto frequency = [&](llvm::BasicBlock* site) -> double {
                return frequencies.getBlockFreq(site).getFrequency();
            };
            double visits = frequency(block);
            double dense = visits;
            for (auto* current = loop; current; current = current->getParentLoop()) {
                auto* entry = current->getLoopPredecessor();
                auto* header = current->getHeader();
                auto* latch = current->getLoopLatch();
                if (!entry || !latch) continue;
                const auto edge = branches.getEdgeProbability(entry, header);
                const double entries = frequency(entry) * edge.getNumerator() / edge.getDenominator();
                // A pre-tested loop checks the header once more on exit.
                const bool pretested = current->getExitingBlock() == header && header != latch && block != header;
                const double iterations = frequency(pretested ? latch : header);
                if (!entries || !iterations) continue;
                if (const auto trips = evolution.getSmallConstantTripCount(current)) {
                    const double scale = entries * (trips - unsigned(pretested)) / iterations;
                    visits *= scale;
                    dense *= scale;
                } else if (current == loop) {
                    dense *= std::max(1.0, entries * length / iterations);
                }
            }
            return {fields, sequential, visits, dense};
        }

        // Keep the original storage until every use is accounted for. In particular,
        // a single escaping address or access to padding rules out the entire split.
        class array_split {
            llvm::AllocaInst& slot;
            llvm::ArrayType* array;
            llvm::StructType* record;
            const llvm::DataLayout& layout;
            const unsigned all_fields;
            llvm::SmallVector<llvm::MemSetInst*> clears;
            llvm::SmallVector<gep*> elements;
            llvm::SmallVector<std::pair<gep*, unsigned>> fields;
            llvm::SmallVector<llvm::LoadInst*> reads;
            llvm::SmallVector<llvm::StoreInst*> writes;
            llvm::DenseMap<llvm::Loop*, unsigned> loop_fields;
            llvm::MapVector<std::pair<llvm::BasicBlock*, llvm::Value*>, unsigned> access_fields;

            bool inspect_element(gep& element, const llvm::LoopInfo& loops) {
                auto* index = element.getOperand(element.getNumOperands() - 1);
                if (!index->getType()->isIntegerTy()) return false;
                unsigned used = 0;
                for (auto* user : element.users()) {
                    if (auto* field = llvm::dyn_cast<gep>(user)) {
                        // Writable projections use byte offsets, including offset zero.
                        if (!field->getSourceElementType()->isIntegerTy(8) || field->getNumIndices() != 1) return false;
                        auto* offset = llvm::dyn_cast<llvm::ConstantInt>(field->getOperand(1));
                        const auto* structure = layout.getStructLayout(record);
                        if (!offset || offset->isNegative() || offset->getValue().uge(layout.getTypeAllocSize(record).getFixedValue())) return false;
                        const auto member = structure->getElementContainingOffset(offset->getZExtValue());
                        if (structure->getElementOffset(member) != offset->getZExtValue()) return false;
                        auto* type = record->getElementType(member);
                        for (auto* access : field->users())
                            if (!scalar_access(access, type, layout.getABITypeAlign(type))) return false;
                        fields.emplace_back(field, member);
                        used |= 1u << member;
                    } else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user)) {
                        if (!load->isSimple() || load->getType() != record) return false;
                        for (auto* use : load->users()) {
                            auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(use);
                            if (!extract || extract->getNumIndices() != 1) return false;
                            used |= 1u << extract->getIndices().front();
                        }
                        reads.push_back(load);
                    } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user)) {
                        if (!store->isSimple() || store->getValueOperand()->getType() != record) return false;
                        writes.push_back(store);
                        used = all_fields;
                    } else return false;
                }
                if (auto* cast = llvm::dyn_cast<llvm::CastInst>(index); cast && cast->isIntegerCast()) index = cast->getOperand(0);
                auto* block = element.getParent();
                if (auto* loop = loops.getLoopFor(block); used && loop && !loop->isLoopInvariant(index))
                    access_fields[{block, index}] |= used;
                elements.push_back(&element);
                return true;
            }

            bool inspect(const llvm::LoopInfo& loops) {
                for (auto* user : slot.users()) {
                    if (auto* clear = llvm::dyn_cast<llvm::MemSetInst>(user)) {
                        auto* length = llvm::dyn_cast<llvm::ConstantInt>(clear->getLength());
                        if (clear->getRawDest() != &slot || clear->isVolatile() || !length ||
                            !length->equalsInt(layout.getTypeAllocSize(array).getFixedValue())) return false;
                        clears.push_back(clear);
                        continue;
                    }
                    auto* element = llvm::dyn_cast<gep>(user);
                    if (!element) return false;
                    // Subscripts step by record. List initializers index through [N x record].
                    if (element->getSourceElementType() == array && element->getNumIndices() == 2) {
                        auto* first = llvm::dyn_cast<llvm::ConstantInt>(element->getOperand(1));
                        if (!first || !first->isZero()) return false;
                    } else if (element->getSourceElementType() != record || element->getNumIndices() != 1) return false;
                    if (!inspect_element(*element, loops)) return false;
                }
                return !access_fields.empty();
            }

            record_layout select_layout(const llvm::LoopInfo& loops, llvm::FunctionAnalysisManager& analyses) {
                auto& function = *slot.getFunction();
                auto& evolution = analyses.getResult<llvm::ScalarEvolutionAnalysis>(function);
                const auto& frequencies = analyses.getResult<llvm::BlockFrequencyAnalysis>(function);
                const auto& branches = analyses.getResult<llvm::BranchProbabilityAnalysis>(function);
                llvm::SmallVector<array_access> accesses;
                for (const auto& [site, used] : access_fields) {
                    auto [block, index] = site;
                    auto* loop = loops.getLoopFor(block);
                    const auto* recurrence = llvm::dyn_cast<llvm::SCEVAddRecExpr>(evolution.getSCEV(index));
                    const bool sequential = recurrence && recurrence->getLoop() == loop && recurrence->getStepRecurrence(evolution)->isOne();
                    auto access = estimate_access(block, loop, used, sequential, array->getNumElements(), evolution, frequencies, branches);
                    if (!access.visits) continue;
                    if (sequential) loop_fields[loop] |= used;
                    accesses.push_back(access);
                }
                // Keep the original layout unless some traversal can skip fields.
                if (llvm::none_of(loop_fields, [&](const auto& entry) { return entry.second != all_fields; })) return {1, all_fields};
                return choose_record_layout(array, layout, analyses.getResult<llvm::TargetIRAnalysis>(function), accesses);
            }

        public:
            explicit array_split(llvm::AllocaInst& slot)
                : slot(slot), array(llvm::cast<llvm::ArrayType>(slot.getAllocatedType())),
                  record(llvm::cast<llvm::StructType>(array->getElementType())), layout(slot.getModule()->getDataLayout()),
                  all_fields((1u << record->getNumElements()) - 1) {}

            record_layout plan(const llvm::LoopInfo& loops, llvm::FunctionAnalysisManager& analyses) {
                if (!inspect(loops)) return {1, all_fields};
                return select_layout(loops, analyses);
            }

            void apply(record_layout plan) {
                const bool blocked = plan.grouped != 0;
                const auto count = array->getNumElements();
                llvm::SmallVector<llvm::Type*> columns;
                llvm::SmallVector<llvm::Type*> members;
                llvm::SmallVector<unsigned, maximum_fields> positions;
                // In a hybrid layout the block array precedes the full-length columns.
                for (unsigned i = 0; i < record->getNumElements(); ++i) {
                    auto* field = record->getElementType(i);
                    if (plan.grouped & (1u << i)) {
                        positions.push_back(members.size());
                        members.push_back(llvm::ArrayType::get(field, plan.width));
                    } else {
                        positions.push_back(columns.size() + unsigned(blocked));
                        columns.push_back(llvm::ArrayType::get(field, count));
                    }
                }
                llvm::ArrayType* blocks = nullptr;
                if (blocked) {
                    blocks = llvm::ArrayType::get(llvm::StructType::get(slot.getContext(), members), count / plan.width);
                    columns.insert(columns.begin(), blocks);
                }
                llvm::Type* storage = blocks;
                if (plan.grouped != all_fields) storage = llvm::StructType::get(slot.getContext(), columns);
                const auto bytes = layout.getTypeAllocSize(storage).getFixedValue();
                if (bytes > layout.getTypeAllocSize(array).getFixedValue()) return;

                llvm::IRBuilder<> builder(&slot);
                auto* split = builder.CreateAlloca(storage, slot.getAddressSpace(), nullptr, blocked ? "aosoa" : "soa");
                split->setAlignment(std::max(slot.getAlign(), layout.getABITypeAlign(storage)));
                if (blocked) {
                    split->setMetadata(block_layout, llvm::MDNode::get(slot.getContext(), {}));
                    const auto block_bytes = std::min<std::uint64_t>(128, layout.getTypeAllocSize(blocks->getElementType()).getFixedValue());
                    split->setAlignment(std::max(split->getAlign(), llvm::Align(std::bit_floor(block_bytes))));
                    for (auto [loop, used] : loop_fields)
                        if ((used & plan.grouped) && used != all_fields && loop->getLoopLatch() && !loop->getLoopID())
                            llvm::addStringMetadataToLoop(loop, "llvm.loop.unroll.count", plan.width);
                }
                for (auto* clear : clears) {
                    clear->setDest(split);
                    clear->setLength(llvm::ConstantInt::get(clear->getLength()->getType(), bytes));
                }
                auto address = [&](llvm::Value* base, unsigned member) {
                    auto* element = llvm::cast<gep>(base);
                    auto* index = element->getOperand(element->getNumOperands() - 1);
                    auto* position = builder.getInt32(positions[member]);
                    if (plan.grouped & (1u << member)) {
                        auto* block = builder.CreateLShr(index, std::countr_zero(plan.width));
                        auto* lane = builder.CreateAnd(index, plan.width - 1);
                        // The first member of a hybrid structure has offset zero.
                        return builder.CreateGEP(blocks, split, { builder.getInt32(0), block, position, lane });
                    }
                    return builder.CreateGEP(storage, split, { builder.getInt32(0), position, index });
                };
                for (auto [field, member] : fields) {
                    builder.SetInsertPoint(field);
                    field->replaceAllUsesWith(address(field->getPointerOperand(), member));
                    field->eraseFromParent();
                }
                for (auto* load : reads) {
                    // Read at the original load, before any intervening field updates.
                    builder.SetInsertPoint(load);
                    while (!load->use_empty()) {
                        auto* extract = llvm::cast<llvm::ExtractValueInst>(*load->user_begin());
                        const auto member = extract->getIndices().front();
                        extract->replaceAllUsesWith(builder.CreateLoad(extract->getType(), address(load->getPointerOperand(), member)));
                        extract->eraseFromParent();
                    }
                    load->eraseFromParent();
                }
                for (auto* store : writes) {
                    builder.SetInsertPoint(store);
                    for (unsigned i = 0; i < record->getNumElements(); ++i) {
                        auto* value = builder.CreateExtractValue(store->getValueOperand(), i);
                        builder.CreateStore(value, address(store->getPointerOperand(), i));
                    }
                    store->eraseFromParent();
                }
                for (auto* element : elements) element->eraseFromParent();
                slot.eraseFromParent();
            }
        };

        // Trace only selected lanes. SLP may leave poison in the unused
        // lanes of intermediate shuffles when it gathers two-field records.
        llvm::LoadInst* record_lane(llvm::Value* value, unsigned& lane) {
            for (unsigned depth = 0; depth < 4; ++depth) {
                auto* shuffle = llvm::dyn_cast<llvm::ShuffleVectorInst>(value);
                if (!shuffle) break;
                const auto* source = llvm::dyn_cast<llvm::FixedVectorType>(shuffle->getOperand(0)->getType());
                const int index = shuffle->getMaskValue(lane);
                if (!source || index < 0) return nullptr;
                const auto width = source->getNumElements();
                value = shuffle->getOperand(static_cast<unsigned>(index) / width);
                lane = static_cast<unsigned>(index) % width;
            }
            auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
            if (!load || !load->isSimple() || load->getType() != llvm::FixedVectorType::get(llvm::Type::getInt32Ty(load->getContext()), 2)) return nullptr;
            return load;
        }

        // AArch64 ADDP sums the two fields of two records directly. Keep
        // the original loads and lane order, including signed wrap flags.
        bool fold_record_sum(llvm::Instruction& op) {
            if (op.getOpcode() != llvm::Instruction::Add || op.getType() != llvm::FixedVectorType::get(llvm::Type::getInt32Ty(op.getContext()), 4)) return false;
            if (!op.getOperand(0)->hasOneUse() || !op.getOperand(1)->hasOneUse()) return false;
            llvm::Value* pairs[4];
            for (unsigned lane = 0; lane < 4; ++lane) {
                auto left = lane;
                auto right = lane;
                pairs[lane] = record_lane(op.getOperand(0), left);
                if (!pairs[lane] || pairs[lane] != record_lane(op.getOperand(1), right) || left == right) return false;
            }
            llvm::IRBuilder<> ir(&op);
            auto sum = [&](unsigned first) {
                auto* a = ir.CreateShuffleVector(pairs[first], pairs[first + 1], {0, 2});
                auto* b = ir.CreateShuffleVector(pairs[first], pairs[first + 1], {1, 3});
                auto* value = ir.CreateAdd(a, b);
                llvm::cast<llvm::Instruction>(value)->copyIRFlags(&op);
                return value;
            };
            auto* lo = sum(0);
            auto* hi = sum(2);
            op.replaceAllUsesWith(ir.CreateShuffleVector(lo, hi, {0, 1, 2, 3}));
            llvm::RecursivelyDeleteTriviallyDeadInstructions(&op);
            return true;
        }
    }

    void split_local_record_arrays(llvm::Module& module, llvm::FunctionAnalysisManager& analyses) {
        for (auto& function : module) {
            if (function.isDeclaration() || function.getSubprogram() || function.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                function.hasFnAttribute("jvav.crypto_primitive")) continue;
            llvm::SmallVector<llvm::AllocaInst*> arrays;
            for (auto& instruction : function.getEntryBlock()) {
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
                if (slot && candidate(*slot)) arrays.push_back(slot);
            }
            if (arrays.empty()) continue;
            auto& loops = analyses.getResult<llvm::LoopAnalysis>(function);
            if (loops.empty()) continue;

            // Expose induction variables without promoting address-taken storage.
            llvm::SmallVector<llvm::AllocaInst*> counters;
            for (auto& instruction : function.getEntryBlock()) {
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
                if (slot && slot->getAllocatedType()->isIntegerTy() && llvm::isAllocaPromotable(slot)) counters.push_back(slot);
            }
            if (!counters.empty()) llvm::PromoteMemToReg(counters, analyses.getResult<llvm::DominatorTreeAnalysis>(function));
            // Rewriting one array can replace indices used by another. Complete
            // all queries against the original SSA values before erasing any.
            std::vector<std::pair<array_split, record_layout>> changes;
            for (auto* slot : arrays) {
                array_split split(*slot);
                const auto plan = split.plan(loops, analyses);
                if (plan.width != 1) changes.emplace_back(std::move(split), plan);
            }
            for (auto& [split, plan] : changes) split.apply(plan);
            if (!changes.empty() || !counters.empty()) analyses.invalidate(function, llvm::PreservedAnalyses::none());
        }
    }

    // LLVM's late unroller exposes the adjacent lanes after the normal SLP pass.
    // Follow the storage through inlining and revisit only functions that kept it.
    void vectorize_record_blocks(llvm::Module& module, llvm::FunctionAnalysisManager& analyses) {
        const bool arm64 = llvm::Triple(module.getTargetTriple()).isAArch64();
        llvm::FunctionPassManager passes;
        passes.addPass(llvm::SLPVectorizerPass());
        for (auto& function : module) {
            if (function.isDeclaration() || function.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                function.hasFnAttribute("jvav.crypto_primitive")) continue;
            bool blocked = false;
            for (auto& instruction : function.getEntryBlock()) {
                if (!llvm::isa<llvm::AllocaInst>(instruction) || !instruction.getMetadata(block_layout)) continue;
                instruction.setMetadata(block_layout, nullptr);
                blocked = true;
            }
            // Loop versioning exposes adjacent fields behind a single
            // dominating check. The normal SLP pass predates unrolling.
            if (!blocked) {
                for (auto& block : function) {
                    if (!block.getTerminator()->getMetadata("jvav.mask.checked")) continue;
                    blocked = true;
                    break;
                }
            }
            if (!blocked) continue;
            passes.run(function, analyses);
            if (arm64) {
                bool changed = false;
                for (auto& block : function)
                    for (auto& op : llvm::make_early_inc_range(block)) changed |= fold_record_sum(op);
                if (changed) analyses.invalidate(function, llvm::PreservedAnalyses::none());
            }
        }
    }
}
