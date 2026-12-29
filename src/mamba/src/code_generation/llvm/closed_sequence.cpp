#include "closed_sequence.h"
#include <code_generation/llvm/reference_elision.h>

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SCCIterator.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PatternMatch.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>

namespace mamba::codegen {
    namespace {
        using call = llvm::CallInst;
        using value = llvm::Value;
        using load = llvm::LoadInst;
        using store = llvm::StoreInst;
        using gep = llvm::GetElementPtrInst;
        using builder = llvm::IRBuilder<>;
        using field_check = llvm::function_ref<bool(gep&)>;
        using substitute = llvm::function_ref<void(llvm::Instruction&, value*)>;

        bool external(call* op, llvm::StringRef name, unsigned arity) {
            auto* target = op ? op->getCalledFunction() : nullptr;
            return target && target->isDeclaration() && target->getName() == name &&
                op->arg_size() == arity && !op->hasOperandBundles() && !op->isMustTailCall();
        }

        bool retain(call* op) { return external(op, "std.detail.native.retain", 1); }
        bool release(call* op) { return external(op, "std.detail.native.release", 1); }

        // A failed join cannot discharge a borrow. Accept only a checked
        // success edge whose other edge traps before executing user code.
        llvm::BasicBlock* success(call& op) {
            if (!op.hasOneUse() || !op.getType()->isIntegerTy(32)) return nullptr;
            auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(*op.user_begin());
            if (!cmp || !cmp->isEquality() || !cmp->hasOneUse() || cmp->getOperand(0) != &op ||
                !llvm::PatternMatch::match(cmp->getOperand(1), llvm::PatternMatch::m_Zero())) return nullptr;
#if LLVM_VERSION_MAJOR >= 23
            auto* branch = llvm::dyn_cast<llvm::CondBrInst>(*cmp->user_begin());
#else
            auto* branch = llvm::dyn_cast<llvm::BranchInst>(*cmp->user_begin());
#endif
            if (!branch || branch->getParent() != op.getParent() || cmp != op.getNextNode() || branch != cmp->getNextNode()) return nullptr;
            unsigned ok = cmp->getPredicate() == llvm::ICmpInst::ICMP_EQ ? 0 : 1;
            auto* failure = branch->getSuccessor(1 - ok);
            auto* trap = llvm::dyn_cast<llvm::IntrinsicInst>(&failure->front());
            if (!trap || trap->getIntrinsicID() != llvm::Intrinsic::trap || !llvm::isa<llvm::UnreachableInst>(failure->getTerminator())) return nullptr;
            auto* next = branch->getSuccessor(ok);
            return next->getSinglePredecessor() == op.getParent() ? next : nullptr;
        }

        // The POSIX boundary supplies the launch and join effects. Pair
        // them by the actual unaliased handle slot, never by lexical order.
        bool joined(call& start, call& drop, llvm::DominatorTree& dom, const llvm::SmallPtrSetImpl<llvm::BasicBlock*>& cyclic) {
            const llvm::Triple target(start.getModule()->getTargetTriple());
            if (!(target.isMacOSX() || target.isOSLinux()) || !external(&start, "pthread_create", 4) ||
                start.getModule()->getDataLayout().getPointerSizeInBits() != 64 ||
                !llvm::isa<llvm::ConstantPointerNull>(start.getArgOperand(1)) || cyclic.contains(start.getParent())) return false;
            auto* handle = llvm::dyn_cast<llvm::AllocaInst>(start.getArgOperand(0));
            auto* launched = success(start);
            if (!handle || !handle->isStaticAlloca() || !handle->getAllocatedType()->isIntegerTy(64) || !launched) return false;
            call* join = nullptr;
            for (auto* user : handle->users()) {
                if (user == &start) continue;
                if (auto* init = llvm::dyn_cast<store>(user)) {
                    if (!init->isSimple() || init->getPointerOperand() != handle || !dom.dominates(init, &start)) return false;
                    continue;
                }
                auto* read = llvm::dyn_cast<load>(user);
                if (join || !read || !read->isSimple() || !read->getType()->isIntegerTy(64) || !read->hasOneUse() ||
                    !dom.dominates(launched, read->getParent())) return false;
                join = llvm::dyn_cast<call>(*read->user_begin());
                if (!external(join, "pthread_join", 2) || join->getArgOperand(0) != read || cyclic.contains(join->getParent())) return false;
            }
            auto* completed = join ? success(*join) : nullptr;
            return completed && dom.dominates(completed, drop.getParent());
        }

