#include "exception_abi.h"

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Analysis/SimplifyQuery.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>

namespace mamba::codegen {
    namespace {
        // Null is a valid empty string or array. Use the next optional
        // layer's marker, even when the successful result is itself absent.
        unsigned absence_depth(type_symbol payload) {
            if (is_class_type(payload)) return 0;
            unsigned depth = 1;
            while (is_optional(payload)) {
                ++depth;
                payload = element_type(payload);
            }
            return depth;
        }

        llvm::Constant* marker(llvm::Module& module, unsigned depth) {
            auto& context = module.getContext();
            if (!depth) return llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(context));
            const auto name = ".jvav.none." + std::to_string(depth);
            if (auto* global = module.getNamedGlobal(name)) return global;
            // Share the address across translation units. A zero header
            // makes ordinary retain and release operations harmless.
            auto* word = llvm::Type::getInt32Ty(context);
            return new llvm::GlobalVariable(module, word, true, llvm::GlobalValue::LinkOnceODRLinkage, llvm::ConstantInt::get(word, 0), name);
        }

        // Raw pointers can legitimately return null. Only discard the
        // status when every normal return independently excludes it.
        bool nonnull_results(llvm::Function& fn) {
            llvm::DominatorTree tree(fn);
            llvm::SmallVector<llvm::AllocaInst*> slots;
            for (auto& inst : fn.getEntryBlock()) {
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&inst);
                if (slot && slot->getAllocatedType()->isPointerTy() && llvm::isAllocaPromotable(slot)) slots.push_back(slot);
            }
            if (!slots.empty()) llvm::PromoteMemToReg(slots, tree);
            for (auto& block : fn) {
                const auto* ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
                if (!ret || ret->getMetadata("jvav.exception_exit")) continue;
                if (!llvm::isKnownNonZero(ret->getReturnValue(), llvm::SimplifyQuery(fn.getDataLayout(), &tree, nullptr, ret))) return false;
            }
            return true;
        }

        struct exception_niche {
            llvm::Constant* failure = nullptr;
            llvm::ConstantInt* code = nullptr;
        };

        // A plain throw initializes the payload to zero. A propagated throw can
        // also copy this field out of the function's own local exception slot.
        bool scalar_store(const llvm::StoreInst& store, const llvm::AllocaInst*& slot) {
            const auto* value = store.getValueOperand();
            if (!store.isSimple() || value->getType() != status_type(store.getContext())) return false;
            if (const auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(value)) {
                if (insert->getIndices().front() == 1) {
                    const auto* field = llvm::dyn_cast<llvm::ExtractValueInst>(insert->getInsertedValueOperand());
                    if (!field || field->getIndices().front() != 1) return false;
                    const auto* load = llvm::dyn_cast<llvm::LoadInst>(field->getAggregateOperand());
                    if (!load || !load->isSimple() || load->getType() != value->getType()) return false;
                    const auto* source = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
                    if (!source || (slot && slot != source)) return false;
                    slot = source;
                    return true;
                }
                value = insert->getAggregateOperand();
            }
            const auto* aggregate = llvm::dyn_cast<llvm::Constant>(value);
            const auto* payload = aggregate ? aggregate->getAggregateElement(1u) : nullptr;
            return payload && payload->isNullValue();
        }

        // Check all uses of the slot before treating a forwarded status as
        // code-only. A captured pointer, opaque call or payload keeps both words.
        bool scalar_status(llvm::Function& fn, const llvm::SmallPtrSetImpl<llvm::Function*>& known) {
            const llvm::AllocaInst* slot = nullptr;
            const auto* output = fn.getArg(fn.arg_size() - 1);
            for (const auto* user : output->users()) {
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                if (!store || store->getPointerOperand() != output || !scalar_store(*store, slot)) return false;
            }
            if (!slot) return true;
            if (!slot->isStaticAlloca() || slot->getAllocatedType() != status_type(fn.getContext())) return false;
            const auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(slot->getNextNode());
            if (!init || init->getPointerOperand() != slot || init->getValueOperand() != empty_status(fn.getContext())) return false;
            for (const auto& use : slot->uses()) {
                if (llvm::isa<llvm::LoadInst>(use.getUser())) continue;
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(use.getUser())) {
                    if (store->getPointerOperand() != slot || !scalar_store(*store, slot)) return false;
                    continue;
                }
                const auto* call = llvm::dyn_cast<llvm::CallInst>(use.getUser());
                if (!call || !call->isArgOperand(&use) || call->getArgOperandNo(&use) + 1 != call->arg_size()) return false;
                auto* callee = call->getCalledFunction();
                if (!callee || !known.contains(callee)) return false;
            }
            return true;
        }

        exception_niche niche_for(llvm::Function& fn) {
            const auto* info = fn.getMetadata("jvav.single_exception");
            if (!info || !fn.getReturnType()->isPointerTy()) return {};
            // The emitter clears the output on entry and writes the code
            // just before each exceptional return. If another lowering has
            // shared that slot, keep the ordinary status flow instead.
            const auto* output = fn.getArg(fn.arg_size() - 1);
            for (const auto* user : output->users()) {
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                if (!store || !store->isSimple() || store->getPointerOperand() != output) return {};
                const auto* value = llvm::dyn_cast<llvm::Constant>(store->getValueOperand());
                if (value && value->isNullValue()) continue;
                const auto* exit = llvm::dyn_cast<llvm::ReturnInst>(store->getParent()->getTerminator());
                if (!exit || !exit->getMetadata("jvav.exception_exit")) return {};
            }
            unsigned depth = 0;
            if (info->getNumOperands() == 2)
                depth = llvm::mdconst::extract<llvm::ConstantInt>(info->getOperand(1))->getZExtValue();
            else if (!nonnull_results(fn)) return {};
            return { marker(*fn.getParent(), depth), llvm::mdconst::extract<llvm::ConstantInt>(info->getOperand(0)) };
        }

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

        void lower(llvm::Function& fn, exception_niche niche, bool scalar, llvm::ConstantInt* single) {
            auto& context = fn.getContext();
            const unsigned count = fn.arg_size() - 1;
            llvm::Type* status = status_type(context);
            if (scalar) status = single ? llvm::Type::getInt1Ty(context) : llvm::Type::getInt32Ty(context);
            const bool unit = fn.getReturnType()->isVoidTy();
            llvm::Type* result = niche.failure ? fn.getReturnType() : unit ? status : llvm::StructType::get(context, {fn.getReturnType(), status});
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
            auto* output = fn.getArg(count);
            llvm::AllocaInst* slot = nullptr;
            if (niche.failure) {
                while (!output->use_empty()) llvm::cast<llvm::StoreInst>(output->user_back())->eraseFromParent();
            } else {
                llvm::IRBuilder<> start(&physical->getEntryBlock(), physical->getEntryBlock().begin());
                slot = start.CreateAlloca(status_type(context), nullptr, "status");
                output->replaceAllUsesWith(slot);
            }
            for (auto& block : *physical) {
                auto* ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
                if (!ret) continue;
                if (niche.failure) {
                    if (ret->getMetadata("jvav.exception_exit")) {
                        ret->setOperand(0, niche.failure);
                        ret->setMetadata("jvav.exception_exit", nullptr);
                    }
                    continue;
                }
                llvm::IRBuilder<> ir(ret);
                llvm::Value* code = ir.CreateLoad(status_type(context), slot);
                if (scalar) code = ir.CreateExtractValue(code, 0);
                if (single) code = ir.CreateIsNotNull(code);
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
                llvm::Value* code = value;
                if (niche.failure) code = ir.CreateSelect(ir.CreateICmpEQ(value, niche.failure), niche.code, ir.getInt32(0));
                else if (!unit) code = ir.CreateExtractValue(value, 1);
                if (single && !niche.failure) code = ir.CreateSelect(code, single, ir.getInt32(0));
                if (scalar) code = make_status(ir, code);
                ir.CreateStore(code, call->getArgOperand(count));
                if (!unit && !call->use_empty()) call->replaceAllUsesWith(niche.failure ? value : ir.CreateExtractValue(value, 0));
                call->eraseFromParent();
            }
            fn.eraseFromParent();
            if (slot && llvm::isAllocaPromotable(slot)) {
                llvm::DominatorTree tree(*physical);
                llvm::PromoteMemToReg({slot}, tree);
            }
        }
    }

    llvm::Constant* absent_handle(llvm::Module& module, type_symbol payload) {
        return marker(module, absence_depth(payload));
    }

    void mark_single_exception(llvm::Function& function, type_symbol result, std::int32_t code) {
        // Preserve the source-level distinction until all callers are
        // linked. At that point LLVM sees only opaque pointers.
        llvm::IRBuilder<> ir(function.getContext());
        llvm::SmallVector<llvm::Metadata*> facts{ llvm::ConstantAsMetadata::get(ir.getInt32(code)) };
        if (function.hasFnAttribute("jvav.reference_result") || owns_handle(result)) {
            const auto depth = function.hasFnAttribute("jvav.reference_result") ? 0 : absence_depth(result);
            facts.push_back(llvm::ConstantAsMetadata::get(ir.getInt32(depth)));
        } else if (!nullable_pointer(result)) return;
        function.setMetadata("jvav.single_exception", llvm::MDNode::get(function.getContext(), facts));
    }

    void lower_exception_abi(llvm::Module& module) {
        const auto arch = llvm::Triple(module.getTargetTriple()).getArch();
        llvm::SmallPtrSet<llvm::Function*, 32> scalar_functions;
        llvm::SmallVector<llvm::Function*> pending;
        if (arch == llvm::Triple::x86_64 || arch == llvm::Triple::aarch64) {
            for (auto& fn : module) {
                if (!fn.hasFnAttribute("jvav.exception_out") || !eligible(fn)) continue;
                if (scalar_status(fn, scalar_functions)) scalar_functions.insert(&fn);
                else pending.push_back(&fn);
            }
            // Stop when no more direct callers qualify. Unresolved cycles and
            // long propagation chains conservatively keep the full status.
            for (unsigned i = 0; i < 8 && !pending.empty(); ++i) {
                std::size_t count = 0;
                for (auto* fn : pending) {
                    if (scalar_status(*fn, scalar_functions)) scalar_functions.insert(fn);
                    else pending[count++] = fn;
                }
                if (count == pending.size()) break;
                pending.resize(count);
            }
        }
        for (auto& fn : llvm::make_early_inc_range(module)) {
            if (!fn.hasFnAttribute("jvav.exception_out")) continue;
            fn.removeFnAttr("jvav.exception_out");
            const bool candidate = (arch == llvm::Triple::x86_64 || arch == llvm::Triple::aarch64) && eligible(fn);
            const bool scalar = candidate && scalar_functions.contains(&fn);
            const bool rewrite = candidate && (scalar || fn.getReturnType()->isVoidTy());
            const auto niche = scalar ? niche_for(fn) : exception_niche{};
            llvm::ConstantInt* single = nullptr;
            unsigned code;
            auto only = fn.getFnAttribute("jvav.only_failure");
            // A debug site carries information even for a singleton set.
            if (scalar && only.isValid() && !module.getFunction(".jvav.debug.exception") && !only.getValueAsString().getAsInteger(10, code))
                single = llvm::ConstantInt::get(llvm::Type::getInt32Ty(fn.getContext()), code);
            fn.removeFnAttr("jvav.only_failure");
            if (fn.getMetadata("jvav.single_exception")) fn.setMetadata("jvav.single_exception", nullptr);
            if (!rewrite) for (auto& block : fn) block.getTerminator()->setMetadata("jvav.exception_exit", nullptr);
            if (rewrite) lower(fn, niche, scalar, single);
        }
    }
}
