#include <code_generation/llvm/emitter.h>

#include <llvm/IR/Constants.h>
#include <map>

namespace mamba::codegen {
    llvm::Value* function_emitter::emit_text_literal(const std::string& bytes, type_symbol type) {
        auto& context = module.getContext();
        if (bytes.empty()) return llvm::Constant::getNullValue(llvm_type(context, type, compilation));

        // Match extended_header. A zero state marks immortal storage. Keep the
        // length explicit, since a zero byte is ordinary text in every encoding.
        auto* word = builder.getIntNTy(integer_width(usize_type));
        auto* size = llvm::ConstantInt::get(word, bytes.size());
        if (is_string_view(type)) {
            auto* start = builder.CreateGlobalString(bytes, ".view");
            auto* view = llvm::PoisonValue::get(llvm_type(context, type, compilation));
            return builder.CreateInsertValue(builder.CreateInsertValue(view, start, 0), size, 1);
        }
        auto* zero = llvm::ConstantInt::get(word, 0);
        auto* data = llvm::ConstantDataArray::getString(context, bytes, false);
        // Clear the entire first word, including the memoized key slot on 64-bit targets.
        auto* header = llvm::ConstantStruct::getAnon(context, {
            zero, zero, size, zero, data
        });
        auto* object = new llvm::GlobalVariable(module, header->getType(), true,
                                                llvm::GlobalValue::PrivateLinkage, header, ".string");
        object->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        return object;
    }

    llvm::Value* function_emitter::emit_exception_text(llvm::Value* status, exception_property property) {
        // Generate only the requested projection. The linker can merge identical
        // lookups, and catching or forwarding a status needs no name data.
        const auto name = ".jvav.exception.text." + std::to_string(static_cast<unsigned>(property));
        auto* lookup = module.getFunction(name);
        if (!lookup) {
            llvm::IRBuilderBase::InsertPointGuard guard(builder);
            auto& context = module.getContext();
            auto* signature = llvm::FunctionType::get(builder.getPtrTy(), { builder.getInt32Ty() }, false);
            lookup = llvm::Function::Create(signature, llvm::GlobalValue::LinkOnceODRLinkage, name, module);
            lookup->addFnAttr(llvm::Attribute::NoUnwind);
            builder.SetCurrentDebugLocation({});
            builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", lookup));
            auto* unknown = llvm::BasicBlock::Create(context, "unknown", lookup);
            auto* dispatch = builder.CreateSwitch(lookup->getArg(0), unknown);
            builder.SetInsertPoint(unknown);
            builder.CreateRet(llvm::ConstantPointerNull::get(builder.getPtrTy()));
            std::map<std::string, llvm::BasicBlock*> labels;
            for_each_exception(compilation, [&](exception_value value) {
                const auto text = exception_text(compilation, value, property);
                auto& label = labels[text];
                if (!label) {
                    label = llvm::BasicBlock::Create(context, "name", lookup);
                    builder.SetInsertPoint(label);
                    builder.CreateRet(emit_text_literal(text, type_symbol::string));
                }
                dispatch->addCase(builder.getInt32(exception_code(compilation, value)), label);
            });
        }
        return builder.CreateCall(lookup, { status });
    }

    llvm::Value* function_emitter::as_text_view(llvm::Value* value) {
        if (value->getType()->isStructTy()) return value;
        auto* ptr = builder.getPtrTy();
        auto* word = builder.getIntNTy(integer_width(usize_type));
        auto data = module.getOrInsertFunction("std.detail.native.string_data", ptr, ptr);
        auto bytes = module.getOrInsertFunction("std.detail.native.string_bytes", word, ptr);
        auto* view = llvm::PoisonValue::get(llvm_type(builder.getContext(), type_symbol::string_view, compilation));
        auto* start = builder.CreateInsertValue(view, builder.CreateCall(data, { value }), 0);
        return builder.CreateInsertValue(start, builder.CreateCall(bytes, { value }), 1);
    }

    llvm::Value* function_emitter::emit_text_unit(const subscript_expression& item) {
        auto* input = emit_expression(item.array);
        const bool owned = input->getType()->isPointerTy();
        auto* view = as_text_view(input);
        if (owned) hold_operand(input);
        auto* index = emit_expression(item.index);
        if (owned) pending_references.pop_back();
        auto* data = builder.CreateExtractValue(view, 0);
        const auto unit = text_unit(file.expression_for(item.array)->type);
        auto* storage = llvm_type(builder.getContext(), unit, compilation);
        auto* slot = builder.CreateInBoundsGEP(storage, data, index);
        auto* result = builder.CreateAlignedLoad(storage, slot, llvm::Align(1));
        if (owned) release(input);
        return result;
    }

