#include <native_abi.h>
#include "class_storage.h"
#include <code_analysis/binding/exceptions.h>
#include "exception_abi.h"
#include <code_generation/llvm/emitter.h>
#include <code_generation/llvm/escape.h>

#include <llvm/ADT/SmallVector.h>

namespace mamba::codegen {
    namespace {
        // Slots are pointers. The first entry is the stable identity shared by
        // owning and non-owning representations, independent of symbol indices.
        enum descriptor_slot : unsigned { identity, external, copy_value, drop_value, borrowed_descriptor, contracts, first_method };

        llvm::Value* entry(llvm::IRBuilder<>& builder, llvm::Value* descriptor, unsigned index) {
            auto* slot = builder.CreateConstGEP1_64(builder.getPtrTy(), descriptor, index);
            return builder.CreateLoad(builder.getPtrTy(), slot);
        }

        // Inherited calls use the declaring interface's table. Keep slots in
        // source order, independent of file indices and specialization order.
        std::vector<symbol_id> interface_methods(const compilation_context& context, type_symbol contract) {
            std::vector<symbol_id> result;
            if (const auto group = context.methods.find(contract); group != context.methods.end()) {
                for (const auto& [name, overloads] : group->second) {
                    for (const auto id : overloads) {
                        const auto& fn = std::get<function_symbol>(context[id].value);
                        if (std::get<parameter_symbol>(context[fn.parameters.front()].value).type == contract)
                            result.push_back(id);
                    }
                }
            }
            std::ranges::sort(result, {}, [&](symbol_id id) { return context.function_syntax(id).name.offset; });
            return result;
        }

        // A nonthrowing implementation of a throwing contract still has
        // to clear the extra status slot used by the caller.
        void forward_method(llvm::IRBuilder<>& ir, llvm::Function& adapter, llvm::Function& target, llvm::Value* receiver) {
            llvm::SmallVector<llvm::Value*, 4> arguments{ receiver };
            for (unsigned i = 1; i < target.arg_size(); ++i) arguments.push_back(adapter.getArg(i));
            if (target.arg_size() < adapter.arg_size()) ir.CreateStore(ir.getInt32(0), adapter.getArg(adapter.arg_size() - 1));
            auto* result = ir.CreateCall(&target, arguments);
            result->setCallingConv(target.getCallingConv());
            result->setAttributes(target.getAttributes());
            if (target.getReturnType()->isVoidTy()) ir.CreateRetVoid();
            else ir.CreateRet(result);
        }

        std::array<llvm::Value*, 3> payload_arguments(llvm::IRBuilder<>& builder, storage_layout layout) {
            auto* word = builder.getIntNTy(integer_width(usize_type));
            return { llvm::ConstantInt::get(word, layout.size), llvm::ConstantInt::get(word, layout.alignment), llvm::ConstantInt::get(word, 0) };
        }

        void release_payload(llvm::IRBuilder<>& builder, llvm::Module& module, llvm::Value* data, storage_layout layout) {
            auto* word = builder.getIntNTy(integer_width(usize_type));
            auto release = module.getOrInsertFunction(native_abi::delete_unique_class, builder.getVoidTy(), builder.getPtrTy(), word, word);
            builder.CreateCall(release, { data, llvm::ConstantInt::get(word, layout.size), llvm::ConstantInt::get(word, layout.alignment) });
        }
    }

    llvm::Value* function_emitter::allocate_class(type_symbol type) {
        const auto& layout = layout_for(type);
        // Even an empty object has an addressable byte after its prefix.
        const auto bytes = module.getDataLayout().getTypeAllocSize(layout.storage).getFixedValue();
        auto* word = builder.getIntNTy(integer_width(usize_type));
        auto* allocation = emit_allocation(finalizable(type) ? "new_finalizable_class" : "new_shared_class", { llvm::ConstantInt::get(word, llvm::alignTo(std::max(bytes, layout.header_bytes + 1), layout.alignment)),
            llvm::ConstantInt::get(word, layout.references), llvm::ConstantInt::get(word, layout.header_bytes), llvm::ConstantInt::get(word, layout.alignment) });
        if (auto* call = llvm::dyn_cast<llvm::CallInst>(allocation)) mark_class_family(*call, type);
        return allocation;
    }

    void function_emitter::mark_complete_class(llvm::CallInst& object, type_symbol type) {
        // Full-layout local storage can omit the callback only if no level of
        // the hierarchy needs destruction, including contained value types.
        auto trivial = [&] {
            for (auto current = type; current != type_symbol::error;) {
                if (compilation.class_destructors.contains(current)) return false;
                const auto& record = compilation.declarations.native_definition(current);
                for (std::size_t i = 0; i < record.fields.size(); ++i)
                    if (compilation.declarations.needs_drop(record.storage_type(i))) return false;
                current = record.base;
            }
            return true;
        };
        mark_constructed_class(object, type_descriptor(type), trivial() ? layout_for(type).storage : nullptr);
    }

