#include "exception_abi.h"

#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>

namespace mamba::codegen {
    namespace {
        // Restrict the result to two scalar registers. The ordinary result
        // destination, if any, is already explicit for indirect Jvav results.
        bool eligible(llvm::Function& fn) {
            auto* type = fn.getReturnType();
            if (!type->isVoidTy() && !type->isPointerTy() && !type->isFloatTy() && !type->isDoubleTy() &&
                !(type->isIntegerTy() && type->getIntegerBitWidth() <= 64)) return false;
            if (fn.isDeclaration() || fn.isVarArg() || fn.hasDLLExportStorageClass() || fn.getMetadata("jvav.export") || fn.arg_empty() ||
                !fn.getArg(fn.arg_size() - 1)->getType()->isPointerTy()) return false;
            return llvm::all_of(fn.uses(), [&](const llvm::Use& use) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(use.getUser());
                return call && call->isCallee(&use) && call->getFunctionType() == fn.getFunctionType() &&
                    !call->isMustTailCall() && !call->hasOperandBundles();
            });
        }

        // Preserve parameter attributes (including ABI extension attributes),
        // but the scalar return attributes no longer describe the aggregate.
        llvm::AttributeList attributes(llvm::AttributeList attrs, llvm::LLVMContext& context, unsigned count) {
            llvm::SmallVector<llvm::AttributeSet> params;
            for (unsigned i = 0; i < count; ++i) params.push_back(attrs.getParamAttrs(i));
            return llvm::AttributeList::get(context, attrs.getFnAttrs(), {}, params);
        }

        void lower(llvm::Function& fn) {
            auto& context = fn.getContext();
            const unsigned count = fn.arg_size() - 1;
            llvm::Type* status = llvm::Type::getInt32Ty(context);
            const bool unit = fn.getReturnType()->isVoidTy();
            llvm::Type* result = unit ? status : llvm::StructType::get(context, {fn.getReturnType(), status});
            auto* type = llvm::FunctionType::get(result, fn.getFunctionType()->params().drop_back(), false);
            auto* physical = llvm::Function::Create(type, fn.getLinkage(), "", fn.getParent());
            physical->takeName(&fn);
            physical->copyAttributesFrom(&fn);
            physical->setAttributes(attributes(fn.getAttributes(), context, count));
            physical->copyMetadata(&fn, 0);
            fn.clearMetadata();
            physical->splice(physical->begin(), &fn);
            for (unsigned i = 0; i < count; ++i) {
                physical->getArg(i)->takeName(fn.getArg(i));
                fn.getArg(i)->replaceAllUsesWith(physical->getArg(i));
            }
            llvm::IRBuilder<> start(&physical->getEntryBlock(), physical->getEntryBlock().begin());
            auto* slot = start.CreateAlloca(status, nullptr, "status");
            fn.getArg(count)->replaceAllUsesWith(slot);
            for (auto& block : *physical) {
                auto* ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
                if (!ret) continue;
                llvm::IRBuilder<> ir(ret);
                auto* code = ir.CreateLoad(status, slot);
                if (unit) ir.CreateRet(code);
                else {
                    auto* pair = ir.CreateInsertValue(llvm::PoisonValue::get(result), ret->getReturnValue(), 0);
                    ir.CreateRet(ir.CreateInsertValue(pair, code, 1));
                }
                ret->eraseFromParent();
            }
            // Keep the caller's local status flow intact for handlers, temporary
            // cleanup and try?. LLVM can promote the local slot after rewriting.
            while (!fn.use_empty()) {
                auto* call = llvm::cast<llvm::CallInst>(fn.user_back());
                llvm::IRBuilder<> ir(call);
                llvm::SmallVector<llvm::Value*> args;
                for (unsigned i = 0; i < count; ++i) args.push_back(call->getArgOperand(i));
                auto* value = ir.CreateCall(physical, args);
                value->setCallingConv(call->getCallingConv());
                value->setAttributes(attributes(call->getAttributes(), context, count));
                value->setDebugLoc(call->getDebugLoc());
                ir.CreateStore(unit ? value : ir.CreateExtractValue(value, 1), call->getArgOperand(count));
                if (!unit && !call->use_empty()) call->replaceAllUsesWith(ir.CreateExtractValue(value, 0));
                call->eraseFromParent();
            }
            fn.eraseFromParent();
            if (llvm::isAllocaPromotable(slot)) {
                llvm::DominatorTree tree(*physical);
                llvm::PromoteMemToReg({slot}, tree);
            }
        }
    }

    void lower_exception_abi(llvm::Module& module) {
        const auto arch = module.getTargetTriple().getArch();
        for (auto& fn : llvm::make_early_inc_range(module)) {
            if (!fn.hasFnAttribute("jvav.exception_out")) continue;
            fn.removeFnAttr("jvav.exception_out");
            if ((arch == llvm::Triple::x86_64 || arch == llvm::Triple::aarch64) && eligible(fn)) lower(fn);
        }
    }
}
