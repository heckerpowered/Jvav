#include <native_abi.h>
#include "async.h"

#include <llvm/ADT/SetVector.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/ValueHandle.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Scalar/DCE.h>
#include <llvm/Transforms/Scalar/EarlyCSE.h>
#include <llvm/Transforms/Scalar/SROA.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>

namespace mamba::codegen {
    // A scalar-only producer has no captured object or visible cleanup on
    // early exit. Check this before the emitter replaces locals with slots.
    bool is_scalar_coroutine(const llvm::Function& body) {
        const auto scalar = [](llvm::Type* type) { return type->isIntegerTy() || type->isFloatingPointTy(); };
        for (const auto& arg : body.args()) if (!scalar(arg.getType())) return false;
        if (!body.getReturnType()->isVoidTy() && !scalar(body.getReturnType())) return false;
        unsigned count = 0;
        for (const auto& op : llvm::instructions(body)) {
            if (++count > 128) return false;
            if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&op)) {
                if (!slot->isStaticAlloca() || slot->isArrayAllocation() || !scalar(slot->getAllocatedType())) return false;
            } else if (auto* read = llvm::dyn_cast<llvm::LoadInst>(&op)) {
                if (!read->isSimple() || !llvm::isa<llvm::AllocaInst>(read->getPointerOperand()) || !scalar(read->getType())) return false;
            } else if (auto* write = llvm::dyn_cast<llvm::StoreInst>(&op)) {
                if (!write->isSimple() || !llvm::isa<llvm::AllocaInst>(write->getPointerOperand()) || !scalar(write->getValueOperand()->getType())) return false;
            } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) {
                if (!call->getCalledFunction() || !call->getCalledFunction()->getName().starts_with(".jvav.yield")) return false;
                if (call->arg_size() > 1 || (!call->arg_empty() && !scalar(call->getArgOperand(0)->getType()))) return false;
            } else if (op.isTerminator()) {
#if LLVM_VERSION_MAJOR >= 23
                if (llvm::isa<llvm::CondBrInst, llvm::UncondBrInst>(op)) continue;
#else
                if (llvm::isa<llvm::BranchInst>(op)) continue;
#endif
                if (!llvm::isa<llvm::SwitchInst, llvm::ReturnInst, llvm::UnreachableInst>(op)) return false;
            } else {
                if (!scalar(op.getType()) || op.mayHaveSideEffects() || op.mayReadFromMemory()) return false;
                for (const auto& operand : op.operands()) if (!scalar(operand->getType())) return false;
            }
        }
        return true;
    }

    namespace {
        struct frame_info {
            llvm::Function* resume;
            bool generator;
            std::uint64_t bytes;
            llvm::Align alignment;
            llvm::SmallVector<std::uint64_t> offsets;

            explicit frame_info(const llvm::MDNode& data) {
                const auto number = [&](unsigned i) { return llvm::mdconst::extract<llvm::ConstantInt>(data.getOperand(i))->getZExtValue(); };
                resume = llvm::cast<llvm::Function>(llvm::cast<llvm::ValueAsMetadata>(data.getOperand(0))->getValue());
                generator = number(1) != 0;
                bytes = llvm::alignTo(number(2), 8);
                alignment = llvm::Align(number(3));
                for (unsigned i = 4; i < data.getNumOperands(); ++i) offsets.push_back(number(i));
            }
        };

        // Reuse the exact control flow and spill offsets of the normal resume
        // function. The first word is a nonnegative resume index, -1 after
        // completion or -2 after close. The final word holds the scalar result.
        constexpr int completed = -1;
        constexpr int closed = -2;

        llvm::Function* local_resume(const frame_info& info) {
            llvm::ValueToValueMapTy map;
            auto* step = llvm::CloneFunction(info.resume, map);
            step->setName(info.resume->getName() + ".local");
            step->removeFnAttr(llvm::Attribute::NoInline);
            step->addFnAttr(llvm::Attribute::AlwaysInline);
            auto* frame = step->getArg(0);
            llvm::SmallVector<llvm::CallInst*> helpers;
            for (auto& op : llvm::instructions(step))
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) helpers.push_back(call);
            for (auto* call : helpers) {
                const auto name = call->getCalledFunction() ? call->getCalledFunction()->getName() : llvm::StringRef{};
                llvm::IRBuilder<> ir(call);
                if (name == native_abi::async_storage || name == native_abi::async_output) call->replaceAllUsesWith(frame);
                else if (name == native_abi::coroutine_closing) call->replaceAllUsesWith(ir.getInt32(0));
                else if (name == native_abi::payload) call->replaceAllUsesWith(ir.CreateConstGEP1_64(ir.getInt8Ty(), frame, info.bytes));
                else if (name == native_abi::coroutine_finish) ir.CreateStore(ir.getInt32(completed), frame);
                else {
                    // A future runtime hook may require the shared representation.
                    step->eraseFromParent();
                    return nullptr;
                }
                call->eraseFromParent();
            }
            return step;
        }

        llvm::StringRef method(const llvm::CallInst& call) {
            const auto* target = call.getCalledFunction();
            if (!target) return {};
            auto name = target->getName();
            if (name == native_abi::retain || name == native_abi::release) return "count";
            const auto attr = target->getFnAttribute("jvav.cursor");
            return attr.isValid() ? attr.getValueAsString() : llvm::StringRef{};
        }

        // A generator passed to a sequence adapter lives in an ordinary
        // aggregate. Expose the cursor to the same escape check as a raw
        // generator. Never infer ownership or effects from an adapter name.
        void expose_sequence(llvm::Function& fn) {
            if (fn.hasOptSize() || fn.getInstructionCount() > 4096) return;
            auto adapter = [&](llvm::CallInst* call) -> llvm::Function* {
                auto* callee = call ? call->getCalledFunction() : nullptr;
                if (!callee || callee == &fn || callee->isDeclaration() || call->isNoInline() || call->hasOperandBundles() ||
                    callee->hasFnAttribute(llvm::Attribute::NoInline) || callee->hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                    callee->hasFnAttribute("jvav.constant_time") ||
                    callee->hasFnAttribute("jvav.crypto_primitive") ||
                    callee->isInterposable() || call->isMustTailCall() || !method(*call).empty()) return nullptr;
                return callee;
            };
            // Follow only values that actually carry a scalar frame, through
            // aggregates and local slots. Recompute the uses after each round
            // because inlining can expose another layer of adapters.
            unsigned remaining = 1600;
            bool changed = false;
            for (unsigned depth = 0; depth != 6; ++depth) {
                llvm::SmallSetVector<llvm::Value*, 32> values;
                for (auto& op : llvm::instructions(fn)) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                    if (call && call->getCalledFunction() && call->getCalledFunction()->getMetadata("jvav.scalar_frame"))
                        values.insert(call);
                }
                llvm::SmallPtrSet<llvm::CallInst*, 16> consumers;
                for (unsigned i = 0; i < values.size() && i < 1024; ++i) {
                    auto* value = values[i];
                    for (auto* use : value->users()) {
                        if (auto* call = llvm::dyn_cast<llvm::CallInst>(use)) {
                            if (!adapter(call)) continue;
                            consumers.insert(call);
                        } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(use)) {
                            if (store->getValueOperand() == value) {
                                auto* slot = llvm::getUnderlyingObject(store->getPointerOperand());
                                if (llvm::isa<llvm::AllocaInst>(slot)) values.insert(slot);
                            }
                            continue;
                        } else if (!llvm::isa<llvm::InsertValueInst, llvm::ExtractValueInst, llvm::GetElementPtrInst,
                                              llvm::LoadInst, llvm::PHINode, llvm::SelectInst>(use)) continue;
                        if (use->getType()->isAggregateType() || use->getType()->isPointerTy()) values.insert(use);
                    }
                }
                llvm::SmallVector<llvm::WeakTrackingVH, 16> expand;
                for (auto& op : llvm::instructions(fn)) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                    if (!call || !consumers.contains(call)) continue;
                    auto* callee = call->getCalledFunction();
                    if (callee->getInstructionCount() > remaining) continue;
                    remaining -= callee->getInstructionCount();
                    expand.push_back(call);
                }
                if (expand.empty()) break;
                bool inlined = false;
                for (auto& site : expand) {
                    auto* call = llvm::dyn_cast_or_null<llvm::CallInst>(site);
                    if (!call || !adapter(call)) continue;
                    llvm::InlineFunctionInfo info;
                    inlined |= llvm::InlineFunction(*call, info).isSuccess();
                }
                if (!inlined) break;
                changed = true;
            }
            if (!changed) return;
            // Run before record ABI lowering hides the cursor's aggregate
            // fields. As in the native backend, a name such as memcpy does
            // not establish a library contract in a Jvav module.
            llvm::PassBuilder builder;
            llvm::LoopAnalysisManager loops;
            llvm::FunctionAnalysisManager analyses;
            llvm::CGSCCAnalysisManager graph;
            llvm::ModuleAnalysisManager modules;
            builder.registerModuleAnalyses(modules);
            builder.registerCGSCCAnalyses(graph);
            analyses.registerPass([&] {
                llvm::TargetLibraryInfoImpl library(llvm::Triple(fn.getParent()->getTargetTriple()));
                library.disableAllFunctions();
                return llvm::TargetLibraryAnalysis(std::move(library));
            });
            builder.registerFunctionAnalyses(analyses);
            builder.registerLoopAnalyses(loops);
            builder.crossRegisterProxies(loops, analyses, graph, modules);
            llvm::FunctionPassManager cleanup;
            cleanup.addPass(llvm::SROAPass(llvm::SROAOptions::PreserveCFG));
            cleanup.addPass(llvm::EarlyCSEPass());
            cleanup.addPass(llvm::SimplifyCFGPass());
            cleanup.addPass(llvm::EarlyCSEPass());
            cleanup.addPass(llvm::SimplifyCFGPass());
            // SROA can leave unused insertvalue chains retaining the handle.
            cleanup.addPass(llvm::DCEPass());
            cleanup.run(fn, analyses);
        }

        struct cursor_plan {
            llvm::SmallVector<llvm::CallInst*, 4> starts;
            llvm::SmallVector<llvm::CallInst*, 8> operations;
        };

        llvm::StringRef cursor_operation(llvm::User& user, llvm::Value& receiver) {
            auto* call = llvm::dyn_cast<llvm::CallInst>(&user);
            if (!call || call->arg_size() != 1 || call->getArgOperand(0) != &receiver || call->hasOperandBundles() || call->isMustTailCall()) return {};
            auto op = method(*call);
            if (op == "count" && !call->getType()->isVoidTy()) return {};
            return op;
        }

        // The nullable cursor may be carried through several loop phis.
        // It can share a frame only when the previous position is dead
        // at every new iterator call. Follow each use back to its definition
        // along a straight line, treating a phi operand as a use on its edge.
        bool same_position(llvm::Instruction& source, llvm::Use& use, llvm::ArrayRef<llvm::CallInst*> starts) {
            auto* at = llvm::cast<llvm::Instruction>(use.getUser());
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(at)) at = phi->getIncomingBlock(use)->getTerminator();
            for (unsigned limit = 0; limit != 16; ++limit) {
                auto* block = at->getParent();
                for (auto* start : starts) {
                    if (start == &source || start->getParent() != block || !start->comesBefore(at)) continue;
                    if (source.getParent() != block || source.comesBefore(start)) return false;
                }
                if (block == source.getParent()) return true;
                auto* pred = block->getSinglePredecessor();
                if (!pred) return false;
                at = pred->getTerminator();
            }
            return false;
        }

        // Merges may carry only the same factory's cursors or null. Preserve
        // the null checks themselves. Any escape or overlapping live range
        // still needs the shared representation.
        bool can_reuse_frame(cursor_plan& plan) {
            if (plan.starts.size() > 12) return false;
            llvm::SmallSetVector<llvm::Instruction*, 16> handles;
            for (auto* start : plan.starts) handles.insert(start);
            for (unsigned i = 0; i < handles.size(); ++i) {
                auto* source = handles[i];
                if (handles.size() > 64) return false;
                for (auto& use : source->uses()) {
                    auto* user = use.getUser();
                    if (auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(user); cmp && cmp->isEquality() && llvm::isa<llvm::ConstantPointerNull>(cmp->getOperand(1))) continue;
                    if (auto* phi = llvm::dyn_cast<llvm::PHINode>(user)) handles.insert(phi);
                    else {
                        const auto op = cursor_operation(*user, *source);
                        if (op != "count" && op != "has_next" && op != "next") return false;
                        plan.operations.push_back(llvm::cast<llvm::CallInst>(user));
                        if (op == "count") continue;
                    }
                    if (!same_position(*source, use, plan.starts)) return false;
                }
            }
            for (auto* source : handles) {
                auto* phi = llvm::dyn_cast<llvm::PHINode>(source);
                if (!phi) continue;
                for (auto& item : phi->incoming_values()) {
                    if (llvm::isa<llvm::ConstantPointerNull>(item.get())) continue;
                    auto* op = llvm::dyn_cast<llvm::Instruction>(item.get());
                    if (!op || !handles.contains(op)) return false;
                }
            }
            return true;
        }

        bool plan_cursors(llvm::CallInst& init, bool generator, llvm::SmallVectorImpl<cursor_plan>& plans) {
            cursor_plan all;
            if (generator) {
                for (auto* user : init.users()) {
                    const auto op = cursor_operation(*user, init);
                    if (op == "count") continue;
                    if (op != "iterator") return false;
                    all.starts.push_back(llvm::cast<llvm::CallInst>(user));
                }
            } else all.starts.push_back(&init);

            // Ordinary direct cursors each have their own frame, even if
            // several traversals of the same generator are interleaved.
            for (auto* cursor : all.starts) {
                auto& plan = plans.emplace_back();
                plan.starts.push_back(cursor);
                for (auto* user : cursor->users()) {
                    const auto op = cursor_operation(*user, *cursor);
                    if (op == "count" || op == "close" || op == "running" || op == "suspended" ||
                        (generator ? op == "has_next" || op == "next" : op == "resume" || op == "result" || op == "done")) {
                        plan.operations.push_back(llvm::cast<llvm::CallInst>(user));
                        continue;
                    }
                    if (!generator || !can_reuse_frame(all)) return false;
                    plans.clear();
                    plans.push_back(std::move(all));
                    return true;
                }
            }
            return true;
        }

        void require_state(llvm::Value* invalid, llvm::CallInst& op) {
            auto* fail = llvm::SplitBlockAndInsertIfThen(invalid, &op, true);
            llvm::IRBuilder<>(fail).CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
        }

        void lower_cursor(llvm::CallInst& init, const cursor_plan& plan, const frame_info& info, llvm::Function& step) {
            llvm::IRBuilder<> setup(&*init.getFunction()->getEntryBlock().getFirstInsertionPt());
            auto* frame = setup.CreateAlloca(setup.getInt8Ty(), setup.getInt64(info.bytes + 8), "local.frame");
            frame->setAlignment(info.alignment);
            auto* buffered = info.generator ? setup.CreateAlloca(setup.getInt1Ty(), nullptr, "buffered") : nullptr;
            for (auto* cursor : plan.starts) {
                llvm::IRBuilder<> start(cursor);
                start.CreateStore(start.getInt32(0), frame);
                if (buffered) start.CreateStore(start.getFalse(), buffered);
                for (unsigned i = 0; i < info.offsets.size(); ++i)
                    start.CreateStore(init.getArgOperand(i), start.CreateConstGEP1_64(start.getInt8Ty(), frame, info.offsets[i]));
            }
            for (auto* call : plan.operations) {
                const auto op = method(*call);
                llvm::IRBuilder<> ir(call);
                const auto state = [&] { return ir.CreateLoad(ir.getInt32Ty(), frame); };
                const auto done = [&] { return ir.CreateICmpSLT(state(), ir.getInt32(0)); };
                if (op == "done") call->replaceAllUsesWith(done());
                else if (op == "running") call->replaceAllUsesWith(ir.getFalse());
                else if (op == "suspended") call->replaceAllUsesWith(ir.CreateNot(done()));
                else if (op == "close") ir.CreateStore(ir.getInt32(closed), frame);
                else if (op == "resume") {
                    require_state(done(), *call);
                    llvm::IRBuilder<>(call).CreateCall(&step, {frame});
                } else if (op != "count") {
                    if (info.generator) {
                        // has_next may be repeated. next alone also advances.
                        auto* advance = ir.CreateNot(ir.CreateOr(done(), ir.CreateLoad(ir.getInt1Ty(), buffered)));
                        auto* run = llvm::SplitBlockAndInsertIfThen(advance, call, false);
                        llvm::IRBuilder<>(run).CreateCall(&step, {frame});
                        ir.SetInsertPoint(call);
                        auto* ready = ir.CreateNot(done());
                        if (op == "has_next") {
                            ir.CreateStore(ready, buffered);
                            call->replaceAllUsesWith(ready);
                        } else {
                            ir.CreateStore(ir.getFalse(), buffered);
                            require_state(ir.CreateNot(ready), *call);
                        }
                    } else require_state(ir.CreateICmpNE(state(), ir.getInt32(completed)), *call);
                    if ((op == "result" || op == "next") && !call->getType()->isVoidTy()) {
                        ir.SetInsertPoint(call);
                        auto* slot = ir.CreateConstGEP1_64(ir.getInt8Ty(), frame, info.bytes);
                        call->replaceAllUsesWith(ir.CreateLoad(call->getType(), slot));
                    }
                }
                call->eraseFromParent();
            }
            for (auto* cursor : plan.starts) {
                // Remaining uses are null checks or the phis feeding them.
                if (!cursor->use_empty()) cursor->replaceAllUsesWith(frame);
                cursor->eraseFromParent();
            }
        }

        void lower_factories(llvm::Function& fn, llvm::DenseMap<llvm::Function*, llvm::Function*>& copies) {
            if (fn.hasFnAttribute(llvm::Attribute::OptimizeNone) || fn.hasFnAttribute("jvav.crypto_primitive") || fn.hasFnAttribute("jvav.constant_time")) return;
            llvm::SmallVector<llvm::AllocaInst*> slots;
            for (auto& op : fn.getEntryBlock())
                if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&op); slot && slot->getAllocatedType()->isPointerTy() && llvm::isAllocaPromotable(slot))
                    slots.push_back(slot);
            if (!slots.empty()) {
                llvm::DominatorTree tree(fn);
                llvm::PromoteMemToReg(slots, tree);
            }

            expose_sequence(fn);
            llvm::SmallVector<llvm::CallInst*> factories;
            for (auto& op : llvm::instructions(fn))
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op); call && call->getCalledFunction() && call->getCalledFunction()->getMetadata("jvav.scalar_frame"))
                    factories.push_back(call);

            unsigned remaining = 4096;
            for (auto* init : factories) {
                auto* target = init->getCalledFunction();
                const frame_info info(*target->getMetadata("jvav.scalar_frame"));
                llvm::SmallVector<cursor_plan, 2> plans;
                if (init->hasOperandBundles() || !plan_cursors(*init, info.generator, plans)) continue;
                const auto bytes = plans.size() * (info.bytes + 16);
                if (bytes > remaining) continue;
                auto& step = copies[info.resume];
                if (!step) step = local_resume(info);
                if (!step) continue;
                remaining -= bytes;
                for (const auto& plan : plans) lower_cursor(*init, plan, info, *step);
                if (info.generator) {
                    for (auto* count : llvm::make_early_inc_range(init->users())) llvm::cast<llvm::CallInst>(count)->eraseFromParent();
                    init->eraseFromParent();
                }
            }
        }
    }

    void fold_local_coroutines(llvm::Module& module) {
        llvm::SmallSetVector<llvm::Function*, 16> consumers;
        for (auto& fn : module) {
            if (!fn.getMetadata("jvav.scalar_frame")) continue;
            for (auto* user : fn.users())
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(user); call && call->getCalledFunction() == &fn)
                    consumers.insert(call->getFunction());
        }
        llvm::DenseMap<llvm::Function*, llvm::Function*> copies;
        for (auto* fn : consumers) lower_factories(*fn, copies);
        for (auto& fn : module) {
            if (fn.getMetadata("jvav.scalar_frame")) fn.setMetadata("jvav.scalar_frame", nullptr);
            if (fn.hasFnAttribute("jvav.cursor")) fn.removeFnAttr("jvav.cursor");
        }
    }
}
