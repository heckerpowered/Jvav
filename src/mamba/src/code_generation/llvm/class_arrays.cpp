#include "class_arrays.h"

#include <llvm/ADT/MapVector.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Analysis/ConstantFolding.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>

namespace mamba::codegen {
    namespace {
        bool runtime_call(llvm::CallInst& call, llvm::StringRef name, unsigned arguments) {
            auto* target = call.getCalledFunction();
            return target && target->isDeclaration() && target->getName() == name &&
                call.arg_size() == arguments && !call.hasOperandBundles();
        }

        bool counter(llvm::CallInst& call) {
            return runtime_call(call, "std.detail.native.retain", 1) || runtime_call(call, "std.detail.native.release", 1);
        }

        bool literal(llvm::Value* value, uint64_t expected) {
            auto* constant = llvm::dyn_cast<llvm::ConstantInt>(value);
            return constant && constant->equalsInt(expected);
        }

        // Array slots can only be addressed as whole pointers. Cleanup uses
        // constant byte offsets while subscripts use pointer-sized elements.
        llvm::Value* slot_index(llvm::GetElementPtrInst& field, llvm::AllocaInst& array) {
            auto* type = field.getSourceElementType();
            auto* index = field.getOperand(field.getNumOperands() - 1);
            if (!index->getType()->isIntegerTy()) return nullptr;
            if (type == array.getAllocatedType() && field.getNumIndices() == 2 && literal(field.getOperand(1), 0)) return index;
            if (field.getNumIndices() != 1) return nullptr;
            if (type->isPointerTy()) return index;
            auto* offset = llvm::dyn_cast<llvm::ConstantInt>(index);
            const unsigned stride = array.getModule()->getDataLayout().getPointerSize();
            if (!type->isIntegerTy(8) || !offset || offset->isNegative() || offset->getZExtValue() % stride) return nullptr;
            return llvm::ConstantInt::get(index->getType(), offset->getZExtValue() / stride);
        }
    }

