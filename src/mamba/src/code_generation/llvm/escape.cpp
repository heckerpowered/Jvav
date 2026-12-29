#include <code_generation/llvm/escape.h>
#include <code_generation/llvm/reference_elision.h>
#include "class_arrays.h"
#include "closed_sequence.h"
#include "class_storage.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/MapVector.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/Local.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>

#include <algorithm>
#include <cstdint>

namespace mamba::codegen {
    namespace {
        constexpr auto class_layout = "jvav.class_layout";
        constexpr auto class_descriptor = "jvav.class_descriptor";
        constexpr auto virtual_method = "jvav.virtual_method";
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
            return call->getMetadata(class_layout) || call->getMetadata(class_descriptor) || (callee && callee->hasFnAttribute(owned_result));
        }

        // A local handle may first be copied through several other slots.
        // Promote all private pointer slots at once so alias chains collapse
        // regardless of declaration order. Address-taken stores remain visible.
        void promote_handles(llvm::Function& function) {
            llvm::SmallVector<llvm::AllocaInst*> slots;
            for (auto& instruction : function.getEntryBlock()) {
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
                if (slot && slot->getAllocatedType()->isPointerTy() && llvm::isAllocaPromotable(slot)) slots.push_back(slot);
            }
            if (slots.empty()) return;
            llvm::DominatorTree tree(function);
            llvm::PromoteMemToReg(slots, tree);
        }

        // After inlining, the entry load and first call argument may
        // identify the same compiler-created block environment. Its entry
        // is fixed, even when a capture is mutated by the callback.
        void resolve_block_entries(llvm::Function& function) {
            if (!llvm::any_of(function.getEntryBlock(), [](const auto& op) { return op.getMetadata("jvav.block.entry"); })) return;
            promote_handles(function);
            for (auto& op : function.getEntryBlock()) {
                auto* entry = op.getMetadata("jvav.block.entry");
                if (!entry) continue;
                auto* target = llvm::mdconst::dyn_extract<llvm::Function>(entry->getOperand(0));
                op.setMetadata("jvav.block.entry", nullptr);
                if (!target) continue;
                for (auto* user : op.users()) {
                    auto* load = llvm::dyn_cast<llvm::LoadInst>(user);
                    if (!load || !load->isSimple()) continue;
                    for (auto* use : llvm::make_early_inc_range(load->users())) {
                        auto* call = llvm::dyn_cast<llvm::CallInst>(use);
                        if (!call || call->getCalledOperand() != load || call->getFunctionType() != target->getFunctionType()) continue;
                        if (call->getArgOperand(0) == &op) call->setCalledFunction(target);
                    }
                }
            }
        }

        bool borrows_object(const llvm::Value* value, const llvm::Argument* receiver) {
            if (value == receiver || class_source(value)) return true;
            // view and ref can receive the address of a handle.
            const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(value);
            if (!slot || !slot->getAllocatedType()->isPointerTy()) return false;
            for (const auto* user : slot->users()) {
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                if (!store || store->getPointerOperand() != slot) continue;
                const auto* source = store->getValueOperand();
                if (source == receiver || class_source(source)) return true;
            }
            return false;
        }

        bool counter_call(const llvm::CallInst& call) {
            const auto* callee = call.getCalledFunction();
            if (!callee || !callee->isDeclaration() || call.arg_size() != 1 || !call.getType()->isVoidTy()) return false;
            return callee->getName() == "std.detail.native.retain" || callee->getName() == "std.detail.native.release";
        }

