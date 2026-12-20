#include <code_generation/llvm/emitter.h>

namespace mamba::codegen {
    llvm::Value* function_emitter::create_vector(type_symbol type, llvm::Value* allocator) {
        const auto& record = compilation.declarations.native_definition(type);
        const auto element = compilation.declarations.layout_of(record.vector_element);
        const auto state = compilation.declarations.layout_of(record.vector_allocator);
        const auto& provider = compilation.vector_providers.at(type);
        auto* word = builder.getIntNTy(integer_width(usize_type));
        auto* ptr = builder.getPtrTy();
        auto make = module.getOrInsertFunction("std.detail.native.new_vector", ptr, word, word, word, word, ptr, ptr);
        auto* result = builder.CreateCall(make, {
            llvm::ConstantInt::get(word, element.size), llvm::ConstantInt::get(word, element.alignment),
            llvm::ConstantInt::get(word, state.size), llvm::ConstantInt::get(word, state.alignment),
            &declare_function(module, compilation, provider.allocate, 0),
            &declare_function(module, compilation, provider.deallocate, 0)
        });
        if (allocator && state.size) {
            auto slot = module.getOrInsertFunction("std.detail.native.vector_allocator", ptr, ptr);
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
        auto at = module.getOrInsertFunction("std.detail.native.vector_at", ptr, ptr, index->getType());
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
            case vector_capacity: {
                const auto* name = call.instruction == vector_capacity ? "std.detail.native.vector_capacity" : "std.detail.native.vector_size";
                value = builder.CreateCall(module.getOrInsertFunction(name, word, ptr), { owner });
                break;
            }
            case vector_version:
                value = builder.CreateCall(module.getOrInsertFunction("std.detail.native.vector_version", word, ptr), { owner });
                break;
            case vector_reserve:
                builder.CreateCall(module.getOrInsertFunction("std.detail.native.vector_reserve", builder.getVoidTy(), ptr, word), { owner, argument });
                break;
            case vector_push: {
                auto* slot = builder.CreateCall(module.getOrInsertFunction("std.detail.native.vector_append", ptr, ptr), { owner });
                builder.CreateAlignedStore(argument, slot, llvm::Align(1));
                break;
            }
            case vector_pop: {
                auto* slot = builder.CreateCall(module.getOrInsertFunction("std.detail.native.vector_pop", ptr, ptr), { owner });
                value = builder.CreateAlignedLoad(llvm_type(module.getContext(), result, compilation), slot, llvm::Align(1));
                break;
            }
            case vector_clear:
                builder.CreateCall(module.getOrInsertFunction("std.detail.native.vector_clear", builder.getVoidTy(), ptr), { owner });
                break;
            default: llvm_unreachable("unexpected vector operation");
        }
        release(owner);
        return value;
    }

}
