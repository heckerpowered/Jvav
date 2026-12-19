#include <code_generation/llvm/emitter.h>
#include <messages.h>

#include <llvm/ADT/SmallVector.h>

#include <stdexcept>

namespace mamba::codegen {
    using enum token_kind;

    llvm::Value* function_emitter::emit_expression(node_id node) {
        // Evaluate long left-associative chains without recursing down their
        // left side. A folded subtree is already a complete value.
        llvm::SmallVector<node_id, 8> parents;
        while (std::holds_alternative<std::monostate>(file.expression_for(node)->constant)) {
            const auto* binary = std::get_if<binary_expression>(&file.syntax.tree[node].value);
            if (!binary) break;
            parents.push_back(node);
            node = binary->left;
        }

        auto* value = emit_value(node, *file.expression_for(node));
        while (true) {
            const auto& bound = *file.expression_for(node);
            if (bound.conversion == implicit_conversion::integer_to_double) {
                value = builder.CreateSIToFP(value, builder.getDoubleTy());
            }
            if (parents.empty()) return value;

            node = parents.pop_back_val();
            const auto& binary = std::get<binary_expression>(file.syntax.tree[node].value);
            if (binary.operation == double_ampersand || binary.operation == double_pipe) {
                value = emit_short_circuit(binary, value);
            } else {
                auto* right = emit_expression(binary.right);
                value = emit_binary(file.expression_for(node)->operation.value(), value, right);
            }
        }
    }