        void promote_slots(llvm::Function& fn, bool integers_only = false) {
            llvm::SmallVector<llvm::AllocaInst*> slots;
            for (auto& op : fn.getEntryBlock()) {
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&op);
                if (slot && (!integers_only || slot->getAllocatedType()->isIntegerTy()) && llvm::isAllocaPromotable(slot)) slots.push_back(slot);
            }
            if (slots.empty()) return;
            llvm::DominatorTree dom(fn);
            llvm::PromoteMemToReg(slots, dom);
        }

        // A zero-based unit-stride fill with one unconditional append per
        // trip can allocate once. Pass the extent at the first append, never
        // hoist an allocation onto the zero-trip path. Keep growth checked.
        void infer_capacity(call& append) {
            auto& fn = *append.getFunction();
            promote_slots(fn, true);
            llvm::DominatorTree dom(fn);
            llvm::LoopInfo loops(dom);
            auto* loop = loops.getLoopFor(append.getParent());
            if (!loop || loop->getParentLoop() || !loop->isInnermost() || !loop->getLoopLatch() ||
                loop->getExitingBlock() != loop->getHeader() || !dom.dominates(append.getParent(), loop->getLoopLatch())) return;
            auto* branch = loop->getHeader()->getTerminator();
            if (branch->getNumSuccessors() != 2 || !loop->contains(branch->getSuccessor(0)) || append.getParent() == loop->getHeader()) return;
#if LLVM_VERSION_MAJOR >= 23
            auto* test = llvm::dyn_cast<llvm::CondBrInst>(branch);
#else
            auto* test = llvm::dyn_cast<llvm::BranchInst>(branch);
#endif
            auto* cmp = test ? llvm::dyn_cast<llvm::ICmpInst>(test->getCondition()) : nullptr;
            if (!cmp || (cmp->getPredicate() != llvm::ICmpInst::ICMP_ULT && cmp->getPredicate() != llvm::ICmpInst::ICMP_SLT) ||
                cmp->getOperand(0) != loop->getCanonicalInductionVariable()) return;
            auto* limit = cmp->getOperand(1);
            if (!loop->isLoopInvariant(limit) || !limit->getType()->isIntegerTy() || limit->getType()->getIntegerBitWidth() > 64) return;
            builder b(&append);
            append.setArgOperand(1, b.CreateZExtOrTrunc(limit, b.getInt64Ty(), "sequence.extent"));
        }

        // Inspect the visible size projection. The length field is supplied
        // by the append effect, not by a type name or a fixed byte offset.
        bool size_projection(llvm::Function& fn, unsigned length, llvm::Function& append) {
            if (fn.arg_size() != 1 || !fn.getReturnType()->isIntegerTy(64) || fn.isDeclaration() || fn.isInterposable()) return false;
            if (!llvm::any_of(llvm::instructions(append), [&](auto& op) {
                auto* read = llvm::dyn_cast<call>(&op);
                return read && read->getCalledFunction() == &fn && read->getArgOperand(0) == append.getArg(0);
            })) return false;
            auto* exit = llvm::dyn_cast<llvm::ReturnInst>(fn.back().getTerminator());
            auto* read = exit ? llvm::dyn_cast_or_null<load>(exit->getReturnValue()) : nullptr;
            auto* field = read ? llvm::dyn_cast<gep>(read->getPointerOperand()) : nullptr;
            auto* index = field && field->getNumIndices() == 2 ? llvm::dyn_cast<llvm::ConstantInt>(field->getOperand(2)) : nullptr;
            return index && index->equalsInt(length) && read->isSimple() && field->getPointerOperand() == fn.getArg(0);
        }