    bool class_arrays::add_address(row& array, llvm::Instruction& address) {
        array.addresses.push_back(&address);
        for (auto* use : address.users()) {
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(use)) {
                if (!load->isSimple() || !load->getType()->isPointerTy()) return false;
                loads.insert(load);
                continue;
            }
            auto* store = llvm::dyn_cast<llvm::StoreInst>(use);
            if (!store || !store->isSimple() || store->getPointerOperand() != &address) return false;
            auto* value = store->getValueOperand();
            if (auto* call = llvm::dyn_cast<llvm::CallInst>(value)) objects.insert(call);
            else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value)) loads.insert(load);
            else if (!llvm::isa<llvm::ConstantPointerNull>(value)) return false;
            stores.push_back(store);
        }
        return true;
    }

    bool class_arrays::add_fixed(llvm::AllocaInst& storage) {
        auto* type = llvm::dyn_cast<llvm::ArrayType>(storage.getAllocatedType());
        if (!storage.isStaticAlloca() || storage.isArrayAllocation() || !type || !type->getElementType()->isPointerTy() ||
            !type->getNumElements() || type->getNumElements() > UINT32_MAX - mutable_slots) return false;
        mutable_slots += type->getNumElements();
        auto& array = rows.emplace_back();
        array.storage = &storage;
        array.length = type->getNumElements();
        for (auto* use : storage.users()) {
            if (auto* clear = llvm::dyn_cast<llvm::MemSetInst>(use)) {
                const auto bytes = storage.getModule()->getDataLayout().getTypeAllocSize(type);
                if (clear->isVolatile() || clear->getRawDest() != &storage ||
                    !literal(clear->getValue(), 0) || !literal(clear->getLength(), bytes)) return false;
                array.zeroes.push_back(clear);
                continue;
            }
            auto* address = llvm::dyn_cast<llvm::GetElementPtrInst>(use);
            if (!address || !slot_index(*address, storage) || !add_address(array, *address)) return false;
        }
        return true;
    }

    bool class_arrays::add_dynamic(llvm::CallInst& storage) {
        if (!runtime_call(storage, "std.detail.native.new_array", 3)) return false;
        const auto& layout = storage.getModule()->getDataLayout();
        auto* length = llvm::dyn_cast<llvm::ConstantInt>(storage.getArgOperand(0));
        if (!length || length->isZero() || length->getZExtValue() > 65536 ||
            !literal(storage.getArgOperand(1), layout.getPointerSize()) || !literal(storage.getArgOperand(2), 1)) return false;
        auto& array = rows.emplace_back();
        array.storage = &storage;
        array.length = length->getZExtValue();
        array.initial.resize(array.length);
        for (auto* user : storage.users()) {
            auto* call = llvm::dyn_cast<llvm::CallInst>(user);
            if (!call || call->arg_empty() || call->getArgOperand(0) != &storage) return false;
            if (counter(*call)) array.guards.push_back(call);
            else if (runtime_call(*call, "std.detail.native.array_length", 1)) array.lengths.push_back(call);
            else if (runtime_call(*call, "std.detail.native.payload", 1) && !array.payload) array.payload = call;
            else if (runtime_call(*call, "std.detail.native.array_at", 3)) {
                auto* stride = llvm::dyn_cast<llvm::Constant>(call->getArgOperand(2));
                if (!stride || !literal(llvm::ConstantFoldConstant(stride, layout), layout.getPointerSize())) return false;
                if (!llvm::all_of(call->users(), [](auto* u) { return llvm::isa<llvm::LoadInst>(u); }) || !add_address(array, *call)) return false;
            } else return false;
        }
        if (!array.payload) return false;
        // Only complete literal initializers qualify. The identity map is
        // immutable even when the fields of its objects subsequently change.
        for (auto* user : array.payload->users()) {
            auto* slot = llvm::dyn_cast<llvm::GetElementPtrInst>(user);
            if (!slot || !slot->getSourceElementType()->isPointerTy() || slot->getNumIndices() != 1 || !slot->hasOneUse()) return false;
            auto* index = llvm::dyn_cast<llvm::ConstantInt>(slot->getOperand(1));
            auto* store = llvm::dyn_cast<llvm::StoreInst>(*slot->user_begin());
            if (!index || index->getZExtValue() >= array.length || !store || !llvm::isa<llvm::CallInst>(store->getValueOperand())) return false;
            auto& value = array.initial[index->getZExtValue()];
            if (value || !add_address(array, *slot)) return false;
            value = store->getValueOperand();
        }
        return !llvm::is_contained(array.initial, nullptr);
    }

    bool class_arrays::follow_slot(llvm::Value* slot) {
        auto* address = llvm::dyn_cast<llvm::GetElementPtrInst>(slot);
        auto* base = address ? address->getPointerOperand() : slot;
        if (auto* allocation = llvm::dyn_cast<llvm::AllocaInst>(base))
            return address && (!arrays.insert(base) || add_fixed(*allocation));
        auto* helper = llvm::dyn_cast<llvm::CallInst>(base);
        if (!helper || !(address ? runtime_call(*helper, "std.detail.native.payload", 1) :
                                    runtime_call(*helper, "std.detail.native.array_at", 3))) return false;
        auto* array = llvm::dyn_cast<llvm::CallInst>(helper->getArgOperand(0));
        return array && (!arrays.insert(array) || add_dynamic(*array));
    }

    bool class_arrays::collect(llvm::CallInst& first) {
        objects.insert(&first);
        unsigned source = 0, read = 0;
        while (source < objects.size() || read < loads.size()) {
            llvm::Value* value;
            if (source < objects.size()) value = objects[source++];
            else {
                auto* load = loads[read++];
                if (!follow_slot(load->getPointerOperand())) return false;
                value = load;
            }
            for (auto* user : value->users()) {
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user)) {
                    if (store->getValueOperand() != value || !follow_slot(store->getPointerOperand())) return false;
                } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(user)) {
                    if (!counter(*call)) return false;
                    operations.push_back(call);
                } else if (auto* test = llvm::dyn_cast<llvm::ICmpInst>(user)) {
                    if (!test->isEquality()) return false;
                } else if (!llvm::isa<llvm::GetElementPtrInst>(user)) return false;
            }
        }
        return !rows.empty();
    }

    // Array aliases may be held across branches. A final release must have
    // the same incoming depth on every path, including a loop back edge.
    bool class_arrays::plan_destruction() {
        unsigned remaining = 4096;
        for (auto& array : rows) {
            if (!array.payload) continue;
            auto* start = &array.payload->getFunction()->getEntryBlock();
            llvm::DenseMap<llvm::BasicBlock*, unsigned> incoming;
            llvm::SmallVector<llvm::BasicBlock*> pending{start};
            incoming[start] = 0;
            while (!pending.empty()) {
                auto* block = pending.pop_back_val();
                unsigned depth = incoming.lookup(block);
                for (auto& instruction : *block) {
                    if (&instruction == array.storage) {
                        if (depth) return false;
                        depth = 1;
                        continue;
                    }
                    auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
                    if (!call || call->arg_empty() || call->getArgOperand(0) != array.storage) continue;
                    if (!depth) return false;
                    if (runtime_call(*call, "std.detail.native.retain", 1)) ++depth;
                    if (!runtime_call(*call, "std.detail.native.release", 1)) continue;
                    if (--depth == 0) {
                        if (array.length > remaining) return false;
                        remaining -= array.length;
                        array.drops.push_back(call);
                    }
                }
                if (depth && llvm::isa<llvm::ReturnInst>(block->getTerminator())) return false;
                for (auto* next : llvm::successors(block)) {
                    auto [it, inserted] = incoming.try_emplace(next, depth);
                    if (inserted) pending.push_back(next);
                    else if (it->second != depth) return false;
                }
            }
            if (array.drops.empty()) return false;
        }
        return true;
    }

    // Model a slot as one claim, even when it contains null. Replacing it
    // transfers the incoming claim and leaves one displaced claim to drop.
    // Clearing it creates a new empty claim. Count temporaries separately
    // and require the same balance on every incoming edge, including loops.
    unsigned class_arrays::live_bound() const {
        if (!mutable_slots || llvm::any_of(rows, [](const row& r) { return r.payload != nullptr; })) return 0;
        llvm::DenseMap<llvm::Instruction*, int> change;
        for (auto* object : objects) change[object] = 1;
        for (auto* op : operations) change[op] = runtime_call(*op, "std.detail.native.release", 1) ? -1 : 1;
        for (auto* store : stores)
            if (llvm::isa<llvm::ConstantPointerNull>(store->getValueOperand())) change[store] = 1;

        auto* start = &objects.front()->getFunction()->getEntryBlock();
        llvm::DenseMap<llvm::BasicBlock*, uint64_t> incoming;
        llvm::SmallVector<llvm::BasicBlock*> pending{start};
        incoming[start] = 0;
        uint64_t peak = 0;
        while (!pending.empty()) {
            auto* block = pending.pop_back_val();
            auto depth = incoming.lookup(block);
            for (auto& op : *block) {
                auto delta = change.lookup(&op);
                if (delta < 0 && !depth) return 0;
                depth += delta;
                peak = std::max(peak, depth);
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(&op))
                    if (call->isMustTailCall() || call->hasFnAttr(llvm::Attribute::ReturnsTwice)) return 0;
            }
            auto* end = block->getTerminator();
            if (llvm::isa<llvm::ReturnInst>(end) && depth) return 0;
            if (llvm::isa<llvm::InvokeInst, llvm::ResumeInst, llvm::CleanupReturnInst, llvm::CatchSwitchInst>(end)) return 0;
            for (auto* next : llvm::successors(block)) {
                auto [it, inserted] = incoming.try_emplace(next, depth);
                if (inserted) pending.push_back(next);
                else if (it->second != depth) return 0;
            }
        }
        if (peak + mutable_slots >= UINT32_MAX) return 0;
        return static_cast<unsigned>(peak + mutable_slots);
    }

    llvm::StructType* class_arrays::batch_type(llvm::Type* cell) const {
        auto bound = live_bound();
        if (!bound) return nullptr;
        auto& context = cell->getContext();
        auto* key = llvm::IntegerType::get(context, bound <= UINT8_MAX ? 8 : bound <= UINT16_MAX ? 16 : 32);
        auto* word = llvm::Type::getInt32Ty(context);
        // Key zero represents an empty slot. The extra count cell lets
        // null releases touch the sentinel without accessing any payload.
        return llvm::StructType::get(context, {llvm::ArrayType::get(cell, bound), llvm::ArrayType::get(word, bound + 1), llvm::ArrayType::get(key, mutable_slots)});
    }

    // Within one block a retain starts with at least one existing owner
    // (or a null key). Additional retains of that SSA value buy protection
    // against intervening drops, each of which might alias it. Never let
    // two cancellations spend the same protection.
    static void cancel_private_pairs(llvm::SmallVectorImpl<llvm::CallInst*>& operations) {
        llvm::SmallPtrSet<llvm::CallInst*, 16> active(operations.begin(), operations.end());
        if (operations.empty()) return;
        for (auto& block : *operations.front()->getFunction()) {
            llvm::CallInst* first = nullptr;
            unsigned protection = 0;
            for (auto& op : block) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                if (!call || !active.contains(call)) continue;
                const bool retain = runtime_call(*call, "std.detail.native.retain", 1);
                if (!first) {
                    if (retain) first = call;
                    protection = 0;
                    continue;
                }
                const bool same = first->getArgOperand(0) == call->getArgOperand(0);
                if (retain) {
                    if (same) ++protection;
                } else if (same) {
                    active.erase(first);
                    active.erase(call);
                    first = nullptr;
                } else if (protection) --protection;
                else first = nullptr;
            }
        }
        llvm::erase_if(operations, [&](auto* op) {
            if (active.contains(op)) return false;
            op->eraseFromParent();
            return true;
        });
    }

    // A live count and a free-list link have disjoint lifetimes. Zero in
    // an unused cell means the next fresh identity follows it in memory.
    // Keep the release code shared, including in unrolled array cleanups.
    static llvm::Function* batch_release(llvm::Module& module, llvm::StructType& shape, llvm::Function* destructor) {
        llvm::IRBuilder<> b(module.getContext());
        auto* ptr = b.getPtrTy();
        auto* word = b.getInt32Ty();
        auto* type = llvm::FunctionType::get(b.getVoidTy(), {ptr, ptr, word}, false);
        auto* fn = llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage, "class.batch.release", module);
        auto* pool = fn->getArg(0);
        auto* head = fn->getArg(1);
        auto* id = fn->getArg(2);
        auto* start = llvm::BasicBlock::Create(module.getContext(), "entry", fn);
        auto* last = llvm::BasicBlock::Create(module.getContext(), "last", fn);
        auto* done = llvm::BasicBlock::Create(module.getContext(), "done", fn);
        b.SetInsertPoint(start);
        auto* counts = b.CreateStructGEP(&shape, pool, 1);
        auto* count = b.CreateGEP(word, counts, id);
        auto* old = b.CreateLoad(word, count);
        b.CreateStore(b.CreateSub(old, b.CreateZExt(b.CreateIsNotNull(id), word)), count);
        b.CreateCondBr(b.CreateICmpEQ(old, b.getInt32(1)), last, done);
        b.SetInsertPoint(last);
        if (destructor) {
            auto* cell = shape.getElementType(0)->getArrayElementType();
            auto* item = b.CreateGEP(cell, pool, b.CreateSub(id, b.getInt32(1)));
            b.CreateCall(destructor, {item})->setCallingConv(destructor->getCallingConv());
        }
        b.CreateStore(b.CreateLoad(word, head), count);
        b.CreateStore(id, head);
        b.CreateBr(done);
        b.SetInsertPoint(done);
        b.CreateRetVoid();
        return fn;
    }

    void class_arrays::lower_batch(llvm::Instruction& pool, llvm::StructType& shape, llvm::Function* destructor, llvm::function_ref<void(llvm::Instruction&, llvm::Value*)> replace) {
        cancel_private_pairs(operations);
        auto& module = *pool.getModule();
        llvm::IRBuilder<> entry(pool.getNextNode());
        auto* word = entry.getInt32Ty();
        auto* cell = shape.getElementType(0)->getArrayElementType();
        auto* key = llvm::cast<llvm::IntegerType>(shape.getElementType(2)->getArrayElementType());
        auto* head = entry.CreateAlloca(word, nullptr, "class.next");
        entry.CreateStore(entry.getInt32(1), head);
        auto* counts = entry.CreateStructGEP(&shape, &pool, 1, "class.counts");
        entry.CreateMemSet(counts, entry.getInt8(0), module.getDataLayout().getTypeAllocSize(shape.getElementType(1)), llvm::Align(4));
        auto* table = entry.CreateStructGEP(&shape, &pool, 2, "class.indices");
        auto* drop = batch_release(module, shape, destructor);

        llvm::DenseMap<llvm::Value*, llvm::Value*> slots;
        unsigned offset = 0;
        for (auto& array : rows) {
            auto* base = entry.CreateConstGEP1_32(key, table, offset);
            offset += array.length;
            for (auto* clear : array.zeroes) {
                llvm::IRBuilder<>(clear).CreateMemSet(base, entry.getInt8(0), array.length * (key->getBitWidth() / 8), llvm::Align(1));
                clear->eraseFromParent();
            }
            for (auto* address : array.addresses) {
                auto* index = slot_index(*llvm::cast<llvm::GetElementPtrInst>(address), *llvm::cast<llvm::AllocaInst>(array.storage));
                slots[address] = llvm::IRBuilder<>(address).CreateGEP(key, base, index);
            }
        }

        llvm::DenseMap<llvm::Value*, llvm::Value*> keys;
        for (auto* object : objects) {
            llvm::IRBuilder<> b(object);
            auto* id = b.CreateLoad(word, head, "class.id");
            auto* count = b.CreateGEP(word, counts, id);
            auto* link = b.CreateLoad(word, count);
            b.CreateStore(b.CreateSelect(b.CreateIsNull(link), b.CreateAdd(id, b.getInt32(1)), link), head);
            b.CreateStore(b.getInt32(1), count);
            keys[object] = id;
        }
        for (auto* load : loads) {
            llvm::IRBuilder<> b(load);
            keys[load] = b.CreateZExt(b.CreateLoad(key, slots.lookup(load->getPointerOperand()), "class.index"), word);
        }
        for (auto* store : stores) {
            llvm::IRBuilder<> b(store);
            auto* id = keys.lookup(store->getValueOperand());
            b.CreateStore(id ? b.CreateTrunc(id, key) : llvm::ConstantInt::get(key, 0), slots.lookup(store->getPointerOperand()));
            store->eraseFromParent();
        }
        for (auto* op : operations) {
            llvm::IRBuilder<> b(op);
            auto* id = keys.lookup(op->getArgOperand(0));
            if (runtime_call(*op, "std.detail.native.release", 1)) b.CreateCall(drop, {&pool, head, id});
            else {
                auto* count = b.CreateGEP(word, counts, id);
                b.CreateStore(b.CreateAdd(b.CreateLoad(word, count), b.CreateZExt(b.CreateIsNotNull(id), word)), count);
            }
            op->eraseFromParent();
        }
        auto materialize = [&](llvm::Instruction& source) {
            llvm::IRBuilder<> b(&source);
            auto* id = keys.lookup(&source);
            auto* slot = b.CreateGEP(cell, &pool, b.CreateSub(id, b.getInt32(1)));
            replace(source, b.CreateSelect(b.CreateIsNull(id), llvm::ConstantPointerNull::get(b.getPtrTy()), slot));
        };
        for (auto* load : loads) materialize(*load);
        for (auto* object : objects) materialize(*object);
        for (auto& array : rows) {
            for (auto* address : array.addresses) address->eraseFromParent();
            llvm::cast<llvm::Instruction>(array.storage)->eraseFromParent();
        }
    }

    unsigned class_arrays::count_bytes() const {
        // All persistent aliases are slots in these arrays. No other copy
        // survives a back edge (PHIs, external calls and other stores fail
        // collection). Include every temporary operation as an upper bound.
        uint64_t bound = 1 + operations.size() + mutable_slots;
        for (const auto& array : rows) bound += array.initial.size();
        return bound <= 255 ? 1 : bound <= 65535 ? 2 : bound <= UINT32_MAX ? 4 : 8;
    }

    unsigned class_arrays::table_bytes(bool finalizable) const {
        const unsigned keys = objects.size() + 1;
        if (mutable_slots > 4096) return UINT32_MAX;
        return mutable_slots * (keys <= 256 ? 1 : 2) + (finalizable ? keys * count_bytes() : 0);
    }

    void class_arrays::lower(llvm::AllocaInst& pool, llvm::Function* destructor, llvm::function_ref<void(llvm::LoadInst&, llvm::Value*)> replace) {
        llvm::IRBuilder<> entry(pool.getNextNode());
        auto* object = llvm::cast<llvm::ArrayType>(pool.getAllocatedType())->getElementType();
        // Index zero is reserved for cleared slots. The maximum number of
        // distinct objects is bounded by the per-function stack budget.
        auto* key = objects.size() <= 255 ? entry.getInt8Ty() : entry.getInt16Ty();
        llvm::DenseMap<llvm::Value*, llvm::Value*> keys;
        for (unsigned i = 0; i < objects.size(); ++i) keys[objects[i]] = llvm::ConstantInt::get(key, i + 1);

        llvm::DenseMap<llvm::Value*, llvm::Value*> slots;
        llvm::DenseMap<llvm::Constant*, llvm::GlobalVariable*> shared;
        for (auto& array : rows) {
            auto* shape = llvm::ArrayType::get(key, array.length);
            llvm::Value* table = nullptr;
            if (array.payload) {
                llvm::SmallVector<llvm::Constant*> indices;
                for (auto* value : array.initial) indices.push_back(llvm::cast<llvm::Constant>(keys.lookup(value)));
                // LLVM uniques the complete initializer, including order and
                // multiplicity. No runtime comparison or speculative aliasing.
                auto* init = llvm::ConstantArray::get(shape, indices);
                auto*& global = shared[init];
                if (!global) {
                    global = new llvm::GlobalVariable(*pool.getModule(), shape, true, llvm::GlobalValue::PrivateLinkage, init, ".jvav.class.indices");
                    global->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
                }
                table = global;
            } else {
                table = entry.CreateAlloca(shape, nullptr, "class.indices");
                for (auto* clear : array.zeroes) {
                    llvm::IRBuilder<>(clear).CreateMemSet(table, entry.getInt8(0), array.length * (key->getBitWidth() / 8), llvm::Align(1));
                    clear->eraseFromParent();
                }
            }

            for (auto* address : array.addresses) {
                llvm::IRBuilder<> builder(address);
                llvm::Value* index;
                if (array.payload) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(address);
                    if (!call) continue; // The constant initializer supplies this store.
                    index = call->getArgOperand(1);
                    auto* invalid = builder.CreateICmpUGE(index, builder.getInt32(array.length));
                    auto* fail = llvm::SplitBlockAndInsertIfThen(invalid, call, true);
                    llvm::IRBuilder<>(fail).CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
                    builder.SetInsertPoint(call);
                } else {
                    index = slot_index(*llvm::cast<llvm::GetElementPtrInst>(address), *llvm::cast<llvm::AllocaInst>(array.storage));
                }
                slots[address] = builder.CreateGEP(key, table, index);
            }
        }
        for (auto* load : loads) {
            llvm::IRBuilder<> builder(load);
            keys[load] = builder.CreateLoad(key, slots.lookup(load->getPointerOperand()), "class.index");
        }
        for (auto* store : stores) {
            if (auto* slot = slots.lookup(store->getPointerOperand())) {
                auto* index = keys.lookup(store->getValueOperand());
                llvm::IRBuilder<>(store).CreateStore(index ? index : llvm::ConstantInt::get(key, 0), slot);
            }
            store->eraseFromParent();
        }

        auto lookup = [&](llvm::IRBuilder<>& builder, llvm::Value* index) {
            auto* offset = builder.CreateSub(builder.CreateZExt(index, builder.getInt32Ty()), builder.getInt32(1));
            auto* pointer = builder.CreateGEP(object, &pool, offset);
            return builder.CreateSelect(builder.CreateIsNull(index), llvm::ConstantPointerNull::get(builder.getPtrTy()), pointer);
        };
        // With no observable destruction the whole pool expires together.
        // Otherwise keep an exact side count per identity, including aliases.
        if (destructor) {
            auto* type = entry.getIntNTy(count_bytes() * 8);
            auto* counts = entry.CreateAlloca(type, entry.getInt32(objects.size() + 1), "class.counts");
            for (unsigned i = 0; i <= objects.size(); ++i)
                entry.CreateStore(llvm::ConstantInt::get(type, i ? 1 : 0), entry.CreateGEP(type, counts, entry.getInt32(i)));

            auto change = [&](llvm::CallInst* at, llvm::Value* index, int delta) {
                llvm::IRBuilder<> builder(at);
                auto* cell = builder.CreateGEP(type, counts, builder.CreateZExt(index, builder.getInt32Ty()));
                auto* old = builder.CreateLoad(type, cell);
                auto* next = builder.CreateAdd(old, llvm::ConstantInt::getSigned(type, delta));
                builder.CreateStore(next, cell);
                if (delta >= 0) return;
                auto* last = builder.CreateAnd(builder.CreateIsNotNull(index), builder.CreateIsNull(next));
                llvm::IRBuilder<> destroy(llvm::SplitBlockAndInsertIfThen(last, at, false));
                destroy.CreateCall(destructor, {lookup(destroy, index)})->setCallingConv(destructor->getCallingConv());
            };
            for (auto* call : operations)
                change(call, keys.lookup(call->getArgOperand(0)), runtime_call(*call, "std.detail.native.release", 1) ? -1 : 1);

            for (const auto& array : rows) {
                if (array.drops.empty()) continue;
                // release_slots visits slots backwards. An identity can only
                // die at its lowest occurrence. Fold duplicates at that point
                // and keep the order of all observable finalizers.
                llvm::MapVector<llvm::Value*, int> multiplicity;
                for (auto* value : array.initial) ++multiplicity[value];
                for (auto* drop : array.drops)
                    for (auto [value, count] : llvm::reverse(multiplicity))
                        change(drop, keys.lookup(value), -count);
            }
        }
        for (auto* call : operations) call->eraseFromParent();
        for (auto* load : loads) {
            llvm::IRBuilder<> builder(load);
            replace(*load, lookup(builder, keys.lookup(load)));
            load->eraseFromParent();
        }
        for (auto& array : rows) {
            for (auto* address : array.addresses) address->eraseFromParent();
            for (auto* length : array.lengths) {
                length->replaceAllUsesWith(entry.getInt32(array.length));
                length->eraseFromParent();
            }
            for (auto* guard : array.guards) guard->eraseFromParent();
            if (array.payload) array.payload->eraseFromParent();
            llvm::cast<llvm::Instruction>(array.storage)->eraseFromParent();
        }
    }
}