    llvm::Value* function_emitter::emit_value(node_id node, const bound_expression& bound) {
        if (!std::holds_alternative<std::monostate>(bound.constant)) return emit_constant(bound.constant);

        const auto& syntax = file.syntax.tree[node].value;
        if (std::holds_alternative<name_expression>(syntax)) return load(file.symbol_for(node).value(), bound.type);
        if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return emit_expression(group->expression);
        if (const auto* call = std::get_if<call_expression>(&syntax)) return emit_call(node, *call);
        if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) return emit_assignment(*assignment, bound);
        if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
            auto* value = emit_expression(unary->operand);
            switch (unary->operation) {
                case plus: return value;
                case minus: return bound.type == type_symbol::real ? builder.CreateFNeg(value) : builder.CreateNeg(value);
                case bang:
                case tilde: return builder.CreateNot(value);
                default: break;
            }
        }
        throw std::logic_error(file.syntax.language(msg::emit_expression));
    }

    llvm::Value* function_emitter::emit_constant(const constant_value& value) {
        if (const auto* integer = std::get_if<std::int32_t>(&value)) return builder.getInt32(*integer);
        if (const auto* boolean = std::get_if<bool>(&value)) return builder.getInt1(*boolean);
        if (const auto* real = std::get_if<double>(&value)) return llvm::ConstantFP::get(builder.getDoubleTy(), *real);

        const auto& bytes = *std::get<constant_string>(value);
        if (bytes.empty()) return llvm::ConstantPointerNull::get(builder.getPtrTy());
        auto* data = builder.CreateGlobalString(bytes, ".string");
        auto make = module.getOrInsertFunction("jvav_rt_string", builder.getPtrTy(), builder.getPtrTy(), builder.getInt64Ty());
        return builder.CreateCall(make, { data, builder.getInt64(bytes.size()) });
    }

    void function_emitter::emit_thread_fence(node_id argument) {
        auto emit_order = [&](fence_order order) {
            switch (order) {
                case fence_order::relaxed: return;
                case fence_order::acquire: builder.CreateFence(llvm::AtomicOrdering::Acquire); return;
                case fence_order::release: builder.CreateFence(llvm::AtomicOrdering::Release); return;
                case fence_order::acquire_release: builder.CreateFence(llvm::AtomicOrdering::AcquireRelease); return;
                case fence_order::sequentially_consistent: builder.CreateFence(llvm::AtomicOrdering::SequentiallyConsistent); return;
            }
        };
        if (const auto* order = std::get_if<std::int32_t>(&file.expression_for(argument)->constant)) {
            return emit_order(static_cast<fence_order>(*order));
        }

        // LLVM fence takes an immediate ordering. Evaluate the argument once
        // and dispatch to a separate instruction for each nontrivial order.
        auto* value = emit_expression(argument);
        auto* done = llvm::BasicBlock::Create(builder.getContext(), "fence.end", &function);
        auto* dispatch = builder.CreateSwitch(value, done);
        for (const auto order : { fence_order::acquire, fence_order::release, fence_order::acquire_release, fence_order::sequentially_consistent }) {
            auto* block = llvm::BasicBlock::Create(builder.getContext(), "fence", &function, done);
            dispatch->addCase(builder.getInt32(static_cast<std::int32_t>(order)), block);
            builder.SetInsertPoint(block);
            emit_order(order);
            builder.CreateBr(done);
        }
        builder.SetInsertPoint(done);
    }

    llvm::Value* function_emitter::emit_call(node_id node, const call_expression& call) {
        const auto id = file.symbol_for(node);
        if (call.instruction == instruction_kind::fence || compilation.is_fence_call(id.value())) {
            emit_thread_fence(call.arguments.front());
            return nullptr;
        }
        auto& target = declare_function(module, compilation, id.value());
        llvm::SmallVector<llvm::Value*, 4> arguments;
        for (const auto argument : call.arguments) {
            arguments.push_back(emit_expression(argument));
        }
        // The call must agree with the declaration on both convention and integer extension.
        auto* instruction = builder.CreateCall(&target, arguments);
        instruction->setCallingConv(target.getCallingConv());
        instruction->setAttributes(target.getAttributes());
        return instruction;
    }

    llvm::Value* function_emitter::emit_assignment(const assignment_expression& assignment, const bound_expression& bound) {
        const auto id = file.symbol_for(assignment.target).value();
        auto* previous = bound.operation ? load(id, bound.type) : nullptr;
        auto* value = emit_expression(assignment.value);
        if (previous) value = emit_binary(*bound.operation, previous, value);

        store(id, value);
        if (bound.type == type_symbol::string) retain(value);
        return value;
    }

    llvm::Value* function_emitter::emit_short_circuit(const binary_expression& binary, llvm::Value* left) {
        auto* left_end = builder.GetInsertBlock();
        auto* right_start = llvm::BasicBlock::Create(module.getContext(), "logic.rhs", &function);
        auto* join = llvm::BasicBlock::Create(module.getContext(), "logic.end", &function);
        const bool conjunction = binary.operation == double_ampersand;
        if (conjunction) builder.CreateCondBr(left, right_start, join);
        else builder.CreateCondBr(left, join, right_start);

        builder.SetInsertPoint(right_start);
        auto* right = emit_expression(binary.right);
        // A nested short circuit can end the RHS in a different block.
        auto* right_end = builder.GetInsertBlock();
        builder.CreateBr(join);

        builder.SetInsertPoint(join);
        auto* result = builder.CreatePHI(builder.getInt1Ty(), 2);
        result->addIncoming(builder.getInt1(!conjunction), left_end);
        result->addIncoming(right, right_end);
        return result;
    }

    llvm::Value* function_emitter::emit_binary(bound_operator operation, llvm::Value* left, llvm::Value* right) {
        if (operation.operand_type == type_symbol::string) {
            return emit_string_operation(operation.operation, left, right);
        }

        const bool real = operation.operand_type == type_symbol::real;
        switch (operation.operation) {
            case plus:  return real ? builder.CreateFAdd(left, right) : builder.CreateAdd(left, right);
            case minus: return real ? builder.CreateFSub(left, right) : builder.CreateSub(left, right);
            case star:  return real ? builder.CreateFMul(left, right) : builder.CreateMul(left, right);
            case slash: return real ? builder.CreateFDiv(left, right) : builder.CreateSDiv(left, right);

            case ampersand:        return builder.CreateAnd(left, right);
            case token_kind::pipe: return builder.CreateOr(left, right);
            case hat:              return builder.CreateXor(left, right);

            case double_equals:  return real ? builder.CreateFCmpOEQ(left, right) : builder.CreateICmpEQ(left, right);
            case bang_equals:    return real ? builder.CreateFCmpUNE(left, right) : builder.CreateICmpNE(left, right);
            case less:           return real ? builder.CreateFCmpOLT(left, right) : builder.CreateICmpSLT(left, right);
            case less_equals:    return real ? builder.CreateFCmpOLE(left, right) : builder.CreateICmpSLE(left, right);
            case greater:        return real ? builder.CreateFCmpOGT(left, right) : builder.CreateICmpSGT(left, right);
            case greater_equals: return real ? builder.CreateFCmpOGE(left, right) : builder.CreateICmpSGE(left, right);
            default: throw std::logic_error(file.syntax.language(msg::emit_binary));
        }
    }

    llvm::Value* function_emitter::emit_string_operation(token_kind operation, llvm::Value* left, llvm::Value* right) {
        auto* pointer = builder.getPtrTy();
        llvm::Value* result;
        if (operation == plus) {
            auto concat = module.getOrInsertFunction("jvav_rt_concat", pointer, pointer, pointer);
            result = builder.CreateCall(concat, { left, right });
        } else {
            auto equal = module.getOrInsertFunction("jvav_rt_equal", builder.getInt32Ty(), pointer, pointer);
            auto* same = builder.CreateCall(equal, { left, right });
            result = builder.CreateICmpEQ(same, builder.getInt32(operation == double_equals));
        }
        release(left);
        release(right);
        return result;
    }
} // namespace mamba::codegen
