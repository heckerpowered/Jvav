#include <code_generation/llvm/emitter.h>

#include <algorithm>

namespace mamba::codegen {
    void function_emitter::emit_global_cleanup(std::span<const symbol_id> references) {
        builder.SetInsertPoint(llvm::BasicBlock::Create(builder.getContext(), "entry", &function));
        for (auto it = references.rbegin(); it != references.rend(); ++it) release_local(*it);
        builder.CreateRetVoid();
    }

    llvm::Value* function_emitter::storage(type_symbol type) {
        llvm::IRBuilder<> entry(&function.getEntryBlock(), function.getEntryBlock().begin());
        auto* slot = entry.CreateAlloca(llvm_type(module.getContext(), type, compilation));
        if (is_struct_type(type) || is_fixed_array(type))
            slot->setAlignment(llvm::Align(compilation.declarations.layout_of(type).alignment));
        return slot;
    }

    llvm::Value* function_emitter::active_flag() {
        llvm::IRBuilder<> entry(&function.getEntryBlock(), function.getEntryBlock().begin());
        auto* active = entry.CreateAlloca(builder.getInt1Ty(), nullptr, "initialized");
        entry.CreateStore(builder.getFalse(), active);
        return active;
    }

    // Both vectors and arrays dispatch once per buffer. Relocation visits
    // elements in declaration order and destruction unwinds the prefix.
    llvm::Function* function_emitter::element_operation(type_symbol slot_type, bool move) {
        const auto name = ".jvav.elements." + compilation.declarations.spelling(slot_type) + (move ? ".move" : ".drop");
        if (auto* operation = module.getFunction(name)) return operation;
        const auto bytes = compilation.declarations.layout_of(owned_slot_type(slot_type)).size;
        auto* word = builder.getIntNTy(integer_width(usize_type));
        auto* ptr = builder.getPtrTy();
        auto* signature = move ? llvm::FunctionType::get(builder.getVoidTy(), { ptr, ptr, word }, false) :
            llvm::FunctionType::get(builder.getVoidTy(), { ptr, word }, false);
        auto* fn = llvm::Function::Create(signature, llvm::GlobalValue::InternalLinkage, name, module);
        function_emitter nested(*fn, compilation, file, globals, assembly);
        auto& body = nested.builder;
        auto* start = llvm::BasicBlock::Create(builder.getContext(), "entry", fn);
        auto* loop = llvm::BasicBlock::Create(builder.getContext(), "loop", fn);
        auto* item = llvm::BasicBlock::Create(builder.getContext(), "element", fn);
        auto* done = llvm::BasicBlock::Create(builder.getContext(), "end", fn);
        auto* count = fn->getArg(fn->arg_size() - 1);
        body.SetInsertPoint(start);
        body.CreateBr(loop);
        body.SetInsertPoint(loop);
        auto* remaining = body.CreatePHI(word, 2);
        remaining->addIncoming(count, start);
        body.CreateCondBr(body.CreateIsNull(remaining), done, item);
        body.SetInsertPoint(item);
        auto* next = body.CreateSub(remaining, llvm::ConstantInt::get(word, 1));
        auto* index = move ? body.CreateSub(count, remaining) : next;
        auto* offset = body.CreateMul(index, llvm::ConstantInt::get(word, bytes));
        auto* source = body.CreateGEP(body.getInt8Ty(), fn->getArg(0), offset);
        if (move) nested.transfer(slot_type, source, body.CreateGEP(body.getInt8Ty(), fn->getArg(1), offset), value_transfer::move);
        else nested.drop(slot_type, source);
        remaining->addIncoming(next, body.GetInsertBlock());
        body.CreateBr(loop);
        body.SetInsertPoint(done);
        body.CreateRetVoid();
        return fn;
    }