        struct reader {
            llvm::SmallVector<call*> lengths, accesses, counters;
            llvm::SmallPtrSet<load*, 16> elements;
            llvm::SmallPtrSet<llvm::AllocaInst*, 8> rows;

            // Local scratch rows can hold non-owning aliases. Require every
            // incoming value to be a projection, another row read or null.
            bool inspect_elements(field_check field) {
                llvm::SmallVector<load*> work(elements.begin(), elements.end());
                llvm::SmallVector<value*> incoming;
                while (!work.empty()) {
                    auto* element = work.pop_back_val();
                    for (auto* user : element->users()) {
                        if (auto* op = llvm::dyn_cast<call>(user)) {
                            if (!retain(op) && !release(op)) return false;
                            counters.push_back(op);
                            continue;
                        }
                        if (auto* address = llvm::dyn_cast<gep>(user)) {
                            if (!field(*address)) return false;
                            for (auto* u : address->users()) {
                                auto* read = llvm::dyn_cast<load>(u);
                                if (!read || !read->isSimple()) return false;
                            }
                            continue;
                        }
                        auto* write = llvm::dyn_cast<store>(user);
                        if (!write || write->getValueOperand() != element) return false;
                        auto* base = write->getPointerOperand();
                        if (auto* slot = llvm::dyn_cast<gep>(base)) base = slot->getPointerOperand();
                        auto* row = llvm::dyn_cast<llvm::AllocaInst>(base);
                        auto* type = row ? llvm::dyn_cast<llvm::ArrayType>(row->getAllocatedType()) : nullptr;
                        if (!type || !type->getElementType()->isPointerTy() || !row->isStaticAlloca()) return false;
                        if (!rows.insert(row).second) continue;
                        auto inspect_slot = [&](value* pos, llvm::User* access) {
                            if (auto* read = llvm::dyn_cast<load>(access)) {
                                if (!read->isSimple() || !read->getType()->isPointerTy()) return false;
                                if (elements.insert(read).second) work.push_back(read);
                            } else {
                                auto* save = llvm::dyn_cast<store>(access);
                                if (!save || !save->isSimple() || save->getPointerOperand() != pos) return false;
                                incoming.push_back(save->getValueOperand());
                            }
                            return true;
                        };
                        for (auto* use : row->users()) {
                            if (auto* marker = llvm::dyn_cast<llvm::IntrinsicInst>(use))
                                if (marker->isLifetimeStartOrEnd()) continue;
                            if (auto* fill = llvm::dyn_cast<llvm::MemSetInst>(use)) {
                                if (!llvm::PatternMatch::match(fill->getValue(), llvm::PatternMatch::m_Zero())) return false;
                                continue;
                            }
                            auto* pos = llvm::dyn_cast<gep>(use);
                            // Inlining can fold the first element's GEP.
                            if (!pos) {
                                if (!inspect_slot(row, use)) return false;
                                continue;
                            }
                            if (pos->getPointerOperand() != row || pos->getNumIndices() != 1) return false;
                            if (!pos->getSourceElementType()->isPointerTy()) {
                                auto* offset = llvm::dyn_cast<llvm::ConstantInt>(pos->getOperand(1));
                                if (!pos->getSourceElementType()->isIntegerTy(8) || !offset || offset->getValue().urem(8)) return false;
                            }
                            for (auto* access : pos->users())
                                if (!inspect_slot(pos, access)) return false;
                        }
                    }
                }
                for (auto* source : incoming)
                    if (!llvm::isa<llvm::ConstantPointerNull>(source) && !elements.contains(llvm::dyn_cast<load>(source))) return false;
                return true;
            }