        // A borrowed parameter can still be returned or stored by the callee.
        // Open small leaf methods to the same use check as the caller. Never
        // pass a headerless pointer across the existing calling convention.
        void expose_borrows(llvm::Function& function, const llvm::Argument* receiver = nullptr, bool include_virtual = false, bool inspect_arrays = false) {
            llvm::SmallVector<llvm::WeakTrackingVH> sites;
            unsigned budget = inline_budget;
            for (auto& instruction : llvm::instructions(function)) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
                auto* callee = call ? call->getCalledFunction() : nullptr;
                if (!callee || callee->isDeclaration() || callee->isInterposable() ||
                    call->isNoInline() || callee->hasFnAttribute(llvm::Attribute::Naked)) continue;
                if (!llvm::any_of(call->args(), [&](const llvm::Use& arg) {
                    if (borrows_object(arg.get(), receiver)) return true;
                    // Open a leaf projection before checking the complete slot
                    // graph. The load marker alone never authorizes a borrow.
                    auto* load = llvm::dyn_cast<llvm::LoadInst>(arg.get());
                    if (!inspect_arrays || !load || !load->getMetadata(class_handle_load)) return false;
                    auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(load->getPointerOperand());
                    auto* slot = gep ? llvm::dyn_cast<llvm::AllocaInst>(gep->getPointerOperand()) : nullptr;
                    return slot && slot->getAllocatedType()->isArrayTy();
                })) continue;
                const auto size = callee->getInstructionCount();
                if (size > max_leaf_instructions || size > budget || llvm::any_of(llvm::instructions(callee), [&](const auto& op) {
                    if (const auto* nested = llvm::dyn_cast<llvm::CallInst>(&op)) {
                        const auto* target = llvm::dyn_cast<llvm::LoadInst>(nested->getCalledOperand());
                        if (include_virtual && target && target->getMetadata(virtual_method)) return false;
                        return !counter_call(*nested);
                    }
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

        // Only a completed constructor fixes the most-derived type. A base
        // initializer can receive storage for a subclass. A general factory
        // may also return an instance supplied by another module.
        void resolve_virtual_methods(llvm::Function& function, llvm::SmallVectorImpl<llvm::CallInst*>& instances, llvm::SmallVectorImpl<llvm::LoadInst*>& methods) {
            llvm::SmallVector<llvm::CallInst*> objects;
            for (auto& op : llvm::instructions(function)) {
                if (op.getMetadata(class_descriptor)) objects.push_back(llvm::cast<llvm::CallInst>(&op));
            }
            if (!objects.empty() && enabled(function)) {
                promote_handles(function);
                expose_borrows(function, nullptr, true);
                for (auto* object : objects) {
                    auto* descriptor = llvm::mdconst::extract<llvm::GlobalVariable>(object->getMetadata(class_descriptor)->getOperand(0));
                    for (auto* user : object->users()) {
                        auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                        if (!call || call->arg_empty() || call->getArgOperand(0) != object) continue;
                        auto* load = llvm::dyn_cast<llvm::LoadInst>(call->getCalledOperand());
                        auto* marker = load ? load->getMetadata(virtual_method) : nullptr;
                        if (!marker) continue;
                        const auto index = llvm::mdconst::extract<llvm::ConstantInt>(marker->getOperand(0))->getZExtValue();
                        auto* entry = descriptor->getInitializer()->getAggregateElement(index);
                        auto* target = llvm::dyn_cast_or_null<llvm::Function>(entry);
                        if (target && target->getFunctionType() == call->getFunctionType()) call->setCalledFunction(target);
                    }
                }
            }
            for (auto* object : objects) {
                if (enabled(function) && object->getMetadata(class_descriptor)->getOperand(1)) instances.push_back(object);
                else object->setMetadata(class_descriptor, nullptr);
            }
            for (auto& op : llvm::instructions(function))
                if (op.getMetadata(virtual_method)) methods.push_back(llvm::cast<llvm::LoadInst>(&op));
        }

        void remove_null_counters(llvm::Function& function) {
            for (auto& instruction : llvm::make_early_inc_range(llvm::instructions(function))) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
                if (call && counter_call(*call) && llvm::isa<llvm::ConstantPointerNull>(call->getArgOperand(0)))
                    call->eraseFromParent();
            }
        }

        void prepare_handles(llvm::Function& function, bool inspect_arrays) {
            promote_handles(function);
            expose_borrows(function, nullptr, false, inspect_arrays);
            remove_null_counters(function);
        }

        bool private_field(const llvm::GetElementPtrInst& field, llvm::StructType* storage) {
            if (field.getSourceElementType() != storage || field.getNumIndices() != 2) return false;
            const auto* base = llvm::dyn_cast<llvm::ConstantInt>(field.getOperand(1));
            const auto* index = llvm::dyn_cast<llvm::ConstantInt>(field.getOperand(2));
            if (!base || !base->isZero() || !index || index->getZExtValue() < class_header_fields) return false;
            for (const auto& use : field.uses()) {
                const auto* user = use.getUser();
                if (llvm::isa<llvm::LoadInst>(user)) continue;
                // A stateless allocator still receives its empty slot by address.
                // Only trust a visible body which never uses the parameter.
                if (const auto* call = llvm::dyn_cast<llvm::CallInst>(user)) {
                    const auto* callee = call->getCalledFunction();
                    const auto* type = llvm::dyn_cast<llvm::StructType>(field.getResultElementType());
                    if (!type || type->getNumElements() || !callee || callee->isDeclaration() || callee->isInterposable() ||
                        call->hasOperandBundles() || !call->isArgOperand(&use)) return false;
                    const auto parameter = call->getArgOperandNo(&use);
                    if (parameter >= callee->arg_size() || !callee->getArg(parameter)->use_empty()) return false;
                    continue;
                }
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                if (!store || store->getValueOperand() == &field) return false;
            }
            return true;
        }

        // A parameter can forward its borrow through any number of direct
        // calls. Propagate escapes back to the exact arguments that supplied
        // them, including around recursive cycles, before changing any calls.
        void infer_class_borrows(llvm::Module& module) {
            using parameter = llvm::Argument*;
            llvm::DenseMap<parameter, llvm::SmallVector<parameter, 2>> callers;
            for (auto& function : module) {
                if (function.isDeclaration() || function.isInterposable() || !enabled(function)) continue;
                bool prepare = true;
                for (auto& arg : function.args()) {
                    if (!function.getAttributes().hasParamAttr(arg.getArgNo(), borrowed_class)) continue;
                    if (prepare) {
                        promote_handles(function);
                        remove_null_counters(function);
                        prepare = false;
                    }
                    callers.try_emplace(&arg);
                }
            }

            llvm::SmallVector<parameter> escapes;
            for (auto& [arg, incoming] : callers) {
                for (auto& use : arg->uses()) {
                    auto* user = use.getUser();
                    if (auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
                        auto* type = llvm::dyn_cast<llvm::StructType>(field->getSourceElementType());
                        if (type && (field->getMetadata(plain_field) || field->getMetadata(finalizable_field)) && private_field(*field, type)) continue;
                    }
                    if (auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(user); cmp && cmp->isEquality()) continue;
                    if (auto* call = llvm::dyn_cast<llvm::CallInst>(user)) {
                        if (counter_call(*call)) continue;
                        auto* target = call->getCalledFunction();
                        if (target && call->isArgOperand(&use) && !call->hasOperandBundles() && call->getArgOperandNo(&use) < target->arg_size()) {
                            auto it = callers.find(target->getArg(call->getArgOperandNo(&use)));
                            if (it != callers.end()) {
                                it->second.push_back(arg);
                                continue;
                            }
                        }
                    }
                    escapes.push_back(arg);
                    break;
                }
            }
            while (!escapes.empty()) {
                auto it = callers.find(escapes.pop_back_val());
                if (it == callers.end()) continue;
                escapes.append(it->second);
                callers.erase(it);
            }
            for (auto& [arg, incoming] : callers) {
                arg->getParent()->addParamAttr(arg->getArgNo(), llvm::Attribute::get(module.getContext(), local_class_borrow));
                // The caller protects this parameter until return, including
                // exceptional exits. None of its local copies can outlive it.
                for (auto* user : llvm::make_early_inc_range(arg->users())) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                    if (call && counter_call(*call)) call->eraseFromParent();
                }
            }
        }

        // A base subobject starts at the address of the complete object.
        // Preserve the full prefix so all inherited field offsets stay valid.
        bool hierarchy_field(const llvm::GetElementPtrInst& field, llvm::StructType* storage) {
            if (field.getSourceElementType()->isPointerTy() && field.getNumIndices() == 1) {
                const auto* index = llvm::dyn_cast<llvm::ConstantInt>(field.getOperand(1));
                if (!index || (!index->equalsInt(class_finalizer_index) && !index->equalsInt(class_dispatch_index))) return false;
                for (const auto* user : field.users()) {
                    if (index->equalsInt(class_dispatch_index) && llvm::isa<llvm::LoadInst>(user)) continue;
                    const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    if (!store || !llvm::isa<llvm::GlobalValue>(store->getValueOperand())) return false;
                }
                return true;
            }
            for (auto* level = storage; level; level = llvm::dyn_cast<llvm::StructType>(level->getElementType(0)))
                if (private_field(field, level)) return true;
            return false;
        }

        struct object_site {
            llvm::CallInst* value;
            llvm::StructType* storage;
            llvm::ConstantInt* children;
            llvm::Function* destructor = nullptr;
            bool hierarchy = false;
            bool preserve_offsets = false;
            bool checked_call = false;

            object_site at(llvm::CallInst* call) const {
                return {call, storage, children, destructor, hierarchy};
            }

            llvm::StructType* payload() const {
                if (hierarchy || preserve_offsets) return storage;
                return llvm::StructType::get(value->getContext(), storage->elements().drop_front(class_header_fields));
            }
        };

        // The runtime normally calls the destructor through a slot filled at
        // successful construction. A local instance can call it directly at
        // the last release, provided the receiver only names private fields.
        bool private_destructor(object_site object) {
            auto& function = *object.destructor;
            if (function.isDeclaration() || function.isInterposable() || !enabled(function) ||
                function.arg_size() != 1 || !function.getReturnType()->isVoidTy()) return false;
            auto* receiver = function.getArg(0);
            promote_handles(function);
            expose_borrows(function, receiver);
            for (const auto* user : receiver->users()) {
                if (object.preserve_offsets) {
                    const auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                    if (call && borrows_locally(*call, *receiver)) continue;
                }
                const auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(user);
                if (!field || !private_field(*field, object.storage)) return false;
            }
            return true;
        }

        bool finalizer_slot(const llvm::GetElementPtrInst& field, const llvm::Function* destructor) {
            if (!destructor || !field.getSourceElementType()->isPointerTy() || field.getNumIndices() != 1 || !field.hasOneUse())
                return false;
            const auto* index = llvm::dyn_cast<llvm::ConstantInt>(field.getOperand(1));
            const auto* store = llvm::dyn_cast<llvm::StoreInst>(*field.user_begin());
            return index && index->equalsInt(class_finalizer_index) && store && store->isSimple() && store->getValueOperand() == destructor;
        }

        enum class use_kind { local, returned, checked_return, stored, escaped };

        // In particular, reject loop-carried aliases. Reusing a single slot at
        // the construction site is safe only if no previous instance survives.
        use_kind classify(object_site& object, llvm::GlobalVariable*& destination) {
            bool returned = false;
            bool borrowed = false;
            for (auto* user : object.value->users()) {
                if (auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
                    if (object.hierarchy ? !hierarchy_field(*field, object.storage) :
                        !private_field(*field, object.storage) && !finalizer_slot(*field, object.destructor)) return use_kind::escaped;
                } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(user)) {
                    if (counter_call(*call)) continue;
                    if (!borrows_locally(*call, *object.value)) return use_kind::escaped;
                    borrowed = true;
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
            if (borrowed) {
                if (destination || returned || object.hierarchy) return use_kind::escaped;
                object.preserve_offsets = true;
                return use_kind::local;
            }
            if (destination) return returned ? use_kind::escaped : use_kind::stored;
            if (!returned) return use_kind::local;

            // Every exit must transfer this exact fresh instance. A function
            // returning an existing owner on another path needs the heap ABI.
            const auto& function = *object.value->getFunction();
            if (!function.hasFnAttribute(owned_result) || function.isInterposable() || function.isVarArg())
                return use_kind::escaped;
            bool checked = false;
            for (const auto& block : function) {
                const auto* result = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
                if (!result || result->getReturnValue() == object.value) continue;
                // A checked factory transfers the fresh object only on success.
                // Ordinary nullable returns and user-defined destructors still
                // need the normal heap representation.
                if (!result->getMetadata("jvav.exception_exit") || !llvm::isa<llvm::ConstantPointerNull>(result->getReturnValue()) ||
                    !function.hasFnAttribute("jvav.exception_out") || object.hierarchy || object.destructor) return use_kind::escaped;
                checked = true;
            }
            return checked ? use_kind::checked_return : use_kind::returned;
        }

        bool is_release(const llvm::CallInst& call) {
            return counter_call(call) && call.getCalledFunction()->getName() == "std.detail.native.release";
        }

        // Only split ownership on the direct exception check emitted by
        // check_exception. A materialized optional or a forwarded result takes
        // the ordinary ABI, including its null value on the failure path.
        llvm::BasicBlock* construction_success(llvm::CallInst& call) {
            if (call.arg_empty()) return nullptr;
            auto* status = llvm::dyn_cast_or_null<llvm::LoadInst>(call.getNextNode());
            if (!status || !status->isSimple() || !status->getType()->isIntegerTy(32) ||
                status->getPointerOperand() != call.getArgOperand(call.arg_size() - 1)) return nullptr;
            auto* ok = llvm::dyn_cast_or_null<llvm::ICmpInst>(status->getNextNode());
            if (!ok || ok->getPredicate() != llvm::ICmpInst::ICMP_EQ || ok->getOperand(0) != status ||
                !llvm::isa<llvm::ConstantInt>(ok->getOperand(1)) || !llvm::cast<llvm::ConstantInt>(ok->getOperand(1))->isZero()) return nullptr;
            auto* end = call.getParent()->getTerminator();
#if LLVM_VERSION_MAJOR >= 23
            auto* branch = llvm::dyn_cast<llvm::CondBrInst>(end);
#else
            auto* branch = llvm::dyn_cast<llvm::BranchInst>(end);
#endif
            if (!branch || ok->getNextNode() != end || end->getNumSuccessors() != 2 || branch->getCondition() != ok ||
                end->getSuccessor(0) == end->getSuccessor(1)) return nullptr;
            return end->getSuccessor(0);
        }

        // Only the constructor, local aliases and one optional transfer may
        // own this value. Account for temporary copies on each control-flow
        // edge so that exactly the final release becomes a deallocation.
        bool trace_owner(object_site object, use_kind kind, llvm::SmallVectorImpl<llvm::CallInst*>& drops) {
            struct state {
                unsigned depth = 0;
                bool transferred = false;
                bool initializing = false;
                bool operator==(const state&) const = default;
            };
            auto* success = object.checked_call ? construction_success(*object.value) : nullptr;
            if (object.checked_call && !success) return false;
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
                        current.initializing = object.destructor && object.value->getCalledFunction()->getName() == "std.detail.native.new_finalizable_class";
                    } else if (accesses.contains(&op)) {
                        if (!current.depth) return false;
                        if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) {
                            if (object.preserve_offsets && borrows_locally(*call, *object.value)) continue;
                            if (!is_release(*call)) ++current.depth;
                            else if (--current.depth == 0) {
                                if (current.transferred || current.initializing) return false;
                                drops.push_back(call);
                            }
                        } else {
                            if (current.transferred) return false;
                            auto* store = llvm::dyn_cast<llvm::StoreInst>(&op);
                            if (store && store->getValueOperand() == object.value) current.transferred = true;
                            if (store && store->getValueOperand() == object.destructor) {
                                const auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(store->getPointerOperand());
                                if (field && finalizer_slot(*field, object.destructor)) current.initializing = false;
                            }
                        }
                    } else if (current.transferred && current.depth > 1 && llvm::isa<llvm::CallBase>(op)) {
                        // A reentrant call might replace the published owner
                        // before the assigning expression drops its temporary.
                        return false;
                    }
                }
                // Once only the destination remains, the source is dead.
                if (current.transferred && current.depth == 1) current = {};
                if (auto* exit = llvm::dyn_cast<llvm::ReturnInst>(block->getTerminator())) {
                    const bool transfer = kind == use_kind::returned || (kind == use_kind::checked_return && exit->getReturnValue() == object.value);
                    if (current.initializing || current.depth != (transfer ? 1u : 0u)) return false;
                }
                for (auto* next : llvm::successors(block)) {
                    const auto edge = success && block == object.value->getParent() && next != success ? state{} : current;
                    auto [it, inserted] = incoming.try_emplace(next, edge);
                    if (inserted) pending.push_back(next);
                    else if (it->second != edge) return false;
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

        // Only out-of-line borrows need padding for the original offsets.
        // Empty instances still have distinct identities.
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

        void rewrite_fields(llvm::Value& handle, llvm::Value* destination, llvm::StructType* payload) {
            for (auto* user : llvm::make_early_inc_range(handle.users())) {
                if (auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
                    if (!payload) continue;
                    // The only admitted prefix access installs the callback.
                    if (field->getSourceElementType()->isPointerTy()) {
                        llvm::cast<llvm::StoreInst>(*field->user_begin())->eraseFromParent();
                        field->eraseFromParent();
                        continue;
                    }
                    llvm::IRBuilder<> builder(field);
                    const auto index = llvm::cast<llvm::ConstantInt>(field->getOperand(2))->getZExtValue();
                    field->replaceAllUsesWith(builder.CreateStructGEP(payload, destination, index - class_header_fields));
                    field->eraseFromParent();
                } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(user); call && counter_call(*call)) {
                    call->eraseFromParent();
                }
            }
        }

        llvm::Value* allocate_slot(object_site object, std::uint64_t& used) {
            const auto& layout = object.value->getModule()->getDataLayout();
            llvm::Type* type = object.payload();
            const auto size = layout.getTypeAllocSize(type).getFixedValue();
            // Empty instances still need distinct addresses for identity tests.
            if (!size) type = llvm::Type::getInt8Ty(object.value->getContext());
            auto alignment = layout.getPrefTypeAlign(type);
            if (object.hierarchy || (object.destructor && object.preserve_offsets)) alignment = std::max(alignment, layout.getPointerABIAlignment(0));
            std::uint64_t padding = 0;
            if (object.preserve_offsets && object.storage->isPacked() && !object.children->isZero()) {
                // A side-count handle points one byte before the aligned payload.
                // Keep this offset for non-inlined borrows and pass the aligned
                // address to the same private initializer as bare payloads.
                auto* prefix = llvm::dyn_cast<llvm::ArrayType>(object.storage->getElementType(0));
                if (!prefix || prefix->getNumElements() != 1 || !prefix->getElementType()->isIntegerTy(8)) return nullptr;
                auto* payload = llvm::StructType::get(type->getContext(), object.storage->elements().drop_front(class_header_fields));
                if (!use_side_counts(layout, payload, object.children->getZExtValue())) return nullptr;
                alignment = layout.getABITypeAlign(payload);
                padding = alignment.value() - 1;
                type = llvm::ArrayType::get(prefix->getElementType(), size + padding);
            }
            const auto bytes = llvm::alignTo(std::max<std::uint64_t>(1, size + padding), alignment);
            if (bytes > stack_budget - used) return nullptr;
            used += bytes;
            auto& entry = object.value->getFunction()->getEntryBlock();
            llvm::IRBuilder<> builder(&entry, entry.begin());
            auto* slot = builder.CreateAlloca(type, nullptr, "local.object");
            slot->setAlignment(alignment);
            if (padding) return builder.CreateConstGEP1_64(builder.getInt8Ty(), slot, padding, "local.handle");
            return slot;
        }

        // A local iterator can own the collection it traverses. The stack
        // slot is reused across loop iterations, so clear the owned prefix
        // at each construction, including paths with a throwing initializer.
        void manage_child_slots(object_site object, llvm::Value* slot, llvm::ArrayRef<llvm::CallInst*> drops) {
            llvm::IRBuilder<> init(object.value);
            auto* type = object.payload();
            const auto first = object.preserve_offsets ? class_header_fields : 0u;
            const auto count = static_cast<unsigned>(object.children->getZExtValue());
            auto* null = llvm::ConstantPointerNull::get(init.getPtrTy());
            for (unsigned i = 0; i < count; ++i)
                init.CreateAlignedStore(null, init.CreateStructGEP(type, slot, first + i), llvm::Align(1));
            auto release = object.value->getModule()->getOrInsertFunction("std.detail.native.release", init.getVoidTy(), init.getPtrTy());
            for (auto* drop : drops) {
                llvm::IRBuilder<> cleanup(drop);
                for (unsigned i = count; i != 0; --i) {
                    auto* field = cleanup.CreateStructGEP(type, slot, first + i - 1);
                    cleanup.CreateCall(release, {cleanup.CreateAlignedLoad(init.getPtrTy(), field, llvm::Align(1))});
                }
            }
        }

        class class_promotion {
            struct factory {
                object_site result;
                llvm::SmallVector<llvm::CallInst*> failure_drops;
                llvm::Function* initializer = nullptr;
                llvm::Function* unique = nullptr;
            };

            llvm::MapVector<llvm::Function*, factory> factories;
            llvm::MapVector<llvm::GlobalVariable*, llvm::SmallVector<object_site>> globals;

            llvm::DenseMap<llvm::Function*, llvm::Function*> destructors;

            llvm::Function* local_destructor(object_site object) {
                auto*& local = destructors[object.destructor];
                if (local) return local;
                llvm::ValueToValueMapTy mapping;
                local = llvm::CloneFunction(object.destructor, mapping);
                local->setName(object.destructor->getName() + ".local");
                local->setLinkage(llvm::GlobalValue::InternalLinkage);
                local->setDSOLocal(true);
                local->setComdat(nullptr);
                auto* receiver = local->getArg(0);
                rewrite_fields(*receiver, receiver, object.payload());
                return local;
            }

            llvm::MapVector<llvm::Function*, llvm::Function*> constructors;

            // Specialize the existing in-place entry, including every call to a
            // base constructor. Reject the entire chain if any level publishes
            // this or depends on the heap prefix.
            bool prepare_constructor(llvm::Function& local, llvm::StructType* storage) {
                auto* slot = local.getArg(local.arg_size() - 1);
                if (!slot->getType()->isPointerTy()) return false;
                for (auto* user : llvm::make_early_inc_range(slot->users())) {
                    auto* test = llvm::dyn_cast<llvm::ICmpInst>(user);
                    if (!test || !test->isEquality() || !llvm::isa<llvm::ConstantPointerNull>(test->getOperand(1))) continue;
                    test->replaceAllUsesWith(llvm::ConstantInt::get(test->getType(), test->getPredicate() == llvm::CmpInst::ICMP_NE));
                    test->eraseFromParent();
                }
                llvm::removeUnreachableBlocks(local);
                promote_handles(local);
                expose_borrows(local, slot);
                for (auto& block : local) {
                    auto* result = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
                    if (result && result->getReturnValue() != slot) return false;
                }
                for (auto* user : llvm::make_early_inc_range(slot->users())) {
                    if (auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
                        if (!hierarchy_field(*field, storage)) return false;
                        continue;
                    }
                    if (llvm::isa<llvm::ReturnInst>(user)) continue;
                    auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                    if (!call) return false;
                    if (counter_call(*call)) {
                        call->eraseFromParent();
                        continue;
                    }
                    auto* callee = call->getCalledFunction();
                    auto* parent = llvm::dyn_cast<llvm::StructType>(storage->getElementType(0));
                    if (!callee || !callee->hasFnAttribute("jvav.class_destination") || !parent ||
                        call->getArgOperand(call->arg_size() - 1) != slot || llvm::count(call->args(), slot) != 1) return false;
                    for (const auto* use : call->users()) {
                        const auto* drop = llvm::dyn_cast<llvm::CallInst>(use);
                        if (!drop || !is_release(*drop)) return false;
                    }
                    auto* base = local_constructor(*callee, parent);
                    if (!base) return false;
                    for (auto* use : llvm::make_early_inc_range(call->users())) llvm::cast<llvm::CallInst>(use)->eraseFromParent();
                    call->setCalledFunction(base);
                    call->setAttributes(base->getAttributes());
                }
                return true;
            }

            llvm::Function* local_constructor(llvm::Function& function, llvm::StructType* storage) {
                if (auto it = constructors.find(&function); it != constructors.end()) return it->second;
                constructors[&function] = nullptr;
                if (function.isDeclaration() || function.isInterposable() || !enabled(function)) return nullptr;
                llvm::ValueToValueMapTy mapping;
                auto* local = llvm::CloneFunction(&function, mapping);
                local->setName(function.getName() + ".init_local");
                local->setLinkage(llvm::GlobalValue::InternalLinkage);
                local->setDSOLocal(true);
                local->setComdat(nullptr);
                local->removeFnAttr(owned_result);
                local->removeFnAttr("jvav.class_destination");
                if (!prepare_constructor(*local, storage)) {
                    local->eraseFromParent();
                    return nullptr;
                }
                return constructors[&function] = local;
            }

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
                if (stack) variant->removeFnAttr("jvav.exception_out");
                return variant;
            }

            void replace_allocation(object_site object, llvm::Value* slot) {
                auto* callee = object.value->getCalledFunction();
                if (object.hierarchy && callee->hasFnAttribute("jvav.class_destination")) {
                    auto* local = constructors.lookup(callee);
                    llvm::SmallVector<llvm::Value*> arguments(object.value->args());
                    arguments.back() = slot;
                    auto* call = llvm::IRBuilder<>(object.value).CreateCall(local, arguments);
                    call->setCallingConv(local->getCallingConv());
                    call->setAttributes(local->getAttributes());
                } else if (auto it = factories.find(callee); it != factories.end()) {
                    auto* variant = declare_variant(*callee, it->second, slot ? placement::stack : placement::unique_heap);
                    llvm::SmallVector<llvm::Value*> arguments(object.value->args());
                    if (slot) {
                        // A non-inlined borrower uses the ordinary field offsets.
                        // Only the private factory takes the payload address.
                        auto* payload = slot;
                        if (object.preserve_offsets && object.storage->getNumElements() > class_header_fields)
                            payload = llvm::IRBuilder<>(object.value).CreateStructGEP(object.storage, slot, class_header_fields);
                        arguments.push_back(payload);
                    }
                    auto* call = llvm::IRBuilder<>(object.value).CreateCall(variant, arguments);
                    call->setCallingConv(variant->getCallingConv());
                    call->setAttributes(variant->getAttributes());
                    if (!slot) slot = call;
                } else if (!slot) {
                    slot = unique_layout(object).allocate(*object.value);
                }
                rewrite_fields(*object.value, slot, object.hierarchy || object.preserve_offsets ? nullptr : object.payload());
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
                    // The trailing argument is now the destination. The exception
                    // pointer, if any, stays in its original position in this clone.
                    variant->removeFnAttr("jvav.exception_out");
                    variant->setMetadata("jvav.single_exception", nullptr);
                    destination = variant->getArg(function.arg_size());
                    destination->setName("result");
                    for (auto* result : returns) {
                        llvm::IRBuilder<>(result).CreateRetVoid();
                        result->eraseFromParent();
                    }
                }
                auto* value = llvm::cast<llvm::CallInst>(mapping.lookup(source.result.value));
                // On failure no object reaches the caller. Release any remaining
                // owned fields at the original last drop, before leaving the factory.
                if (destination && !source.failure_drops.empty() && !source.result.children->isZero()) {
                    llvm::SmallVector<llvm::CallInst*> drops;
                    for (auto* drop : source.failure_drops) drops.push_back(llvm::cast<llvm::CallInst>(mapping.lookup(drop)));
                    manage_child_slots(source.result.at(value), destination, drops);
                }
                replace_allocation(source.result.at(value), destination);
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

            llvm::DenseMap<llvm::CallInst*, object_site> appended;
            llvm::SmallSetVector<llvm::Function*, 8> builders;

            void promote_sequences() {
                // Group candidate producers by the SSA owner or the stack
                // slot supplying it. Each root needs just one full proof.
                llvm::DenseMap<llvm::Value*, object_site> producers;
                for (auto& [source, site] : appended) {
                    auto* append = llvm::cast<llvm::CallInst>(*source->user_begin());
                    auto* owner = append->getArgOperand(0);
                    if (auto* read = llvm::dyn_cast<llvm::LoadInst>(owner)) owner = read->getPointerOperand();
                    producers.try_emplace(owner, site);
                }
                for (auto* function : builders) {
                    llvm::SmallVector<llvm::CallInst*> roots;
                    for (auto& op : llvm::instructions(function)) {
                        auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                        auto* target = call ? call->getCalledFunction() : nullptr;
                        if (target && target->hasFnAttribute("jvav.vector.empty")) roots.push_back(call);
                    }
                    for (auto* root : roots) {
                        llvm::Value* key = root;
                        if (root->hasOneUse())
                            if (auto* publish = llvm::dyn_cast<llvm::StoreInst>(*root->user_begin())) key = publish->getPointerOperand();
                        auto candidate = producers.find(key);
                        if (candidate == producers.end()) continue;
                        auto first = candidate->second;
                        if (first.destructor && !private_destructor(first)) continue;
                        auto* payload = first.payload();
                        llvm::Type* cell = payload;
                        if (!function->getParent()->getDataLayout().getTypeAllocSize(cell))
                            cell = llvm::Type::getInt8Ty(function->getContext());
                        auto fresh = [&](llvm::CallInst& site) {
                            auto it = appended.find(&site);
                            return it != appended.end() && it->second.storage == first.storage && it->second.destructor == first.destructor;
                        };
                        auto field = [&](llvm::GetElementPtrInst& gep) { return private_field(gep, first.storage); };
                        auto finalizer = [&] { return first.destructor ? local_destructor(first) : nullptr; };
                        llvm::SmallVector<llvm::CallInst*> consumed;
                        auto replace = [&](llvm::Instruction& source, llvm::Value* destination) {
                            if (auto* site = llvm::dyn_cast<llvm::CallInst>(&source)) {
                                consumed.push_back(site);
                                replace_allocation(appended.find(site)->second, destination);
                            } else {
                                rewrite_fields(source, destination, payload);
                                if (destination == &source) return;
                                source.replaceAllUsesWith(destination);
                                source.eraseFromParent();
                            }
                        };
                        if (!close_sequence(*root, cell, fresh, field, finalizer, replace)) continue;
                        for (auto* site : consumed) appended.erase(site);
                        producers.erase(candidate);
                    }
                }
            }

            llvm::MapVector<llvm::CallInst*, object_site> stored_objects;

            // One pool slot per creation site requires the allocation itself
            // to execute at most once. Indexed reads and writes may be in loops.
            static bool single_creation(llvm::CallInst& call) {
                auto* block = call.getParent();
                auto remaining = call.getFunction()->size();
                while (!block->isEntryBlock()) {
                    block = block->getSinglePredecessor();
                    if (!block || !--remaining) return false;
                }
                return true;
            }

            static bool private_accesses(llvm::Value& handle, llvm::StructType* storage) {
                for (auto* use : handle.users()) {
                    auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(use);
                    if (field && !private_field(*field, storage)) return false;
                }
                return true;
            }

            void promote_batch(class_arrays& group, object_site first, llvm::Type* cell, std::uint64_t& used) {
                auto* shape = group.batch_type(cell);
                if (!shape) return;
                auto& function = *first.value->getFunction();
                auto& module = *function.getParent();
                const auto& layout = module.getDataLayout();
                auto alignment = layout.getABITypeAlign(shape);
                const auto bytes = layout.getTypeAllocSize(shape).getFixedValue();
                // Avoid speculatively reserving a large batch on a cold path.
                if (bytes > 256 * 1024) return;
                auto& entry = function.getEntryBlock();
                llvm::IRBuilder<> builder(&entry, entry.begin());
                llvm::Instruction* pool;
                const auto stack = llvm::alignTo(bytes + 4, std::max(alignment, llvm::Align(4)));
                if (stack <= stack_budget - used) {
                    used += stack;
                    pool = builder.CreateAlloca(shape, nullptr, "class.batch");
                } else {
                    auto* word = first.children->getType();
                    auto* size = llvm::ConstantInt::get(word, bytes);
                    auto* align = llvm::ConstantInt::get(word, alignment.value());
                    auto allocate = module.getOrInsertFunction("std.detail.native.new_unique_class", builder.getPtrTy(), word, word, word);
                    auto release = module.getOrInsertFunction("std.detail.native.delete_unique_class", builder.getVoidTy(), builder.getPtrTy(), word, word);
                    pool = builder.CreateCall(allocate, {size, align, first.children}, "class.batch");
                    for (auto& block : function)
                        if (auto* end = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator()))
                            llvm::IRBuilder<>(end).CreateCall(release, {pool, size, align});
                }
                auto* payload = first.payload();
                auto* destructor = first.destructor ? local_destructor(first) : nullptr;
                group.lower_batch(*pool, *shape, destructor, [&](llvm::Instruction& source, llvm::Value* slot) {
                    if (auto* call = llvm::dyn_cast<llvm::CallInst>(&source)) {
                        replace_allocation(stored_objects.find(call)->second, slot);
                        return;
                    }
                    rewrite_fields(source, slot, payload);
                    source.replaceAllUsesWith(slot);
                    source.eraseFromParent();
                });
            }

