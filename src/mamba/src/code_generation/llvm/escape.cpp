#include <code_generation/llvm/escape.h>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/MapVector.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>

#include <algorithm>
#include <cstdint>

namespace mamba::codegen {
    namespace {
        constexpr auto class_layout = "jvav.plain_class";
        constexpr auto owned_result = "jvav.returns_owned_class";
        constexpr std::uint64_t stack_budget = 4096;
        constexpr unsigned max_leaf_instructions = 32;
        constexpr unsigned inline_budget = 256;

        bool enabled(const llvm::Function& function) {
            return !function.getSubprogram() && !function.hasFnAttribute(llvm::Attribute::OptimizeNone) &&
                !function.hasFnAttribute("jvav.crypto_primitive");
        }

        bool class_source(const llvm::Value* value) {
            const auto* call = llvm::dyn_cast<llvm::CallInst>(value);
            if (!call) return false;
            const auto* callee = call->getCalledFunction();
            return call->getMetadata(class_layout) || (callee && callee->hasFnAttribute(owned_result));
        }

        // Only promote private handle slots. An address taken by a closure or
        // passed out of the function remains a store and blocks stack allocation.
        void promote_handles(llvm::Function& function) {
            llvm::SmallVector<llvm::AllocaInst*> slots;
            for (auto& instruction : function.getEntryBlock()) {
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
                if (!slot || !slot->getAllocatedType()->isPointerTy() || !llvm::isAllocaPromotable(slot)) continue;
                for (auto* user : slot->users()) {
                    auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    if (!store || !class_source(store->getValueOperand())) continue;
                    slots.push_back(slot);
                    break;
                }
            }
            if (slots.empty()) return;
            llvm::DominatorTree tree(function);
            llvm::PromoteMemToReg(slots, tree);
        }

        // A borrowed parameter can still be returned or stored by the callee.
        // Open small leaf methods to the same use check as the caller. Never
        // pass a headerless pointer across the existing calling convention.
        void expose_borrows(llvm::Function& function) {
            llvm::SmallVector<llvm::WeakTrackingVH> sites;
            unsigned budget = inline_budget;
            for (auto& instruction : llvm::instructions(function)) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
                auto* callee = call ? call->getCalledFunction() : nullptr;
                if (!callee || callee->isDeclaration() || callee->isInterposable() ||
                    call->isNoInline() || callee->hasFnAttribute(llvm::Attribute::Naked)) continue;
                if (!llvm::any_of(call->args(), [](const llvm::Use& arg) { return class_source(arg.get()); })) continue;
                const auto size = callee->getInstructionCount();
                if (size > max_leaf_instructions || size > budget || llvm::any_of(llvm::instructions(callee), [](const auto& op) {
                    return llvm::isa<llvm::CallBase>(op);
                })) continue;
                sites.push_back(call);
                budget -= size;
            }
            for (auto& site : sites) {
                if (!site) continue;
                llvm::InlineFunctionInfo info;
                (void)llvm::InlineFunction(*llvm::cast<llvm::CallInst>(site), info);
            }
            if (!sites.empty()) promote_handles(function);
        }

        bool counter_call(const llvm::CallInst& call) {
            const auto* callee = call.getCalledFunction();
            if (!callee || !callee->isDeclaration() || call.arg_size() != 1 || !call.getType()->isVoidTy()) return false;
            return callee->getName() == "std.detail.native.retain" || callee->getName() == "std.detail.native.release";
        }