    llvm::Value* function_emitter::construct_class(type_symbol type) {
        llvm::Value* object;
        if (class_destination && type == constructing_type) {
            // A base constructor initializes the same allocation. Its local
            // handle is still an owner on both normal and exceptional exits.
            auto* fresh = llvm::BasicBlock::Create(builder.getContext(), "new", &function);
            auto* existing = llvm::BasicBlock::Create(builder.getContext(), "base", &function);
            auto* ready = llvm::BasicBlock::Create(builder.getContext(), "init", &function);
            builder.CreateCondBr(builder.CreateIsNull(class_destination), fresh, existing);
            builder.SetInsertPoint(fresh);
            auto* allocated = allocate_class(type);
            auto* initialized = builder.GetInsertBlock();
            builder.CreateBr(ready);
            builder.SetInsertPoint(existing);
            retain(class_destination);
            builder.CreateBr(ready);
            builder.SetInsertPoint(ready);
            auto* result = builder.CreatePHI(builder.getPtrTy(), 2);
            result->addIncoming(allocated, initialized);
            result->addIncoming(class_destination, existing);
            object = result;
        } else object = allocate_class(type);
        set_dispatch(type, object);
        return object;
    }

    void function_emitter::initialize_base(node_id node, const call_expression& call) {
        const auto type = file.expression_for(node)->type;
        auto* object = address(*constructing);
        if (is_class_type(type)) object = builder.CreateLoad(builder.getPtrTy(), object);
        if (file.symbol_for(node)) {
            auto* result = emit_call(node, call, {}, nullptr, nullptr, object);
            if (is_class_type(type)) release(result);
        } else if (is_struct_type(type)) {
            builder.CreateStore(emit_expression(node, object), object);
        } else {
            const auto& record = compilation.declarations.native_definition(type);
            const auto& layout = layout_for(type);
            set_dispatch(type, object);
            std::vector<std::size_t> guards;
            for (std::size_t step = 0; step < call.arguments.size(); ++step) {
                const auto i = call.parameter_at(step);
                const auto field = record.storage_type(i);
                auto* slot = builder.CreateStructGEP(layout.storage, object, layout.indices.at(i));
                auto* value = emit_expression(call.arguments[i], compilation.declarations.indirect_result(field) ? slot : nullptr);
                builder.CreateAlignedStore(value, slot, llvm::Align(1));
                if (compilation.declarations.needs_drop(field)) {
                    guards.push_back(temporary_owners.size());
                    keep_temporary(field, value);
                }
            }
            for (auto index : std::views::reverse(guards)) temporary_owners.erase(temporary_owners.begin() + index);
            finish_construction(object, type);
        }
        if (base_ready) builder.CreateStore(builder.getTrue(), base_ready);
        set_dispatch(constructing_type, object);
    }

    llvm::Value* function_emitter::dispatch_address(type_symbol type, llvm::Value* object) {
        if (is_class_type(type)) return builder.CreateConstGEP1_64(builder.getPtrTy(), object, class_dispatch_index);
        return object;
    }

    void function_emitter::set_dispatch(type_symbol type, llvm::Value* object) {
        const auto& record = compilation.declarations.native_definition(type);
        if (is_class_type(type) ? record.hierarchy() : record.polymorphic)
            builder.CreateAlignedStore(type_descriptor(type), dispatch_address(type, object), llvm::Align(1));
    }

    llvm::Value* function_emitter::dynamic_type(type_symbol type, llvm::Value* receiver) {
        if (compilation.declarations.erased(type)) return builder.CreateAlignedLoad(builder.getPtrTy(), receiver, llvm::Align(1));
        if (is_native_type(type)) {
            const auto& record = compilation.declarations.native_definition(type);
            if (is_class_type(type) ? record.hierarchy() : record.polymorphic)
                return builder.CreateAlignedLoad(builder.getPtrTy(), dispatch_address(type, receiver), llvm::Align(1));
        }
        return type_descriptor(type);
    }

    symbol_id function_emitter::slot_declaration(type_symbol type, std::size_t slot) const {
        auto result = compilation.virtual_tables.at(type).at(slot);
        for (auto parent = compilation.declarations.native_definition(type).base; parent != type_symbol::error; parent = compilation.declarations.native_definition(parent).base) {
            const auto& table = compilation.virtual_tables.at(parent);
            if (slot >= table.size()) break;
            result = table[slot];
        }
        return result;
    }