            void promote_arrays(class_arrays& group, object_site first, std::uint64_t& used, bool native_batches) {
                for (auto* call : group.objects) {
                    auto it = stored_objects.find(call);
                    if (it == stored_objects.end() || it->second.storage != first.storage ||
                        it->second.destructor != first.destructor || !private_accesses(*call, first.storage)) return;
                }
                for (auto* load : group.loads)
                    if (!private_accesses(*load, first.storage)) return;

                if (first.destructor && (!group.plan_destruction() || !private_destructor(first))) return;
                auto& function = *first.value->getFunction();
                const auto& layout = function.getParent()->getDataLayout();
                auto* payload = first.payload();
                llvm::Type* cell = payload;
                if (!layout.getTypeAllocSize(cell)) cell = llvm::Type::getInt8Ty(function.getContext());
                auto* shape = llvm::ArrayType::get(cell, group.objects.size());
                auto alignment = layout.getPrefTypeAlign(shape);
                const auto bytes = llvm::alignTo(layout.getTypeAllocSize(shape).getFixedValue(), alignment) +
                    group.table_bytes(first.destructor != nullptr);
                if (bytes > stack_budget - used || !llvm::all_of(group.objects, [](auto* site) { return single_creation(*site); })) {
                    if (native_batches) promote_batch(group, first, cell, used);
                    return;
                }
                used += bytes;
                auto& entry = function.getEntryBlock();
                auto* pool = llvm::IRBuilder<>(&entry, entry.begin()).CreateAlloca(shape, nullptr, "class.pool");
                pool->setAlignment(alignment);
                auto* destructor = first.destructor ? local_destructor(first) : nullptr;
                group.lower(*pool, destructor, [&](llvm::LoadInst& load, llvm::Value* slot) {
                    rewrite_fields(load, slot, payload);
                    load.replaceAllUsesWith(slot);
                });
                for (unsigned i = 0; i < group.objects.size(); ++i) {
                    auto* owner = group.objects[i];
                    auto* slot = llvm::IRBuilder<>(owner).CreateConstGEP1_32(cell, pool, i);
                    replace_allocation(stored_objects.find(owner)->second, slot);
                }
            }

