#include <code_generation/llvm/emitter.h>

namespace mamba::codegen {
    llvm::Value* function_emitter::create_vector(type_symbol type, llvm::Value* allocator) {
        const auto& record = compilation.declarations.native_definition(type);
        const auto element = compilation.declarations.layout_of(record.vector_element);
        const auto state = compilation.declarations.layout_of(record.vector_allocator);
        const auto& provider = compilation.vector_providers.at(type);
        auto* word = builder.getIntNTy(integer_width(usize_type));
        auto* ptr = builder.getPtrTy();
        auto make = module.getOrInsertFunction("jvav_rt_vector", ptr, word, word, word, word, ptr, ptr);
        auto* result = builder.CreateCall(make, {
            llvm::ConstantInt::get(word, element.size), llvm::ConstantInt::get(word, element.alignment),
            llvm::ConstantInt::get(word, state.size), llvm::ConstantInt::get(word, state.alignment),
            &declare_function(module, compilation, provider.allocate, 0),
            &declare_function(module, compilation, provider.deallocate, 0)
        });
        if (allocator && state.size) {
            auto slot = module.getOrInsertFunction("jvav_rt_vector_allocator", ptr, ptr);
            builder.CreateAlignedStore(allocator, builder.CreateCall(slot, { result }), llvm::Align(1));
        }
        return result;
    }

    llvm::Value* function_emitter::emit_vector_element(const subscript_expression& item, const bound_expression& bound,
                                                       const assignment_expression* assignment) {
        auto* owner = emit_expression(item.array);
        pending_references.push_back(owner);
        auto* index = emit_expression(item.index);
        auto* ptr = builder.getPtrTy();
        auto at = module.getOrInsertFunction("jvav_rt_vector_at", ptr, ptr, index->getType());
        auto* storage = llvm_type(module.getContext(), bound.type, compilation);
        auto* slot = builder.CreateCall(at, { owner, index });
        llvm::Value* value = nullptr;
        if (!assignment || bound.operation) value = builder.CreateAlignedLoad(storage, slot, llvm::Align(1));
        if (assignment) {
            auto* rhs = emit_expression(assignment->value);
            value = bound.operation ? emit_binary(*bound.operation, value, rhs) : rhs;
            // The RHS may have grown or cleared the vector through another handle.
            builder.CreateAlignedStore(value, builder.CreateCall(at, { owner, index }), llvm::Align(1));
        }
        pending_references.pop_back();
        release(owner);
        return value;
    }

    llvm::Value* function_emitter::emit_vector_method(const call_expression& call, type_symbol result) {
        using enum instruction_kind;
        auto* owner = emit_expression(call.arguments.front());
        pending_references.push_back(owner);
        auto* argument = call.arguments.size() == 2 ? emit_expression(call.arguments[1]) : nullptr;
        pending_references.pop_back();
        auto* ptr = builder.getPtrTy();
        auto* word = builder.getIntNTy(integer_width(usize_type));
        llvm::Value* value = nullptr;
        switch (call.instruction) {
            case vector_size:
            case vector_empty:
            case vector_capacity: {
                const auto* name = call.instruction == vector_capacity ? "jvav_rt_vector_capacity" : "jvav_rt_vector_size";
                value = builder.CreateCall(module.getOrInsertFunction(name, word, ptr), { owner });
                if (call.instruction == vector_empty) value = builder.CreateIsNull(value);
                break;
            }
            case vector_version:
                value = builder.CreateCall(module.getOrInsertFunction("jvav_rt_vector_version", word, ptr), { owner });
                break;
            case vector_reserve:
                builder.CreateCall(module.getOrInsertFunction("jvav_rt_vector_reserve", builder.getVoidTy(), ptr, word), { owner, argument });
                break;
            case vector_push: {
                auto* slot = builder.CreateCall(module.getOrInsertFunction("jvav_rt_vector_append", ptr, ptr), { owner });
                builder.CreateAlignedStore(argument, slot, llvm::Align(1));
                break;
            }
            case vector_pop: {
                auto* slot = builder.CreateCall(module.getOrInsertFunction("jvav_rt_vector_pop", ptr, ptr), { owner });
                value = builder.CreateAlignedLoad(llvm_type(module.getContext(), result, compilation), slot, llvm::Align(1));
                break;
            }
            case vector_clear:
                builder.CreateCall(module.getOrInsertFunction("jvav_rt_vector_clear", builder.getVoidTy(), ptr), { owner });
                break;
            default: llvm_unreachable("unexpected vector operation");
        }
        release(owner);
        return value;
    }