    llvm::Function* function_emitter::slot_target(type_symbol type, std::size_t slot, symbol_id id) {
        auto& target = declare_function(module, compilation, id, 0);
        const auto contract = slot_declaration(type, slot);
        if (contract == id) return &target;
        auto& base = declare_function(module, compilation, contract, 0);
        if (base.getFunctionType() == target.getFunctionType()) return &target;
        const auto name = ".jvav.override." + compilation.linkage_name(contract) + "." + compilation.linkage_name(id);
        if (auto* existing = module.getFunction(name)) return existing;
        auto* adapter = llvm::Function::Create(base.getFunctionType(), llvm::GlobalValue::InternalLinkage, name, module);
        adapter->setCallingConv(base.getCallingConv());
        adapter->setAttributes(base.getAttributes());
        llvm::IRBuilder<> body(llvm::BasicBlock::Create(builder.getContext(), "entry", adapter));
        forward_method(body, *adapter, target, adapter->getArg(0));
        return adapter;
    }

    llvm::Value* function_emitter::virtual_target(symbol_id method, llvm::Value* receiver) {
        const auto& fn = std::get<function_symbol>(compilation[method].value);
        const auto type = std::get<parameter_symbol>(compilation[fn.parameters.front()].value).type;
        const auto slot = first_method + *fn.virtual_slot;
        auto* target = entry(builder, dynamic_type(type, receiver), slot);
        if (is_class_type(type)) mark_virtual_method(*llvm::cast<llvm::LoadInst>(target), slot);
        return target;
    }

    llvm::Constant* function_emitter::type_descriptor(type_symbol type) {
        return erased_descriptor(type, false);
    }

    llvm::Constant* function_emitter::erased_descriptor(type_symbol type, bool borrowed) {
        auto* tag = type_identity(type);
        auto* pointer = builder.getPtrTy();
        const auto name = (borrowed ? ".jvav.borrow." : ".jvav.owner.") + tag->getName().str();
        if (auto* descriptor = module.getNamedGlobal(name)) return descriptor;
        const auto table = compilation.virtual_tables.find(type);
        const auto count = table == compilation.virtual_tables.end() ? 0 : table->second.size();
        auto* storage = llvm::ArrayType::get(pointer, first_method + count);
        auto* descriptor = new llvm::GlobalVariable(module, storage, true, llvm::GlobalValue::InternalLinkage, nullptr, name);
        auto* null = llvm::ConstantPointerNull::get(pointer);
        std::vector<llvm::Constant*> slots(first_method + count, null);
        slots[identity] = tag;
        slots[contracts] = contract_tables(type);
        if (borrowed || !compilation.declarations.inline_erased(type)) slots[external] = tag;
        const bool erased = compilation.erased_types.contains(type) || compilation.erased_borrows.contains(type) || is_class_type(type);
        if (erased && compilation.declarations.can_copy(type)) slots[copy_value] = erased_operation(type, true, borrowed);
        if (erased && !borrowed) slots[drop_value] = erased_operation(type, false, false);
        if (is_struct_type(type) && compilation.declarations.native_definition(type).polymorphic && !borrowed)
            slots[borrowed_descriptor] = erased_descriptor(type, true);
        else slots[borrowed_descriptor] = descriptor;
        for (std::size_t i = 0; i < count; ++i)
            slots[first_method + i] = slot_target(type, i, table->second[i]);
        descriptor->setInitializer(llvm::ConstantArray::get(storage, slots));
        return descriptor;
    }

    llvm::Value* function_emitter::build_erased(llvm::Value* descriptor, llvm::Value* value) {
        auto* type = llvm::StructType::get(builder.getContext(), { builder.getPtrTy(), builder.getPtrTy() });
        auto* pair = builder.CreateInsertValue(llvm::PoisonValue::get(type), descriptor, 0);
        return builder.CreateInsertValue(pair, value, 1);
    }

    llvm::Value* function_emitter::erased_payload(llvm::Value* slot) {
        auto* descriptor = builder.CreateAlignedLoad(builder.getPtrTy(), slot, llvm::Align(1));
        auto* payload = builder.CreateConstGEP1_64(builder.getPtrTy(), slot, 1);
        auto* indirect = builder.CreateIsNotNull(entry(builder, descriptor, external));
        return builder.CreateSelect(indirect, builder.CreateAlignedLoad(builder.getPtrTy(), payload, llvm::Align(1)), payload);
    }

