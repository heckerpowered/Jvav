#include <code_generation/llvm/reference_elision.h>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/KnownBits.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>

#include <optional>

namespace mamba::codegen {
    namespace {
        bool named(llvm::CallInst& call, llvm::StringRef name) {
            auto* target = call.getCalledFunction();
            return target && target->isDeclaration() && target->getName() == name && !call.hasOperandBundles();
        }

        bool operation(llvm::CallInst& call, llvm::StringRef name) {
            auto* target = call.getCalledFunction();
            return target && !target->isDeclaration() && !target->isInterposable() && !call.hasOperandBundles() && target->hasFnAttribute(name);
        }

        // The right-hand side is retained before computing the destination
        // address. Leave the index calculation in place. Only arithmetic and
        // reads of private integer locals may separate the retain and use.
        bool adjacent_effects(llvm::Instruction* retain, llvm::Instruction* use) {
            if (retain->getParent() != use->getParent()) return false;
            for (auto* op = retain->getNextNode(); op != use; op = op->getNextNode()) {
                if (!op) return false;
                if (llvm::isa<llvm::GetElementPtrInst>(op)) continue;
                if (!op->getType()->isIntegerTy()) return false;
                if (llvm::isa<llvm::BinaryOperator, llvm::CastInst>(op) && llvm::isSafeToSpeculativelyExecute(op)) continue;
                auto* load = llvm::dyn_cast<llvm::LoadInst>(op);
                auto* slot = load ? llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()) : nullptr;
                if (!slot || !load->isSimple() || !llvm::isAllocaPromotable(slot)) return false;
            }
            return true;
        }

        // A replacement is an exchange plus ownership effects. Recover the slot
        // from the body rather than the spelling of a subscript or method.
        // Only the receiver, a single buffer field and a scalar index may
        // participate in its address. No callback can observe a partial update.
        struct slot_effect {
            llvm::LoadInst* displaced = nullptr;
            llvm::StoreInst* write = nullptr;
            llvm::Argument* index = nullptr;
            bool computed_index = false;
            llvm::ReturnInst* result = nullptr;
            llvm::SmallVector<llvm::CallInst*, 4> counters;

            static llvm::Value* projection(llvm::Value* value) {
                auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(value);
                if (!extract || extract->getNumIndices() != 1) return value;
                auto* record = extract->getAggregateOperand();
                while (auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(record)) {
                    if (insert->getNumIndices() != 1) break;
                    if (insert->getIndices() == extract->getIndices()) return insert->getInsertedValueOperand();
                    record = insert->getAggregateOperand();
                }
                return value;
            }

