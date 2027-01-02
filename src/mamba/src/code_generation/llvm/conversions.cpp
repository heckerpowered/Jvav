#include <native_abi.h>
#include <code_analysis/binding/exceptions.h>
#include <code_generation/llvm/debug_info.h>
#include <code_generation/llvm/emitter.h>

#include <llvm/IR/Intrinsics.h>
#include <cmath>

namespace mamba::codegen {
    void function_emitter::require_value(llvm::Value* condition, exception_value failure, node_id node) {
        auto* success = llvm::BasicBlock::Create(builder.getContext(), "check.ok", &function);
        auto* failed = llvm::BasicBlock::Create(builder.getContext(), "check.failed", &function);
        builder.CreateCondBr(condition, success, failed);
        builder.SetInsertPoint(failed);
        const auto code = exception_code(compilation, failure);
        propagate(debug ? debug->check_failure(builder, code, file.syntax.tree[node].span) : builder.getInt32(code));
        builder.SetInsertPoint(success);
    }

    llvm::Value* function_emitter::emit_cast(node_id node, const bound_operator& op, llvm::Value* value) {
        const auto source = op.operand_type;
        const auto target = op.checked ? element_type(op.result_type) : op.result_type;
        auto* storage = llvm_type(builder.getContext(), target, compilation);
        auto to_float = [&](llvm::Value* input, type_symbol from, llvm::Type* to) {
            return is_unsigned_integer(from) ? builder.CreateUIToFP(input, to) : builder.CreateSIToFP(input, to);
        };
        auto to_integer = [&](llvm::Value* input, type_symbol to) {
            const auto cast = is_unsigned_integer(to) ? llvm::Intrinsic::fptoui_sat : llvm::Intrinsic::fptosi_sat;
            return builder.CreateIntrinsic(cast, { builder.getIntNTy(integer_width(to)), input->getType() }, { input });
        };
        // The largest integer may round up to a power of two. A saturating
        // conversion back would then spuriously reproduce the original.
        auto within_range = [&](llvm::Value* real, type_symbol integer) {
            const auto bits = integer_width(integer) - !is_unsigned_integer(integer);
            auto* limit = llvm::ConstantFP::get(real->getType(), std::ldexp(1.0, static_cast<int>(bits)));
            auto* upper = builder.CreateFCmpOLT(real, limit);
            auto* lower = is_unsigned_integer(integer) ? builder.CreateFCmpOGE(real, llvm::ConstantFP::get(real->getType(), 0.0))
                : builder.CreateFCmpOGE(real, builder.CreateFNeg(limit));
            return builder.CreateAnd(lower, upper);
        };

        llvm::Value* result;
        llvm::Value* exact = builder.getTrue();
        if (is_function_pointer(target) || (is_struct_type(target) && compilation.declarations.native_definition(target).closure_environment)) {
            result = value;
        } else if (is_floating(target) && is_floating(source)) {
            result = builder.CreateFPCast(value, storage);
            if (op.checked && source != target)
                exact = builder.CreateFCmpUEQ(value, builder.CreateFPCast(result, value->getType()));
        } else if (is_floating(target)) {
            result = to_float(value, source, storage);
            if (op.checked)
                exact = builder.CreateAnd(within_range(result, source), builder.CreateICmpEQ(value, to_integer(result, source)));
        } else if (is_floating(source)) {
            result = to_integer(value, target);
            if (op.checked)
                exact = builder.CreateAnd(within_range(value, target), builder.CreateFCmpOEQ(value, to_float(result, target, value->getType())));
        } else if (is_pointer(target)) {
            result = value->getType()->isPointerTy() ? value : builder.CreateIntToPtr(value, storage);
            if (op.checked) {
                const auto alignment = compilation.declarations.layout_of(pointee(target)).alignment;
                auto* word = builder.getIntNTy(integer_width(usize_type));
                if (alignment > 1)
                    exact = builder.CreateIsNull(builder.CreateAnd(builder.CreatePtrToInt(result, word), alignment - 1));
                const auto& limits = file.evaluated.pointer_limits;
                if (const auto found = limits.find(node.index); found != limits.end()) {
                    auto relative_offset = [&](evaluation_result::pointer_origin origin) {
                        auto* slot = origin.source == evaluation_result::pointer_origin::kind::parameter
                            ? address({ file.source.scope.file_index, origin.index }) : pointer_origin_slot(origin.index);
                        llvm::Value* base = builder.CreateLoad(builder.getPtrTy(), slot);
                        if (origin.source == evaluation_result::pointer_origin::kind::array)
                            base = builder.CreateCall(module.getOrInsertFunction(native_abi::payload, builder.getPtrTy(), builder.getPtrTy()), { base });
                        return builder.CreateSub(builder.CreatePtrToInt(result, word), builder.CreatePtrToInt(base, word));
                    };
                    llvm::Value* fits = builder.getFalse();
                    if (const auto* range = std::get_if<evaluation_result::offset_limit>(&found->second)) {
                        fits = builder.CreateICmpULE(relative_offset(range->base), llvm::ConstantInt::get(word, range->last));
                    } else if (const auto* limit = std::get_if<evaluation_result::count_limit>(&found->second)) {
                        const auto type = std::get<parameter_symbol>(compilation[limit->count].value).type;
                        auto* count = load(limit->count, type);
                        auto* minimum = llvm::ConstantInt::get(count->getType(), limit->minimum);
                        fits = is_unsigned_integer(type) ? builder.CreateICmpUGE(count, minimum) : builder.CreateICmpSGE(count, minimum);
                        if (limit->base) {
                            auto* last = builder.CreateZExtOrTrunc(builder.CreateSub(count, minimum), word);
                            auto* bytes = builder.CreateMul(last, llvm::ConstantInt::get(word, limit->stride));
                            fits = builder.CreateAnd(fits, builder.CreateICmpULE(relative_offset(*limit->base), bytes));
                        }
                    } else if (const auto* array = std::get_if<evaluation_result::array_limit>(&found->second)) {
                        auto* owner = builder.CreateLoad(builder.getPtrTy(), pointer_origin_slot(array->index));
                        auto length = module.getOrInsertFunction(native_abi::array_length, builder.getInt32Ty(), builder.getPtrTy());
                        auto* count = builder.CreateZExtOrTrunc(builder.CreateCall(length, { owner }), word);
                        auto* bytes = builder.CreateMul(count, llvm::ConstantInt::get(word, array->stride));
                        auto* size = llvm::ConstantInt::get(word, array->required_bytes);
                        auto* offset = relative_offset({ evaluation_result::pointer_origin::kind::array, array->index });
                        fits = builder.CreateAnd(builder.CreateICmpUGE(bytes, size), builder.CreateICmpULE(offset, builder.CreateSub(bytes, size)));
                    }
                    // Zero is a valid pointer payload even with a zero-length contract.
                    exact = builder.CreateAnd(exact, builder.CreateOr(builder.CreateIsNull(result), fits));
                }
            }
        } else if (is_pointer(source)) {
            result = builder.CreatePtrToInt(value, storage);
        } else {
            const bool signed_input = source != type_symbol::boolean && !is_unsigned_integer(source);
            const bool signed_output = !is_unsigned_integer(target);
            result = builder.CreateIntCast(value, storage, signed_input);
            if (op.checked) {
                exact = builder.CreateICmpEQ(value, builder.CreateIntCast(result, value->getType(), signed_output));
                if (signed_input != signed_output) {
                    auto* signed_value = signed_input ? value : result;
                    auto* nonnegative = builder.CreateICmpSGE(signed_value, llvm::Constant::getNullValue(signed_value->getType()));
                    exact = builder.CreateAnd(exact, nonnegative);
                }
            }
        }
        if (!op.checked) return result;
        return builder.CreateSelect(exact, optional_some(op.result_type, result), optional_none(op.result_type));
    }
} // namespace mamba::codegen