            void promote_arrays(llvm::DenseMap<llvm::Function*, std::uint64_t>& used, bool native_batches) {
                llvm::SmallPtrSet<llvm::CallInst*, 32> visited;
                for (auto [call, object] : stored_objects) {
                    if (visited.contains(call)) continue;
                    class_arrays group;
                    if (!group.collect(*call)) continue;
                    visited.insert(group.objects.begin(), group.objects.end());
                    promote_arrays(group, object, used[call->getFunction()], native_batches);
                }
            }

            void follow_returns(llvm::SmallVectorImpl<object_site>& sites, llvm::SmallVectorImpl<object_site>& locals, bool group_arrays, bool promote_children) {
                llvm::SmallPtrSet<llvm::Function*, 16> prepared;
                // Follow fresh results outwards through direct callers. Each
                // call site gets its own decision, even for the same factory.
                for (std::size_t i = 0; i < sites.size(); ++i) {
                    auto object = sites[i];
                    auto* function = object.value->getFunction();
                    if (prepared.insert(function).second) prepare_handles(*function, group_arrays && promote_children);
                    object.value->setMetadata(class_layout, nullptr);
                    object.value->setMetadata(class_descriptor, nullptr);
                    llvm::GlobalVariable* destination = nullptr;
                    const auto kind = classify(object, destination);
                    if (object.checked_call && kind != use_kind::local) continue;
                    if (kind == use_kind::escaped) {
                        if (group_arrays && promote_children && !object.hierarchy && !object.preserve_offsets && object.children->isZero() && object.value->hasOneUse()) {
                            auto* call = llvm::dyn_cast<llvm::CallInst>(*object.value->user_begin());
                            auto* target = call ? call->getCalledFunction() : nullptr;
                            if (target && target->hasFnAttribute("jvav.vector.append") && call->arg_size() == 2 && call->getArgOperand(1) == object.value) {
                                appended.try_emplace(object.value, object);
                                builders.insert(function);
                            }
                        }
                        if (group_arrays && !object.hierarchy && object.children->isZero() &&
                            llvm::any_of(object.value->users(), [](auto* u) { return llvm::isa<llvm::StoreInst>(u); })) stored_objects.try_emplace(object.value, object);
                        continue;
                    }
                    if (object.hierarchy) {
                        if (kind == use_kind::stored || (kind == use_kind::returned && function->hasFnAttribute("jvav.class_destination"))) continue;
                        auto* callee = object.value->getCalledFunction();
                        if (callee->hasFnAttribute("jvav.class_destination") && !local_constructor(*callee, object.storage)) continue;
                    }
                    if (!object.destructor && kind == use_kind::stored) globals[destination].push_back(object);
                    if (kind == use_kind::local) locals.push_back(object);
                    const bool checked = kind == use_kind::checked_return;
                    if (kind != use_kind::returned && !(checked && promote_children)) continue;
                    llvm::SmallVector<llvm::CallInst*> drops;
                    if (!trace_owner(object, kind, drops) || (!checked && !drops.empty())) continue;
                    // A wrapper may delegate construction into its destination when
                    // it can only fail before creation, or when the result has no
                    // owned fields. Only a direct allocation can clean up partially
                    // initialized child slots on a later failure.
                    if (!drops.empty() && !object.children->isZero() &&
                        object.value->getCalledFunction()->getName() != "std.detail.native.new_shared_class") continue;
                    if (!factories.try_emplace(function, factory{object, std::move(drops)}).second) continue;
                    for (auto& use : function->uses()) {
                        auto* call = llvm::dyn_cast<llvm::CallInst>(use.getUser());
                        if (!call || !call->isCallee(&use) || call->getCalledFunction() != function ||
                            call->isMustTailCall() || call->hasOperandBundles() || !enabled(*call->getFunction())) continue;
                        auto result = object.at(call);
                        result.checked_call = checked;
                        sites.push_back(result);
                    }
                }
            }