    llvm::Value* function_emitter::emit_iteration(const call_expression& call, type_symbol result) {
        const auto item = call.arguments.front();
        const auto body = call.arguments.back();
        const auto source = std::get<variable_declaration>(file.syntax.tree[item].value).initializer;
        const auto id = file.symbol_for(item).value();
        const auto element = file.expression_for(item)->type;
        auto* storage = llvm_type(module.getContext(), element, compilation);
        auto* ptr = builder.getPtrTy();
        auto* word = builder.getIntNTy(integer_width(usize_type));
        const auto source_type = file.expression_for(source)->type;
        const bool vector = compilation.declarations.vector_element(source_type) != type_symbol::error;
        const bool owned = vector || is_array_type(source_type);
        auto* input = is_fixed_array(source_type) ? emit_address(source) : emit_expression(source);
        if (owned) pending_references.push_back(input);
        llvm::Value* count;
        llvm::Value* initial = nullptr;
        if (vector) {
            initial = builder.CreateCall(module.getOrInsertFunction("jvav_rt_vector_version", word, ptr), { input });
            count = builder.CreateCall(module.getOrInsertFunction("jvav_rt_vector_size", word, ptr), { input });
        } else if (is_array_type(source_type)) {
            auto length = module.getOrInsertFunction("jvav_rt_array_length", builder.getInt32Ty(), ptr);
            count = builder.CreateZExtOrTrunc(builder.CreateCall(length, { input }), word);
        } else if (is_fixed_array(source_type)) {
            count = llvm::ConstantInt::get(word, fixed_length(source_type));
        } else {
            count = builder.CreateExtractValue(input, 1);
            input = builder.CreateExtractValue(input, 0);
        }
        llvm::Value* output = nullptr;
        if (call.instruction != instruction_kind::sequence_for_each) {
            output = create_vector(result, nullptr);
            pending_references.push_back(output);
            if (call.instruction == instruction_kind::sequence_map)
                builder.CreateCall(module.getOrInsertFunction("jvav_rt_vector_reserve", builder.getVoidTy(), ptr, word), { output, count });
        }

        // Bind the element by value. Captures use the enclosing function's
        // slots directly, so chained and nested iterations need no closure.
        auto& entry = function.getEntryBlock();
        llvm::IRBuilder<> prologue(&entry, entry.begin());
        auto* slot = prologue.CreateAlloca(storage);
        slot->setAlignment(llvm::Align(compilation.declarations.layout_of(element).alignment));
        locals.emplace(id.index, slot);
        auto* start = builder.GetInsertBlock();
        auto* test = llvm::BasicBlock::Create(module.getContext(), "iteration.test", &function);
        auto* loop = llvm::BasicBlock::Create(module.getContext(), "iteration.body", &function);
        auto* next = llvm::BasicBlock::Create(module.getContext(), "iteration.next", &function);
        auto* exit = llvm::BasicBlock::Create(module.getContext(), "iteration.end", &function);
        builder.CreateBr(test);
        builder.SetInsertPoint(test);
        auto* index = builder.CreatePHI(word, 2);
        index->addIncoming(llvm::ConstantInt::get(word, 0), start);
        builder.CreateCondBr(builder.CreateICmpULT(index, count), loop, exit);
        builder.SetInsertPoint(loop);
        llvm::Value* address;
        if (vector) {
            auto at = module.getOrInsertFunction("jvav_rt_vector_at", ptr, ptr, word);
            address = builder.CreateCall(at, { input, index });
        } else if (is_array_type(source_type)) {
            auto at = module.getOrInsertFunction("jvav_rt_array_at", ptr, ptr, builder.getInt32Ty(), builder.getInt64Ty());
            address = builder.CreateCall(at, { input, builder.CreateTruncOrBitCast(index, builder.getInt32Ty()),
                                               llvm::ConstantExpr::getSizeOf(storage) });
        } else {
            address = builder.CreateGEP(storage, input, index);
        }
        auto* value = builder.CreateAlignedLoad(storage, address, llvm::Align(1));
        builder.CreateStore(value, slot);
        const auto keep = temporary_owners.size();
        auto* mapped = emit_expression(body);
        if (!output && is_reference_type(file.expression_for(body)->converted_type())) release(mapped);
        release_temporaries(keep);
        temporary_owners.resize(keep);
        if (initial) {
            auto version = module.getOrInsertFunction("jvav_rt_vector_version", word, ptr);
            check_span_bounds(builder.CreateICmpEQ(initial, builder.CreateCall(version, { input })));
        }
        if (output) {
            if (call.instruction == instruction_kind::sequence_filter) {
                auto* accept = llvm::BasicBlock::Create(module.getContext(), "iteration.accept", &function);
                builder.CreateCondBr(mapped, accept, next);
                builder.SetInsertPoint(accept);
                mapped = value;
            }
            auto append = module.getOrInsertFunction("jvav_rt_vector_append", ptr, ptr);
            builder.CreateAlignedStore(mapped, builder.CreateCall(append, { output }), llvm::Align(1));
        }
        builder.CreateBr(next);
        builder.SetInsertPoint(next);
        index->addIncoming(builder.CreateAdd(index, llvm::ConstantInt::get(word, 1)), next);
        builder.CreateBr(test);
        builder.SetInsertPoint(exit);
        locals.erase(id.index);
        if (output) pending_references.pop_back();
        if (owned) {
            pending_references.pop_back();
            release(input);
        }
        return output;
    }
}
