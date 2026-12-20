#include <code_generation/llvm/escape.h>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/MapVector.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/CFG.h>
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
        constexpr auto class_layout = "jvav.class_layout";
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
            llvm::ConstantInt* children;

            llvm::StructType* payload() const {
                return llvm::StructType::get(value->getContext(), storage->elements().drop_front(class_header_words));
            }
        };

        enum class use_kind { local, returned, stored, escaped };

        // In particular, reject loop-carried aliases. Reusing a single slot at
        // the construction site is safe only if no previous instance survives.
        use_kind classify(object_site object, llvm::GlobalVariable*& destination) {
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
                } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user)) {
                    if (destination || store->getValueOperand() != object.value) return use_kind::escaped;
                    destination = llvm::dyn_cast<llvm::GlobalVariable>(store->getPointerOperand());
                    if (!destination) return use_kind::escaped;
                } else return use_kind::escaped;
            }
            if (destination) return returned ? use_kind::escaped : use_kind::stored;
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

        bool is_release(const llvm::CallInst& call) {
            return counter_call(call) && call.getCalledFunction()->getName() == "std.detail.native.release";
        }

        // Only the constructor, local aliases and one optional transfer may
        // own this value. Account for temporary copies on each control-flow
        // edge so that exactly the final release becomes a deallocation.
        bool trace_owner(object_site object, use_kind kind, llvm::SmallVectorImpl<llvm::CallInst*>& drops) {
            struct state {
                unsigned depth = 0;
                bool transferred = false;
                bool operator==(const state&) const = default;
            };
            llvm::SmallPtrSet<llvm::Instruction*, 16> accesses;
            for (auto* user : object.value->users()) {
                auto* op = llvm::cast<llvm::Instruction>(user);
                accesses.insert(op);
                if (llvm::isa<llvm::GetElementPtrInst>(op))
                    for (auto* use : op->users()) accesses.insert(llvm::cast<llvm::Instruction>(use));
            }
            auto* entry = &object.value->getFunction()->getEntryBlock();
            llvm::DenseMap<llvm::BasicBlock*, state> incoming;
            llvm::SmallVector<llvm::BasicBlock*> pending{entry};
            incoming[entry] = {};
            while (!pending.empty()) {
                auto* block = pending.pop_back_val();
                auto current = incoming.lookup(block);
                for (auto& op : *block) {
                    if (&op == object.value) {
                        if (current.depth) return false;
                        current.depth = 1;
                    } else if (accesses.contains(&op)) {
                        if (!current.depth) return false;
                        if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) {
                            if (!is_release(*call)) ++current.depth;
                            else if (--current.depth == 0) {
                                if (current.transferred) return false;
                                drops.push_back(call);
                            }
                        } else {
                            if (current.transferred) return false;
                            auto* store = llvm::dyn_cast<llvm::StoreInst>(&op);
                            if (store && store->getValueOperand() == object.value) current.transferred = true;
                        }
                    } else if (current.transferred && current.depth > 1 && llvm::isa<llvm::CallBase>(op)) {
                        // A reentrant call might replace the published owner
                        // before the assigning expression drops its temporary.
                        return false;
                    }
                }
                // Once only the destination remains, the source is dead.
                if (current.transferred && current.depth == 1) current = {};
                if (llvm::isa<llvm::ReturnInst>(block->getTerminator()) && current.depth != (kind == use_kind::returned ? 1u : 0u))
                    return false;
                for (auto* next : llvm::successors(block)) {
                    auto [it, inserted] = incoming.try_emplace(next, current);
                    if (inserted) pending.push_back(next);
                    else if (it->second != current) return false;
                }
            }
            return true;
        }

        struct global_accesses {
            llvm::SmallVector<llvm::LoadInst*> reads;
            llvm::SmallVector<llvm::CallInst*> drops;
        };

        // A global can change representation only as a whole. Every write
        // must replace the previous owner, and no reader may export its handle.
        bool exclusive_global(llvm::GlobalVariable& global, llvm::ArrayRef<object_site> sources, global_accesses& accesses) {
            if (!global.hasLocalLinkage() || !global.hasInitializer() || !global.getInitializer()->isNullValue()) return false;
            llvm::SmallPtrSet<llvm::Value*, 8> writers;
            for (auto source : sources) {
                if (source.storage != sources.front().storage || source.children != sources.front().children) return false;
                writers.insert(source.value);
            }
            bool cleanup = false;
            for (auto* user : global.users()) {
                auto* op = llvm::dyn_cast<llvm::Instruction>(user);
                if (!op || !enabled(*op->getFunction())) return false;
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(op)) {
                    if (!store->isSimple() || store->getPointerOperand() != &global || !writers.erase(store->getValueOperand())) return false;
                    auto* release = llvm::dyn_cast_or_null<llvm::CallInst>(store->getPrevNode());
                    if (!release || !is_release(*release)) return false;
                    auto* old = llvm::dyn_cast_or_null<llvm::LoadInst>(release->getPrevNode());
                    if (!old || old->getPointerOperand() != &global || release->getArgOperand(0) != old) return false;
                    continue;
                }
                auto* load = llvm::dyn_cast<llvm::LoadInst>(op);
                if (!load || !load->isSimple() || !load->getType()->isPointerTy()) return false;
                accesses.reads.push_back(load);
                for (auto* use : load->users()) {
                    if (auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(use)) {
                        if (!private_field(*field, sources.front().storage)) return false;
                    } else if (auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(use)) {
                        if (!cmp->isEquality()) return false;
                    } else {
                        auto* call = llvm::dyn_cast<llvm::CallInst>(use);
                        if (!call || !is_release(*call) || !load->hasOneUse() || load->getNextNode() != call) return false;
                        accesses.drops.push_back(call);
                        auto* store = llvm::dyn_cast_or_null<llvm::StoreInst>(call->getNextNode());
                        if (store && store->getPointerOperand() == &global) continue;
                        auto* function = call->getFunction();
                        if (cleanup || !function->hasLocalLinkage() || !function->getName().starts_with(".jvav.cleanup")) return false;
                        cleanup = true;
                    }
                }
            }
            return cleanup && writers.empty();
        }

        // No prefix is reserved. Empty instances still have distinct identities.
        struct unique_layout {
            llvm::ConstantInt* bytes;
            llvm::ConstantInt* alignment;
            llvm::ConstantInt* children;

            explicit unique_layout(object_site object) : children(object.children) {
                const auto& layout = object.value->getModule()->getDataLayout();
                auto* payload = object.payload();
                auto* word = llvm::cast<llvm::IntegerType>(children->getType());
                bytes = llvm::ConstantInt::get(word, std::max<std::uint64_t>(1, layout.getTypeAllocSize(payload).getFixedValue()));
                alignment = llvm::ConstantInt::get(word, layout.getABITypeAlign(payload).value());
            }

            llvm::Value* allocate(llvm::CallInst& allocation) const {
                llvm::IRBuilder<> builder(&allocation);
                auto* word = bytes->getType();
                auto helper = allocation.getModule()->getOrInsertFunction("std.detail.native.new_unique_class", builder.getPtrTy(), word, word, word);
                return builder.CreateCall(helper, {bytes, alignment, children}, "unique.object");
            }

            void destroy(llvm::CallInst& release) const {
                llvm::IRBuilder<> builder(&release);
                auto* word = bytes->getType();
                auto* owner = release.getArgOperand(0);
                if (children->isZero()) {
                    auto helper = release.getModule()->getOrInsertFunction("std.detail.native.delete_unique_class", builder.getVoidTy(), builder.getPtrTy(), word, word);
                    builder.CreateCall(helper, {owner, bytes, alignment});
                } else {
                    auto helper = release.getModule()->getOrInsertFunction("std.detail.native.destroy_unique_class", builder.getVoidTy(), builder.getPtrTy(), word, word, word);
                    builder.CreateCall(helper, {owner, bytes, alignment, children});
                }
                release.eraseFromParent();
            }
        };

        void rewrite_fields(llvm::Instruction& handle, llvm::Value* destination, llvm::StructType* payload) {
            for (auto* user : llvm::make_early_inc_range(handle.users())) {
                if (auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
                    llvm::IRBuilder<> builder(field);
                    const auto index = llvm::cast<llvm::ConstantInt>(field->getOperand(2))->getZExtValue();
                    field->replaceAllUsesWith(builder.CreateStructGEP(payload, destination, index - class_header_words));
                    field->eraseFromParent();
                } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(user); call && counter_call(*call)) {
                    call->eraseFromParent();
                }
            }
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
                llvm::Function* unique = nullptr;
            };

            llvm::MapVector<llvm::Function*, factory> factories;
            llvm::MapVector<llvm::GlobalVariable*, llvm::SmallVector<object_site>> globals;

            enum class placement { stack, unique_heap };

            // Both specializations are private. A heap factory allocates at the
            // original construction site, after any preceding side effects.
            llvm::Function* declare_variant(llvm::Function& function, factory& source, placement where) {
                const bool stack = where == placement::stack;
                auto*& variant = stack ? source.initializer : source.unique;
                if (variant) return variant;
                auto& context = function.getContext();
                auto* type = function.getFunctionType();
                if (stack) {
                    llvm::SmallVector<llvm::Type*> parameters(type->params());
                    parameters.push_back(llvm::PointerType::getUnqual(context));
                    type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), parameters, false);
                }
                variant = llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage, function.getName() + (stack ? ".init_local" : ".unique"), *function.getParent());
                variant->setCallingConv(function.getCallingConv());
                variant->setAttributes(function.getAttributes());
                variant->removeFnAttr(owned_result);
                return variant;
            }

            void replace_allocation(object_site object, llvm::Value* slot) {
                auto* callee = object.value->getCalledFunction();
                if (auto it = factories.find(callee); it != factories.end()) {
                    auto* variant = declare_variant(*callee, it->second, slot ? placement::stack : placement::unique_heap);
                    llvm::SmallVector<llvm::Value*> arguments(object.value->args());
                    if (slot) arguments.push_back(slot);
                    auto* call = llvm::IRBuilder<>(object.value).CreateCall(variant, arguments);
                    call->setCallingConv(variant->getCallingConv());
                    call->setAttributes(variant->getAttributes());
                    if (!slot) slot = call;
                } else if (!slot) {
                    slot = unique_layout(object).allocate(*object.value);
                }
                rewrite_fields(*object.value, slot, object.payload());
                object.value->replaceAllUsesWith(slot);
                object.value->eraseFromParent();
            }

            void define_variant(llvm::Function& function, const factory& source, llvm::Function* variant) {
                llvm::ValueToValueMapTy mapping;
                for (auto& argument : function.args()) {
                    auto* copy = variant->getArg(argument.getArgNo());
                    copy->setName(argument.getName());
                    mapping[&argument] = copy;
                }
                llvm::SmallVector<llvm::ReturnInst*> returns;
                llvm::CloneFunctionInto(variant, &function, mapping, llvm::CloneFunctionChangeType::LocalChangesOnly, returns);
                variant->setDSOLocal(true);
                variant->removeFnAttr(owned_result);
                llvm::Value* destination = nullptr;
                if (variant == source.initializer) {
                    destination = variant->getArg(function.arg_size());
                    destination->setName("result");
                    for (auto* result : returns) {
                        llvm::IRBuilder<>(result).CreateRetVoid();
                        result->eraseFromParent();
                    }
                }
                auto* value = llvm::cast<llvm::CallInst>(mapping.lookup(source.result.value));
                replace_allocation({value, source.result.storage, source.result.children}, destination);
            }

            void promote_global(llvm::GlobalVariable& global, llvm::ArrayRef<object_site> sources) {
                global_accesses accesses;
                if (!exclusive_global(global, sources, accesses)) return;
                for (auto source : sources)
                    if (!trace_owner(source, use_kind::stored, accesses.drops)) return;

                const unique_layout layout(sources.front());
                auto* payload = sources.front().payload();
                for (auto* drop : accesses.drops) layout.destroy(*drop);
                for (auto* load : accesses.reads) rewrite_fields(*load, load, payload);
                for (auto source : sources) replace_allocation(source, nullptr);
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
                    llvm::GlobalVariable* destination = nullptr;
                    const auto kind = classify(object, destination);
                    if (kind == use_kind::stored) globals[destination].push_back(object);
                    if (kind == use_kind::local) locals.push_back(object);
                    if (kind != use_kind::returned) continue;
                    llvm::SmallVector<llvm::CallInst*> drops;
                    if (!trace_owner(object, kind, drops) || !drops.empty()) continue;
                    if (!factories.try_emplace(function, factory{object}).second) continue;
                    for (auto& use : function->uses()) {
                        auto* call = llvm::dyn_cast<llvm::CallInst>(use.getUser());
                        if (!call || !call->isCallee(&use) || call->getCalledFunction() != function ||
                            call->isMustTailCall() || call->hasOperandBundles() || !enabled(*call->getFunction())) continue;
                        sites.push_back({call, object.storage, object.children});
                    }
                }
            }

        public:
            void run(llvm::SmallVectorImpl<object_site>& sites) {
                llvm::SmallVector<object_site> locals;
                follow_returns(sites, locals);
                llvm::DenseMap<llvm::Function*, std::uint64_t> used;
                for (auto object : locals) {
                    if (object.children->isZero()) {
                        if (auto* slot = allocate_slot(object, used[object.value->getFunction()])) {
                            replace_allocation(object, slot);
                            continue;
                        }
                    }
                    llvm::SmallVector<llvm::CallInst*> drops;
                    if (!trace_owner(object, use_kind::local, drops)) continue;
                    const unique_layout layout(object);
                    for (auto* drop : drops) layout.destroy(*drop);
                    replace_allocation(object, nullptr);
                }
                for (auto& [global, sources] : globals) promote_global(*global, sources);
                // Forwarders were discovered after their sources. Build them
                // first so their destination propagates back to the constructor.
                for (auto& [function, source] : llvm::reverse(factories)) {
                    if (source.initializer) define_variant(*function, source, source.initializer);
                    if (source.unique) define_variant(*function, source, source.unique);
                    if (function->hasLocalLinkage() && function->use_empty()) function->eraseFromParent();
                }
            }
        };
    }

    void mark_class_allocation(llvm::CallInst& allocation, llvm::StructType* storage) {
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
            if (enabled(*call->getFunction())) sites.push_back({call, llvm::cast<llvm::StructType>(type), llvm::cast<llvm::ConstantInt>(call->getArgOperand(1))});
            else call->setMetadata(class_layout, nullptr);
        }
        class_promotion{}.run(sites);
        for (auto name : { "std.detail.native.new_class", "std.detail.native.retain", "std.detail.native.release" }) {
            auto* helper = module.getFunction(name);
            if (helper && helper->isDeclaration() && helper->use_empty()) helper->eraseFromParent();
        }
    }
}