            bool inspect(call& op, llvm::Function& append, unsigned length) {
                auto* fn = op.getCalledFunction();
                if (!fn || op.hasOperandBundles() || op.isMustTailCall() || fn->isInterposable()) return false;
                if (size_projection(*fn, length, append)) {
                    lengths.push_back(&op);
                    return true;
                }
                if (!fn->hasFnAttribute("jvav.vector.get") || op.arg_size() != 2 || !op.getArgOperand(1)->getType()->isIntegerTy(64) ||
                    fn->getFnAttribute("jvav.vector.pool") != append.getFnAttribute("jvav.vector.pool")) return false;
                for (auto* user : op.users()) {
                    auto* read = llvm::dyn_cast<load>(user);
                    if (!read || !read->isSimple() || !read->getMetadata(class_handle_load)) return false;
                    elements.insert(read);
                }
                accesses.push_back(&op);
                return true;
            }
        };

        // Slots have implicit indices because every append transfers a
        // distinct fresh object. No element address survives a resize.
        struct storage {
            llvm::Module& module;
            llvm::Type* cell;
            llvm::StructType* state;
            llvm::IntegerType* word;
            llvm::FunctionCallee allocate, deallocate;
            uint64_t stride, alignment;

            storage(llvm::Module& m, llvm::Type* type) : module(m), cell(type) {
                auto* ptr = llvm::PointerType::getUnqual(m.getContext());
                word = llvm::Type::getInt64Ty(m.getContext());
                state = llvm::StructType::get(ptr, word, word);
                allocate = m.getOrInsertFunction("std.detail.native.new_unique_class", ptr, word, word, word);
                deallocate = m.getOrInsertFunction("std.detail.native.delete_unique_class", llvm::Type::getVoidTy(m.getContext()), ptr, word, word);
                stride = m.getDataLayout().getTypeAllocSize(cell).getFixedValue();
                alignment = m.getDataLayout().getABITypeAlign(cell).value();
            }

            value* data(builder& b, value* p) { return b.CreateLoad(b.getPtrTy(), p); }
            value* size(builder& b, value* p) { return b.CreateLoad(word, b.CreateStructGEP(state, p, 1)); }
            value* bytes(builder& b, value* n) { return b.CreateMul(n, b.getInt64(stride)); }

            llvm::Function* make_append() {
                builder b(module.getContext());
                auto* type = llvm::FunctionType::get(b.getPtrTy(), {b.getPtrTy(), word}, false);
                auto* fn = llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage, "class.sequence.append", module);
                auto* p = fn->getArg(0);
                auto* start = llvm::BasicBlock::Create(module.getContext(), "entry", fn);
                auto* grow = llvm::BasicBlock::Create(module.getContext(), "grow", fn);
                auto* resize = llvm::BasicBlock::Create(module.getContext(), "resize", fn);
                auto* copy = llvm::BasicBlock::Create(module.getContext(), "copy", fn);
                auto* publish = llvm::BasicBlock::Create(module.getContext(), "publish", fn);
                auto* full = llvm::BasicBlock::Create(module.getContext(), "full", fn);
                auto* ready = llvm::BasicBlock::Create(module.getContext(), "ready", fn);
                b.SetInsertPoint(start);
                auto* n = size(b, p);
                auto* capacity = b.CreateStructGEP(state, p, 2);
                auto* cap = b.CreateLoad(word, capacity);
                b.CreateCondBr(b.CreateICmpEQ(n, cap), grow, ready);
                b.SetInsertPoint(grow);
                const auto limit = INT64_MAX / std::max<uint64_t>(8, stride);
                b.CreateCondBr(b.CreateICmpUGE(n, b.getInt64(limit)), full, resize);
                b.SetInsertPoint(full);
                b.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
                b.CreateUnreachable();
                b.SetInsertPoint(resize);
                auto* empty = b.CreateIsNull(n);
                auto* doubled = b.CreateSelect(b.CreateICmpUGT(n, b.getInt64(limit / 2)), b.getInt64(limit), b.CreateAdd(n, n));
                auto* hint = fn->getArg(1);
                auto* first = b.CreateSelect(b.CreateICmpULT(b.CreateSub(hint, b.getInt64(1)), b.getInt64(limit)), hint, b.getInt64(1));
                auto* next = b.CreateSelect(empty, first, doubled);
                auto* dest = b.CreateCall(allocate, {bytes(b, next), b.getInt64(alignment), b.getInt64(0)});
                b.CreateCondBr(empty, publish, copy);
                b.SetInsertPoint(copy);
                auto* old = data(b, p);
                auto* length = bytes(b, n);
                b.CreateMemCpy(dest, llvm::Align(alignment), old, llvm::Align(alignment), length);
                b.CreateCall(deallocate, {old, length, b.getInt64(alignment)});
                b.CreateBr(publish);
                b.SetInsertPoint(publish);
                b.CreateStore(dest, p);
                b.CreateStore(next, capacity);
                b.CreateBr(ready);
                b.SetInsertPoint(ready);
                b.CreateStore(b.CreateAdd(n, b.getInt64(1)), b.CreateStructGEP(state, p, 1));
                b.CreateRet(b.CreateGEP(cell, data(b, p), n));
                return fn;
            }