    llvm::Value* function_emitter::emit_text_call(node_id node, const call_expression& call) {
        using enum instruction_kind;
        const auto op = call.instruction;
        const auto receiver = call.arguments.front();
        const auto result = file.expression_for(node)->type;
        const auto source = file.expression_for(receiver)->type;
        if (op == text_construct && (is_fixed_array(source) || is_pointer(source))) {
            auto* word = builder.getIntNTy(integer_width(usize_type));
            auto* ptr = builder.getPtrTy();
            auto* data = is_fixed_array(source) ? emit_address(receiver) : emit_expression(receiver);
            auto* count = is_fixed_array(source) ? llvm::ConstantInt::get(word, fixed_length(source)) : emit_expression(call.arguments.back());
            auto* unit = llvm::ConstantInt::get(word, stride(text_unit(result)));
            auto validate = module.getOrInsertFunction("std.detail.native.view_bytes", word, ptr, word, word);
            auto* length = builder.CreateCall(validate, { data, count, unit });
            auto* view = llvm::PoisonValue::get(llvm_type(builder.getContext(), result, compilation));
            return builder.CreateInsertValue(builder.CreateInsertValue(view, data, 0), length, 1);
        }
        auto* input = emit_expression(receiver);
        if (op == text_construct && !is_string_view(result) && input->getType()->isPointerTy()) return input;
        auto* ptr = builder.getPtrTy();
        auto* word = builder.getIntNTy(integer_width(usize_type));
        auto* width = llvm::ConstantInt::get(word, stride(text_unit(file.expression_for(receiver)->type)));
        if (op == text_size || op == text_bytes || op == text_empty) {
            llvm::Value* length;
            if (input->getType()->isStructTy()) length = builder.CreateExtractValue(input, 1);
            else {
                auto bytes = module.getOrInsertFunction("std.detail.native.string_bytes", word, ptr);
                length = builder.CreateCall(bytes, { input });
            }
            if (input->getType()->isPointerTy()) release(input);
            if (op == text_size) return builder.CreateUDiv(length, width);
            if (op == text_empty) return builder.CreateIsNull(length);
            return length;
        }

        auto* view = as_text_view(input);
        if (op == text_units || (op == text_construct && is_string_view(result))) return view;
        auto* data = builder.CreateExtractValue(view, 0);
        auto* bytes = builder.CreateExtractValue(view, 1);
        llvm::Value* value;
        if (op == text_construct) {
            value = emit_allocation("new_string", { data, builder.CreateZExtOrTrunc(bytes, builder.getInt64Ty()) });
        } else {
            // Slice receivers are converted to views during binding.
            const bool owns_receiver = op == text_boundary && input->getType()->isPointerTy();
            if (owns_receiver) hold_operand(input);
            auto* first = emit_expression(call.arguments[call.parameter_at(1)]);
            if (op == text_slice) {
                auto* end = emit_expression(call.arguments[call.parameter_at(2)]);
                if (call.parameter_at(1) == 2) std::swap(first, end);
                auto slice = module.getOrInsertFunction("std.detail.native.slice", ptr, ptr, word, word, word, word);
                auto* start = builder.CreateCall(slice, { data, bytes, first, end, width });
                auto* length = builder.CreateMul(builder.CreateSub(end, first), width);
                return builder.CreateInsertValue(builder.CreateInsertValue(view, start, 0), length, 1);
            }
            if (owns_receiver) pending_references.pop_back();
            auto check = module.getOrInsertFunction("std.detail.native.boundary", builder.getInt32Ty(), ptr, word, word, word);
            value = builder.CreateIsNotNull(builder.CreateCall(check, { data, bytes, first, width }));
        }
        if (input->getType()->isPointerTy()) release(input);
        return value;
    }

    llvm::Value* function_emitter::emit_string_operation(token_kind operation, llvm::Value* left, llvm::Value* right) {
        auto* ptr = builder.getPtrTy();
        const bool join = operation == token_kind::plus;
        auto* result_type = builder.getInt32Ty();
        llvm::Value* result;
        if (left->getType()->isPointerTy() && right->getType()->isPointerTy()) {
            if (join) return emit_allocation("concat", { left, right }, { left, right });
            auto helper = module.getOrInsertFunction("std.detail.native.equal", result_type, ptr, ptr);
            result = builder.CreateCall(helper, { left, right });
        } else {
            auto* word = builder.getIntNTy(integer_width(usize_type));
            auto* a = as_text_view(left);
            auto* b = as_text_view(right);
            llvm::Value* parts[] = {
                builder.CreateExtractValue(a, 0), builder.CreateExtractValue(a, 1),
                builder.CreateExtractValue(b, 0), builder.CreateExtractValue(b, 1)
            };
            if (join) return emit_allocation("join", parts, { left, right });
            auto helper = module.getOrInsertFunction("std.detail.native.equal_bytes", result_type, ptr, word, ptr, word);
            result = builder.CreateCall(helper, parts);
        }
        if (left->getType()->isPointerTy()) release(left);
        if (right->getType()->isPointerTy()) release(right);
        return builder.CreateICmpEQ(result, builder.getInt32(operation == token_kind::double_equals));
    }
} // namespace mamba::codegen