        void prepare_handles(llvm::Function& function) {
            promote_handles(function);
            expose_borrows(function);
            for (auto& instruction : llvm::make_early_inc_range(llvm::instructions(function))) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
                if (call && counter_call(*call) && llvm::isa<llvm::ConstantPointerNull>(call->getArgOperand(0)))
                    call->eraseFromParent();
            }
        }

        bool private_field(const llvm::GetElementPtrInst& field, llvm::StructType* storage) {
            if (field.getSourceElementType() != storage || field.getNumIndices() != 2) return false;
            const auto* base = llvm::dyn_cast<llvm::ConstantInt>(field.getOperand(1));
            const auto* index = llvm::dyn_cast<llvm::ConstantInt>(field.getOperand(2));
            if (!base || !base->isZero() || !index || index->getZExtValue() < class_header_words) return false;
            for (const auto* user : field.users()) {
                if (llvm::isa<llvm::LoadInst>(user)) continue;
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                if (!store || store->getValueOperand() == &field) return false;
            }
            return true;
        }

        struct object_site {
            llvm::CallInst* value;
            llvm::StructType* storage;

            llvm::StructType* payload() const {
                return llvm::StructType::get(value->getContext(), storage->elements().drop_front(class_header_words));
            }
        };

        enum class use_kind { local, returned, escaped };

        // In particular, reject loop-carried aliases. Reusing a single slot at
        // the construction site is safe only if no previous instance survives.
        use_kind classify(object_site object) {
            bool returned = false;
            for (auto* user : object.value->users()) {
                if (auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
                    if (!private_field(*field, object.storage)) return use_kind::escaped;
                } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(user)) {
                    if (!counter_call(*call)) return use_kind::escaped;
                } else if (auto* comparison = llvm::dyn_cast<llvm::ICmpInst>(user)) {
                    if (!comparison->isEquality()) return use_kind::escaped;
                } else if (llvm::isa<llvm::ReturnInst>(user)) {
                    returned = true;
                } else return use_kind::escaped;
            }
            if (!returned) return use_kind::local;

            // Every exit must transfer this exact fresh instance. A function
            // returning an existing owner on another path needs the heap ABI.
            const auto& function = *object.value->getFunction();
            if (!function.hasFnAttribute(owned_result) || function.isInterposable() || function.isVarArg())
                return use_kind::escaped;
            for (const auto& block : function) {
                const auto* result = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
                if (result && result->getReturnValue() != object.value) return use_kind::escaped;
            }
            return use_kind::returned;
        }

        llvm::AllocaInst* allocate_slot(object_site object, std::uint64_t& used) {
            const auto& layout = object.value->getModule()->getDataLayout();
            llvm::Type* type = object.payload();
            const auto size = layout.getTypeAllocSize(type).getFixedValue();
            // Empty instances still need distinct addresses for identity tests.
            if (!size) type = llvm::Type::getInt8Ty(object.value->getContext());
            const auto bytes = llvm::alignTo(std::max<std::uint64_t>(1, size), layout.getPrefTypeAlign(type));
            if (bytes > stack_budget - used) return nullptr;
            used += bytes;
            auto& entry = object.value->getFunction()->getEntryBlock();
            llvm::IRBuilder<> builder(&entry, entry.begin());
            return builder.CreateAlloca(type, nullptr, "local.object");
        }

        class class_promotion {
            struct factory {
                object_site result;
                llvm::Function* initializer = nullptr;
            };

            llvm::MapVector<llvm::Function*, factory> factories;

            // Keep the ordinary entry point for escaping and external users.
            // Only materialize a destination-taking variant on first demand.
            llvm::Function* declare_initializer(llvm::Function& function, factory& source) {
                if (source.initializer) return source.initializer;
                auto& context = function.getContext();
                llvm::SmallVector<llvm::Type*> parameters(function.getFunctionType()->params());
                parameters.push_back(llvm::PointerType::getUnqual(context));
                auto* type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), parameters, false);
                auto* init = llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage, function.getName() + ".init_local", *function.getParent());
                init->setCallingConv(function.getCallingConv());
                init->setAttributes(function.getAttributes());
                init->removeFnAttr(owned_result);
                source.initializer = init;
                return init;
            }

            void initialize_at(object_site object, llvm::Value* slot) {
                llvm::IRBuilder<> builder(object.value);
                auto* callee = object.value->getCalledFunction();
                if (auto it = factories.find(callee); it != factories.end()) {
                    auto* init = declare_initializer(*callee, it->second);
                    llvm::SmallVector<llvm::Value*> arguments(object.value->args());
                    arguments.push_back(slot);
                    auto* call = builder.CreateCall(init, arguments);
                    call->setCallingConv(init->getCallingConv());
                    call->setAttributes(init->getAttributes());
                }

                auto* payload = object.payload();
                for (auto* user : llvm::make_early_inc_range(object.value->users())) {
                    if (auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
                        builder.SetInsertPoint(field);
                        const auto index = llvm::cast<llvm::ConstantInt>(field->getOperand(2))->getZExtValue();
                        field->replaceAllUsesWith(builder.CreateStructGEP(payload, slot, index - class_header_words));
                        field->eraseFromParent();
                    } else if (auto* counter = llvm::dyn_cast<llvm::CallInst>(user)) {
                        counter->eraseFromParent();
                    }
                }
                object.value->replaceAllUsesWith(slot);
                object.value->eraseFromParent();
            }

            void define_initializer(llvm::Function& function, const factory& source) {
                auto* init = source.initializer;
                llvm::ValueToValueMapTy mapping;
                for (auto& argument : function.args()) {
                    auto* copy = init->getArg(argument.getArgNo());
                    copy->setName(argument.getName());
                    mapping[&argument] = copy;
                }
                auto* destination = init->getArg(function.arg_size());
                destination->setName("result");
                llvm::SmallVector<llvm::ReturnInst*> returns;
                llvm::CloneFunctionInto(init, &function, mapping, llvm::CloneFunctionChangeType::LocalChangesOnly, returns);
                // Cloning copies the public factory's attributes onto the private entry point.
                init->setDSOLocal(true);
                init->removeFnAttr(owned_result);
                for (auto* result : returns) {
                    llvm::IRBuilder<>(result).CreateRetVoid();
                    result->eraseFromParent();
                }
                auto* value = llvm::cast<llvm::CallInst>(mapping.lookup(source.result.value));
                initialize_at({value, source.result.storage}, destination);
            }

            void follow_returns(llvm::SmallVectorImpl<object_site>& sites, llvm::SmallVectorImpl<object_site>& locals) {
                llvm::SmallPtrSet<llvm::Function*, 16> prepared;
                // Follow fresh results outwards through direct callers. Each
                // call site gets its own decision, even for the same factory.
                for (std::size_t i = 0; i < sites.size(); ++i) {
                    const auto object = sites[i];
                    auto* function = object.value->getFunction();
                    if (prepared.insert(function).second) prepare_handles(*function);
                    object.value->setMetadata(class_layout, nullptr);
                    const auto kind = classify(object);
                    if (kind == use_kind::local) locals.push_back(object);
                    if (kind != use_kind::returned) continue;
                    if (!factories.try_emplace(function, factory{object}).second) continue;
                    for (auto& use : function->uses()) {
                        auto* call = llvm::dyn_cast<llvm::CallInst>(use.getUser());
                        if (!call || !call->isCallee(&use) || call->getCalledFunction() != function ||
                            call->isMustTailCall() || call->hasOperandBundles() || !enabled(*call->getFunction())) continue;
                        sites.push_back({call, object.storage});
                    }
                }
            }

        public:
            void run(llvm::SmallVectorImpl<object_site>& sites) {
                llvm::SmallVector<object_site> locals;
                follow_returns(sites, locals);
                llvm::DenseMap<llvm::Function*, std::uint64_t> used;
                for (auto object : locals) {
                    auto* slot = allocate_slot(object, used[object.value->getFunction()]);
                    if (slot) initialize_at(object, slot);
                }
                // Forwarders were discovered after their sources. Build them
                // first so their destination propagates back to the constructor.
                for (auto& [function, source] : llvm::reverse(factories)) {
                    if (source.initializer) define_initializer(*function, source);
                    if (function->hasLocalLinkage() && function->use_empty()) function->eraseFromParent();
                }
            }
        };
    }

    void mark_plain_class(llvm::CallInst& allocation, llvm::StructType* storage) {
        // Preserve the complete layout through bitcode linking and inlining.
        auto* type = llvm::ConstantAsMetadata::get(llvm::PoisonValue::get(storage));
        allocation.setMetadata(class_layout, llvm::MDNode::get(allocation.getContext(), type));
    }

    void promote_local_classes(llvm::Module& module) {
        auto* factory = module.getFunction("std.detail.native.new_class");
        if (!factory || !factory->isDeclaration()) return;
        llvm::SmallVector<object_site> sites;
        for (auto* user : factory->users()) {
            auto* call = llvm::dyn_cast<llvm::CallInst>(user);
            auto* marker = call ? call->getMetadata(class_layout) : nullptr;
            if (!marker) continue;
            auto* type = llvm::cast<llvm::ConstantAsMetadata>(marker->getOperand(0))->getValue()->getType();
            if (enabled(*call->getFunction())) sites.push_back({call, llvm::cast<llvm::StructType>(type)});
            else call->setMetadata(class_layout, nullptr);
        }
        class_promotion{}.run(sites);
        for (auto name : { "std.detail.native.new_class", "std.detail.native.retain", "std.detail.native.release" }) {
            auto* helper = module.getFunction(name);
            if (helper && helper->isDeclaration() && helper->use_empty()) helper->eraseFromParent();
        }
    }
}
