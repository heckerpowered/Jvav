#include "async.h"

#include <code_analysis/binding/exceptions.h>

#include <code_generation/llvm/debug_info.h>
#include <code_generation/source_error.h>
#include <messages.h>

#include <algorithm>
#include <utility>
#include <llvm/ADT/SetVector.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/Analysis/ConstantFolding.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/Support/MathExtras.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/Local.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>

namespace mamba::codegen {
    namespace {
        // The expression emitter splits the block at each suspension. Demote
        // inter-block values before adding new edges from the resume switch,
        // while all definitions still dominate their uses.
        void spill_values(llvm::Function& body) {
            llvm::SmallVector<llvm::PHINode*> phis;
            for (auto& op : llvm::instructions(body))
                if (auto* phi = llvm::dyn_cast<llvm::PHINode>(&op)) phis.push_back(phi);
            for (auto* phi : phis) llvm::DemotePHIToStack(phi);
            llvm::SmallVector<llvm::Instruction*> spills;
            for (auto& op : llvm::instructions(body))
                if (!llvm::isa<llvm::AllocaInst>(op) && op.isUsedOutsideOfBlock(op.getParent())) spills.push_back(&op);
            for (auto* op : spills) llvm::DemoteRegToStack(*op);
        }

        // A body without a suspension runs to completion on the caller's
        // stack. Keep large or dynamic locals on the normal allocated frame.
        bool can_complete_inline(llvm::Function& body) {
            const auto& layout = body.getDataLayout();
            std::uint64_t remaining = 4096;
            for (auto& op : llvm::instructions(body)) {
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(&op)) {
                    auto* target = call->getCalledFunction();
                    if (target && (target->getName() == ".jvav.await" || target->getName().starts_with(".jvav.yield"))) return false;
                }
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&op);
                if (!slot) continue;
                if (!slot->isStaticAlloca() || slot->isArrayAllocation()) return false;
                const auto size = layout.getTypeAllocSize(slot->getAllocatedType());
                const auto padding = slot->getAlign().value() - 1;
                if (size.isScalable() || padding > remaining || size.getFixedValue() > remaining - padding) return false;
                remaining -= size.getFixedValue() + padding;
            }
            return true;
        }

        // Inlining a conditional task factory joins a ready call and an
        // ordinary task. Only the ordinary branch should register a wait or
        // read a heap payload. Leave observations in their original order.
        void split_ready_observers(llvm::PHINode& handle, llvm::CallInst& task, llvm::Value* value, llvm::Value* error, llvm::ArrayRef<llvm::CallInst*> calls) {
            llvm::IRBuilder<> ir(&handle);
            const unsigned direct = handle.getIncomingValue(0) == &task ? 0 : 1;
            const auto select = [&](llvm::Value* active, llvm::Value* pending) {
                auto* phi = ir.CreatePHI(active->getType(), 2);
                phi->addIncoming(active, handle.getIncomingBlock(direct));
                phi->addIncoming(pending, handle.getIncomingBlock(1 - direct));
                return phi;
            };
            auto* wait = select(ir.getFalse(), ir.getTrue());
            auto* status = select(error, ir.getInt32(0));
            auto* data = value->getType()->isVoidTy() ? nullptr : select(value, llvm::Constant::getNullValue(value->getType()));
            // Retain and release already have a no-op path for null.
            handle.setIncomingValue(direct, llvm::Constant::getNullValue(handle.getType()));
            for (auto* call : calls) {
                auto name = call->getCalledFunction()->getName();
                if (name == "std.detail.native.retain" || name == "std.detail.native.release") continue;
                auto* head = call->getParent();
                auto* end = llvm::SplitBlockAndInsertIfThen(wait, call, false);
                auto* normal = end->getParent();
                auto* next = call->getNextNode();
                call->moveBefore(*normal, end->getIterator());
                if (name == ".jvav.await") continue;
                auto* read = llvm::cast<llvm::LoadInst>(next);
                auto* result = llvm::IRBuilder<>(read).CreatePHI(read->getType(), 2);
                read->replaceAllUsesWith(result);
                read->moveBefore(*normal, end->getIterator());
                result->addIncoming(name == "std.detail.native.payload" ? data : status, head);
                result->addIncoming(read, normal);
            }
            task.eraseFromParent();
        }

        // A ready task used solely by await, done or result has no observable
        // identity. Inspect every use before replacing it with the body call.
        template <typename Emit>
        void fold_ready_observers(llvm::CallInst& task, llvm::Type* result_type, unsigned bytes, unsigned alignment, Emit emit, bool owns_value = false) {
            if (task.hasOperandBundles() || task.isMustTailCall()) return;
            const bool record = bytes != 0;
            llvm::SmallVector<llvm::CallInst*> calls;
            llvm::SmallVector<llvm::LoadInst*> reads;
            llvm::SmallVector<llvm::CallInst*> results;
            llvm::SmallVector<llvm::CallInst*> predicates;
            auto* i32 = llvm::Type::getInt32Ty(task.getContext());
            auto* join = !record && task.hasOneUse() ? llvm::dyn_cast<llvm::PHINode>(*task.user_begin()) : nullptr;
            if (join && (owns_value || join->getNumIncomingValues() != 2 || join->getIncomingBlock(0) == join->getIncomingBlock(1))) return;
            auto* handle = join ? static_cast<llvm::Value*>(join) : &task;
            bool awaited = false;
            for (auto* user : handle->users()) {
                auto* use = llvm::dyn_cast<llvm::CallInst>(user);
                if (!use || !use->getCalledFunction() || use->arg_empty() || use->getArgOperand(0) != handle || use->hasOperandBundles()) return;
                auto observer = use->getCalledFunction()->getFnAttribute("jvav.completion");
                if (observer.isValid()) {
                    if (join) return;
                    if (observer.getValueAsString() == "done") {
                        if (use->arg_size() != 1 || !use->getType()->isIntegerTy(1)) return;
                        predicates.push_back(use);
                    } else {
                        if (record || owns_value || observer.getValueAsString() != "result" || use->arg_size() != 2 || !use->getArgOperand(1)->getType()->isPointerTy() ||
                            use->getArgOperand(1) == &task || use->getType() != result_type) return;
                        results.push_back(use);
                    }
                    continue;
                }
                if (use->arg_size() != 1) return;
                const auto name = use->getCalledFunction()->getName();
                if (name == "std.detail.native.async_error" || name == "std.detail.native.payload") {
                    if (join && (!use->hasOneUse() || *use->user_begin() != use->getNextNode())) return;
                    const bool address = record && name == "std.detail.native.payload";
                    auto* type = name == "std.detail.native.async_error" ? i32 : address ? use->getType() : result_type;
                    for (auto* item : use->users()) {
                        auto* load = llvm::dyn_cast<llvm::LoadInst>(item);
                        if (!load || !load->isSimple() || load->getType() != type) return;
                        if (address) {
                            // Keep the temporary address private. The ordinary
                            // reader loads the entire trivially copied record.
                            for (auto* other : load->users()) {
                                auto* read = llvm::dyn_cast<llvm::LoadInst>(other);
                                if (!read || !read->isSimple() || !read->getType()->isAggregateType() ||
                                    read->getAlign().value() > alignment || task.getModule()->getDataLayout().getTypeStoreSize(read->getType()) > bytes) return;
                            }
                        }
                        reads.push_back(load);
                    }
                } else if (!use->use_empty() || (name != ".jvav.await" && name != "std.detail.native.retain" && name != "std.detail.native.release")) return;
                if (name == ".jvav.await") {
                    if (join && awaited) return;
                    awaited = true;
                }
                calls.push_back(use);
            }
            if (join && !awaited) return;
            llvm::IRBuilder<> ir(&task);
            auto [value, error] = emit(ir);
            if (join) {
                split_ready_observers(*join, task, value, error, calls);
                return;
            }
            for (auto* read : reads) {
                auto* call = llvm::cast<llvm::CallInst>(read->getPointerOperand());
                read->replaceAllUsesWith(call->getCalledFunction()->getName() == "std.detail.native.payload" ? value : error);
                read->eraseFromParent();
            }
            for (auto* done : predicates) {
                done->replaceAllUsesWith(ir.getTrue());
                done->eraseFromParent();
            }
            for (auto* result : results) {
                llvm::IRBuilder<>(result).CreateStore(error, result->getArgOperand(1));
                if (!result->getType()->isVoidTy()) result->replaceAllUsesWith(value);
                result->eraseFromParent();
            }
            // The producer transfers one owned reference to the task. For
            // local awaits the same reference can instead follow the result
            // through the task's retains and drops. The successful read
            // still acquires its own reference, including on repeated awaits.
            for (auto* call : calls) {
                auto name = call->getCalledFunction()->getName();
                if (owns_value && (name == "std.detail.native.retain" || name == "std.detail.native.release"))
                    call->setArgOperand(0, value);
                else call->eraseFromParent();
            }
            task.eraseFromParent();
        }

        bool ready_call(const llvm::Value* value) {
            auto* call = llvm::dyn_cast<llvm::CallInst>(value);
            auto* producer = call ? call->getCalledFunction() : nullptr;
            auto* tag = producer ? producer->getMetadata("jvav.ready") : nullptr;
            if (!tag) return false;
            if (!producer->hasFnAttribute("jvav.join_body")) return true;
            const auto fallible = !llvm::mdconst::extract<llvm::ConstantInt>(tag->getOperand(1))->isZero();
            if (call->arg_size() <= fallible) return false;
            for (unsigned i = 0; i < call->arg_size() - fallible; ++i) {
                auto* input = llvm::dyn_cast<llvm::CallInst>(call->getArgOperand(i));
                auto* fn = input ? input->getCalledFunction() : nullptr;
                if (!fn || !fn->getMetadata("jvav.ready") || fn->hasFnAttribute("jvav.join_body")) return false;
            }
            return true;
        }

        bool has_ready_input(const llvm::CallInst& call) {
            return llvm::any_of(call.args(), [](const auto& arg) { return ready_call(arg.get()); });
        }

        // A completed producer can still report an error. Only simplify the
        // predicate. Its result, error and ownership are checked separately.
        void select_ready_paths(llvm::Function& body, llvm::ArrayRef<llvm::CallInst*> tests) {
            bool changed = false;
            for (auto* test : tests) {
                if (test->use_empty() || !ready_call(test->getArgOperand(0))) continue;
                test->replaceAllUsesWith(llvm::ConstantInt::getTrue(body.getContext()));
                changed = true;
            }
            if (changed) llvm::removeUnreachableBlocks(body);
        }

        void fold_ready_task(llvm::CallInst& task, llvm::Function& body, bool fallible, unsigned bytes, unsigned alignment, bool array_input, bool owns_value, unsigned& budget) {
            const bool record = bytes != 0;
            if (task.arg_size() + record != body.arg_size()) return;
            if (fallible && (task.arg_empty() || !task.getArgOperand(task.arg_size() - 1)->getType()->isPointerTy())) return;
            const auto result_index = task.arg_size() - fallible;
            for (const auto& arg : body.args()) {
                const auto index = arg.getArgNo();
                if (record && index == result_index) {
                    if (!arg.getType()->isPointerTy()) return;
                } else if (task.getArgOperand(index - (record && index > result_index))->getType() != arg.getType()) return;
            }
            const bool task_join = task.getCalledFunction()->hasFnAttribute("jvav.join_body");
            llvm::CallInst* direct = nullptr;
            fold_ready_observers(task, body.getReturnType(), bytes, alignment, [&](llvm::IRBuilder<>& ir) {
                auto* i32 = ir.getInt32Ty();
                llvm::SmallVector<llvm::Value*> args(task.args());
                llvm::Value* error = ir.getInt32(0);
                llvm::AllocaInst* slot = nullptr;
                if (fallible) {
                    // Creation succeeds even when the body throws. Propagate
                    // the exception at each observation, not at construction.
                    auto& entry = task.getFunction()->getEntryBlock();
                    slot = llvm::IRBuilder<>(&*entry.getFirstInsertionPt()).CreateAlloca(i32, nullptr, "ready.error");
                    ir.CreateStore(error, args.back());
                    ir.CreateStore(error, slot);
                    args.back() = slot;
                }
                llvm::AllocaInst* output = nullptr;
                if (record) {
                    auto& entry = task.getFunction()->getEntryBlock();
                    auto* storage = llvm::ArrayType::get(ir.getInt8Ty(), bytes);
                    output = llvm::IRBuilder<>(&*entry.getFirstInsertionPt()).CreateAlloca(storage, nullptr, "ready.record");
                    output->setAlignment(llvm::Align(alignment));
                    args.insert(args.begin() + result_index, output);
                }
                direct = ir.CreateCall(&body, args);
                if (task.isNoInline()) direct->setIsNoInline();
                llvm::Value* value = direct;
                if (output) value = output;
                if (slot) error = ir.CreateLoad(i32, slot);
                return std::pair{value, error};
            }, owns_value);
            // A short wrapper may only read a completed task or a borrowed
            // array. Expose those reads within the per-caller inline budget.
            if (!direct) return;
            const bool observes_ready = has_ready_input(*direct);
            if ((!array_input && !observes_ready) || direct->isNoInline() || direct->getFunction() == &body || !budget ||
                !body.hasLocalLinkage() || body.getInstructionCount() > std::min(budget, task_join ? 512u : 128u) ||
                body.hasFnAttribute(llvm::Attribute::NoInline) || body.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                body.hasFnAttribute("jvav.crypto_primitive") || body.hasFnAttribute("jvav.constant_time")) return;
            llvm::InlineFunctionInfo info;
            const auto cost = body.getInstructionCount();
            auto* caller = direct->getFunction();
            if (!llvm::InlineFunction(*direct, info, false, nullptr, false).isSuccess()) return;
            budget -= cost;
            if (observes_ready) {
                llvm::SmallVector<llvm::AllocaInst*> inputs;
                for (auto* local : info.StaticAllocas)
                    if (local->getAllocatedType()->isPointerTy() && llvm::isAllocaPromotable(local)) inputs.push_back(local);
                if (inputs.empty()) return;
                llvm::DominatorTree tree(*caller);
                llvm::PromoteMemToReg(inputs, tree);
            }
        }

        // A completed first argument wins even on failure or a tie. The other
        // producers have already started. Drop the inputs in argument order
        // just as the ready path in async_any does.
        void fold_ready_winner(llvm::CallInst& task) {
            auto& module = *task.getModule();
            auto* word = module.getDataLayout().getIntPtrType(task.getContext());
            fold_ready_observers(task, word, 0, 0, [&](llvm::IRBuilder<>& ir) {
                auto release = module.getOrInsertFunction("std.detail.native.release", ir.getVoidTy(), ir.getPtrTy());
                for (auto& arg : task.args()) ir.CreateCall(release, {arg.get()});
                return std::pair{llvm::ConstantInt::get(word, 0), ir.getInt32(0)};
            });
        }

        // wait_all takes ownership of every argument. Even a failed
        // completion is ready. Preserve both the order of the drops and
        // the first failure in argument order, as in async_join.
        void fold_ready_join(llvm::CallInst& task, unsigned count) {
            if (!count) return;
            auto& module = *task.getModule();
            auto* unit = llvm::Type::getVoidTy(task.getContext());
            fold_ready_observers(task, unit, 0, 0, [&](llvm::IRBuilder<>& ir) {
                auto error = module.getOrInsertFunction("std.detail.native.async_error", ir.getPtrTy(), ir.getPtrTy());
                auto release = module.getOrInsertFunction("std.detail.native.release", unit, ir.getPtrTy());
                llvm::Value* first = ir.getInt32(0);
                llvm::Value* last = nullptr;
                for (unsigned i = 0; i < count; ++i) {
                    auto* arg = task.getArgOperand(i);
                    auto* status = ir.CreateLoad(ir.getInt32Ty(), ir.CreateCall(error, {arg}));
                    first = ir.CreateSelect(ir.CreateIsNull(first), status, first);
                    last = ir.CreateCall(release, {arg});
                }
                if (task.arg_size() > count) ir.CreateStore(ir.getInt32(0), task.getArgOperand(count));
                return std::pair{last, first};
            });
        }

        unsigned join_count(const llvm::CallInst& call) {
            auto* target = call.getCalledFunction();
            if (!target || call.arg_empty()) return 0;
            auto tag = target->getFnAttribute("jvav.wait_all");
            if (!tag.isValid()) return 0;
            return call.arg_size() - (tag.getValueAsString() == "fallible");
        }

        // Retain the ordinary suspending implementation for unresolved
        // calls. A collector whose only wait joins its parameters can also
        // run synchronously when the caller proves every producer ready.
        llvm::Function* join_body(llvm::Function& code, unsigned count) {
            if (!count || count > 16 || code.getInstructionCount() > 1400) return nullptr;
            llvm::CallInst* join = nullptr;
            for (auto& op : llvm::instructions(code)) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                if (!call || join_count(*call) != count) continue;
                if (join) return nullptr;
                join = call;
            }
            if (!join) return nullptr;
            llvm::ValueToValueMapTy map;
            auto* copy = llvm::CloneFunction(&code, map);
            auto* call = llvm::cast<llvm::CallInst>(map.lookup(join));
            llvm::SmallVector<llvm::AllocaInst*> slots;
            for (auto& op : copy->getEntryBlock()) {
                auto* local = llvm::dyn_cast<llvm::AllocaInst>(&op);
                if (local && local->getAllocatedType()->isPointerTy() && llvm::isAllocaPromotable(local)) slots.push_back(local);
            }
            if (!slots.empty()) {
                llvm::DominatorTree tree(*copy);
                llvm::PromoteMemToReg(slots, tree);
            }
            for (unsigned i = 0; i < count; ++i) {
                if (call->getArgOperand(i) == copy->getArg(i)) continue;
                copy->eraseFromParent();
                return nullptr;
            }
            fold_ready_join(*call, count);
            if (can_complete_inline(*copy)) return copy;
            copy->eraseFromParent();
            return nullptr;
        }

        // Look through one forwarding function and a small conditional
        // factory, only when the result flows straight to await.
        bool returns_ready(llvm::Function& body, llvm::CallInst* call, unsigned depth) {
            auto* fn = call ? call->getCalledFunction() : nullptr;
            if (!fn || fn == &body || fn->isDeclaration() || fn->isInterposable() || fn->getMetadata("jvav.ready") ||
                call->isNoInline() || call->hasOperandBundles() || fn->hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                fn->hasFnAttribute("jvav.crypto_primitive") || fn->hasFnAttribute("jvav.constant_time") || fn->getInstructionCount() > 96 ||
                !can_complete_inline(*fn)) return false;
            llvm::CallInst* first = nullptr;
            bool ready = false;
            unsigned returns = 0;
            for (auto& block : *fn) {
                auto* ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
                if (!ret) continue;
                auto* value = llvm::dyn_cast_or_null<llvm::CallInst>(ret->getReturnValue());
                if (!value || !value->hasOneUse() || !value->getCalledFunction() || ++returns > 4) return false;
                first = value;
                ready |= value->getCalledFunction()->getMetadata("jvav.ready") != nullptr || join_count(*value) != 0;
            }
            // A known input can prune cancellation and timeout alternatives.
            // Otherwise only one ready and one pending value can be folded.
            if (returns > 2 && !has_ready_input(*call)) return false;
            return ready || (returns == 1 && depth && returns_ready(body, first, depth - 1));
        }

        // A constant argument can select the only reachable completion.
        // Fold integer and optional presence checks before an unreachable await forces a frame.
        void fold_factory_guards(llvm::Function& body, llvm::ArrayRef<llvm::AllocaInst*> inputs, llvm::ArrayRef<llvm::BasicBlock*> guards) {
            if (guards.empty()) return;
            if (!inputs.empty()) {
                llvm::DominatorTree tree(body);
                llvm::PromoteMemToReg(inputs, tree);
            }
            bool changed = false;
            for (auto* block : guards) {
                for (auto& op : *block) {
                    if (!op.getType()->isIntegerTy() || (!op.isBinaryOp() && !op.isCast() && !llvm::isa<llvm::ICmpInst, llvm::ExtractValueInst>(op))) continue;
                    if (auto* value = llvm::ConstantFoldInstruction(&op, body.getDataLayout())) op.replaceAllUsesWith(value);
                }
                changed |= llvm::ConstantFoldTerminator(block, false);
            }
            if (changed) llvm::removeUnreachableBlocks(body);
        }

        void expose_ready_factories(llvm::Function& body) {
            llvm::SmallVector<llvm::WeakTrackingVH> markers;
            for (auto& op : llvm::instructions(body)) {
                auto* marker = llvm::dyn_cast<llvm::CallInst>(&op);
                if (marker && marker->getCalledFunction() && marker->getCalledFunction()->getName() == ".jvav.await")
                    markers.emplace_back(marker);
            }
            llvm::SmallVector<llvm::AllocaInst*> inputs;
            llvm::SmallSetVector<llvm::BasicBlock*, 4> guards;
            for (auto& handle : markers) {
                auto* marker = llvm::dyn_cast_or_null<llvm::CallInst>(handle);
                if (!marker) continue;
                bool constant_input = false;
                for (unsigned i = 0; i < 2; ++i) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(marker->getArgOperand(0));
                    if (!returns_ready(body, call, 1 - i)) break;
                    llvm::InlineFunctionInfo info;
                    // A later await can move local temporaries into the frame.
                    // Lifetime intrinsics require actual stack allocations.
                    constant_input |= llvm::any_of(call->args(), [](auto& arg) {
                        return llvm::isa<llvm::ConstantInt, llvm::ConstantPointerNull, llvm::ConstantAggregateZero>(arg.get());
                    });
                    auto* block = call->getParent();
                    if (!llvm::InlineFunction(*call, info, false, nullptr, false).isSuccess()) break;
                    if (!constant_input) continue;
                    guards.insert(block);
                    for (auto* slot : info.StaticAllocas) {
                        auto* type = slot->getAllocatedType();
                        if ((!type->isIntegerTy() && !type->isPointerTy() && !type->isStructTy()) || !llvm::isAllocaPromotable(slot)) continue;
                        inputs.push_back(slot);
                        // In a short-circuit test each subsequent argument
                        // may be inspected in a separate conditional block.
                        for (auto* use : slot->users()) {
                            auto* read = llvm::dyn_cast<llvm::LoadInst>(use);
                            if (read && read->getParent()->getTerminator()->getNumSuccessors() > 1) guards.insert(read->getParent());
                        }
                    }
                }
            }
            fold_factory_guards(body, inputs, guards.getArrayRef());
        }

        void fold_ready_awaits(llvm::Function& fn) {
            if (fn.hasFnAttribute(llvm::Attribute::OptimizeNone) || fn.hasFnAttribute("jvav.crypto_primitive") || fn.hasFnAttribute("jvav.constant_time")) return;
            llvm::SmallVector<llvm::WeakTrackingVH> tasks, races, joins;
            llvm::SmallVector<llvm::CallInst*> tests;
            llvm::SmallSetVector<llvm::AllocaInst*, 8> locals;
            for (auto& op : llvm::instructions(fn)) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                if (!call || !call->getCalledFunction()) continue;
                auto* target = call->getCalledFunction();
                if (target->getMetadata("jvav.ready")) tasks.emplace_back(call);
                else if (target->hasFnAttribute("jvav.when_any")) races.emplace_back(call);
                else if (target->hasFnAttribute("jvav.wait_all")) joins.emplace_back(call);
                else {
                    auto observer = target->getFnAttribute("jvav.completion");
                    if (observer.isValid() && observer.getValueAsString() == "done" && call->arg_size() == 1 &&
                        call->getType()->isIntegerTy(1) && !call->hasOperandBundles() && !call->isMustTailCall()) tests.push_back(call);
                    continue;
                }
                for (auto* user : call->users()) {
                    auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    if (!store || store->getValueOperand() != call) continue;
                    auto* slot = llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand());
                    if (slot && slot->isStaticAlloca() && llvm::isAllocaPromotable(slot)) locals.insert(slot);
                }
            }
            if (!locals.empty()) {
                llvm::DominatorTree tree(fn);
                llvm::SmallVector<llvm::AllocaInst*> slots(locals.begin(), locals.end());
                llvm::PromoteMemToReg(slots, tree);
            }
            // Promotion exposes tests on a temporary. Pruning an alternative
            // can delete tasks or races recorded in that block.
            if (!tasks.empty()) select_ready_paths(fn, tests);
            // Remove immediate observations of the winner before looking
            // at the input handles. They may now have only local uses.
            for (auto& handle : races) {
                auto* race = llvm::dyn_cast_or_null<llvm::CallInst>(handle);
                if (race && ready_call(race->getArgOperand(0))) fold_ready_winner(*race);
            }
            for (auto& handle : joins) {
                auto* call = llvm::dyn_cast_or_null<llvm::CallInst>(handle);
                if (!call) continue;
                const auto count = join_count(*call);
                bool all_ready = count != 0;
                for (unsigned i = 0; all_ready && i < count; ++i) all_ready = ready_call(call->getArgOperand(i));
                if (all_ready) fold_ready_join(*call, count);
            }
            // A collector reads and releases several tasks. Give that
            // expansion its own limit without growing ordinary wrappers.
            unsigned budget = 256;
            unsigned join_budget = 512;
            // Visit consumers before their producers when both occur in
            // one block. Inlining a result reader may leave only local uses.
            for (auto& handle : llvm::reverse(tasks)) {
                auto* task = llvm::dyn_cast_or_null<llvm::CallInst>(handle);
                if (!task || !ready_call(task)) continue;
                auto* tag = task->getCalledFunction()->getMetadata("jvav.ready");
                auto* body = llvm::cast<llvm::Function>(llvm::cast<llvm::ValueAsMetadata>(tag->getOperand(0))->getValue());
                const bool fallible = !llvm::mdconst::extract<llvm::ConstantInt>(tag->getOperand(1))->isZero();
                const auto extent = [&](unsigned i) { return static_cast<unsigned>(llvm::mdconst::extract<llvm::ConstantInt>(tag->getOperand(i))->getZExtValue()); };
                const bool collector = task->getCalledFunction()->hasFnAttribute("jvav.join_body");
                fold_ready_task(*task, *body, fallible, extent(2), extent(3), extent(4) != 0, extent(5) != 0, collector ? join_budget : budget);
            }
        }

        struct frame_layout {
            const llvm::DataLayout& layout;
            std::uint64_t bytes = 4; // resume index, with zero denoting first entry
            llvm::Align alignment{8};

            std::uint64_t reserve(llvm::Type* type, llvm::Align align) {
                alignment = std::max(alignment, align);
                const auto offset = llvm::alignTo(bytes, align);
                bytes = offset + layout.getTypeAllocSize(type);
                return offset;
            }
        };
    }

    llvm::Value* function_emitter::read_record_result(type_symbol type, llvm::Value* owner, llvm::Value* destination, value_transfer operation) {
        auto* ptr = builder.getPtrTy();
        auto* payload = builder.CreateCall(module.getOrInsertFunction("std.detail.native.payload", ptr, ptr), {owner});
        auto* source = builder.CreateLoad(ptr, payload);
        auto* value_type = llvm_type(builder.getContext(), type, compilation);
        if (!compilation.declarations.indirect_result(type)) return builder.CreateLoad(value_type, source);

        auto* target = destination ? destination : storage(type);
        transfer(type, source, target, operation);
        return builder.CreateAlignedLoad(value_type, target, llvm::Align(1));
    }

    void function_emitter::emit_coroutine_method(const function_symbol& signature) {
        auto& entry = function;
        auto& ir = builder;
        ir.SetInsertPoint(llvm::BasicBlock::Create(module.getContext(), "entry", &entry));
        auto* ptr = ir.getPtrTy();
        auto* i32 = ir.getInt32Ty();
        const auto publish_task = [&](llvm::Value* task, unsigned count) {
            if (!signature.is_noexcept()) {
                llvm::Value* status = ir.getInt32(0);
                if (compilation.allocation_error)
                    status = ir.CreateSelect(ir.CreateIsNull(task), ir.getInt32(exception_code(compilation, { *compilation.allocation_error, 0 })), status);
                ir.CreateStore(status, entry.getArg(count));
            }
        };
        const auto method = signature.coroutine_method;
        if (method == "wait_all" || method == "when_any") {
            auto* word = ir.getIntPtrTy(module.getDataLayout());
            const auto count = signature.parameters.size();
            auto* length = llvm::ConstantInt::get(word, count);
            auto* tasks = ir.CreateAlloca(ptr, length);
            for (std::size_t i = 0; i < count; ++i)
                ir.CreateStore(entry.getArg(i), ir.CreateConstGEP1_64(ptr, tasks, i));
            if (method == "when_any" && count && signature.is_noexcept() && !compilation.allocation_error)
                entry.addFnAttr("jvav.when_any");
            if (method == "wait_all" && count && !compilation.allocation_error)
                entry.addFnAttr("jvav.wait_all", signature.is_noexcept() ? "plain" : "fallible");
            const auto operation = method == "when_any" ? "std.detail.native.async_any" : "std.detail.native.async_join";
            auto* task = ir.CreateCall(module.getOrInsertFunction(operation, ptr, ptr, word), {tasks, length});
            publish_task(task, count);
            ir.CreateRet(task);
            return;
        }
        llvm::Value* owner = entry.getArg(0);
        const auto& self = std::get<parameter_symbol>(compilation[signature.parameters.front()].value);
        if (self.by_address()) owner = ir.CreateLoad(ptr, owner);
        const bool async = compilation.declarations.awaited_type(self.type) != type_symbol::error;
        const bool iterator = method == "iterator" || method == "async_iterator";
        const bool take_async = method == "next" && compilation.declarations.handle_argument(self.type, "std.concurrency.async.async_generator_iterator<") != type_symbol::error;
        const auto name = (async ? "std.detail.native.async_" : "std.detail.native.coroutine_") + std::string(iterator ? "iterator" : take_async ? "take_async" : method);
        const bool reads_value = method == "result" || method == "next";
        const bool may_resume = method == "next" || method == "resume" || method == "has_next";
        const bool borrowed = self.by_address() || self.borrowed_handle();
        const bool record = reads_value && is_struct_type(signature.return_type);
        const bool indirect = entry.hasFnAttribute("jvav.indirect_result");
        if (!async && !take_async && !record && !self.by_address() && borrowed && entry.arg_size() == 1)
            entry.addFnAttr("jvav.cursor", method);
        // A callback, copy constructor or destructor can replace the caller's last handle.
        const bool pin = borrowed && (may_resume || method == "close" || (record && indirect));
        if (pin) ir.CreateCall(module.getOrInsertFunction("std.detail.native.retain", ir.getVoidTy(), ptr), {owner});
        const bool predicate = method == "has_next" || method == "running" || method == "suspended" || method == "done";
        llvm::Type* type = ir.getVoidTy();
        if (iterator || method == "has_next_async") type = ptr;
        else if (predicate) type = i32;
        llvm::SmallVector<llvm::Value*> arguments{owner};
        llvm::SmallVector<llvm::Type*> types{ptr};
        if (may_resume || method == "result") {
            if (!signature.is_noexcept()) exception_output = entry.getArg(indirect ? 2 : 1);
            arguments.push_back(exception_output ? exception_output : ir.CreateAlloca(i32));
            types.push_back(ptr);
        }
        auto* call = ir.CreateCall(module.getOrInsertFunction(name, llvm::FunctionType::get(type, types, false)), arguments);
        llvm::Value* result = nullptr;
        if (predicate) result = ir.CreateIsNotNull(call);
        else if (iterator || method == "has_next_async") {
            publish_task(call, 1);
            result = call;
        }
        else if (record) {
            if (exception_output) {
                auto* ready = llvm::BasicBlock::Create(ir.getContext(), "ready", &entry);
                auto* failed = llvm::BasicBlock::Create(ir.getContext(), "failed", &entry);
                ir.CreateCondBr(ir.CreateIsNull(ir.CreateLoad(i32, exception_output)), ready, failed);
                ir.SetInsertPoint(failed);
                if (!borrowed || pin) release(owner);
                if (indirect) ir.CreateRetVoid();
                else ir.CreateRet(llvm::Constant::getNullValue(entry.getReturnType()));
                ir.SetInsertPoint(ready);
            }
            const auto operation = method == "next" ? value_transfer::move : value_transfer::copy;
            if (indirect) {
                // Run the same cleanup on success and on a throwing copy.
                hold_operand(owner);
                if (!async) {
                    ir.CreateCall(module.getOrInsertFunction("std.detail.native.coroutine_begin_transfer", ir.getVoidTy(), ptr), {owner});
                    pending_references.back().manual_transfer = true;
                }
                read_record_result(signature.return_type, owner, entry.getArg(1), operation);
                abandon_operands();
                ir.CreateRetVoid();
                return;
            }
            result = read_record_result(signature.return_type, owner, nullptr, operation);
        } else if (reads_value && !entry.getReturnType()->isVoidTy()) {
            auto* slot = ir.CreateCall(module.getOrInsertFunction("std.detail.native.payload", ptr, ptr), {owner});
            result = ir.CreateLoad(entry.getReturnType(), slot);
            if (method == "next") ir.CreateStore(ir.getInt64(0), slot);
            else if (owns_handle(signature.return_type)) ir.CreateCall(module.getOrInsertFunction("std.detail.native.retain", ir.getVoidTy(), ptr), {result});
        }
        if (!borrowed || pin) ir.CreateCall(module.getOrInsertFunction("std.detail.native.release", ir.getVoidTy(), ptr), {owner});
        if (result) ir.CreateRet(result);
        else ir.CreateRetVoid();
    }

    using emit_async_body = llvm::function_ref<llvm::Value*(llvm::Function*, llvm::Function*)>;

    static void lower_resumable(llvm::Function& entry, const compilation_context& compilation, symbol_id id, bool optimized, llvm::Function* prepared, emit_async_body emit) {
        auto& module = *entry.getParent();
        auto& context = module.getContext();
        const auto& signature = std::get<function_symbol>(compilation[id].value);
        const bool manual = compilation.function_syntax(id).yielding;
        const bool asynchronous = compilation.function_syntax(id).asynchronous;
        const auto element = compilation.declarations.generator_element(signature.return_type);
        const bool generator = element != type_symbol::error;
        const auto result = compilation.declarations.body_result(signature.return_type);
        const auto& language = compilation.files[id.file_index].syntax.language;
        const auto parameters = compilation.runtime_parameters(id);
        llvm::IRBuilder<> start(llvm::BasicBlock::Create(context, "entry", &entry));
        auto* ptr = start.getPtrTy();
        auto* word = start.getIntPtrTy(module.getDataLayout());
        auto* i32 = start.getInt32Ty();
        auto* unit = start.getVoidTy();
        if (!signature.is_noexcept()) start.CreateStore(start.getInt32(0), entry.getArg(parameters.size()));
        // No frame owns the captured arguments until both allocations succeed.
        auto check_storage = [&](llvm::Value* storage) {
            if (!compilation.allocation_error) return storage;
            auto* failed = llvm::BasicBlock::Create(context, "allocation.failed", &entry);
            auto* ready = llvm::BasicBlock::Create(context, "allocated", &entry);
            start.CreateCondBr(start.CreateIsNull(storage), failed, ready);
            start.SetInsertPoint(failed);
            for (std::size_t i = parameters.size(); i-- > 0;) {
                const auto& parameter = std::get<parameter_symbol>(compilation[parameters[i]].value);
                if (owns_handle(parameter.type) && !parameter.borrowed_handle() && !parameter.by_address())
                    start.CreateCall(module.getOrInsertFunction("std.detail.native.release", unit, ptr), {entry.getArg(i)});
            }
            start.CreateStore(start.getInt32(exception_code(compilation, { *compilation.allocation_error, 0 })), entry.getArg(parameters.size()));
            start.CreateRet(llvm::ConstantPointerNull::get(ptr));
            start.SetInsertPoint(ready);
            return storage;
        };
        if (entry.getName().starts_with("std.concurrency.async.sleep_nanoseconds$private") && compilation.module(id.file_index) == "$std") {
            start.CreateRet(check_storage(start.CreateCall(module.getOrInsertFunction("std.detail.native.async_sleep", ptr, start.getInt64Ty()), {entry.getArg(0)})));
            return;
        }
        if (compilation.module(id.file_index) == "$std" && entry.getName().starts_with("std.concurrency.async.new_signal$private")) {
            start.CreateRet(check_storage(start.CreateCall(module.getOrInsertFunction("std.detail.native.async_new_signal", ptr))));
            return;
        }
        if (compilation.module(id.file_index) == "$std" && entry.getName() == "std.concurrency.async.yield_now") {
            start.CreateRet(check_storage(start.CreateCall(module.getOrInsertFunction("std.detail.native.async_yield_now", ptr))));
            return;
        }

        // Keep the public return type a shared handle. Lower the body with
        // the original result type so returns and exception cleanup retain
        // exactly the same ownership rules as their synchronous equivalents.
        const auto value_type = generator ? element : result;
        const bool record = is_struct_type(value_type);
        auto* storage_type = record ? unit : llvm_type(context, result, compilation);
        auto* payload_type = llvm_type(context, value_type, compilation);
        if (!record && !payload_type->isVoidTy() && module.getDataLayout().getTypeAllocSize(payload_type) > sizeof(std::uint64_t))
            throw source_error(id.file_index, compilation[id].name_span, language(manual ? msg::yield_signature : msg::async_signature));
        auto arguments = entry.getFunctionType()->params();
        llvm::SmallVector<llvm::Type*> body_parameters(arguments.begin(), arguments.end());
        if (record) body_parameters.insert(body_parameters.begin() + parameters.size(), ptr);
        auto* type = llvm::FunctionType::get(storage_type, body_parameters, false);
        auto* code = prepared ? prepared : llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage, ".async.body", module);
        if (record && !generator) code->addFnAttr("jvav.indirect_result");
        auto* resume_type = llvm::FunctionType::get(unit, {ptr}, false);
        auto* resume = llvm::Function::Create(resume_type, llvm::GlobalValue::InternalLinkage, entry.getName() + ".resume", module);
        llvm::Value* destroy = prepared ? nullptr : emit(code, resume);
        const bool eager = optimized && asynchronous && !manual && !generator;
        if (prepared) expose_ready_factories(*code);
        if (eager) fold_ready_awaits(*code);
        const bool immediate = eager && can_complete_inline(*code);
        if (!prepared && eager && !immediate && !destroy && !compilation.allocation_error &&
            llvm::any_of(llvm::instructions(*code), [](auto& op) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                return call && call->getCalledFunction() && call->getCalledFunction()->getName() == ".jvav.await";
            })) {
            // File-local lowering cannot see the ready metadata on imports or
            // later declarations. Keep a direct reference to the raw body so
            // the linker brings its private dependencies along with it.
            resume->eraseFromParent();
            auto* stub = start.CreateRet(code);
            stub->setMetadata("jvav.pending", llvm::MDNode::get(context, {
                llvm::ConstantAsMetadata::get(start.getInt64(id.file_index)), llvm::ConstantAsMetadata::get(start.getInt64(id.index))}));
            return;
        }
        if (!destroy) destroy = llvm::ConstantPointerNull::get(ptr);
        frame_layout layout{module.getDataLayout()};
        std::uint64_t record_bytes = 0;
        std::uint64_t record_alignment = 1;
        if (record) {
            const auto shape = compilation.declarations.layout_of(value_type);
            record_bytes = std::max<std::uint64_t>(shape.size, layout.layout.getTypeAllocSize(payload_type).getFixedValue());
            record_alignment = std::max<std::uint64_t>(shape.alignment, layout.layout.getABITypeAlign(payload_type).value());
        }
        const auto create_task = [&](llvm::Value* copy) {
            if (record) {
                auto* bytes = llvm::ConstantInt::get(word, record_bytes);
                auto* alignment = llvm::ConstantInt::get(word, record_alignment);
                if (manual) return start.CreateCall(module.getOrInsertFunction("std.detail.native.coroutine_create_record", ptr, word, word, ptr, ptr), {bytes, alignment, destroy, copy});
                const auto* name = immediate ? "std.detail.native.async_create_ready_record" : "std.detail.native.async_create_record";
                return start.CreateCall(module.getOrInsertFunction(name, ptr, word, word, ptr), {bytes, alignment, destroy});
            }
            auto* owned = start.getInt32(owns_handle(value_type));
            if (manual) return start.CreateCall(module.getOrInsertFunction("std.detail.native.coroutine_create", ptr, i32, ptr), {owned, copy});
            const auto* name = immediate ? "std.detail.native.async_create_ready" : "std.detail.native.async_create";
            return start.CreateCall(module.getOrInsertFunction(name, ptr, i32), {owned});
        };

        // A small direct record is copied into local storage. For handles
        // the task's ownership can transfer to the local result. Keep the
        // shared owner for records with observable copy or drop behavior.
        const bool direct_result = !record || (record_bytes && record_bytes <= 64 && record_alignment <= 64 && !compilation.declarations.indirect_result(value_type));
        if (eager && direct_result && !compilation.allocation_error) {
            auto* direct = immediate ? code : nullptr;
            if (!direct && prepared && !record) {
                direct = join_body(*code, parameters.size());
                if (direct) {
                    direct->setName(entry.getName() + ".ready_inputs");
                    entry.addFnAttr("jvav.join_body");
                }
            }
            if (direct) {
                const bool array_input = llvm::any_of(parameters, [&](auto parameter) {
                    const auto& input = std::get<parameter_symbol>(compilation[parameter].value);
                    return !input.by_address() && is_array_type(input.type);
                });
                entry.setMetadata("jvav.ready", llvm::MDNode::get(context, {
                    llvm::ValueAsMetadata::get(direct), llvm::ConstantAsMetadata::get(start.getInt1(!signature.is_noexcept())),
                    llvm::ConstantAsMetadata::get(start.getInt32(record_bytes)), llvm::ConstantAsMetadata::get(start.getInt32(record_alignment)),
                    llvm::ConstantAsMetadata::get(start.getInt1(array_input)), llvm::ConstantAsMetadata::get(start.getInt1(!record && owns_handle(value_type)))}));
            }
        }
        if (immediate) {
            // Only the caller can observe this handle, after the body has
            // written the result or exception. No resumption can race it.
            resume->eraseFromParent();
            code->setName(entry.getName() + ".immediate");
            auto* task = check_storage(create_task(nullptr));
            auto payload = module.getOrInsertFunction("std.detail.native.payload", ptr, ptr);
            llvm::SmallVector<llvm::Value*> args;
            for (std::size_t i = 0; i < parameters.size(); ++i) args.push_back(entry.getArg(i));
            if (record) args.push_back(start.CreateLoad(ptr, start.CreateCall(payload, {task})));
            if (!signature.is_noexcept()) args.push_back(start.CreateCall(module.getOrInsertFunction("std.detail.native.async_error", ptr, ptr), {task}));
            auto* value = start.CreateCall(code, args);
            if (!storage_type->isVoidTy()) start.CreateStore(value, start.CreateCall(payload, {task}));
            start.CreateRet(task);
            return;
        }

        const bool local_candidate = optimized && manual && !asynchronous && !record &&
            !owns_handle(value_type) && signature.is_noexcept() && is_scalar_coroutine(*code);
        spill_values(*code);

        auto* frame = resume->getArg(0);
        llvm::IRBuilder<> dispatch(llvm::BasicBlock::Create(context, "dispatch", resume));
        auto storage = module.getOrInsertFunction("std.detail.native.async_storage", ptr, ptr);
        auto* base = dispatch.CreateCall(storage, {frame});
        auto* output = dispatch.CreateCall(module.getOrInsertFunction("std.detail.native.async_output", ptr, ptr), {frame});
        llvm::SmallVector<std::uint64_t> inputs;
        for (auto& arg : code->args()) {
            if (record && arg.getArgNo() == parameters.size()) {
                auto* payload = dispatch.CreateCall(module.getOrInsertFunction("std.detail.native.payload", ptr, ptr), {output});
                arg.replaceAllUsesWith(dispatch.CreateLoad(ptr, payload));
                continue;
            }
            if (arg.getArgNo() >= parameters.size()) {
                arg.replaceAllUsesWith(dispatch.CreateCall(module.getOrInsertFunction(manual ? "std.detail.native.coroutine_error" : "std.detail.native.async_error", ptr, ptr), {output}));
                continue;
            }
            const auto offset = layout.reserve(arg.getType(), layout.layout.getABITypeAlign(arg.getType()));
            inputs.push_back(offset);
            auto* address = dispatch.CreateConstGEP1_64(dispatch.getInt8Ty(), base, offset);
            arg.replaceAllUsesWith(dispatch.CreateLoad(arg.getType(), address));
        }
        llvm::SmallVector<llvm::AllocaInst*> slots;
        llvm::SmallVector<llvm::ReturnInst*> exits;
        llvm::SmallVector<llvm::CallInst*> suspensions;
        for (auto& op : llvm::instructions(*code)) {
            if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&op)) slots.push_back(slot);
            if (auto* exit = llvm::dyn_cast<llvm::ReturnInst>(&op)) exits.push_back(exit);
            if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op); call && call->getCalledFunction() &&
                ((manual && call->getCalledFunction()->getName().starts_with(".jvav.yield")) ||
                 (asynchronous && call->getCalledFunction()->getName() == ".jvav.await"))) suspensions.push_back(call);
        }
        for (auto* slot : slots) {
            if (slot->isArrayAllocation()) throw source_error(id.file_index, compilation[id].name_span, language(msg::async_frame));
            const auto offset = layout.reserve(slot->getAllocatedType(), slot->getAlign());
            slot->replaceAllUsesWith(dispatch.CreateConstGEP1_64(dispatch.getInt8Ty(), base, offset));
            slot->eraseFromParent();
        }
        auto* first = &code->getEntryBlock();
        resume->splice(resume->end(), code);
        code->eraseFromParent();
        auto* invalid = llvm::BasicBlock::Create(context, "invalid", resume);
        llvm::IRBuilder<>(invalid).CreateUnreachable();
        llvm::Value* closing = nullptr;
        if (manual) closing = dispatch.CreateIsNotNull(dispatch.CreateCall(module.getOrInsertFunction("std.detail.native.coroutine_closing", i32, ptr), {output}));
        auto* states = dispatch.CreateSwitch(dispatch.CreateLoad(i32, base), invalid, suspensions.size() + 1);
        auto finish = module.getOrInsertFunction(manual ? "std.detail.native.coroutine_finish" : "std.detail.native.async_finish", unit, ptr);
        if (manual) {
            // Before the first resume the parameter slots have not been
            // initialized. Only the captured arguments need to be dropped.
            auto* initial = llvm::BasicBlock::Create(context, "initial", resume);
            auto* discard = llvm::BasicBlock::Create(context, "discard", resume);
            states->addCase(dispatch.getInt32(0), initial);
            llvm::IRBuilder<>(initial).CreateCondBr(closing, discard, first);
            llvm::IRBuilder<> drop(discard);
            for (std::size_t i = inputs.size(); i-- > 0;) {
                if (!owns_handle(std::get<parameter_symbol>(compilation[parameters[i]].value).type)) continue;
                auto* slot = drop.CreateConstGEP1_64(drop.getInt8Ty(), base, inputs[i]);
                drop.CreateCall(module.getOrInsertFunction("std.detail.native.release", unit, ptr), {drop.CreateLoad(ptr, slot)});
            }
            drop.CreateCall(finish, {frame});
            drop.CreateRetVoid();
        } else states->addCase(dispatch.getInt32(0), first);
        auto* paused = llvm::BasicBlock::Create(context, "paused", resume);
        llvm::IRBuilder<>(paused).CreateRetVoid();
        for (auto* marker : suspensions) {
            auto* branch = marker->getParent()->getTerminator();
            auto* next = branch->getSuccessor(0);
            llvm::IRBuilder<> ir(marker);
            auto* index = ir.getInt32(states->getNumCases());
            ir.CreateStore(index, base);
            if (marker->getCalledFunction()->getName().starts_with(".jvav.yield")) {
                if (generator && !record) {
                    auto* slot = ir.CreateCall(module.getOrInsertFunction("std.detail.native.payload", ptr, ptr), {output});
                    ir.CreateStore(marker->getArgOperand(0), slot);
                }
                // The emitter built cleanup in the exact lexical scope of
                // this yield. Select it only when closing a suspended frame.
                auto* route = llvm::BasicBlock::Create(context, "continue", resume);
                states->addCase(index, route);
                llvm::IRBuilder<>(route).CreateCondBr(closing, next, branch->getSuccessor(1));
                if (asynchronous) ir.CreateCall(module.getOrInsertFunction("std.detail.native.coroutine_publish", unit, ptr), {frame});
                ir.CreateBr(paused);
                auto* placeholder = marker->getCalledFunction();
                branch->eraseFromParent();
                marker->eraseFromParent();
                placeholder->eraseFromParent();
                continue;
            }
            states->addCase(index, next);
            auto* wait = ir.CreateCall(module.getOrInsertFunction("std.detail.native.async_wait", i32, ptr, ptr), {frame, marker->getArgOperand(0)});
            ir.CreateCondBr(ir.CreateIsNull(wait), next, paused);
            branch->eraseFromParent();
            marker->eraseFromParent();
        }
        for (auto* exit : exits) {
            llvm::IRBuilder<> ir(exit);
            if (auto* value = exit->getReturnValue()) {
                auto* slot = ir.CreateCall(module.getOrInsertFunction("std.detail.native.payload", ptr, ptr), {output});
                ir.CreateStore(value, slot);
            }
            ir.CreateCall(finish, {frame});
            ir.CreateRetVoid();
            exit->eraseFromParent();
        }

        llvm::Value* copy = llvm::ConstantPointerNull::get(ptr);
        if (generator) {
            // A traversal owns its own copies of the arguments. Never copy
            // an active frame, which can contain addresses into itself.
            auto* factory = llvm::Function::Create(llvm::FunctionType::get(ptr, {ptr}, false), llvm::GlobalValue::InternalLinkage, entry.getName() + ".iterator", module);
            llvm::IRBuilder<> clone(llvm::BasicBlock::Create(context, "entry", factory));
            auto* source = clone.CreateCall(storage, {factory->getArg(0)});
            llvm::SmallVector<llvm::Value*> args;
            for (std::size_t i = 0; i < inputs.size(); ++i) {
                auto* address = clone.CreateConstGEP1_64(clone.getInt8Ty(), source, inputs[i]);
                auto* value = clone.CreateLoad(entry.getArg(i)->getType(), address);
                if (owns_handle(std::get<parameter_symbol>(compilation[parameters[i]].value).type))
                    clone.CreateCall(module.getOrInsertFunction("std.detail.native.retain", unit, ptr), {value});
                args.push_back(value);
            }
            if (!signature.is_noexcept()) args.push_back(clone.CreateAlloca(i32));
            clone.CreateRet(clone.CreateCall(&entry, args));
            copy = factory;
        }
        if (local_candidate && layout.bytes <= 1024 && inputs.size() == entry.arg_size()) {
            llvm::SmallVector<llvm::Metadata*> frame_info{
                llvm::ValueAsMetadata::get(resume), llvm::ConstantAsMetadata::get(start.getInt1(generator)),
                llvm::ConstantAsMetadata::get(start.getInt64(layout.bytes)), llvm::ConstantAsMetadata::get(start.getInt64(layout.alignment.value()))
            };
            for (const auto offset : inputs) frame_info.push_back(llvm::ConstantAsMetadata::get(start.getInt64(offset)));
            entry.setMetadata("jvav.scalar_frame", llvm::MDNode::get(context, frame_info));
        }
        auto* task = check_storage(create_task(copy));
        auto allocate = module.getOrInsertFunction(manual ? "std.detail.native.coroutine_start" : "std.detail.native.async_start", ptr, ptr, ptr, word, word);
        auto* allocation = start.CreateCall(allocate, {task, resume, llvm::ConstantInt::get(word, layout.bytes), llvm::ConstantInt::get(word, layout.alignment.value())});
        check_storage(allocation);
        auto* data = start.CreateCall(storage, {allocation});
        start.CreateStore(start.getInt32(0), data);
        for (std::size_t i = 0; i < inputs.size(); ++i)
            start.CreateStore(entry.getArg(i), start.CreateConstGEP1_64(start.getInt8Ty(), data, inputs[i]));
        // Async calls start eagerly. Manual frames keep their captured
        // arguments until their first resume or destruction.
        if (!manual) start.CreateCall(resume, {allocation});
        start.CreateRet(task);
    }

    void emit_resumable(llvm::Function& entry, const compilation_context& compilation, symbol_id id, function_body body, const control_flow_graph& graph, const addresses& globals, const native_assembly& assembly, debug_info* debug, bool optimized) {
        lower_resumable(entry, compilation, id, optimized && !debug, nullptr, [&](llvm::Function* code, llvm::Function* resume) -> llvm::Value* {
            const auto& signature = std::get<function_symbol>(compilation[id].value);
            const auto element = compilation.declarations.generator_element(signature.return_type);
            const bool generator = element != type_symbol::error;
            const auto value_type = generator ? element : compilation.declarations.body_result(signature.return_type);
            const auto parameters = compilation.runtime_parameters(id);
            if (debug) {
                debug->begin_function(*resume, id, parameters, graph);
                // The emitter uses its current function's scope for synthetic branches.
                code->setSubprogram(resume->getSubprogram());
            }
            function_emitter emitter(*code, compilation, body, globals, assembly, debug);
            if (generator && is_struct_type(value_type)) emitter.yield_slot = code->getArg(parameters.size());
            emitter.emit(graph, parameters);
            if (is_struct_type(value_type) && compilation.declarations.needs_drop(value_type)) return emitter.element_operation(value_type, false);
            return nullptr;
        });
    }

    static llvm::ReturnInst* pending_body(llvm::Function* fn) {
        if (!fn || fn->isDeclaration()) return nullptr;
        auto* ret = llvm::dyn_cast<llvm::ReturnInst>(fn->getEntryBlock().getTerminator());
        return ret && ret->getMetadata("jvav.pending") ? ret : nullptr;
    }

    // Resolve direct calls in postorder. A back edge still awaiting a task
    // without proven readiness retains its normal suspension and shared frame.
    static void finish_async_bodies(llvm::Module& module, const compilation_context& compilation) {
        llvm::SmallVector<llvm::Function*> roots;
        for (auto& fn : module) if (pending_body(&fn)) roots.push_back(&fn);
        llvm::SmallPtrSet<llvm::Function*, 16> visited;
        llvm::SmallVector<std::pair<llvm::Function*, bool>> work;
        for (auto* root : roots) {
            work.emplace_back(root, false);
            while (!work.empty()) {
                auto [entry, finish] = work.pop_back_val();
                if (!finish && !visited.insert(entry).second) continue;
                auto* stub = pending_body(entry);
                auto* body = llvm::cast<llvm::Function>(stub->getReturnValue());
                if (!finish) {
                    work.emplace_back(entry, true);
                    for (auto& op : llvm::instructions(body)) {
                        auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                        auto* target = call ? call->getCalledFunction() : nullptr;
                        if (!target || target->isDeclaration()) continue;
                        if (pending_body(target)) work.emplace_back(target, false);
                        else if (target->getReturnType()->isPointerTy() && target->getInstructionCount() <= 96) {
                            // An ordinary factory may just forward to a collector.
                            for (auto& block : *target) {
                                auto* ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
                                auto* inner = ret ? llvm::dyn_cast_or_null<llvm::CallInst>(ret->getReturnValue()) : nullptr;
                                if (inner && pending_body(inner->getCalledFunction())) work.emplace_back(inner->getCalledFunction(), false);
                            }
                        }
                    }
                    continue;
                }
                auto* tag = stub->getMetadata("jvav.pending");
                auto index = [&](unsigned n) { return static_cast<std::size_t>(llvm::mdconst::extract<llvm::ConstantInt>(tag->getOperand(n))->getZExtValue()); };
                const symbol_id id{index(0), index(1)};
                entry->getEntryBlock().eraseFromParent();
                lower_resumable(*entry, compilation, id, true, body, nullptr);
            }
        }
    }

    // Ordinary synchronous consumers may live in other files. Once the
    // per-file modules are linked their callees are available for inspection.
    void fold_ready_results(llvm::Module& module, const compilation_context& compilation) {
        finish_async_bodies(module, compilation);
        llvm::SmallSetVector<llvm::Function*, 16> callers;
        for (auto& fn : module) {
            if (!fn.getMetadata("jvav.ready")) continue;
            for (auto* user : fn.users())
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(user); call && call->getCalledFunction() == &fn)
                    callers.insert(call->getFunction());
        }
        for (auto* fn : callers) fold_ready_awaits(*fn);
        for (auto& fn : module) {
            if (fn.getMetadata("jvav.ready")) fn.setMetadata("jvav.ready", nullptr);
            if (fn.hasFnAttribute("jvav.completion")) fn.removeFnAttr("jvav.completion");
            if (fn.hasFnAttribute("jvav.when_any")) fn.removeFnAttr("jvav.when_any");
            if (fn.hasFnAttribute("jvav.wait_all")) fn.removeFnAttr("jvav.wait_all");
            if (fn.hasFnAttribute("jvav.join_body")) fn.removeFnAttr("jvav.join_body");
        }
    }
}