            void drain(value* p, call& drop, llvm::Function* destructor) {
                builder b(&drop);
                auto* buffer = data(b, p);
                auto* capacity = b.CreateLoad(word, b.CreateStructGEP(state, p, 2));
                if (destructor) {
                    auto* n = size(b, p);
                    auto* start = drop.getParent();
                    auto* end = start->splitBasicBlock(&drop, "sequence.done");
                    auto* body = llvm::BasicBlock::Create(module.getContext(), "sequence.drain", end->getParent(), end);
                    start->getTerminator()->eraseFromParent();
                    b.SetInsertPoint(start);
                    b.CreateCondBr(b.CreateIsNull(n), end, body);
                    b.SetInsertPoint(body);
                    auto* remaining = b.CreatePHI(word, 2);
                    remaining->addIncoming(n, start);
                    auto* i = b.CreateSub(remaining, b.getInt64(1));
                    remaining->addIncoming(i, body);
                    b.CreateCall(destructor, {b.CreateGEP(cell, buffer, i)})->setCallingConv(destructor->getCallingConv());
                    b.CreateCondBr(b.CreateIsNull(i), end, body);
                    b.SetInsertPoint(&drop);
                }
                b.CreateCall(deallocate, {buffer, bytes(b, capacity), b.getInt64(alignment)});
            }