            bool address(llvm::Function& fn, llvm::DominatorTree& dom) {
                auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(write->getPointerOperand());
                if (!field) return false;
                if (field->getNumIndices() == 1 && field->getSourceElementType()->isPointerTy()) {
                    auto* buffer = llvm::dyn_cast<llvm::LoadInst>(projection(field->getPointerOperand()));
                    if (!buffer || !buffer->isSimple()) return false;
                    auto* key = field->getOperand(1);
                    if (auto* load = llvm::dyn_cast<llvm::LoadInst>(key)) {
                        auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
                        if (!slot || !llvm::isAllocaPromotable(slot)) return false;
                        llvm::StoreInst* init = nullptr;
                        for (auto* user : slot->users()) {
                            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user)) {
                                if (init) return false;
                                init = store;
                            }
                        }
                        if (!init || !dom.dominates(init, load)) return false;
                        key = init->getValueOperand();
                    }
                    index = llvm::dyn_cast<llvm::Argument>(key);
                    // A computed subscript can map different arguments to
                    // the same location. Only the actual exchange is exact.
                    computed_index = !index && !llvm::isa<llvm::ConstantInt>(key);
                    field = llvm::dyn_cast<llvm::GetElementPtrInst>(buffer->getPointerOperand());
                }
                return field && field->getPointerOperand() == fn.getArg(0) && field->hasAllConstantIndices() &&
                    (field->getMetadata(plain_field) || field->getMetadata(finalizable_field));
            }

            bool analyze(llvm::Function& fn) {
                if (fn.isDeclaration() || fn.isInterposable() || fn.isVarArg() || !fn.getReturnType()->isVoidTy() ||
                    fn.arg_size() < 2 || fn.getInstructionCount() > 128 || fn.getSubprogram() ||
                    !fn.getAttributes().hasParamAttr(0, borrowed_class) || fn.hasFnAttribute(llvm::Attribute::OptimizeNone)) return false;
                auto* incoming = fn.getArg(fn.arg_size() - 1);
                if (!incoming->getType()->isPointerTy()) return false;
                unsigned budget = 512;
                for (auto& op : llvm::instructions(fn)) {
                    if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(&op)) {
                        if (result) return false;
                        result = ret;
                    } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&op)) {
                        if (!store->isSimple()) return false;
                        if (llvm::isa<llvm::AllocaInst>(store->getPointerOperand())) continue;
                        if (write || store->getValueOperand() != incoming) return false;
                        write = store;
                    } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) {
                        if (named(*call, "std.detail.native.retain") || named(*call, "std.detail.native.release")) counters.push_back(call);
                        else if (call->hasOperandBundles() || !read_only_access(call->getCalledFunction(), budget)) return false;
                    } else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(&op)) {
                        if (!load->isSimple()) return false;
                    } else if (llvm::isa<llvm::CallBase>(op) || op.mayHaveSideEffects()) return false;
                }
                if (!write || !result) return false;
                const bool borrowed = fn.getAttributes().hasParamAttr(incoming->getArgNo(), borrowed_class);
                if (counters.size() != (borrowed ? 4u : 3u)) return false;
                auto* acquire = counters[borrowed ? 1 : 0];
                auto* drop = counters[counters.size() - 2];
                auto* end = counters.back();
                displaced = llvm::dyn_cast_or_null<llvm::LoadInst>(acquire->getPrevNode());
                if (!displaced || !displaced->hasOneUse() || !displaced->getMetadata("jvav.count_layout") ||
                    displaced->getPointerOperand() != write->getPointerOperand() || acquire->getNextNode() != write ||
                    write->getNextNode() != drop || drop->getNextNode() != end ||
                    !named(*acquire, "std.detail.native.retain") || acquire->getArgOperand(0) != incoming ||
                    !named(*drop, "std.detail.native.release") || drop->getArgOperand(0) != displaced ||
                    !named(*end, "std.detail.native.release") || end->getArgOperand(0) != incoming) return false;
                if (borrowed && (!adjacent_effects(counters.front(), displaced) || !named(*counters.front(), "std.detail.native.retain") ||
                    counters.front()->getArgOperand(0) != incoming)) return false;
                llvm::DominatorTree dom(fn);
                if (!dom.dominates(write, result) || !address(fn, dom)) return false;
                // A single static store must execute exactly once per return.
                llvm::SmallPtrSet<llvm::BasicBlock*, 16> seen;
                llvm::SmallVector<llvm::BasicBlock*> pending{write->getParent()};
                while (!pending.empty()) {
                    for (auto* next : llvm::successors(pending.pop_back_val())) {
                        if (next == write->getParent()) return false;
                        if (seen.insert(next).second) pending.push_back(next);
                    }
                }
                return true;
            }
        };

        struct exchanges {
            llvm::DenseMap<llvm::Function*, std::optional<slot_effect>> effects;
            llvm::DenseMap<llvm::Function*, llvm::Function*> variants;

            const slot_effect* lookup(llvm::CallInst& call) {
                auto* fn = call.getCalledFunction();
                if (!fn || fn == call.getFunction() || call.hasOperandBundles() || call.isMustTailCall() || call.arg_size() != fn->arg_size()) return nullptr;
                auto [it, fresh] = effects.try_emplace(fn);
                if (fresh && !it->second.emplace().analyze(*fn)) it->second.reset();
                return it->second ? &*it->second : nullptr;
            }

            // Preserve all address calculations, guards and the store itself.
            // The caller becomes responsible for the displaced reference.
            llvm::CallInst* exchange(llvm::CallInst& call) {
                auto* fn = call.getCalledFunction();
                auto*& local = variants[fn];
                if (!local) {
                    const auto& effect = *effects.find(fn)->second;
                    auto* type = llvm::FunctionType::get(effect.displaced->getType(), fn->getFunctionType()->params(), false);
                    local = llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage, fn->getName() + ".exchange", fn->getParent());
                    llvm::ValueToValueMapTy mapping;
                    for (auto& arg : fn->args()) mapping[&arg] = local->getArg(arg.getArgNo());
                    llvm::SmallVector<llvm::ReturnInst*> returns;
                    llvm::CloneFunctionInto(local, fn, mapping, llvm::CloneFunctionChangeType::LocalChangesOnly, returns);
                    local->setDSOLocal(true);
                    local->setComdat(nullptr);
                    local->setDLLStorageClass(llvm::GlobalValue::DefaultStorageClass);
                    for (auto* counter : effect.counters) llvm::cast<llvm::Instruction>(mapping.lookup(counter))->eraseFromParent();
                    llvm::IRBuilder<>(returns.front()).CreateRet(mapping.lookup(effect.displaced));
                    returns.front()->eraseFromParent();
                }
                llvm::SmallVector<llvm::Value*> args(call.args());
                auto* result = llvm::IRBuilder<>(&call).CreateCall(local, args, "displaced");
                result->setCallingConv(call.getCallingConv());
                result->setAttributes(call.getAttributes());
                call.eraseFromParent();
                return result;
            }
        };

        // Before scalar promotion, an unchanged parameter can still be loaded
        // from a private stack slot on each iteration.
        bool invariant_index(llvm::Value* key, llvm::Loop& loop) {
            if (loop.isLoopInvariant(key)) return true;
            auto* load = llvm::dyn_cast<llvm::LoadInst>(key);
            if (!load || !load->isSimple()) return false;
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
            if (!slot || !loop.isLoopInvariant(slot) || !llvm::isAllocaPromotable(slot)) return false;
            return llvm::none_of(slot->users(), [&](auto* user) {
                return llvm::isa<llvm::StoreInst>(user) && loop.contains(llvm::cast<llvm::Instruction>(user));
            });
        }

        // A compact projection preserves equality of slot indices: only
        // discard bits proven constant for the entire expression. If the
        // projected range would use too much stack, account by identity.
        struct slot_domain {
            llvm::Value* key = nullptr;
            unsigned shift = 0;
            unsigned slots = 1;

            void project(llvm::Value* value, const llvm::DataLayout& layout, unsigned remaining) {
                key = value;
                const auto known = llvm::computeKnownBits(key, layout);
                const auto varying = ~(known.Zero | known.One);
                if (varying.isZero()) {
                    key = nullptr;
                    return;
                }
                shift = varying.countr_zero();
                const auto bits = varying.getActiveBits() - shift;
                const auto bytes = 2 * layout.getPointerSize() + 1;
                slots = bits < 32 && (1u << bits) <= remaining / bytes ? 1u << bits : 0;
            }

            llvm::Value* offset(llvm::IRBuilder<>& builder) const {
                if (!key) return builder.getInt32(0);
                auto* scaled = shift ? builder.CreateLShr(key, shift) : key;
                return builder.CreateAnd(scaled, slots - 1, "slot.offset");
            }
        };

        // For unbounded or sparse keys, the actual old and new references
        // suffice. No allocation depends on the largest user-supplied index.
        void defer_by_identity(llvm::CallInst& update, exchanges& methods, llvm::LoadInst* incoming, const slot_domain& domain, unsigned& remaining, llvm::BasicBlock& preheader, llvm::BasicBlock& exit) {
            auto* module = update.getModule();
            llvm::IRBuilder<> entry(&*update.getFunction()->getEntryBlock().getFirstInsertionPt());
            auto* ptr = entry.getPtrTy();
            auto* state = entry.CreateAlloca(ptr, nullptr, "ownership.log");
            llvm::IRBuilder<> begin(preheader.getTerminator());
            begin.CreateStore(llvm::ConstantPointerNull::get(ptr), state);
            const auto& layout = module->getDataLayout();
            auto* word = entry.getIntPtrTy(layout);
            auto* cache_type = llvm::ArrayType::get(ptr, 32);
            const auto bytes = layout.getTypeAllocSize(cache_type).getFixedValue();
            llvm::AllocaInst* cache = nullptr;
            if (domain.key && domain.key->getType() == word && remaining >= bytes) {
                remaining -= bytes;
                cache = entry.CreateAlloca(cache_type, nullptr, "slot.cache");
                begin.CreateStore(llvm::Constant::getNullValue(cache_type), cache);
            }
            auto* old = methods.exchange(update);
            llvm::IRBuilder<> step(old->getNextNode());
            auto* log = step.CreateLoad(ptr, state);
            llvm::IRBuilder<> finish(&*exit.getFirstInsertionPt());
            llvm::CallInst* commit;
            if (cache) {
                auto* width = llvm::ConstantInt::get(word, cache_type->getNumElements() / 2);
                auto* key = domain.shift ? step.CreateLShr(domain.key, domain.shift) : domain.key;
                auto record = module->getOrInsertFunction("std.detail.native.record_indexed", ptr, ptr, ptr, ptr, ptr, word, word);
                step.CreateStore(step.CreateCall(record, {log, old, incoming, cache, width, key}), state);
                auto settle = module->getOrInsertFunction("std.detail.native.settle_indexed", finish.getVoidTy(), ptr, ptr, word);
                commit = finish.CreateCall(settle, {finish.CreateLoad(ptr, state), cache, width});
            } else {
                auto record = module->getOrInsertFunction("std.detail.native.record_exchange", ptr, ptr, ptr, ptr);
                step.CreateStore(step.CreateCall(record, {log, old, incoming}), state);
                auto settle = module->getOrInsertFunction("std.detail.native.settle_owners", finish.getVoidTy(), ptr);
                commit = finish.CreateCall(settle, finish.CreateLoad(ptr, state));
            }
            commit->setMetadata("jvav.deferred_settlement", llvm::MDNode::get(module->getContext(), {}));
        }

        void defer_ownership(llvm::CallInst& update, exchanges& methods, llvm::LoadInst* incoming, const slot_domain& domain, llvm::BasicBlock& preheader, llvm::BasicBlock& exit) {
            auto* module = update.getModule();
            llvm::IRBuilder<> entry(&*update.getFunction()->getEntryBlock().getFirstInsertionPt());
            const auto slots = domain.slots;
            auto* owners = llvm::ArrayType::get(entry.getPtrTy(), slots);
            auto* first = entry.CreateAlloca(owners, nullptr, "first.owner");
            auto* last = entry.CreateAlloca(owners, nullptr, "last.owner");
            auto* flags = llvm::ArrayType::get(entry.getInt1Ty(), slots);
            auto* changed = entry.CreateAlloca(flags, nullptr, "slot.changed");
            llvm::IRBuilder<> begin(preheader.getTerminator());
            begin.CreateStore(llvm::Constant::getNullValue(owners), first);
            begin.CreateStore(llvm::Constant::getNullValue(owners), last);
            begin.CreateStore(llvm::Constant::getNullValue(flags), changed);
            auto* old = methods.exchange(update);
            llvm::IRBuilder<> step(old->getNextNode());
            auto* index = domain.offset(step);
            auto* initial = step.CreateInBoundsGEP(owners, first, {step.getInt32(0), index});
            auto* final = step.CreateInBoundsGEP(owners, last, {step.getInt32(0), index});
            auto* seen = step.CreateInBoundsGEP(flags, changed, {step.getInt32(0), index});
            auto* previous = step.CreateLoad(step.getPtrTy(), initial);
            step.CreateStore(step.CreateSelect(step.CreateLoad(step.getInt1Ty(), seen), previous, old), initial);
            step.CreateStore(incoming, final);
            step.CreateStore(step.getTrue(), seen);

            // Both operations accept null for untouched slots. Keeping the
            // two phases separate protects cycles and permutations. Use a
            // shared loop for multiple slots to bound the expanded atomic IR.
            llvm::IRBuilder<> finish(&*exit.getFirstInsertionPt());
            auto* tag = llvm::MDNode::get(module->getContext(), {});
            if (slots > 1) {
                auto* word = finish.getIntPtrTy(module->getDataLayout());
                auto* type = llvm::FunctionType::get(finish.getVoidTy(), {finish.getPtrTy(), finish.getPtrTy(), word}, false);
                auto helper = module->getOrInsertFunction("std.detail.native.settle_slots", type);
                auto* commit = finish.CreateCall(helper, {first, last, llvm::ConstantInt::get(word, slots)});
                commit->setIsNoInline();
                commit->setMetadata("jvav.deferred_settlement", tag);
            } else {
                auto* retain = module->getFunction("std.detail.native.retain");
                auto* release = module->getFunction("std.detail.native.release");
                finish.CreateCall(retain, finish.CreateLoad(finish.getPtrTy(), last))->setMetadata("jvav.deferred_settlement", tag);
                finish.CreateCall(release, finish.CreateLoad(finish.getPtrTy(), first))->setMetadata("jvav.deferred_settlement", tag);
            }
        }

        // One writer, one address calculation. Preserve each write and
        // bounds check. Only the first old owner and last new owner of each
        // slot contribute to the net change, even if the source aliases it.
        // The original owners remain live until every final retain completes.
        void settle_loop(llvm::Loop& loop, exchanges& methods, unsigned& remaining) {
            auto* preheader = loop.getLoopPreheader();
            auto* exit = loop.getExitBlock();
            if (!preheader || !exit || !loop.hasDedicatedExits() || !loop.isInnermost() || exit->isEHPad()) return;
            llvm::CallInst* update = nullptr;
            slot_domain domain;
            llvm::SmallVector<llvm::CallInst*> counters;
            unsigned budget = 1024;
            for (auto* block : loop.blocks()) {
                if (llvm::succ_empty(block)) return;
                for (auto& op : *block) {
                    if (!budget) return;
                    --budget;
                    if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) {
                        if (call->hasOperandBundles()) return;
                        if (named(*call, "std.detail.native.retain") || named(*call, "std.detail.native.release")) {
                            counters.push_back(call);
                            continue;
                        }
                        if (auto* effect = methods.lookup(*call)) {
                            if (update || !effect->write->getMetadata(nonreentrant_replacement) ||
                                !loop.isLoopInvariant(call->getArgOperand(0))) return;
                            if (effect->computed_index) domain.slots = 0;
                            else if (effect->index) {
                                auto* key = call->getArgOperand(effect->index->getArgNo());
                                if (!invariant_index(key, loop)) domain.project(key, call->getModule()->getDataLayout(), remaining);
                            }
                            update = call;
                        } else if (!read_only_access(call->getCalledFunction(), budget)) return;
                    } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&op)) {
                        auto* slot = llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand());
                        if (!slot || !store->isSimple() || !store->getValueOperand()->getType()->isIntegerTy() ||
                            !llvm::isAllocaPromotable(slot)) return;
                    } else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(&op)) {
                        if (!load->isSimple()) return;
                    } else if (llvm::isa<llvm::CallBase>(op) || op.mayHaveSideEffects()) return;
                }
            }
            if (!update) return;
            const auto arg = update->arg_size() - 1;
            auto* incoming = llvm::dyn_cast<llvm::LoadInst>(update->getArgOperand(arg));
            if (!incoming || !incoming->getMetadata(class_handle_load) || incoming->getParent() != update->getParent()) return;
            const bool borrowed = update->getCalledFunction()->getAttributes().hasParamAttr(arg, borrowed_class);
            auto* acquire = llvm::dyn_cast_or_null<llvm::CallInst>(incoming->getNextNode());
            if (!acquire || !adjacent_effects(acquire, update) || !named(*acquire, "std.detail.native.retain") ||
                acquire->getArgOperand(0) != incoming) return;
            auto* drop = borrowed ? llvm::dyn_cast_or_null<llvm::CallInst>(update->getNextNode()) : nullptr;
            if (borrowed && (!drop || !named(*drop, "std.detail.native.release") || drop->getArgOperand(0) != incoming)) return;
            // Other reads may carry expression guards. Match each pair in
            // one basic block so neither a branch nor a backedge can separate it.
            llvm::SmallPtrSet<llvm::Value*, 8> guards;
            for (auto* call : counters) {
                // Adaptive settlement may drop the last owner at the store.
                // Never elide a read guard that spans that exchange.
                if (call == acquire && !guards.empty()) return;
                if (call == acquire || call == drop) continue;
                auto* value = llvm::dyn_cast<llvm::LoadInst>(call->getArgOperand(0));
                if (!value || value == incoming || !value->getMetadata(class_handle_load) || value->getParent() != call->getParent()) return;
                if (named(*call, "std.detail.native.retain")) {
                    if (value->getNextNode() != call || !guards.insert(value).second) return;
                } else if (!guards.erase(value)) return;
            }
            if (!guards.empty()) return;
            const auto bytes = domain.slots * (2 * update->getModule()->getDataLayout().getPointerSize() + 1);
            if (domain.slots && bytes <= remaining) {
                remaining -= bytes;
                defer_ownership(*update, methods, incoming, domain, *preheader, *exit);
            } else defer_by_identity(*update, methods, incoming, domain, remaining, *preheader, *exit);
            for (auto* counter : counters) counter->eraseFromParent();
        }

        // Some containers return an owned copy instead of a slot. A private
        // entry can borrow that result if the only effect is its final retain.
        llvm::CallInst* result_retain(llvm::Function& getter) {
            llvm::CallInst* acquire = nullptr;
            unsigned budget = 512;
            for (auto& block : getter) {
                auto* ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
                if (!ret) continue;
                auto* value = llvm::dyn_cast_or_null<llvm::LoadInst>(ret->getReturnValue());
                auto* call = llvm::dyn_cast_or_null<llvm::CallInst>(ret->getPrevNode());
                if (acquire || !value || !value->getMetadata(class_handle_load) || !call ||
                    !named(*call, "std.detail.native.retain") || call->getArgOperand(0) != value) return nullptr;
                acquire = call;
            }
            if (!acquire || !read_only_access(&getter, budget, acquire)) return nullptr;
            return acquire;
        }

        struct getter_variants {
            llvm::DenseMap<llvm::Function*, llvm::Function*> variants;

            void borrow(llvm::CallInst& call, llvm::CallInst& acquire) {
                auto* original = call.getCalledFunction();
                auto*& local = variants[original];
                if (!local) {
                    llvm::ValueToValueMapTy mapping;
                    local = llvm::CloneFunction(original, mapping);
                    local->setLinkage(llvm::GlobalValue::InternalLinkage);
                    local->setDSOLocal(true);
                    local->setComdat(nullptr);
                    local->setName(original->getName() + ".borrow");
                    local->removeFnAttr("jvav.returns_owned_class");
                    llvm::cast<llvm::Instruction>(mapping.lookup(&acquire))->eraseFromParent();
                }
                call.setCalledFunction(local);
                call.removeFnAttr("jvav.returns_owned_class");
            }
        };

        // An inner collection may borrow from an outer one only while the
        // latter still has an owner. Keep its complete set of effects together.
        using nested_loans = llvm::SmallVector<llvm::SmallVector<llvm::Instruction*, 8>, 2>;

        // The destination is fresh, cannot be published and has no independent
        // elements. Its writes may only select references from live source slots.
        // Reject *any* other observable write or unproven call in the interval:
        // another argument, global or callback might alias a lending container.
        class loan {
            llvm::Function& function;
            exchanges& methods;
            llvm::SmallVector<llvm::CallInst*> replacements;
            llvm::CallInst* vector = nullptr;
            llvm::CallInst* array = nullptr;
            llvm::CallInst* drop = nullptr;
            llvm::StructType* layout = nullptr;
            unsigned length_index = 0;
            llvm::SmallPtrSet<llvm::Instruction*, 32> interval;
            llvm::SmallPtrSet<llvm::Instruction*, 16> allowed;
            llvm::SmallPtrSet<llvm::Value*, 16> elements;
            llvm::SmallPtrSet<llvm::Argument*, 4> lending_arrays;
            llvm::SmallPtrSet<llvm::CallInst*, 16> counters;
            llvm::SmallVector<llvm::Instruction*> writes;
            llvm::DenseMap<llvm::CallInst*, llvm::CallInst*> copies;

            bool select_vector(llvm::CallInst& create) {
                vector = &create;
                for (auto* user : create.users()) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                    if (!call || call->arg_empty() || call->getArgOperand(0) != vector) return false;
                    if (named(*call, "std.detail.native.release")) {
                        if (drop) return false;
                        drop = call;
                    } else if (operation(*call, "jvav.vector.append")) {
                        writes.push_back(call);
                        allowed.insert(call);
                    } else if (operation(*call, "jvav.vector.reserve")) allowed.insert(call);
                    else if (operation(*call, "jvav.reference_result")) {
                        for (auto* access : call->users()) {
                            auto* load = llvm::dyn_cast<llvm::LoadInst>(access);
                            if (!load || !load->isSimple() || !load->getMetadata(class_handle_load)) return false;
                            elements.insert(load);
                        }
                    } else if (const auto* effect = methods.lookup(*call); effect && effect->index) {
                        replacements.push_back(call);
                        allowed.insert(call);
                    } else if (!call->getType()->isIntegerTy()) return false;
                }
                if (!drop || writes.empty()) return false;
                auto* append = llvm::cast<llvm::CallInst>(writes.front())->getCalledFunction();
                if (append->getFnAttribute("jvav.vector.append").getValueAsString().getAsInteger(10, length_index)) return false;
                for (auto* user : append->getArg(0)->users()) {
                    auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(user);
                    if (!field || !field->getMetadata(finalizable_field) || field->getNumIndices() != 2) continue;
                    auto* index = llvm::dyn_cast<llvm::ConstantInt>(field->getOperand(2));
                    if (index && index->equalsInt(length_index) && field->getResultElementType()->isIntegerTy())
                        layout = llvm::dyn_cast<llvm::StructType>(field->getSourceElementType());
                }
                if (!layout) return false;

                llvm::SmallVector<llvm::Instruction*> pending{create.getNextNode()};
                while (!pending.empty()) {
                    auto* start = pending.pop_back_val();
                    for (auto* op = start; op; op = op->getNextNode()) {
                        if (op == vector) return false;
                        if (op == drop || !interval.insert(op).second) break;
                        if (!op->isTerminator()) continue;
                        if (llvm::succ_empty(op->getParent()) && !llvm::isa<llvm::UnreachableInst>(op)) return false;
                        for (auto* next : llvm::successors(op->getParent())) pending.push_back(&next->front());
                    }
                }
                for (auto* user : create.users())
                    if (user != drop && !interval.contains(llvm::cast<llvm::Instruction>(user))) return false;
                return true;
            }

            bool select_array(llvm::CallInst& create) {
                if (create.arg_size() != 3) return false;
                auto* count = llvm::dyn_cast<llvm::ConstantInt>(create.getArgOperand(0));
                auto* stride = llvm::dyn_cast<llvm::ConstantInt>(create.getArgOperand(1));
                auto* children = llvm::dyn_cast<llvm::ConstantInt>(create.getArgOperand(2));
                if (!count || !stride || !stride->equalsInt(create.getModule()->getDataLayout().getPointerSize()) ||
                    !children || !children->isOne()) return false;
                llvm::CallInst* payload = nullptr;
                for (auto* user : create.users()) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                    if (!call || call->arg_empty() || call->getArgOperand(0) != &create) return false;
                    if (named(*call, "std.detail.native.payload") && !payload) payload = call;
                    else if (named(*call, "std.detail.native.array_at")) {
                        for (auto* access : call->users()) {
                            auto* load = llvm::dyn_cast<llvm::LoadInst>(access);
                            if (!load || !load->isSimple() || !load->getMetadata(class_handle_load)) return false;
                            elements.insert(load);
                        }
                    } else if (!named(*call, "std.detail.native.array_length") && !named(*call, "std.detail.native.retain") &&
                        !named(*call, "std.detail.native.release")) return false;
                    allowed.insert(call);
                }
                if (!payload) return false;
                for (auto* user : payload->users()) {
                    auto* address = llvm::dyn_cast<llvm::GetElementPtrInst>(user);
                    if (!address || !address->hasOneUse()) return false;
                    auto* store = llvm::dyn_cast<llvm::StoreInst>(*address->user_begin());
                    if (!store || !store->isSimple() || store->getPointerOperand() != address) return false;
                    allowed.insert(store);
                    writes.push_back(store);
                }
                if (writes.empty() || !count->equalsInt(writes.size())) return false;
                array = &create;
                allowed.insert(array);
                for (auto& op : llvm::instructions(function)) interval.insert(&op);
                return true;
            }

            bool select_fixed(llvm::AllocaInst& target) {
                for (auto* user : target.users()) {
                    auto* address = llvm::dyn_cast<llvm::GetElementPtrInst>(user);
                    if (!address || address->getPointerOperand() != &target) return false;
                    for (auto* access : address->users()) {
                        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(access)) {
                            if (!load->isSimple() || !load->getType()->isPointerTy()) return false;
                            elements.insert(load);
                        } else {
                            auto* store = llvm::dyn_cast<llvm::StoreInst>(access);
                            if (!store || !store->isSimple() || store->getPointerOperand() != address) return false;
                            allowed.insert(store);
                            if (!llvm::isa<llvm::ConstantPointerNull>(store->getValueOperand())) writes.push_back(store);
                        }
                    }
                }
                if (writes.empty()) return false;
                for (auto& op : llvm::instructions(function)) interval.insert(&op);
                return true;
            }

            // A by-value array parameter owns its handle until the epilogue.
            // Only cancel balanced expression guards, never its final release.
            bool array_parameter(llvm::CallInst& access) {
                auto* owner = llvm::dyn_cast<llvm::Argument>(access.getArgOperand(0));
                if (!owner || !drop) return false;
                if (!lending_arrays.insert(owner).second) return true;
                llvm::SmallPtrSet<llvm::BasicBlock*, 8> guarded;
                bool final = false;
                for (auto* user : owner->users()) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                    if (!call || call->arg_empty() || call->getArgOperand(0) != owner) return false;
                    if (!interval.contains(call)) {
                        if (final || !named(*call, "std.detail.native.release") || call->getParent() != drop->getParent() ||
                            !drop->comesBefore(call)) return false;
                        final = true;
                    } else if (named(*call, "std.detail.native.retain") || named(*call, "std.detail.native.release")) {
                        guarded.insert(call->getParent());
                        counters.insert(call);
                    } else if (!named(*call, "std.detail.native.array_at") && !named(*call, "std.detail.native.array_length")) return false;
                }
                for (auto* block : guarded) {
                    unsigned depth = 0;
                    for (auto& op : *block) {
                        auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                        if (!call || !counters.contains(call) || call->getArgOperand(0) != owner) continue;
                        if (named(*call, "std.detail.native.retain")) ++depth;
                        else if (!depth) return false;
                        else --depth;
                    }
                    if (depth) return false;
                }
                return final;
            }

            bool source(llvm::Value* value) {
                auto* op = llvm::dyn_cast<llvm::Instruction>(value);
                if (!op || !interval.contains(op)) return false;
                if (!elements.insert(op).second) return true;
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(op)) {
                    if (!load->isSimple() || !load->getMetadata(class_handle_load)) return false;
                    auto* address = load->getPointerOperand();
                    if (auto* getter = llvm::dyn_cast<llvm::CallInst>(address))
                        return interval.contains(getter) && (operation(*getter, "jvav.reference_result") ||
                            (named(*getter, "std.detail.native.array_at") && array_parameter(*getter)));
                    auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(address);
                    return field && (field->getMetadata(plain_field) || field->getMetadata(finalizable_field) ||
                        llvm::isa<llvm::Argument>(field->getPointerOperand()));
                }
                auto* getter = llvm::dyn_cast<llvm::CallInst>(op);
                if (!getter || !operation(*getter, "jvav.returns_owned_class") || getter->isMustTailCall()) return false;
                auto* acquire = result_retain(*getter->getCalledFunction());
                if (!acquire) return false;
                copies[getter] = acquire;
                allowed.insert(getter);
                return true;
            }

            bool local_uses(llvm::Value& value) {
                for (auto* user : value.users()) {
                    auto* op = llvm::cast<llvm::Instruction>(user);
                    if (!interval.contains(op)) return false;
                    if (allowed.contains(op)) continue;
                    if (auto* test = llvm::dyn_cast<llvm::ICmpInst>(op); test && test->isEquality()) continue;
                    if (auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(op)) {
                        for (auto* use : field->users()) {
                            auto* load = llvm::dyn_cast<llvm::LoadInst>(use);
                            if (!load || !load->isSimple() || !interval.contains(load)) return false;
                        }
                        continue;
                    }
                    auto* call = llvm::dyn_cast<llvm::CallInst>(op);
                    if (!call) return false;
                    if (named(*call, "std.detail.native.retain") || named(*call, "std.detail.native.release")) counters.insert(call);
                    else if (!borrows_locally(*call, value)) return false;
                }
                return true;
            }

            bool covered() {
                for (auto* write : writes) {
                    auto* store = llvm::dyn_cast<llvm::StoreInst>(write);
                    if (!source(store ? store->getValueOperand() : llvm::cast<llvm::CallInst>(write)->getArgOperand(1))) return false;
                }
                for (auto* call : replacements)
                    if (!source(call->getArgOperand(call->arg_size() - 1))) return false;
                for (auto* element : elements) if (!local_uses(*element)) return false;
                llvm::SmallPtrSet<llvm::Function*, 8> readers;
                for (auto* op : interval) {
                    if (allowed.contains(op)) continue;
                    if (auto* call = llvm::dyn_cast<llvm::CallInst>(op)) {
                        if (counters.contains(call) || named(*call, "std.detail.native.array_at") || named(*call, "std.detail.native.array_length")) continue;
                        auto* callee = call->getCalledFunction();
                        if (!callee || call->hasOperandBundles()) return false;
                        unsigned budget = 512;
                        if (readers.insert(callee).second && !read_only_access(callee, budget)) return false;
                    } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(op)) {
                        if (!store->isSimple() || !llvm::isa<llvm::AllocaInst>(store->getPointerOperand()) ||
                            !store->getValueOperand()->getType()->isIntOrIntVectorTy()) return false;
                    } else if (llvm::isa<llvm::CallBase>(op) || op->mayHaveSideEffects()) return false;
                }
                return true;
            }

        public:
            loan(llvm::Function& fn, exchanges& methods) : function(fn), methods(methods) {}

            void apply(llvm::Instruction& target, getter_variants& variants, nested_loans& nested) {
                if (auto* create = llvm::dyn_cast<llvm::CallInst>(&target)) {
                    if (named(*create, "std.detail.native.new_array")) {
                        if (!select_array(*create)) return;
                    } else if (!select_vector(*create)) return;
                } else if (!select_fixed(llvm::cast<llvm::AllocaInst>(target))) return;
                for (const auto& effects : nested) {
                    if (llvm::all_of(effects, [&](auto* op) { return interval.contains(op); }))
                        allowed.insert(effects.begin(), effects.end());
                }
                if (!covered()) return;
                for (auto [getter, acquire] : copies) variants.borrow(*getter, *acquire);
                for (auto* call : counters) call->eraseFromParent();
                for (auto* write : writes) write->setMetadata("jvav.contained_borrow", llvm::MDNode::get(function.getContext(), {}));
                if (array) array->setArgOperand(2, llvm::Constant::getNullValue(array->getArgOperand(2)->getType()));
                if (vector) {
                    // The normal destructor still releases the allocation. Its
                    // slots borrowed their contents and must not release them.
                    llvm::IRBuilder<> builder(drop);
                    auto* length = builder.CreateStructGEP(layout, vector, length_index);
                    auto* clear = builder.CreateAlignedStore(llvm::Constant::getNullValue(layout->getElementType(length_index)), length, llvm::Align(1));
                    clear->setMetadata("jvav.borrow_end", llvm::MDNode::get(function.getContext(), {}));
                    auto& effects = nested.emplace_back();
                    effects.push_back(vector);
                    effects.push_back(clear);
                    effects.push_back(drop);
                    for (auto* call : replacements) {
                        auto* changed = methods.exchange(*call);
                        changed->setMetadata("jvav.contained_borrow", llvm::MDNode::get(function.getContext(), {}));
                        effects.push_back(changed);
                    }
                    for (auto* user : vector->users()) {
                        auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                        if (call && (operation(*call, "jvav.vector.reserve") || operation(*call, "jvav.vector.append")))
                            effects.push_back(call);
                    }
                }
            }
        };
    }

    void infer_container_borrows(llvm::Module& module) {
        getter_variants variants;
        for (auto& function : module) {
            if (function.isDeclaration() || function.getSubprogram() || function.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                function.hasFnAttribute("jvav.crypto_primitive")) continue;
            exchanges methods;
            bool may_replace = false;
            llvm::SmallVector<llvm::Instruction*> targets;
            for (auto& op : llvm::instructions(function)) {
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) {
                    if (call->arg_size() >= 2 && call->getType()->isVoidTy() && call->getArgOperand(call->arg_size() - 1)->getType()->isPointerTy())
                        may_replace = true;
                    if (operation(*call, "jvav.vector.empty") || named(*call, "std.detail.native.new_array")) targets.push_back(call);
                } else if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&op)) {
                    auto* type = llvm::dyn_cast<llvm::ArrayType>(slot->getAllocatedType());
                    if (type && type->getElementType()->isPointerTy()) targets.push_back(slot);
                }
            }
            // Bound compilation work for functions with many independent locals.
            if (targets.size() > 262144 / (1 + function.getInstructionCount())) continue;
            nested_loans nested;
            for (auto* target : llvm::reverse(targets)) loan(function, methods).apply(*target, variants, nested);
            if (may_replace) {
                llvm::DominatorTree dom(function);
                llvm::LoopInfo loops(dom);
                unsigned stack_bytes = 1024;
                for (auto* loop : loops.getLoopsInPreorder()) settle_loop(*loop, methods, stack_bytes);
            }
        }
    }
}