    llvm::Value* function_emitter::prepare_erased_storage(type_symbol type) {
        auto* slot = emit_allocation("new_unique_class", payload_arguments(builder, compilation.declarations.layout_of(type)));
        temporary_owners.push_back({ type, slot, nullptr, nullptr, true });
        return slot;
    }

    void function_emitter::discard_erased_storage(type_symbol type, llvm::Value* slot) {
        release_payload(builder, module, slot, compilation.declarations.layout_of(type));
    }

    // A base subobject can be smaller than the value the descriptor represents.
    // Clone through the non-owning descriptor before any static base copy occurs.
    llvm::Value* function_emitter::copy_polymorphic(type_symbol type, llvm::Value* object, type_symbol target) {
        auto* borrowed = storage(target);
        auto* result = storage(target);
        auto* descriptor = entry(builder, dynamic_type(type, object), borrowed_descriptor);
        builder.CreateStore(build_erased(descriptor, object), borrowed);
        copy_erased(borrowed, result);
        return builder.CreateLoad(llvm_type(builder.getContext(), target, compilation), result);
    }

    llvm::Value* function_emitter::erase_value(const bound_expression& input, llvm::Value* value, llvm::Value* destination) {
        const auto type = input.type;
        const bool borrowed = input.conversion == implicit_conversion::borrow_erased;
        if (is_class_type(type)) {
            auto* object = borrowed ? builder.CreateLoad(builder.getPtrTy(), value) : value;
            return build_erased(dynamic_type(type, object), object);
        }
        if (borrowed) {
            auto* descriptor = is_struct_type(type) && compilation.declarations.native_definition(type).polymorphic ?
                entry(builder, dynamic_type(type, value), borrowed_descriptor) : erased_descriptor(type, true);
            return build_erased(descriptor, value);
        }
        auto* descriptor = type_descriptor(type);
        if (!compilation.declarations.inline_erased(type)) {
            auto* slot = destination ? destination : emit_allocation("new_unique_class", payload_arguments(builder, compilation.declarations.layout_of(type)));
            builder.CreateAlignedStore(value, slot, llvm::Align(1));
            return build_erased(descriptor, slot);
        }
        if (value->getType()->isPointerTy()) return build_erased(descriptor, value);
        auto* slot = storage(pointer_to(type_symbol::void_type));
        builder.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), slot);
        builder.CreateAlignedStore(value, slot, llvm::Align(1));
        return build_erased(descriptor, builder.CreateLoad(builder.getPtrTy(), slot));
    }

    llvm::Function* function_emitter::erased_operation(type_symbol type, bool copy, bool borrowed) {
        const auto name = (copy ? borrowed ? ".jvav.clone.borrow." : ".jvav.clone." : ".jvav.destroy.") + type_identity(type)->getName().str();
        if (auto* existing = module.getFunction(name)) return existing;
        auto* pointer = builder.getPtrTy();
        auto* signature = copy ? llvm::FunctionType::get(builder.getVoidTy(), { pointer, pointer, pointer }, false) :
            llvm::FunctionType::get(builder.getVoidTy(), { pointer }, false);
        auto* action = llvm::Function::Create(signature, llvm::GlobalValue::InternalLinkage, name, module);
        function_emitter nested(*action, compilation, file, globals, assembly);
        auto& body = nested.builder;
        body.SetInsertPoint(llvm::BasicBlock::Create(builder.getContext(), "entry", action));
        const bool indirect = !compilation.declarations.inline_erased(type);
        const auto layout = compilation.declarations.layout_of(type);
        auto* source = body.CreateConstGEP1_64(pointer, action->getArg(0), 1);
        if (borrowed || indirect) source = body.CreateAlignedLoad(pointer, source, llvm::Align(1));
        if (copy) {
            auto* out = action->getArg(1);
            nested.exception_output = action->getArg(2);
            body.CreateStore(empty_status(body.getContext()), nested.exception_output);
            auto* word = body.CreateConstGEP1_64(pointer, out, 1);
            auto* target = indirect ? nested.emit_allocation("new_unique_class", payload_arguments(body, layout)) : word;
            llvm::BasicBlock* failed = nullptr;
            if (indirect) {
                failed = llvm::BasicBlock::Create(builder.getContext(), "copy.failed", action);
                nested.handlers.push_back({ {}, failed, 0 });
            } else body.CreateAlignedStore(llvm::ConstantPointerNull::get(pointer), word, llvm::Align(1));
            nested.transfer(type, source, target, value_transfer::copy);
            if (indirect) body.CreateAlignedStore(target, word, llvm::Align(1));
            body.CreateAlignedStore(type_descriptor(type), out, llvm::Align(1));
            if (failed) {
                body.CreateRetVoid();
                body.SetInsertPoint(failed);
                release_payload(body, module, target, layout);
                body.CreateStore(body.CreateLoad(status_type(body.getContext()), nested.exception_address()), nested.exception_output);
            }
        } else {
            if (compilation.declarations.needs_drop(type)) nested.drop(type, source);
            if (indirect) release_payload(body, module, source, layout);
        }
        body.CreateRetVoid();
        return action;
    }

    void function_emitter::copy_erased(llvm::Value* from, llvm::Value* to) {
        auto* pointer = builder.getPtrTy();
        auto* descriptor = builder.CreateAlignedLoad(pointer, from, llvm::Align(1));
        auto* copy = entry(builder, descriptor, copy_value);
        auto* signature = llvm::FunctionType::get(builder.getVoidTy(), { pointer, pointer, pointer }, false);
        builder.CreateCall(signature, copy, { from, to, exception_address() });
        check_exception();
    }

    void function_emitter::drop_erased(llvm::Value* slot) {
        auto* pointer = builder.getPtrTy();
        auto* descriptor = builder.CreateAlignedLoad(pointer, slot, llvm::Align(1));
        auto* active = llvm::BasicBlock::Create(builder.getContext(), "erased.active", &function);
        auto* destroy = llvm::BasicBlock::Create(builder.getContext(), "erased.destroy", &function);
        auto* done = llvm::BasicBlock::Create(builder.getContext(), "erased.end", &function);
        builder.CreateCondBr(builder.CreateIsNotNull(descriptor), active, done);
        builder.SetInsertPoint(active);
        auto* action = entry(builder, descriptor, drop_value);
        builder.CreateCondBr(builder.CreateIsNotNull(action), destroy, done);
        builder.SetInsertPoint(destroy);
        auto* signature = llvm::FunctionType::get(builder.getVoidTy(), { pointer }, false);
        builder.CreateCall(signature, action, { slot });
        builder.CreateAlignedStore(llvm::ConstantPointerNull::get(pointer), slot, llvm::Align(1));
        builder.CreateBr(done);
        builder.SetInsertPoint(done);
    }

    llvm::Constant* function_emitter::contract_tables(type_symbol type) {
        auto* ptr = builder.getPtrTy();
        auto* null = llvm::ConstantPointerNull::get(ptr);
        const auto& types = compilation.declarations;
        if (!is_native_type(type) || types.erased(type)) return null;
        const auto& record = types.native_definition(type);
        if (record.base == type_symbol::error && record.implemented_interfaces.empty()) return null;
        const auto name = ".jvav.contracts." + type_identity(type)->getName().str();
        if (auto* prior = module.getNamedGlobal(name)) return prior;
        auto store = [&](std::vector<llvm::Constant*>& entries, const std::string& label) {
            auto* storage = llvm::ArrayType::get(ptr, entries.size());
            return new llvm::GlobalVariable(module, storage, true, llvm::GlobalValue::PrivateLinkage, llvm::ConstantArray::get(storage, entries), label);
        };
        std::vector<llvm::Constant*> tables;
        for (auto base = record.base; base != type_symbol::error; base = types.native_definition(base).base) {
            std::vector<llvm::Constant*> tag{ type_identity(base) };
            tables.push_back(store(tag, ".jvav.base"));
        }
        for (const auto& [contract, groups] : compilation.methods) {
            if (!types.erased(contract) || !types.subtype(type, contract)) continue;
            std::vector<llvm::Constant*> table{ type_identity(contract) };
            for (const auto requirement : interface_methods(compilation, contract)) {
                const auto& fn = std::get<function_symbol>(compilation[requirement].value);
                const auto it = std::ranges::find_if(fn.dispatch_targets, [&](const auto& match) { return match.first == type; });
                if (it != fn.dispatch_targets.end()) table.push_back(interface_entry(requirement, it->second));
                else if (!compilation.function_syntax(requirement).modifiers.abstract) table.push_back(&declare_function(module, compilation, requirement, 0));
                else table.push_back(null);
            }
            tables.push_back(store(table, ".jvav.interface"));
        }
        if (tables.empty()) return null;
        tables.push_back(null);
        return store(tables, name);
    }

    llvm::Value* function_emitter::test_type(llvm::Value* descriptor, type_symbol target, bool receiver_cast) {
        const auto& types = compilation.declarations;
        if (types.erased(target) && types.native_definition(target).object) return builder.getTrue();
        if (types.erased(target)) return builder.CreateIsNotNull(find_contract(entry(builder, descriptor, contracts), target));
        auto* exact = same_identity(entry(builder, descriptor, identity), target);
        if (receiver_cast) {
            auto* type = llvm::ConstantAsMetadata::get(builder.getInt64(static_cast<std::size_t>(target)));
            llvm::cast<llvm::Instruction>(exact)->setMetadata("jvav.receiver.cast", llvm::MDNode::get(builder.getContext(), type));
        }
        if (!is_native_type(target) || types.native_definition(target).final_) return exact;
        auto* start = builder.GetInsertBlock();
        auto* bases = llvm::BasicBlock::Create(builder.getContext(), "cast.bases", &function);
        auto* resolved = llvm::BasicBlock::Create(builder.getContext(), "cast.match", &function);
        builder.CreateCondBr(exact, resolved, bases);
        builder.SetInsertPoint(bases);
        auto* matches = builder.CreateIsNotNull(find_contract(entry(builder, descriptor, contracts), target));
        builder.CreateBr(resolved);
        builder.SetInsertPoint(resolved);
        auto* result = builder.CreatePHI(builder.getInt1Ty(), 2);
        result->addIncoming(builder.getTrue(), start);
        result->addIncoming(matches, bases);
        return result;
    }

    llvm::Value* function_emitter::emit_runtime_cast(node_id argument, type_symbol target, cast_kind kind, llvm::Value* destination) {
        const auto from = file.expression_for(argument)->type;
        auto* object = is_class_type(from) ? borrow_handle(argument) : emit_reference(argument);
        const auto& types = compilation.declarations;
        const bool wrap = types.accepts_variant(target, from);
        const bool member = types.accepts_variant(from, target);
        auto* descriptor = member || wrap ? nullptr : dynamic_type(from, object);
        llvm::Value* matches = builder.getTrue();
        if (member) matches = builder.CreateICmpEQ(builder.CreateAlignedLoad(builder.getInt32Ty(), object, llvm::Align(1)),
            builder.getInt32(types.native_definition(target).variant_index));
        else if (!wrap) {
            const bool receiver_cast = class_receiver && kind == cast_kind::convert && is_class_type(target) &&
                std::holds_alternative<name_expression>(file.syntax.tree[argument].value) && file.symbol_for(argument) == class_receiver &&
                types.derives(target, from);
            matches = test_type(descriptor, target, receiver_cast);
        }
        if (kind == cast_kind::test) return matches;
        if (kind == cast_kind::negated_test) return builder.CreateNot(matches);
        if (kind == cast_kind::checked) destination = payload_address(optional_of(target), destination);
        auto convert = [&]() -> llvm::Value* {
            if (wrap) {
                const auto index = types.native_definition(from).variant_index;
                auto* clone = destination ? builder.CreateConstGEP1_64(builder.getInt8Ty(), destination, types.layout_of(target).offsets.at(index)) : storage(from);
                transfer(from, object, clone, value_transfer::copy);
                return wrap_variant(target, from, builder.CreateAlignedLoad(llvm_type(builder.getContext(), from, compilation), clone, llvm::Align(1)));
            }
            if (compilation.declarations.erased(target)) {
                if (is_class_type(from)) {
                    retain(object);
                    return build_erased(descriptor, object);
                }
                if (types.polymorphic_base(from)) return copy_polymorphic(from, object, target);
                if (!types.erased(from)) {
                    const bool external = !types.inline_erased(from);
                    auto* clone = external ? prepare_erased_storage(from) : storage(from);
                    transfer(from, object, clone, value_transfer::copy);
                    if (external) temporary_owners.pop_back();
                    auto* value = builder.CreateAlignedLoad(llvm_type(builder.getContext(), from, compilation), clone, llvm::Align(1));
                    return erase_value(*file.expression_for(argument), value, external ? clone : nullptr);
                }
                auto* output = destination ? destination : storage(target);
                copy_erased(object, output);
                return builder.CreateAlignedLoad(llvm_type(builder.getContext(), target, compilation), output, llvm::Align(1));
            }
            auto* source = compilation.declarations.erased(from) ? erased_payload(object) : object;
            if (member) source = builder.CreateConstGEP1_64(builder.getInt8Ty(), object, types.layout_of(from).offsets.front());
            if (is_class_type(from)) {
                retain(source);
                return source;
            }
            return copy_reference_result(target, source, destination);
        };
        if (kind == cast_kind::convert) {
            require_value(matches, bad_cast, argument);
            return convert();
        }
        return emit_checked_result(target, matches, convert);
    }

    llvm::Value* function_emitter::copy_reference_result(type_symbol type, llvm::Value* source, llvm::Value* destination) {
        if (!compilation.declarations.indirect_result(type)) return load_owned_slot(source, type);
        auto* output = destination ? destination : storage(type);
        transfer(type, source, output, value_transfer::copy);
        return builder.CreateAlignedLoad(llvm_type(builder.getContext(), type, compilation), output, llvm::Align(1));
    }

    llvm::Value* function_emitter::emit_checked_result(type_symbol target, llvm::Value* matches, const std::function<llvm::Value*()>& convert) {
        auto* success = llvm::BasicBlock::Create(builder.getContext(), "cast.ok", &function);
        auto* failure = llvm::BasicBlock::Create(builder.getContext(), "cast.failed", &function);
        auto* end = llvm::BasicBlock::Create(builder.getContext(), "cast.end", &function);
        builder.CreateCondBr(matches, success, failure);
        builder.SetInsertPoint(success);
        // Source evaluation belongs to the enclosing handler. Only the
        // materialization of a matching value is protected by as?.
        handlers.insert(handlers.begin(), handler{ {}, failure, pending_references.size(), temporary_owners.size() });
        auto* some = optional_some(optional_of(target), convert());
        handlers.erase(handlers.begin());
        success = builder.GetInsertBlock();
        builder.CreateBr(end);
        builder.SetInsertPoint(failure);
        if (exception_slot) builder.CreateStore(empty_status(builder.getContext()), exception_slot);
        auto* none = optional_none(optional_of(target));
        failure = builder.GetInsertBlock();
        builder.CreateBr(end);
        builder.SetInsertPoint(end);
        auto* result = builder.CreatePHI(none->getType(), 2);
        result->addIncoming(some, success);
        result->addIncoming(none, failure);
        return result;
    }

    // Keep the published vtable and witness ABIs unchanged. Select a
    // protected entry only for concrete receiver types known in this image.
    llvm::Function* function_emitter::guarded_dispatch(symbol_id method, llvm::Function& contract) {
        const auto name = ".jvav.fault.dispatch." + compilation.linkage_name(method);
        if (auto* existing = module.getFunction(name)) return existing;
        const auto& fn = std::get<function_symbol>(compilation[method].value);
        const auto owner = std::get<parameter_symbol>(compilation[fn.parameters.front()].value).type;
        const bool erased = compilation.declarations.erased(owner);
        auto* wrapper = llvm::Function::Create(contract.getFunctionType(), llvm::GlobalValue::InternalLinkage, name, module);
        wrapper->setCallingConv(contract.getCallingConv());
        function_emitter nested(*wrapper, compilation, file, globals, assembly);
        auto& ir = nested.builder;
        auto block = [&](auto label) { return llvm::BasicBlock::Create(module.getContext(), label, wrapper); };
        ir.SetInsertPoint(block("entry"));
        auto* receiver = wrapper->getArg(0);
        auto* output = wrapper->getArg(wrapper->arg_size() - 1);
        ir.CreateStore(empty_status(module.getContext()), output);
        auto* descriptor = nested.dynamic_type(owner, receiver);
        auto* tag = entry(ir, descriptor, identity);
        auto finish = [&](llvm::CallInst* call) {
            call->setCallingConv(wrapper->getCallingConv());
            if (wrapper->getReturnType()->isVoidTy()) ir.CreateRetVoid();
            else ir.CreateRet(call);
        };
        auto branch = [&](type_symbol type, symbol_id id) {
            const auto& plan = compilation.files[id.file_index].fault_accesses;
            if (!plan || !plan->functions.contains(id.index)) return;
            auto* matched = block("protected");
            auto* next = block("next");
            ir.CreateCondBr(nested.same_identity(tag, type), matched, next);
            ir.SetInsertPoint(matched);
            auto& target = declare_function(module, compilation, id, 0, true);
            llvm::Value* object = receiver;
            if (erased && !compilation.declarations.erased(type)) {
                object = nested.erased_payload(object);
                if (is_class_type(type)) object = ir.CreateAlignedLoad(ir.getPtrTy(), object, llvm::Align(1));
            }
            llvm::SmallVector<llvm::Value*, 8> args{object};
            for (unsigned i = 1; i + 1 < target.arg_size(); ++i) args.push_back(wrapper->getArg(i));
            if (target.arg_size() < wrapper->arg_size()) ir.CreateStore(empty_status(module.getContext()), wrapper->getArg(wrapper->arg_size() - 2));
            args.push_back(output);
            auto* call = ir.CreateCall(&target, args);
            call->setAttributes(target.getAttributes());
            finish(call);
            ir.SetInsertPoint(next);
        };
        if (erased) {
            for (const auto& [type, witness] : fn.dispatch_targets) branch(type, witness);
        } else if (fn.virtual_slot) {
            for (const auto& [type, table] : compilation.virtual_tables) {
                if (*fn.virtual_slot >= table.size() || (type != owner && !compilation.declarations.derives(type, owner))) continue;
                branch(type, table[*fn.virtual_slot]);
            }
        }
        auto& plain = declare_function(module, compilation, method, 0);
        llvm::Value* callee = &plain;
        auto* signature = plain.getFunctionType();
        llvm::SmallVector<llvm::Value*, 8> args;
        for (unsigned i = 0; i + 1 < wrapper->arg_size(); ++i) args.push_back(wrapper->getArg(i));
        if (erased) callee = nested.interface_dispatch(method);
        else if (fn.virtual_slot) {
            callee = nested.virtual_target(method, receiver);
            signature = declare_function(module, compilation, slot_declaration(owner, *fn.virtual_slot), 0).getFunctionType();
            if (signature->getNumParams() > args.size()) args.push_back(nested.exception_address());
        }
        auto* call = ir.CreateCall(signature, callee, args);
        call->setAttributes(plain.getAttributes());
        finish(call);
        return wrapper;
    }

    llvm::Function* function_emitter::interface_dispatch(symbol_id id) {
        const auto name = ".jvav.dispatch." + compilation.linkage_name(id);
        if (auto* existing = module.getFunction(name)) return existing;
        auto& method = declare_function(module, compilation, id, 0);
        auto* wrapper = llvm::Function::Create(method.getFunctionType(), llvm::GlobalValue::InternalLinkage, name, module);
        wrapper->setCallingConv(method.getCallingConv());
        wrapper->setAttributes(method.getAttributes());
        function_emitter nested(*wrapper, compilation, file, globals, assembly);
        nested.builder.SetInsertPoint(llvm::BasicBlock::Create(builder.getContext(), "entry", wrapper));
        const auto& signature = std::get<function_symbol>(compilation[id].value);
        nested.emit_dispatch(std::get<parameter_symbol>(compilation[signature.parameters.front()].value));
        return wrapper;
    }

    llvm::Function* function_emitter::interface_entry(symbol_id requirement, symbol_id witness) {
        const auto& implementation = std::get<function_symbol>(compilation[witness].value);
        const auto self = std::get<parameter_symbol>(compilation[implementation.parameters.front()].value).type;
        auto& method = declare_function(module, compilation, requirement, 0);
        auto& target = declare_function(module, compilation, witness, 0);
        if (compilation.declarations.erased(self) && target.getFunctionType() == method.getFunctionType()) return &target;
        const auto name = ".jvav.witness." + compilation.linkage_name(requirement) + "." + compilation.linkage_name(witness);
        if (auto* existing = module.getFunction(name)) return existing;
        auto* adapter = llvm::Function::Create(method.getFunctionType(), llvm::GlobalValue::InternalLinkage, name, module);
        adapter->setCallingConv(method.getCallingConv());
        adapter->setAttributes(method.getAttributes());
        function_emitter nested(*adapter, compilation, file, globals, assembly);
        auto& body = nested.builder;
        body.SetInsertPoint(llvm::BasicBlock::Create(builder.getContext(), "entry", adapter));
        llvm::Value* object = adapter->getArg(0);
        if (!compilation.declarations.erased(self)) {
            object = nested.erased_payload(object);
            if (is_class_type(self)) object = body.CreateAlignedLoad(body.getPtrTy(), object, llvm::Align(1));
        }
        forward_method(body, *adapter, target, object);
        return adapter;
    }

    void function_emitter::emit_dispatch(const parameter_symbol& receiver) {
        const auto methods = interface_methods(compilation, receiver.type);
        const auto method = std::ranges::find(methods, receiver.function);
        if (method == methods.end()) {
            // Members depending on an unknown Self are not callable on an erased receiver.
            builder.CreateUnreachable();
            return;
        }
        auto* descriptor = dynamic_type(receiver.type, function.getArg(0));
        auto* table = find_contract(entry(builder, descriptor, contracts), receiver.type);
        auto* target = entry(builder, table, 1 + (method - methods.begin()));
        llvm::SmallVector<llvm::Value*, 4> arguments;
        for (auto& arg : function.args()) arguments.push_back(&arg);
        auto* result = builder.CreateCall(function.getFunctionType(), target, arguments);
        result->setCallingConv(function.getCallingConv());
        result->setAttributes(function.getAttributes());
        if (function.getReturnType()->isVoidTy()) builder.CreateRetVoid();
        else builder.CreateRet(result);
    }
} // namespace mamba::codegen
