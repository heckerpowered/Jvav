#include <code_generation/llvm/emitter.h>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/ValueHandle.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>

#include <algorithm>
#include <optional>

namespace mamba::codegen {
    namespace {
        bool reads_slot(llvm::Value* value, llvm::Value* slot, llvm::Instruction* before) {
            auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
            return load && load->isSimple() && load->getPointerOperand() == slot && load->getNextNode() == before;
        }

        // At a match, try or fallback join, an arm may already have constructed
        // its result in the caller's slot. Only store on the remaining paths.
        void forward_join(llvm::StoreInst& store, llvm::PHINode& result) {
            if (!result.hasOneUse() || result.getNextNode() != &store) return;
            auto* slot = store.getPointerOperand();
            auto* local = llvm::dyn_cast<llvm::AllocaInst>(slot);
            const bool available_on_entry = llvm::isa<llvm::Argument>(slot) || (local && local->isStaticAlloca());
            llvm::SmallVector<llvm::LoadInst*> unused;
            for (unsigned i = 0; i < result.getNumIncomingValues(); ++i) {
                auto* branch = llvm::dyn_cast<llvm::BranchInst>(result.getIncomingBlock(i)->getTerminator());
                if (!branch || !branch->isUnconditional()) return;
                auto* value = result.getIncomingValue(i);
                if (reads_slot(value, slot, branch)) unused.push_back(llvm::cast<llvm::LoadInst>(value));
                else if (!available_on_entry) return;
            }
            if (unused.empty()) return;
            for (unsigned i = 0; i < result.getNumIncomingValues(); ++i) {
                auto* end = result.getIncomingBlock(i)->getTerminator();
                auto* value = result.getIncomingValue(i);
                if (!reads_slot(value, slot, end)) llvm::IRBuilder<>(end).CreateAlignedStore(value, slot, store.getAlign());
            }
            store.eraseFromParent();
            result.eraseFromParent();
            for (auto* value : unused)
                if (value->use_empty()) value->eraseFromParent();
        }

