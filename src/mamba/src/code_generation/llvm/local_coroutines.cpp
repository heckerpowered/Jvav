#include "async.h"

#include <llvm/ADT/SetVector.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/InstIterator.h>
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
                const auto name = call->getCalledFunction()->getName();
                llvm::IRBuilder<> ir(call);
                if (name == "std.detail.native.async_storage" || name == "std.detail.native.async_output") call->replaceAllUsesWith(frame);
                else if (name == "std.detail.native.coroutine_closing") call->replaceAllUsesWith(ir.getInt32(0));
                else if (name == "std.detail.native.payload") call->replaceAllUsesWith(ir.CreateConstGEP1_64(ir.getInt8Ty(), frame, info.bytes));
                else if (name == "std.detail.native.coroutine_finish") ir.CreateStore(ir.getInt32(completed), frame);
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
            if (name == "std.detail.native.retain" || name == "std.detail.native.release") return "count";
            const auto attr = target->getFnAttribute("jvav.cursor");
            return attr.isValid() ? attr.getValueAsString() : llvm::StringRef{};
        }

        // Even one indirect use (including a merge with another owner) makes
        // the cursor's identity observable. Decide before replacing any use.
        bool local_uses(llvm::CallInst& handle, bool factory, bool generator) {
            for (auto* user : handle.users()) {
                auto* use = llvm::dyn_cast<llvm::CallInst>(user);
                if (!use || use->arg_size() != 1 || use->getArgOperand(0) != &handle || use->hasOperandBundles()) return false;
                const auto op = method(*use);
                if (op == "count" && use->getType()->isVoidTy()) continue;
                if (!factory && (op == "close" || op == "running" || op == "suspended")) continue;
                if (factory) {
                    if (op != "iterator" || !local_uses(*use, false, true)) return false;
                } else if (generator) {
                    if (op != "has_next" && op != "next") return false;
                } else if (op != "resume" && op != "result" && op != "done") return false;
            }
            return true;
        }

        void require_state(llvm::Value* invalid, llvm::CallInst& op) {
            auto* fail = llvm::SplitBlockAndInsertIfThen(invalid, &op, true);
            llvm::IRBuilder<>(fail).CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
        }

        void lower_cursor(llvm::CallInst& init, llvm::CallInst& cursor, const frame_info& info, llvm::Function& step) {
            llvm::IRBuilder<> setup(&*init.getFunction()->getEntryBlock().getFirstInsertionPt());
            auto* frame = setup.CreateAlloca(setup.getInt8Ty(), setup.getInt64(info.bytes + 8), "local.frame");
            frame->setAlignment(info.alignment);
            auto* buffered = info.generator ? setup.CreateAlloca(setup.getInt1Ty(), nullptr, "buffered") : nullptr;
            llvm::IRBuilder<> start(&cursor);
            start.CreateStore(start.getInt32(0), frame);
            if (buffered) start.CreateStore(start.getFalse(), buffered);
            for (unsigned i = 0; i < info.offsets.size(); ++i)
                start.CreateStore(init.getArgOperand(i), start.CreateConstGEP1_64(start.getInt8Ty(), frame, info.offsets[i]));

            for (auto* user : llvm::make_early_inc_range(cursor.users())) {
                auto* call = llvm::cast<llvm::CallInst>(user);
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
            cursor.eraseFromParent();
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

            llvm::SmallVector<llvm::CallInst*> factories;
            for (auto& op : llvm::instructions(fn))
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op); call && call->getCalledFunction() && call->getCalledFunction()->getMetadata("jvav.scalar_frame"))
                    factories.push_back(call);

            unsigned remaining = 4096;
            for (auto* init : factories) {
                auto* target = init->getCalledFunction();
                const frame_info info(*target->getMetadata("jvav.scalar_frame"));
                if (init->hasOperandBundles() || !local_uses(*init, info.generator, info.generator)) continue;
                llvm::SmallVector<llvm::CallInst*> cursors;
                if (info.generator) {
                    for (auto* user : init->users()) {
                        auto* call = llvm::cast<llvm::CallInst>(user);
                        if (method(*call) == "iterator") cursors.push_back(call);
                    }
                } else cursors.push_back(init);
                const auto bytes = cursors.size() * (info.bytes + 16);
                if (bytes > remaining) continue;
                auto& step = copies[info.resume];
                if (!step) step = local_resume(info);
                if (!step) continue;
                remaining -= bytes;
                for (auto* cursor : cursors) lower_cursor(*init, *cursor, info, *step);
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