    void function_emitter::drop(type_symbol type, llvm::Value* slot) {
        const auto& declarations = compilation.declarations;
        if (owns_handle(type)) {
            auto* value = builder.CreateAlignedLoad(builder.getPtrTy(), slot, llvm::Align(1));
            builder.CreateAlignedStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), slot, llvm::Align(1));
            release(value);
        } else if (inline_optional(type)) {
            auto* present = builder.CreateAlignedLoad(builder.getInt1Ty(), slot, llvm::Align(1));
            auto* body = llvm::BasicBlock::Create(builder.getContext(), "drop.payload", &function);
            auto* done = llvm::BasicBlock::Create(builder.getContext(), "drop.end", &function);
            builder.CreateCondBr(present, body, done);
            builder.SetInsertPoint(body);
            drop(element_type(type), builder.CreateStructGEP(llvm_type(builder.getContext(), type, compilation), slot, 1));
            builder.CreateBr(done);
            builder.SetInsertPoint(done);
        } else if (declarations.is_data_enum(type)) {
            visit_variant(type, slot, nullptr, value_transfer::none);
        } else if (declarations.erased(type)) {
            drop_erased(slot);
        } else if (is_struct_type(type)) {
            set_dispatch(type, slot);
            if (const auto it = compilation.class_destructors.find(type); it != compilation.class_destructors.end()) {
                auto& destructor = declare_function(module, compilation, it->second, 0);
                builder.CreateCall(&destructor, { slot });
            }
            const auto& record = declarations.native_definition(type);
            drop_fields(type, slot, false);
            if (is_struct_type(record.base) && declarations.needs_drop(record.base)) drop(record.base, slot);
        } else if (is_fixed_array(type)) {
            const auto element = fixed_element(type);
            const auto bytes = declarations.layout_of(element).size;
            for (auto i = fixed_length(type); i-- > 0;)
                drop(element, builder.CreateConstGEP1_64(builder.getInt8Ty(), slot, i * bytes));
        }
    }

    void function_emitter::release_owner(const owner& value) {
        if (value.raw_payload) return discard_erased_storage(value.type, value.slot);
        if (value.completed) return drop_fields(value.type, value.slot, false, value.completed);
        if (!value.active) return drop(value.type, value.slot);
        auto* body = llvm::BasicBlock::Create(builder.getContext(), "drop", &function);
        auto* done = llvm::BasicBlock::Create(builder.getContext(), "drop.done", &function);
        builder.CreateCondBr(builder.CreateLoad(builder.getInt1Ty(), value.active), body, done);
        builder.SetInsertPoint(body);
        builder.CreateStore(builder.getFalse(), value.active);
        drop(value.type, value.slot);
        builder.CreateBr(done);
        builder.SetInsertPoint(done);
    }

    void function_emitter::release_local(symbol_id id) {
        const auto& symbol = compilation[id].value;
        if (const auto* var = std::get_if<variable_symbol>(&symbol); var && var->alias()) {
            const auto& owners = reference_owners[id.index];
            for (auto it = owners.rbegin(); it != owners.rend(); ++it) release_owner(*it);
            return;
        }
        const auto* parameter = std::get_if<parameter_symbol>(&symbol);
        const auto type = parameter ? parameter->type : *std::get<variable_symbol>(symbol).type;
        auto* slot = address(id);
        if (constructing == id && !active_fields.empty()) {
            auto* object = is_class_type(type) ? builder.CreateLoad(builder.getPtrTy(), slot) : slot;
            drop_fields(type, object, true);
        }
        if (constructing == id && base_ready)
            release_owner({ compilation.declarations.native_definition(type).base, slot, base_ready });
        if (owns_handle(type)) drop(type, slot);
        else if (globals.contains(id.index)) drop(type, slot);
        else if (constructing != id && active_locals.contains(id.index))
            release_owner({ type, slot, active_locals.at(id.index) });
    }

    void function_emitter::disarm(symbol_id id) {
        if (id == constructing) {
            if (base_ready) builder.CreateStore(builder.getFalse(), base_ready);
            if (initialized_count) builder.CreateStore(builder.getInt32(0), initialized_count);
            for (auto [field, flag] : active_fields) builder.CreateStore(builder.getFalse(), flag);
        }
        if (active_locals.contains(id.index)) builder.CreateStore(builder.getFalse(), active_locals.at(id.index));
        else {
            const auto& symbol = compilation[id].value;
            const auto* parameter = std::get_if<parameter_symbol>(&symbol);
            const auto type = parameter ? parameter->type : *std::get<variable_symbol>(symbol).type;
            if (owns_handle(type)) builder.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), address(id));
        }
    }

    llvm::Value* function_emitter::keep_temporary(type_symbol type, llvm::Value* value, llvm::Value* slot) {
        if (!slot) slot = storage(type);
        store_initial_value(value, slot);
        if (compilation.declarations.needs_drop(type)) {
            auto* active = owns_handle(type) ? nullptr : active_flag();
            if (active) builder.CreateStore(builder.getTrue(), active);
            else {
                auto* allocation = llvm::cast<llvm::AllocaInst>(slot);
                llvm::IRBuilder<> entry(&function.getEntryBlock(), std::next(allocation->getIterator()));
                entry.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), slot);
            }
            temporary_owners.push_back({ type, slot, active });
        }
        return slot;
    }

    // When all constructors agree, drop_fields emits the calls directly.
    // Otherwise the trailing indices travel with the object. Only the
    // constructor needs a count for a partially initialized object.
    llvm::Value* function_emitter::order_address(type_symbol type, llvm::Value* object) {
        if (is_class_type(type)) {
            auto* storage = layout_for(type).storage;
            return builder.CreateStructGEP(storage, object, storage->getNumElements() - 1);
        }
        const auto& record = compilation.declarations.native_definition(type);
        const auto layout = compilation.declarations.layout_of(type);
        const auto field = record.storage_type(record.fields.size() - 1);
        const auto end = layout.offsets.back() + compilation.declarations.layout_of(field).size;
        return builder.CreateConstGEP1_64(builder.getInt8Ty(), object, end);
    }

    void function_emitter::record_initialization(std::size_t index) {
        if (!active_fields.contains(index)) return;
        builder.CreateStore(builder.getTrue(), active_fields.at(index));
        if (!initialized_count) return;
        auto* object = address(*constructing);
        if (is_class_type(constructing_type)) object = builder.CreateLoad(builder.getPtrTy(), object);
        const auto order = compilation.declarations.initialization_order(constructing_type);
        auto* item = builder.getIntNTy(order.index_bytes * 8);
        auto* count = builder.CreateLoad(builder.getInt32Ty(), initialized_count);
        auto* next = builder.CreateGEP(item, order_address(constructing_type, object), count);
        builder.CreateAlignedStore(llvm::ConstantInt::get(item, index), next, llvm::Align(1));
        builder.CreateStore(builder.CreateAdd(count, builder.getInt32(1)), initialized_count);
    }

    void function_emitter::store_default_order(type_symbol type, llvm::Value* object) {
        const auto order = compilation.declarations.initialization_order(type);
        if (!order.bytes()) return;
        auto* first = order_address(type, object);
        auto* item = builder.getIntNTy(order.index_bytes * 8);
        for (std::size_t i = 0; i < order.fields.size(); ++i) {
            auto* next = builder.CreateConstGEP1_64(item, first, i);
            builder.CreateAlignedStore(llvm::ConstantInt::get(item, order.fields[i]), next, llvm::Align(1));
        }
    }

    void function_emitter::drop_fields(type_symbol type, llvm::Value* object, bool incomplete, llvm::Value* completed) {
        const auto& record = compilation.declarations.native_definition(type);
        const auto order = compilation.declarations.initialization_order(type);
        const auto layout = compilation.declarations.layout_of(type);
        auto destroy = [&](std::size_t index, llvm::Value* active) {
            if (!compilation.declarations.needs_drop(record.storage_type(index))) return;
            llvm::Value* field;
            if (is_class_type(type)) {
                const auto& storage = layout_for(type);
                field = builder.CreateStructGEP(storage.storage, object, storage.indices.at(index));
            } else field = builder.CreateConstGEP1_64(builder.getInt8Ty(), object, layout.offsets.at(index));
            release_owner({ record.storage_type(index), field, active });
        };
        if (!order.bytes()) {
            for (auto it = order.fields.rbegin(); it != order.fields.rend(); ++it)
                destroy(*it, incomplete ? active_fields.at(*it) : nullptr);
            return;
        }
        if (incomplete) {
            completed = builder.CreateLoad(builder.getInt32Ty(), initialized_count);
            builder.CreateStore(builder.getInt32(0), initialized_count);
        }
        visit_field_order(type, object, completed, true, [&](auto index, auto*) { destroy(index, nullptr); });
    }

    void function_emitter::visit_field_order(type_symbol type, llvm::Value* object, llvm::Value* size, bool reverse, const std::function<void(std::size_t, llvm::Value*)>& visit) {
        const auto order = compilation.declarations.initialization_order(type);
        auto* first = order_address(type, object);
        auto* item = builder.getIntNTy(order.index_bytes * 8);
        if (!size) size = builder.getInt32(order.fields.size());
        auto* start = builder.GetInsertBlock();
        auto* loop = llvm::BasicBlock::Create(builder.getContext(), "fields.visit", &function);
        auto* body = llvm::BasicBlock::Create(builder.getContext(), "fields.next", &function);
        auto* done = llvm::BasicBlock::Create(builder.getContext(), "fields.done", &function);
        builder.CreateBr(loop);
        builder.SetInsertPoint(loop);
        auto* count = builder.CreatePHI(builder.getInt32Ty(), order.fields.size() + 1);
        count->addIncoming(size, start);
        builder.CreateCondBr(builder.CreateIsNull(count), done, body);
        builder.SetInsertPoint(body);
        auto* last = builder.CreateSub(count, builder.getInt32(1));
        auto* position = reverse ? last : builder.CreateSub(size, count);
        auto* index = builder.CreateAlignedLoad(item, builder.CreateGEP(item, first, position), llvm::Align(1));
        auto* branch = builder.CreateSwitch(index, done, order.fields.size());
        for (auto field : order.fields) {
            auto* block = llvm::BasicBlock::Create(builder.getContext(), "field.visit", &function);
            branch->addCase(llvm::ConstantInt::get(item, field), block);
            builder.SetInsertPoint(block);
            visit(field, position);
            count->addIncoming(last, builder.GetInsertBlock());
            builder.CreateBr(loop);
        }
        builder.SetInsertPoint(done);
    }

    void function_emitter::prepare_field_write(llvm::Value* slot, node_id target, type_symbol type) {
        const auto& field = *file.expression_for(target);
        const auto index = field.operation->field_index;
        if (field.initializes_field()) record_initialization(index);
        else if (field.write == field_write::conditional_initialization && active_fields.contains(index)) {
            auto* replace = llvm::BasicBlock::Create(builder.getContext(), "field.replace", &function);
            auto* initialize = llvm::BasicBlock::Create(builder.getContext(), "field.initialize", &function);
            auto* done = llvm::BasicBlock::Create(builder.getContext(), "field.write", &function);
            builder.CreateCondBr(builder.CreateLoad(builder.getInt1Ty(), active_fields.at(index)), replace, initialize);
            builder.SetInsertPoint(replace);
            if (compilation.declarations.needs_drop(type)) drop(type, slot);
            builder.CreateBr(done);
            builder.SetInsertPoint(initialize);
            record_initialization(index);
            builder.CreateBr(done);
            builder.SetInsertPoint(done);
        } else if (compilation.declarations.needs_drop(type)) drop(type, slot);
    }

    void function_emitter::write_field(llvm::Value* slot, node_id target, type_symbol type, llvm::Value* value) {
        prepare_field_write(slot, target, type);
        builder.CreateAlignedStore(value, slot, llvm::Align(1));
    }

    // The source remains live until a custom operation has completed.
    // A defaulted move transfers the ownership of each subobject exactly once.
    void function_emitter::visit_variant(type_symbol type, llvm::Value* source, llvm::Value* destination, value_transfer operation) {
        const auto& record = compilation.declarations.native_definition(type);
        const auto layout = compilation.declarations.layout_of(type);
        auto* tag = builder.CreateAlignedLoad(builder.getInt32Ty(), source, llvm::Align(1));
        if (destination) {
            auto* sum = llvm_type(builder.getContext(), type, compilation);
            builder.CreateAlignedStore(llvm::Constant::getNullValue(sum), destination, llvm::Align(1));
            builder.CreateAlignedStore(tag, destination, llvm::Align(1));
        }
        auto* done = llvm::BasicBlock::Create(builder.getContext(), "case.end", &function);
        auto* branch = builder.CreateSwitch(tag, done, record.fields.size());
        for (std::size_t index = 0; index < record.fields.size(); ++index) {
            const auto member = record.fields[index].second;
            if (!destination && !compilation.declarations.needs_drop(member)) continue;
            auto* body = llvm::BasicBlock::Create(builder.getContext(), "case.active", &function);
            branch->addCase(builder.getInt32(index), body);
            builder.SetInsertPoint(body);
            auto* input = builder.CreateConstGEP1_64(builder.getInt8Ty(), source, layout.offsets.at(index));
            if (!destination) drop(member, input);
            else {
                auto* output = builder.CreateConstGEP1_64(builder.getInt8Ty(), destination, layout.offsets.at(index));
                transfer(member, input, output, operation);
            }
            builder.CreateBr(done);
        }
        builder.SetInsertPoint(done);
    }

    void function_emitter::transfer(type_symbol type, llvm::Value* source, llvm::Value* target, value_transfer operation) {
        if (source == target) return;
        const bool copy = operation == value_transfer::copy;
        const auto& declarations = compilation.declarations;
        auto* storage_type = llvm_type(builder.getContext(), type, compilation);
        if (declarations.erased(type)) {
            if (copy) copy_erased(source, target);
            else builder.CreateAlignedStore(builder.CreateAlignedLoad(storage_type, source, llvm::Align(1)), target, llvm::Align(1));
            return;
        }
        if (operation != value_transfer::relocate && declarations.indirect_result(type)) {
            const auto& methods = copy ? compilation.copy_constructors : compilation.move_constructors;
            if (const auto it = methods.find(type); it != methods.end()) {
                auto& callee = declare_function(module, compilation, it->second, 0);
                const auto& fn = std::get<function_symbol>(compilation[it->second].value);
                llvm::SmallVector<llvm::Value*, 3> arguments{ source, target };
                if (!fn.is_noexcept()) arguments.push_back(exception_address());
                builder.CreateCall(&callee, arguments);
                if (!fn.is_noexcept()) check_exception();
                return;
            }
            if (declarations.is_data_enum(type)) {
                visit_variant(type, source, target, operation);
                return;
            }
            if (inline_optional(type)) {
                auto* present = builder.CreateAlignedLoad(builder.getInt1Ty(), source, llvm::Align(1));
                builder.CreateAlignedStore(present, target, llvm::Align(1));
                auto* body = llvm::BasicBlock::Create(builder.getContext(), "transfer.payload", &function);
                auto* done = llvm::BasicBlock::Create(builder.getContext(), "transfer.done", &function);
                builder.CreateCondBr(present, body, done);
                builder.SetInsertPoint(body);
                transfer(element_type(type), builder.CreateStructGEP(storage_type, source, 1), builder.CreateStructGEP(storage_type, target, 1), operation);
                builder.CreateBr(done);
                builder.SetInsertPoint(done);
                return;
            }
            const auto keep = temporary_owners.size();
            auto member = [&](type_symbol field, std::size_t offset) {
                auto* from = builder.CreateConstGEP1_64(builder.getInt8Ty(), source, offset);
                auto* to = builder.CreateConstGEP1_64(builder.getInt8Ty(), target, offset);
                transfer(field, from, to, operation);
                if (copy && declarations.needs_drop(field)) temporary_owners.push_back({ field, to });
            };
            if (is_struct_type(type)) {
                const auto& record = declarations.native_definition(type);
                const auto layout = declarations.layout_of(type);
                if (is_struct_type(record.base)) member(record.base, 0);
                set_dispatch(type, target);
                const auto order = declarations.initialization_order(type);
                std::vector<bool> ordered(record.fields.size());
                for (auto i : order.fields) ordered[i] = true;
                for (std::size_t i = 0; i < record.fields.size(); ++i)
                    if (!ordered[i]) member(record.storage_type(i), layout.offsets.at(i));
                if (order.bytes()) {
                    builder.CreateMemCpyInline(order_address(type, target), llvm::Align(1), order_address(type, source), llvm::Align(1), builder.getInt64(order.bytes()));
                    visit_field_order(type, source, nullptr, false, [&](auto index, auto* completed) {
                        const auto outer = temporary_owners.size();
                        if (copy) temporary_owners.push_back({ type, target, nullptr, completed });
                        const auto offset = layout.offsets.at(index);
                        transfer(record.storage_type(index), builder.CreateConstGEP1_64(builder.getInt8Ty(), source, offset),
                                 builder.CreateConstGEP1_64(builder.getInt8Ty(), target, offset), operation);
                        temporary_owners.resize(outer);
                    });
                } else for (auto i : order.fields) member(record.storage_type(i), layout.offsets.at(i));
            } else if (is_fixed_array(type)) {
                const auto element = fixed_element(type);
                const auto bytes = declarations.layout_of(element).size;
                for (std::size_t i = 0; i < fixed_length(type); ++i) member(element, i * bytes);
            }
            temporary_owners.resize(keep);
            return;
        }
        auto* value = builder.CreateAlignedLoad(storage_type, source, llvm::Align(1));
        if (copy && owns_handle(type)) retain(value);
        builder.CreateAlignedStore(value, target, llvm::Align(1));
    }

    llvm::Value* function_emitter::prepare_move(node_id node, type_symbol type) {
        const auto& input = *file.expression_for(node);
        // An explicit move of a local already has a complete source slot.
        // Consume it once, without running its move constructor a second time.
        if (input.transfer == value_transfer::move && input.type == type && std::holds_alternative<name_expression>(file.syntax.tree[node].value)) {
            const auto id = *file.symbol_for(node);
            disarm(id);
            return address(id);
        }
        auto* prepared = storage(type);
        emit_initialization(node, prepared);
        return prepared;
    }

    llvm::Value* function_emitter::transfer_value(node_id node, const bound_expression& input, llvm::Value* destination) {
        if (file.source.protects_access(node, fault_output != nullptr)) {
            // The plan admits only trivial transfers. Reuse an assignment's
            // result instead of reading its destination a second time.
            auto* value = emit_value(node, input);
            if (destination) builder.CreateAlignedStore(value, destination, llvm::Align(1));
            return value;
        }
        const auto& syntax = file.syntax.tree[node].value;
        if (input.operation && (input.operation->operation == token_kind::coalesce || input.operation->operation == token_kind::unwrap ||
                                input.operation->operation == token_kind::safe_unwrap)) {
            const auto* fallback = std::get_if<binary_expression>(&syntax);
            const auto operand = fallback ? fallback->left : std::get<unary_expression>(syntax).operand;
            const auto type = input.operation->operand_type;
            auto* optional = emit_reference(operand);
            auto* target = destination ? destination : storage(input.type);
            llvm::BasicBlock* join = nullptr;
            if (fallback) {
                auto* present = builder.CreateAlignedLoad(builder.getInt1Ty(), optional, llvm::Align(1));
                auto* some = llvm::BasicBlock::Create(builder.getContext(), "some", &function);
                auto* none = llvm::BasicBlock::Create(builder.getContext(), "none", &function);
                join = llvm::BasicBlock::Create(builder.getContext(), "optional.end", &function);
                builder.CreateCondBr(present, some, none);
                builder.SetInsertPoint(none);
                emit_initialization(fallback->right, target);
                builder.CreateBr(join);
                builder.SetInsertPoint(some);
            } else if (input.throws_empty || input.operation->operation == token_kind::safe_unwrap) {
                auto* value = builder.CreateAlignedLoad(llvm_type(builder.getContext(), type, compilation), optional, llvm::Align(1));
                check_presence(type, value, input.operation->operation == token_kind::safe_unwrap, node);
            }
            transfer(input.type, type == input.type ? optional : payload_address(type, optional), target, input.transfer);
            // A destructive move ends the original payload's lifetime.
            if (input.transfer == value_transfer::move) builder.CreateAlignedStore(builder.getFalse(), optional, llvm::Align(1));
            if (join) {
                builder.CreateBr(join);
                builder.SetInsertPoint(join);
            }
            return builder.CreateAlignedLoad(llvm_type(builder.getContext(), input.type, compilation), target, llvm::Align(1));
        }
        const auto id = file.symbol_for(node);
        auto* source = !input.operation && input.narrowed_from == type_symbol::error && std::holds_alternative<name_expression>(file.syntax.tree[node].value) ? address(*id) : emit_address(node);
        auto* target = destination ? destination : storage(input.type);
        if (source != target || input.transfer != value_transfer::relocate) transfer(input.type, source, target, input.transfer);
        if (input.transfer != value_transfer::copy && !input.operation && id) disarm(*id);
        return builder.CreateAlignedLoad(llvm_type(builder.getContext(), input.type, compilation), target, llvm::Align(1));
    }

    static bool custom_field_cleanup(const declaration_index& declarations, type_symbol type) {
        const auto& record = declarations.native_definition(type);
        if (record.hierarchy()) return true;
        const auto order = declarations.initialization_order(type);
        return order.bytes() || !std::ranges::is_sorted(order.fields) ||
            std::ranges::any_of(order.fields, [&](auto index) { return !owns_handle(record.storage_type(index)); });
    }

    bool function_emitter::finalizable(type_symbol type) const {
        return compilation.class_destructors.contains(type) || custom_field_cleanup(compilation.declarations, type);
    }

    llvm::Function* function_emitter::finalizer(type_symbol type) {
        const auto& record = compilation.declarations.native_definition(type);
        const auto destructor = compilation.class_destructors.find(type);
        if (!custom_field_cleanup(compilation.declarations, type)) return &declare_function(module, compilation, destructor->second, 0);
        const auto name = ".jvav.drop." + record.name;
        if (auto* existing = module.getFunction(name)) return existing;
        auto* signature = llvm::FunctionType::get(builder.getVoidTy(), { builder.getPtrTy() }, false);
        auto* callback = llvm::Function::Create(signature, llvm::GlobalValue::InternalLinkage, name, module);
        function_emitter cleanup(*callback, compilation, file, globals, assembly);
        cleanup.builder.SetInsertPoint(llvm::BasicBlock::Create(builder.getContext(), "entry", callback));
        auto* object = callback->getArg(0);
        cleanup.set_dispatch(type, object);
        if (destructor != compilation.class_destructors.end())
            cleanup.builder.CreateCall(&declare_function(module, compilation, destructor->second, 0), { object });
        cleanup.drop_fields(type, object, false);
        if (record.base != type_symbol::error) cleanup.builder.CreateCall(finalizer(record.base), { object });
        cleanup.builder.CreateRetVoid();
        return callback;
    }
} // namespace mamba::codegen