        void remove_writebacks(llvm::Function& function) {
            llvm::SmallVector<llvm::StoreInst*> stores;
            for (auto& block : function) {
                for (auto& op : llvm::make_early_inc_range(block)) {
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&op)) {
                        if (store->isSimple() && store->getValueOperand()->getType()->isAggregateType()) stores.push_back(store);
                    } else if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) {
                        // The compiler-generated construct_at only relocates
                        // its indirect argument. Argument evaluation stays put.
                        auto* target = call->getCalledFunction();
                        if (target && target->hasFnAttribute("jvav.relocate") && !target->isInterposable() &&
                            call->getType()->isVoidTy() && call->arg_size() == 3 &&
                            call->getArgOperand(1) == call->getArgOperand(2) && !call->hasOperandBundles() && !call->isMustTailCall())
                            call->eraseFromParent();
                    }
                }
            }
            for (auto* store : stores) {
                auto* value = store->getValueOperand();
                if (reads_slot(value, store->getPointerOperand(), store)) {
                    store->eraseFromParent();
                    if (value->use_empty()) llvm::cast<llvm::LoadInst>(value)->eraseFromParent();
                } else if (auto* result = llvm::dyn_cast<llvm::PHINode>(value)) forward_join(*store, *result);
            }
        }

        bool calls(llvm::Instruction* op, llvm::Function* target) {
            auto* call = llvm::dyn_cast_or_null<llvm::CallInst>(op);
            return target && call && call->getCalledFunction() == target && call->arg_size() == target->arg_size() &&
                !call->hasOperandBundles() && !call->isMustTailCall();
        }

        bool eligible(const llvm::Function& function) {
            return !function.isDeclaration() && !function.getSubprogram() && !function.hasFnAttribute(llvm::Attribute::OptimizeNone) &&
                !function.hasFnAttribute("jvav.crypto_primitive");
        }

        // Native concat borrows both arguments and its caller releases them
        // immediately afterwards. A view can change during evaluation of a
        // later operand, so leave the separate view helper alone.
        struct text_destinations {
            static constexpr unsigned max_parts = 64;
            static constexpr unsigned search_limit = 256;
            llvm::Function* concat;
            llvm::Function* bytes;
            llvm::Function* retain;
            llvm::Function* release;
            llvm::AllocaInst* scratch = nullptr;

            bool drops(llvm::Instruction* op, llvm::Value* value) const {
                return calls(op, release) && llvm::cast<llvm::CallInst>(op)->getArgOperand(0) == value;
            }

            bool joins(llvm::Instruction* op) const {
                if (!calls(op, concat)) return false;
                auto* call = llvm::cast<llvm::CallInst>(op);
                auto* first = call->getNextNode();
                return drops(first, call->getArgOperand(0)) && drops(first->getNextNode(), call->getArgOperand(1));
            }

            struct producer {
                llvm::CallInst* join;
                llvm::SmallVector<llvm::Value*, 2> retained;
            };

            // Recognize a straight-line return of a + b. Promote only private
            // pointer slots so argument identity is visible through local loads.
            // An owning parameter's final drop cancels its initial retain.
            // A borrowed parameter still needs that retain in the caller.
            std::optional<producer> describe(llvm::Function& function) const {
                if (!eligible(function) || function.hasFnAttribute(llvm::Attribute::NoInline) || function.isInterposable() ||
                    function.size() > 2 || !function.getReturnType()->isPointerTy() || function.getInstructionCount() > 48) return {};
                auto& entry = function.getEntryBlock();
                auto* body = &entry;
                if (function.size() == 2) {
                    auto* branch = llvm::dyn_cast<llvm::BranchInst>(entry.getTerminator());
                    if (!branch || !branch->isUnconditional()) return {};
                    body = branch->getSuccessor(0);
                }
                auto* exit = llvm::dyn_cast<llvm::ReturnInst>(body->getTerminator());
                if (!exit || !joins(llvm::dyn_cast<llvm::Instruction>(exit->getReturnValue()))) return {};
                auto* join = llvm::cast<llvm::CallInst>(exit->getReturnValue());
                if (join->getParent() != body) return {};
                llvm::SmallVector<llvm::AllocaInst*> slots;
                for (auto& op : entry) {
                    auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&op);
                    if (slot && slot->isStaticAlloca() && slot->getAllocatedType()->isPointerTy() && llvm::isAllocaPromotable(slot))
                        slots.push_back(slot);
                }
                if (!slots.empty()) {
                    llvm::DominatorTree tree(function);
                    llvm::PromoteMemToReg(slots, tree);
                }
                for (auto& arg : join->args())
                    if (!llvm::isa<llvm::Argument, llvm::Constant>(arg.get())) return {};
                auto operand = [&](llvm::Value* value) {
                    return value == join->getArgOperand(0) || value == join->getArgOperand(1);
                };
                producer result{ join, {} };
                for (auto& op : llvm::instructions(function)) {
                    if (&op == join) break;
                    if (llvm::isa<llvm::BranchInst>(op)) continue;
                    if (!calls(&op, retain)) return {};
                    auto* input = llvm::cast<llvm::CallInst>(op).getArgOperand(0);
                    if (!operand(input)) return {};
                    result.retained.push_back(input);
                }
                for (auto* op = join->getNextNode()->getNextNode()->getNextNode(); op != exit; op = op->getNextNode()) {
                    if (!calls(op, release)) return {};
                    auto* value = llvm::cast<llvm::CallInst>(op)->getArgOperand(0);
                    auto it = llvm::find(result.retained, value);
                    if (it == result.retained.end()) return {};
                    result.retained.erase(it);
                }
                return result;
            }

            void expand(llvm::CallInst& call, const producer& body) const {
                if (call.isNoInline() || !calls(&call, body.join->getFunction())) return;
                auto* equal = call.getModule()->getFunction("std.detail.native.equal");
                auto sink = [&](llvm::User* user) {
                    auto* use = llvm::dyn_cast<llvm::CallInst>(user);
                    auto* target = use ? use->getCalledFunction() : nullptr;
                    return target && use->getParent() == call.getParent() &&
                        (target == bytes || target == equal || target->hasFnAttribute("jvav.text.consumer"));
                };
                const bool consumed = llvm::any_of(call.users(), [&](llvm::User* user) {
                    auto* use = llvm::dyn_cast<llvm::Instruction>(user);
                    if (!use || use->getParent() != call.getParent()) return false;
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(use)) {
                        auto* slot = llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand());
                        return slot && call.hasOneUse() && llvm::any_of(slot->users(), sink);
                    }
                    return (call.hasNUses(2) && joins(use)) || ((call.hasOneUse() || call.hasNUses(2)) && sink(use));
                });
                if (!consumed) return;
                auto argument = [&](llvm::Value* value) {
                    auto* param = llvm::dyn_cast<llvm::Argument>(value);
                    return param ? call.getArgOperand(param->getArgNo()) : value;
                };
                llvm::IRBuilder<> out(&call);
                for (auto* value : body.retained) out.CreateCall(retain, { argument(value) });
                auto* left = argument(body.join->getArgOperand(0));
                auto* right = argument(body.join->getArgOperand(1));
                call.replaceAllUsesWith(out.CreateCall(concat, { left, right }));
                out.CreateCall(release, { left });
                out.CreateCall(release, { right });
                call.eraseFromParent();
            }

            void expand_producers(llvm::Module& module) const {
                llvm::DenseMap<llvm::Function*, producer> producers;
                for (auto& function : module)
                    if (auto body = describe(function)) producers.try_emplace(&function, std::move(*body));
                if (producers.empty()) return;
                for (auto& function : module) {
                    if (!eligible(function)) continue;
                    for (auto& block : function)
                        for (auto& op : llvm::make_early_inc_range(block)) {
                            auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                            if (!call) continue;
                            auto it = producers.find(call->getCalledFunction());
                            if (it != producers.end()) expand(*call, it->second);
                        }
                }
            }

            // One sequence represents a pending expression. Equality uses two
            // adjacent sequences, with split marking the first right-hand part.
            struct sequence {
                llvm::SmallVector<llvm::Value*> parts;
                llvm::SmallVector<llvm::CallInst*> tree;
                unsigned split = 0;
                llvm::SmallVector<llvm::StoreInst*, 2> bindings;

                bool binding(llvm::Value* value) const {
                    return llvm::any_of(bindings, [&](auto* store) { return store->getPointerOperand() == value; });
                }
            };

            // Local declarations and view arguments both use an owning slot.
            // Accept one definition, a single reader and the compiler's ARC
            // bookkeeping. A second reader or an escaping address needs storage.
            llvm::StoreInst* single_reader(llvm::Value* input, llvm::CallInst& reader) const {
                auto* load = llvm::dyn_cast<llvm::LoadInst>(input);
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load ? load->getPointerOperand() : input);
                if (!slot || !slot->isStaticAlloca() || !slot->getAllocatedType()->isPointerTy() || slot->hasNUsesOrMore(search_limit)) return nullptr;
                llvm::StoreInst* definition = nullptr;
                for (auto* use : slot->users()) {
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(use)) {
                        if (!store->isSimple() || store->getPointerOperand() != slot) return nullptr;
                        if (llvm::isa<llvm::ConstantPointerNull>(store->getValueOperand())) continue;
                        if (definition || !joins(llvm::dyn_cast<llvm::Instruction>(store->getValueOperand())) ||
                            !store->getValueOperand()->hasOneUse()) return nullptr;
                        definition = store;
                    } else if (auto* read = llvm::dyn_cast<llvm::LoadInst>(use)) {
                        if (!read->isSimple()) return nullptr;
                        for (auto* user : read->users()) {
                            auto* op = llvm::dyn_cast<llvm::Instruction>(user);
                            if (read == input && (op == &reader || calls(op, retain))) continue;
                            if (!drops(op, read)) return nullptr;
                        }
                    } else if (use != &reader || input != slot) return nullptr;
                }
                if (!definition || definition->getParent() != reader.getParent() || !definition->comesBefore(&reader)) return nullptr;
                if (load && (load->getParent() != reader.getParent() || !definition->comesBefore(load))) return nullptr;
                return definition;
            }

            void collect(sequence& seq, llvm::Instruction* op, bool consuming) const {
                // Never sink a materialization past an unknown effect or CFG
                // edge. In particular a throwing call must still see the old
                // cleanup state. Limit both work and stack space per expression.
                unsigned budget = search_limit;
                while (op && seq.parts.size() < max_parts && budget--) {
                    if (llvm::is_contained(seq.bindings, op)) {
                        op = op->getPrevNode();
                        continue;
                    }
                    if (calls(op, release)) {
                        auto* input = llvm::cast<llvm::CallInst>(op)->getArgOperand(0);
                        auto* old = llvm::dyn_cast<llvm::LoadInst>(input);
                        if (old && seq.binding(old->getPointerOperand())) {
                            op = op->getPrevNode();
                            continue;
                        }
                        auto* first = op->getPrevNode();
                        auto* producer = first ? first->getPrevNode() : nullptr;
                        if (!joins(producer)) break;
                        auto it = llvm::find(seq.parts, producer);
                        if (it == seq.parts.end()) break;
                        // Direct sink operands and local bindings have already
                        // been checked. Nested results have just a use and drop.
                        if (!producer->hasNUses(2) && !(consuming && producer->hasOneUse())) break;
                        auto* join = llvm::cast<llvm::CallInst>(producer);
                        seq.tree.push_back(join);
                        if (it - seq.parts.begin() < seq.split) ++seq.split;
                        *it = join->getArgOperand(0);
                        seq.parts.insert(it + 1, join->getArgOperand(1));
                        op = producer->getPrevNode();
                        continue;
                    }
                    if (!calls(op, retain) && (llvm::isa<llvm::CallBase>(op) || op->mayHaveSideEffects())) break;
                    op = op->getPrevNode();
                }
            }

            llvm::Value* write_parts(llvm::IRBuilder<>& out, const sequence& seq) {
                auto* ptr = out.getPtrTy();
                auto* count = out.getInt32(seq.parts.size());
                if (!scratch) {
                    auto& block = out.GetInsertBlock()->getParent()->getEntryBlock();
                    llvm::IRBuilder<> entry(&block, block.begin());
                    scratch = entry.CreateAlloca(ptr, count, "text.parts");
                } else if (llvm::cast<llvm::ConstantInt>(scratch->getArraySize())->getZExtValue() < seq.parts.size()) {
                    scratch->setOperand(0, count);
                }
                for (unsigned i = 0; i < seq.parts.size(); ++i)
                    out.CreateStore(seq.parts[i], out.CreateInBoundsGEP(ptr, scratch, out.getInt32(i)));
                return scratch;
            }

            static void finish(const sequence& seq, llvm::Instruction* resume) {
                // Keep the original releases of the leaves in evaluation order.
                // A parent no longer needs to drop its unmaterialized child.
                for (auto* join : llvm::reverse(seq.tree)) {
                    auto* first = join->getNextNode();
                    auto* second = first->getNextNode();
                    for (auto* drop : { first, second }) {
                        auto* input = llvm::cast<llvm::CallInst>(drop)->getArgOperand(0);
                        if (llvm::is_contained(seq.tree, input)) drop->eraseFromParent();
                        else drop->moveBefore(*resume->getParent(), resume->getIterator());
                    }
                }
                for (auto* join : seq.tree) join->eraseFromParent();
            }

            void fold(llvm::CallInst& root) {
                if (!joins(&root)) return;
                sequence seq;
                seq.parts = { root.getArgOperand(0), root.getArgOperand(1) };
                seq.tree.push_back(&root);
                collect(seq, root.getPrevNode(), false);
                if (seq.tree.size() == 1) return;
                auto& module = *root.getModule();
                llvm::IRBuilder<> out(&root);
                auto* word = out.getIntNTy(integer_width(usize_type));
                auto* parts = write_parts(out, seq);
                auto helper = module.getOrInsertFunction("std.detail.native.concat_parts", out.getPtrTy(), out.getPtrTy(), word);
                root.replaceAllUsesWith(out.CreateCall(helper, { parts, llvm::ConstantInt::get(word, seq.parts.size()) }));
                finish(seq, root.getNextNode()->getNextNode()->getNextNode());
            }

            // Resolve the final use before rewriting any ownership operation.
            // The ordinary ABI remains available when any operand escapes.
            void consume(llvm::CallInst& call, llvm::Function* equal) {
                auto* target = call.getCalledFunction();
                if (!calls(&call, target)) return;
                const bool compare = target == equal;
                const bool length = target == bytes;
                auto& module = *call.getModule();
                llvm::Function* hook = nullptr;
                if (!compare && !length) {
                    if (!target->hasFnAttribute("jvav.text.consumer") || call.isNoInline()) return;
                    hook = module.getFunction(target->getFnAttribute("jvav.text.consumer").getValueAsString());
                    if (!hook || hook->isDeclaration() || !hook->hasFnAttribute("jvav.text.hook")) return;
                    const bool output = call.getType()->isIntegerTy(1);
                    const auto expected = output ? call.arg_size() + 3 : 2;
                    if (hook->arg_size() != expected || hook->getReturnType() != call.getType()) return;
                    if (call.arg_size() == 2 && call.getArgOperand(0)->getType() != hook->getArg(0)->getType()) return;
                }
                const unsigned first = compare ? 0 : call.arg_size() - 1;
                sequence seq;
                seq.split = compare ? 1 : 0;
                llvm::SmallVector<llvm::Value*, 2> roots;
                auto* drop = call.getNextNode();
                for (unsigned i = first; i < call.arg_size(); ++i) {
                    auto* input = call.getArgOperand(i);
                    if (!hook) {
                        if (!drops(drop, input)) return;
                        drop = drop->getNextNode();
                    }
                    auto* binding = single_reader(input, call);
                    if (binding) {
                        if (llvm::is_contained(seq.bindings, binding)) return;
                        seq.bindings.push_back(binding);
                        input = binding->getValueOperand();
                    } else if (hook && target->hasFnAttribute("jvav.text.reference")) return;
                    if (joins(llvm::dyn_cast<llvm::Instruction>(input))) {
                        if (!binding && !input->hasNUses(hook ? 1 : 2)) return;
                        roots.push_back(input);
                    }
                    seq.parts.push_back(input);
                }
                if (roots.empty()) return;
                collect(seq, call.getPrevNode(), true);
                for (auto* root : roots)
                    if (!llvm::is_contained(seq.tree, root)) return;

                llvm::IRBuilder<> out(&call);
                auto* ptr = out.getPtrTy();
                auto* word = out.getIntNTy(integer_width(usize_type));
                auto* count = llvm::ConstantInt::get(word, seq.parts.size());
                auto* parts = write_parts(out, seq);
                llvm::Value* result;
                if (compare) {
                    auto* left = llvm::ConstantInt::get(word, seq.split);
                    auto* right = llvm::ConstantInt::get(word, seq.parts.size() - seq.split);
                    auto* tail = out.CreateInBoundsGEP(ptr, parts, left);
                    auto helper = module.getOrInsertFunction("std.detail.native.equal_parts", call.getType(), ptr, word, ptr, word);
                    result = out.CreateCall(helper, { parts, left, tail, right });
                } else {
                    auto size = module.getOrInsertFunction("std.detail.native.concat_size", word, ptr, word);
                    // Even a sink which does not use the length must preserve
                    // the original overflow failure before writing anything.
                    auto* total = out.CreateCall(size, { parts, count });
                    result = total;
                    if (hook) {
                        llvm::SmallVector<llvm::Value*, 5> args;
                        if (first) args.push_back(call.getArgOperand(0));
                        args.push_back(parts);
                        args.push_back(count);
                        if (call.getType()->isIntegerTy(1)) {
                            args.push_back(total);
                            args.push_back(out.getInt1(target->hasFnAttribute("jvav.text.newline")));
                        }
                        auto* replacement = out.CreateCall(hook, args);
                        replacement->setCallingConv(hook->getCallingConv());
                        replacement->setAttributes(hook->getAttributes());
                        result = replacement;
                    }
                }
                call.replaceAllUsesWith(result);
                auto* resume = call.getNextNode();
                call.eraseFromParent();
                // The local stays empty on all cleanup edges. The borrowed
                // inputs now live until the segmented consumer has returned.
                for (auto* root : roots) root->replaceAllUsesWith(llvm::ConstantPointerNull::get(ptr));
                finish(seq, resume);
            }

            void consume_results(llvm::Function& function, llvm::Function* equal) {
                scratch = nullptr;
                llvm::SmallVector<llvm::WeakTrackingVH> consumers;
                for (auto& op : llvm::instructions(function)) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(&op);
                    auto* target = call ? call->getCalledFunction() : nullptr;
                    if (target && (target == bytes || target == equal || target->hasFnAttribute("jvav.text.consumer")))
                        consumers.push_back(call);
                }
                for (auto& call : llvm::reverse(consumers))
                    if (call) consume(*llvm::cast<llvm::CallInst>(call), equal);
            }
        };
    }

    // The binder authenticates the embedded source. Match the resolved overload
    // here, before linking and inline expansion erase parameter passing modes.
    void register_text_consumer(llvm::Function& function, const compilation_context& compilation, symbol_id id) {
        const auto& file = compilation.files[id.file_index];
        const auto& syntax = compilation.function_syntax(id);
        const auto& source = syntax.template_origin ? std::get<function_declaration>(file.syntax.tree[*syntax.template_origin].value) : syntax;
        const auto name = source.name.text(file.text_library_source);
        if (syntax.contracts.file_private) {
            if (!syntax.template_origin && (name == "print_text_parts" || name == "print_stdout_parts" || name == "print_buffer_parts" ||
                name == "hash_utf8_parts" || name == "hash_utf16_parts" || name == "hash_utf32_parts")) {
                function.addFnAttr("jvav.text.hook");
                function.setLinkage(llvm::GlobalValue::ExternalLinkage);
            }
            return;
        }
        const auto& fn = std::get<function_symbol>(compilation[id].value);
        if (!fn.is_noexcept() || fn.parameters.empty() || fn.parameters.size() != function.arg_size()) return;
        const auto& item = std::get<parameter_symbol>(compilation[fn.parameters.back()].value);
        std::string_view hook;
        if (name == "hash_code" && syntax.extension && fn.parameters.size() == 1) {
            if (item.type == type_symbol::string) hook = "hash_utf8_parts";
            else if (item.type == type_symbol::string16) hook = "hash_utf16_parts";
            else if (item.type == type_symbol::string32) hook = "hash_utf32_parts";
            else return;
        } else if ((name == "print" || name == "println") && item.type == type_symbol::string) {
            // A pack with several values includes its own formatting and
            // failure order. Only replace a single text item.
            if (source.parameters.size() != fn.parameters.size() || !source.parameters.back().pack) return;
            if (fn.parameters.size() == 1) hook = "print_stdout_parts";
            else if (fn.parameters.size() == 2) {
                const auto& output = std::get<parameter_symbol>(compilation[fn.parameters.front()].value);
                if (output.by_address()) return;
                if (is_class_type(output.type)) {
                    if (!output.borrowed_handle() || compilation.declarations.native_definition(output.type).name != "std.io.buffer.byte_buffer") return;
                    hook = "print_buffer_parts";
                } else hook = "print_text_parts";
            } else return;
        } else return;
        const auto target = compilation.find_function(private_name(qualify(file.scope.name, hook), id.file_index));
        if (!target) return;
        function.addFnAttr("jvav.text.consumer", compilation.runtime_name(*target, 0));
        if (name == "println") function.addFnAttr("jvav.text.newline");
        if (item.by_address()) function.addFnAttr("jvav.text.reference");
    }

    void defer_text_materialization(llvm::Module& module) {
        for (auto& function : module)
            if (function.hasFnAttribute("jvav.text.hook")) function.setLinkage(llvm::GlobalValue::InternalLinkage);
        text_destinations text{ module.getFunction("std.detail.native.concat"), module.getFunction("std.detail.native.string_bytes"),
            module.getFunction("std.detail.native.retain"), module.getFunction("std.detail.native.release") };
        if (!text.concat || !text.release) return;
        text.expand_producers(module);
        auto* equal = module.getFunction("std.detail.native.equal");
        for (auto& function : module)
            if (eligible(function)) text.consume_results(function, equal);
    }

    void forward_result_storage(llvm::Module& module) {
        text_destinations text{ module.getFunction("std.detail.native.concat"), module.getFunction("std.detail.native.string_bytes"),
            module.getFunction("std.detail.native.retain"), module.getFunction("std.detail.native.release") };
        if (text.concat && text.release) text.expand_producers(module);
        for (auto& function : module) {
            if (!eligible(function)) continue;
            remove_writebacks(function);
            if (!text.concat || !text.release) continue;
            text.consume_results(function, module.getFunction("std.detail.native.equal"));
            llvm::SmallVector<llvm::WeakTrackingVH> joins;
            for (auto& op : llvm::instructions(function))
                if (calls(&op, text.concat)) joins.push_back(&op);
            for (auto& call : llvm::reverse(joins))
                if (call) text.fold(*llvm::cast<llvm::CallInst>(call));
        }
    }
}