        public:
            void run(llvm::SmallVectorImpl<object_site>& sites, bool group_arrays, bool promote_children) {
                llvm::SmallVector<object_site> locals;
                follow_returns(sites, locals, group_arrays, promote_children);
                llvm::DenseMap<llvm::Function*, std::uint64_t> used;
                for (auto object : locals) {
                    llvm::SmallVector<llvm::CallInst*> drops;
                    const bool owns_fields = !object.children->isZero();
                    const bool allow_children = !object.destructor || (object.preserve_offsets && !object.checked_call && object.children->isOne());
                    const bool stack_children = owns_fields && promote_children && allow_children && !object.hierarchy && object.children->getZExtValue() <= 8;
                    if (owns_fields && object.preserve_offsets && !stack_children) continue;
                    // The container borrow pass uses the empty handle-vector
                    // factory to prove ownership of individual element slots.
                    if (object.destructor && object.preserve_offsets && (!group_arrays || object.storage->isPacked() ||
                        object.value->getCalledFunction()->hasFnAttribute("jvav.vector.empty"))) continue;
                    if ((object.checked_call || object.destructor || object.preserve_offsets || stack_children) && !trace_owner(object, use_kind::local, drops)) continue;
                    if (object.destructor && !private_destructor(object)) continue;
                    if (!owns_fields || stack_children) {
                        if (auto* slot = allocate_slot(object, used[object.value->getFunction()])) {
                            if (object.destructor) {
                                // Forwarded borrows use normal field offsets, so the
                                // checked destructor can use its original receiver.
                                auto* destructor = object.preserve_offsets ? object.destructor : local_destructor(object);
                                for (auto* drop : drops)
                                    llvm::IRBuilder<>(drop).CreateCall(destructor, {slot})->setCallingConv(destructor->getCallingConv());
                            }
                            // Run the destructor while its owned fields are still live.
                            if (stack_children) manage_child_slots(object, slot, drops);
                            replace_allocation(object, slot);
                            continue;
                        }
                    }
                    if (object.checked_call || object.destructor || object.hierarchy || (owns_fields && object.preserve_offsets)) continue;
                    // The shared unique-heap factory variant returns a packed
                    // payload. It cannot also serve callers needing ABI offsets.
                    if (object.preserve_offsets) {
                        if (factories.contains(object.value->getCalledFunction())) continue;
                    } else if (!stack_children && !trace_owner(object, use_kind::local, drops)) continue;
                    const unique_layout layout(object);
                    for (auto* drop : drops) layout.destroy(*drop);
                    replace_allocation(object, nullptr);
                }
                promote_arrays(used, promote_children);
                promote_sequences();
                for (auto& [global, sources] : globals) promote_global(*global, sources);
                // Forwarders were discovered after their sources. Build them
                // first so their destination propagates back to the constructor.
                for (auto& [function, source] : llvm::reverse(factories)) {
                    if (source.initializer) define_variant(*function, source, source.initializer);
                    if (source.unique) define_variant(*function, source, source.unique);
                    if (function->hasLocalLinkage() && function->use_empty()) function->eraseFromParent();
                }
                for (auto& [source, local] : constructors)
                    if (local && local->use_empty()) local->eraseFromParent();
            }
        };
    }

    void mark_class_allocation(llvm::CallInst& allocation, llvm::StructType* storage, llvm::Function* destructor) {
        // Preserve the complete layout through bitcode linking and inlining.
        auto* type = llvm::ConstantAsMetadata::get(llvm::PoisonValue::get(storage));
        auto* callback = destructor ? llvm::ConstantAsMetadata::get(destructor) : nullptr;
        allocation.setMetadata(class_layout, llvm::MDNode::get(allocation.getContext(), {type, callback}));
    }

    void mark_constructed_class(llvm::CallInst& object, llvm::Constant* descriptor, llvm::StructType* storage) {
        auto* layout = storage ? llvm::ConstantAsMetadata::get(llvm::PoisonValue::get(storage)) : nullptr;
        object.setMetadata(class_descriptor, llvm::MDNode::get(object.getContext(), {llvm::ConstantAsMetadata::get(descriptor), layout}));
    }

    void mark_virtual_method(llvm::LoadInst& target, unsigned slot) {
        auto* index = llvm::ConstantInt::get(llvm::Type::getInt32Ty(target.getContext()), slot);
        target.setMetadata(virtual_method, llvm::MDNode::get(target.getContext(), llvm::ConstantAsMetadata::get(index)));
    }

    void promote_local_classes(llvm::Module& module, bool group_arrays, bool promote_children) {
        llvm::SmallVector<llvm::CallInst*> instances;
        llvm::SmallVector<llvm::LoadInst*> methods;
        for (auto& function : module) {
            if (function.isDeclaration()) continue;
            if (group_arrays && enabled(function)) resolve_block_entries(function);
            resolve_virtual_methods(function, instances, methods);
        }
        // Keep method markers until all callers have had a chance to inline a
        // small forwarding body, independent of definition order.
        for (auto* load : methods) {
            load->setMetadata(virtual_method, nullptr);
            if (load->use_empty()) llvm::RecursivelyDeleteTriviallyDeadInstructions(load);
        }
        infer_class_borrows(module);
        llvm::SmallVector<object_site> sites;
        auto* none = llvm::ConstantInt::get(module.getDataLayout().getIntPtrType(module.getContext()), 0);
        for (auto* call : instances) {
            auto* type = llvm::cast<llvm::ConstantAsMetadata>(call->getMetadata(class_descriptor)->getOperand(1))->getValue()->getType();
            auto* target = call->getCalledFunction();
            if (target->getName() == "std.detail.native.new_finalizable_class" ||
                (target->hasFnAttribute("jvav.class_destination") && llvm::isa<llvm::ConstantPointerNull>(call->getArgOperand(call->arg_size() - 1))))
                sites.push_back({call, llvm::cast<llvm::StructType>(type), none, nullptr, true});
            else call->setMetadata(class_descriptor, nullptr);
        }
        for (auto name : {"std.detail.native.new_shared_class", "std.detail.native.new_finalizable_class"}) {
            auto* factory = module.getFunction(name);
            if (!factory || !factory->isDeclaration()) continue;
            for (auto* user : factory->users()) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                auto* marker = call ? call->getMetadata(class_layout) : nullptr;
                if (!marker) continue;
                auto* type = llvm::cast<llvm::ConstantAsMetadata>(marker->getOperand(0))->getValue()->getType();
                auto* callback = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(marker->getOperand(1));
                auto* destructor = callback ? llvm::cast<llvm::Function>(callback->getValue()) : nullptr;
                if (enabled(*call->getFunction())) sites.push_back({call, llvm::cast<llvm::StructType>(type), llvm::cast<llvm::ConstantInt>(call->getArgOperand(1)), destructor});
                else call->setMetadata(class_layout, nullptr);
            }
        }
        class_promotion{}.run(sites, group_arrays, promote_children);
        for (auto name : { "std.detail.native.new_shared_class", "std.detail.native.new_finalizable_class", "std.detail.native.retain", "std.detail.native.release" }) {
            auto* helper = module.getFunction(name);
            if (helper && helper->isDeclaration() && helper->use_empty()) helper->eraseFromParent();
        }
    }
}