            void lower(reader& reads, substitute replace) {
                for (auto* op : reads.counters) op->eraseFromParent();
                for (auto* op : reads.lengths) {
                    builder b(op);
                    op->replaceAllUsesWith(size(b, op->getArgOperand(0)));
                    op->eraseFromParent();
                }
                for (auto* op : reads.accesses) {
                    builder b(op);
                    auto* p = op->getArgOperand(0);
                    auto* i = op->getArgOperand(1);
                    auto* invalid = b.CreateICmpUGE(i, size(b, p));
                    auto* fail = llvm::SplitBlockAndInsertIfThen(invalid, op, true);
                    builder(fail).CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
                    b.SetInsertPoint(op);
                    auto* slot = b.CreateGEP(cell, data(b, p), i);
                    for (auto* user : llvm::make_early_inc_range(op->users())) {
                        auto* read = llvm::cast<load>(user);
                        reads.elements.erase(read);
                        replace(*read, slot);
                    }
                    op->eraseFromParent();
                }
                for (auto* read : reads.elements) replace(*read, read);
            }
        };

        struct worker {
            llvm::Function* clone = nullptr;
            reader reads;
            bool inspect(llvm::Function& source, llvm::Function& append, unsigned length, field_check field) {
                if (source.isDeclaration() || source.isInterposable() || source.arg_size() != 1 ||
                    !source.getReturnType()->isPointerTy() || !source.getArg(0)->getType()->isPointerTy() ||
                    source.getSubprogram() || source.hasFnAttribute(llvm::Attribute::OptimizeNone)) return false;
                llvm::ValueToValueMapTy mapping;
                clone = llvm::CloneFunction(&source, mapping);
                clone->setName(source.getName() + ".joined");
                clone->setLinkage(llvm::GlobalValue::InternalLinkage);
                clone->setDSOLocal(true);
                clone->setComdat(nullptr);
                clone->setMetadata("jvav.export", nullptr);
                promote_slots(*clone);
                // Follow small direct forwarding functions in the private
                // clone. Unknown consumers never inherit this calling policy.
                unsigned budget = 512;
                for (;;) {
                    call* forward = nullptr;
                    for (auto* use : clone->getArg(0)->users()) {
                        auto* root = llvm::dyn_cast<load>(use);
                        if (!root || !root->isSimple() || !root->getType()->isPointerTy()) return false;
                        for (auto* user : root->users()) {
                            auto* op = llvm::dyn_cast<call>(user);
                            auto* fn = op ? op->getCalledFunction() : nullptr;
                            if (!fn || op->arg_empty() || op->getArgOperand(0) != root || llvm::count(op->args(), root) != 1) return false;
                            if (retain(op) || release(op) || fn->hasFnAttribute("jvav.vector.get") || size_projection(*fn, length, append)) continue;
                            if (fn->isDeclaration() || fn->isInterposable() || op->isNoInline() ||
                                fn->getInstructionCount() > budget || !fn->getAttributes().hasParamAttr(0, borrowed_class)) return false;
                            forward = op;
                            break;
                        }
                        if (forward) break;
                    }
                    if (!forward) break;
                    budget -= forward->getCalledFunction()->getInstructionCount();
                    llvm::InlineFunctionInfo info;
                    if (!llvm::InlineFunction(*forward, info).isSuccess()) return false;
                    promote_slots(*clone);
                }
                for (auto* use : clone->getArg(0)->users()) {
                    for (auto* user : use->users()) {
                        auto* op = llvm::cast<call>(user);
                        if (retain(op) || release(op)) reads.counters.push_back(op);
                        else if (!reads.inspect(*op, append, length)) return false;
                    }
                }
                return !reads.accesses.empty() && reads.inspect_elements(field);
            }
        };

        struct sequence {
            llvm::SmallVector<call*> appends, starts, counters, observations;
            llvm::SmallVector<llvm::Instruction*> resets;
            llvm::DenseMap<llvm::Function*, worker> workers;
            reader local;
            call* drop = nullptr;
            store* publish = nullptr;
            llvm::AllocaInst* context = nullptr;

            ~sequence() {
                for (auto& pair : workers)
                    if (pair.second.clone && pair.second.clone->use_empty()) pair.second.clone->eraseFromParent();
            }

            bool classify(value& owner) {
                for (auto* use : owner.users()) {
                    auto* op = llvm::dyn_cast<call>(use);
                    auto* fn = op ? op->getCalledFunction() : nullptr;
                    if (!fn || op->arg_empty() || op->getArgOperand(0) != &owner || llvm::count(op->args(), &owner) != 1 ||
                        op->hasOperandBundles() || op->isMustTailCall()) return false;
                    if (retain(op) || release(op)) counters.push_back(op);
                    else if (fn->hasFnAttribute("jvav.vector.append")) appends.push_back(op);
                    else observations.push_back(op);
                }
                return true;
            }

            bool collect(call& create, llvm::DominatorTree& dom) {
                if (create.hasOneUse()) publish = llvm::dyn_cast<store>(*create.user_begin());
                if (!publish) return classify(create);
                context = llvm::dyn_cast<llvm::AllocaInst>(publish->getPointerOperand());
                if (!context || !context->isStaticAlloca() || !context->getAllocatedType()->isPointerTy() ||
                    !publish->isSimple() || publish->getValueOperand() != &create) return false;
                store* initial = nullptr;
                for (auto* use : context->users()) {
                    auto* save = llvm::dyn_cast<store>(use);
                    if (save && dom.dominates(save, publish) && llvm::isa<llvm::ConstantPointerNull>(save->getValueOperand())) initial = save;
                }
                for (auto* use : context->users()) {
                    if (use == publish) continue;
                    if (auto* save = llvm::dyn_cast<store>(use)) {
                        if (!save->isSimple() || !llvm::isa<llvm::ConstantPointerNull>(save->getValueOperand())) return false;
                        if (!dom.dominates(save, publish)) resets.push_back(save);
                    } else if (auto* read = llvm::dyn_cast<load>(use)) {
                        if (!read->isSimple() || !read->getType()->isPointerTy()) return false;
                        if (dom.dominates(publish, read)) {
                            if (!classify(*read)) return false;
                        } else if (!initial || !dom.dominates(initial, read) || !dom.dominates(read, publish) || !read->hasOneUse() ||
                            !release(llvm::dyn_cast<call>(*read->user_begin()))) return false;
                    } else {
                        auto* op = llvm::dyn_cast<call>(use);
                        if (!external(op, "pthread_create", 4) || op->getArgOperand(3) != context || !dom.dominates(publish, op)) return false;
                        starts.push_back(op);
                    }
                }
                return true;
            }

            // Solve the owner's balance on the CFG. One release must close
            // the interval on every returning path. Disallow re-entry and
            // any access from the dead side of the interval.
            bool interval(call& create) {
                llvm::SmallPtrSet<llvm::Instruction*, 32> uses;
                for (auto* op : counters) uses.insert(op);
                for (auto* op : appends) uses.insert(op);
                for (auto* op : observations) uses.insert(op);
                for (auto* op : starts) uses.insert(op);
                // A row declared outside the owner scope may keep an
                // element alive after the root is gone. Include its cleanup
                // and actual field loads, not just the indexed lookup.
                for (auto* element : local.elements) {
                    uses.insert(element);
                    for (auto* user : element->users()) {
                        uses.insert(llvm::cast<llvm::Instruction>(user));
                        if (auto* address = llvm::dyn_cast<gep>(user))
                            for (auto* read : address->users()) uses.insert(llvm::cast<load>(read));
                    }
                }
                auto* entry = &create.getFunction()->getEntryBlock();
                llvm::DenseMap<llvm::BasicBlock*, int> incoming;
                llvm::SmallVector<llvm::BasicBlock*> pending{entry};
                incoming[entry] = 0;
                while (!pending.empty()) {
                    auto* block = pending.pop_back_val();
                    int depth = incoming.lookup(block);
                    for (auto& op : *block) {
                        if (&op == &create) {
                            if (depth) return false;
                            depth = 1;
                        } else if (uses.erase(&op)) {
                            if (depth <= 0) return false;
                            auto* c = llvm::dyn_cast<call>(&op);
                            if (!c || !llvm::is_contained(counters, c)) continue;
                            if (retain(c)) ++depth;
                            else if (release(c) && !--depth) {
                                if (drop) return false;
                                drop = c;
                                depth = -1;
                            }
                        }
                    }
                    auto* end = block->getTerminator();
                    if (llvm::isa<llvm::ReturnInst>(end) && depth > 0) return false;
                    if (llvm::isa<llvm::InvokeInst, llvm::ResumeInst>(end)) return false;
                    for (auto* next : llvm::successors(block)) {
                        auto [it, inserted] = incoming.try_emplace(next, depth);
                        if (!inserted && it->second != depth) return false;
                        if (inserted) pending.push_back(next);
                    }
                }
                return drop && uses.empty();
            }
        };
    }

    bool close_sequence(call& create, llvm::Type* cell, llvm::function_ref<bool(call&)> fresh, field_check field, llvm::function_ref<llvm::Function*()> finalizer, substitute replace) {
        llvm::DominatorTree dom(*create.getFunction());
        // A handle slot must not be reused even in an irreducible cycle.
        llvm::SmallPtrSet<llvm::BasicBlock*, 16> cyclic;
        for (auto it = llvm::scc_begin(create.getFunction()); !it.isAtEnd(); ++it)
            if (it.hasCycle()) cyclic.insert(it->begin(), it->end());
        sequence plan;
        if (cyclic.contains(create.getParent()) || !plan.collect(create, dom) || plan.appends.empty()) return false;
        auto* append = plan.appends.front()->getCalledFunction();
        unsigned length;
        if (append->getFnAttribute("jvav.vector.append").getValueAsString().getAsInteger(10, length) ||
            append->getFnAttribute("jvav.vector.pool") != create.getCalledFunction()->getFnAttribute("jvav.vector.pool")) return false;
        for (auto* read : plan.observations)
            if (!plan.local.inspect(*read, *append, length)) return false;
        if (!plan.local.inspect_elements(field) || !plan.interval(create)) return false;
        // Propagate the published phase to a fixed point. Do not give up
        // after a fixed number of blocks or assume any particular fan-out.
        llvm::SmallPtrSet<llvm::Instruction*, 16> writes;
        for (auto* op : plan.appends) {
            if (op->arg_size() != 2 || op->getCalledFunction() != append) return false;
            auto* source = llvm::dyn_cast<call>(op->getArgOperand(1));
            if (!source || !fresh(*source) || !source->hasOneUse() || source->getNextNode() != op) return false;
            writes.insert(source);
        }
        llvm::SmallVector<llvm::Instruction*> pending(plan.starts.begin(), plan.starts.end());
        pending.append(plan.local.accesses.begin(), plan.local.accesses.end());
        llvm::SmallPtrSet<llvm::Instruction*, 32> seen;
        while (!pending.empty()) {
            auto* op = pending.pop_back_val();
            if (!seen.insert(op).second) continue;
            if (writes.contains(op)) return false;
            if (auto* next = op->getNextNode()) pending.push_back(next);
            else for (auto* block : llvm::successors(op->getParent())) pending.push_back(&block->front());
        }
        for (auto* op : plan.resets) {
            if (op->getParent() != plan.drop->getParent() || op->getNextNode() != plan.drop) return false;
        }
        for (auto* start : plan.starts) {
            if (!joined(*start, *plan.drop, dom, cyclic)) return false;
            auto* source = llvm::dyn_cast<llvm::Function>(start->getArgOperand(2));
            if (!source || source == create.getFunction()) return false;
            auto& worker = plan.workers[source];
            if (!worker.clone && !worker.inspect(*source, *append, length, field)) return false;
        }

        storage pool(*create.getModule(), cell);
        auto* destructor = finalizer();
        auto* add = pool.make_append();
        builder b(&create);
        auto* state = b.CreateAlloca(pool.state, nullptr, "class.sequence");
        b.CreateStore(llvm::Constant::getNullValue(pool.state), state);
        for (auto* start : plan.starts) {
            auto* source = llvm::cast<llvm::Function>(start->getArgOperand(2));
            start->setArgOperand(2, plan.workers.find(source)->second.clone);
        }
        for (auto& pair : plan.workers) pool.lower(pair.second.reads, replace);
        pool.lower(plan.local, replace);
        call* insertion = nullptr;
        for (auto* op : plan.appends) {
            auto* source = llvm::cast<call>(op->getArgOperand(1));
            insertion = builder(source).CreateCall(add, {state, b.getInt64(1)}, "class.fresh");
            op->eraseFromParent();
            replace(*source, insertion);
        }
        pool.drain(state, *plan.drop, destructor);
        for (auto* op : plan.counters) op->eraseFromParent();
        create.replaceAllUsesWith(state);
        create.eraseFromParent();
        if (plan.appends.size() == 1) infer_capacity(*insertion);
        return true;
    }
}
