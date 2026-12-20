#include <code_generation/fixed_division.h>
#include <code_generation/llvm/emitter.h>
#include <code_generation/llvm/escape.h>
#include <messages.h>

#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/TargetParser/Triple.h>

#include <algorithm>
#include <bit>
#include <stdexcept>

namespace mamba::codegen {
    using enum token_kind;

    // Explicitly padded record types alternate fields and padding arrays.
    static unsigned record_element(llvm::Type* storage, unsigned field) {
        return llvm::cast<llvm::StructType>(storage)->isPacked() ? 2 * field : field;
    }

    llvm::Value* function_emitter::emit_expression(node_id node) {
        // Evaluate long left-associative chains without recursing down their
        // left side. A folded subtree is already a complete value.
        llvm::SmallVector<node_id, 8> parents;
        while (std::holds_alternative<std::monostate>(file.expression_for(node)->constant)) {
            const auto* binary = std::get_if<binary_expression>(&file.syntax.tree[node].value);
            const auto& operation = file.expression_for(node)->operation;
            if (!binary || (operation && is_class_type(operation->operand_type))) break;
            parents.push_back(node);
            node = binary->left;
        }

        llvm::Value* value;
        const auto& input = *file.expression_for(node);
        if (const auto* binary = std::get_if<binary_expression>(&file.syntax.tree[node].value);
            binary && input.operation && is_class_type(input.operation->operand_type)) {
            auto* left = borrow_handle(binary->left);
            auto* right = borrow_handle(binary->right);
            value = builder.CreateICmpEQ(left, right);
            if (binary->operation != double_equals) value = builder.CreateNot(value);
        } else value = emit_value(node, input);
        while (true) {
            const auto& bound = *file.expression_for(node);
            if (bound.conversion == implicit_conversion::borrow_text) {
                if (value->getType()->isPointerTy()) {
                    keep_until_expression_end(value);
                    value = as_text_view(value);
                }
            } else if (bound.conversion == implicit_conversion::integer_to_double) {
                value = is_unsigned_integer(bound.type) ? builder.CreateUIToFP(value, builder.getDoubleTy()) : builder.CreateSIToFP(value, builder.getDoubleTy());
            } else if (bound.conversion == implicit_conversion::integer_width_change) {
                const auto width = integer_width(bound.converted_type());
                value = builder.CreateIntCast(value, builder.getIntNTy(width), !is_unsigned_integer(bound.type));
            }
            if (parents.empty()) return value;

            node = parents.pop_back_val();
            const auto& binary = std::get<binary_expression>(file.syntax.tree[node].value);
            if (binary.operation == coalesce) {
                value = emit_fallback(binary, value);
            } else if (binary.operation == double_ampersand || binary.operation == double_pipe) {
                value = emit_short_circuit(binary, value);
            } else {
                const bool owns_left = is_reference_type(file.expression_for(binary.left)->converted_type());
                if (owns_left) pending_references.push_back(value);
                auto* right = emit_expression(binary.right);
                if (owns_left) pending_references.pop_back();
                value = emit_binary(file.expression_for(node)->operation.value(), value, right);
            }
        }
    }

    void function_emitter::check_span_bounds(llvm::Value* valid) {
        auto* success = llvm::BasicBlock::Create(builder.getContext(), "span.ok", &function);
        auto* failure = llvm::BasicBlock::Create(builder.getContext(), "span.out_of_range", &function);
        auto* test = builder.CreateCondBr(valid, success, failure);
        // Only direct span parameters with public indices reach this check
        // in a checked body. Preserve the ordinary out-of-range trap.
        if (function.hasFnAttribute("jvav.constant_time"))
            test->setMetadata("jvav.public", llvm::MDNode::get(builder.getContext(), {}));
        builder.SetInsertPoint(failure);
        builder.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
        builder.CreateUnreachable();
        builder.SetInsertPoint(success);
    }

    llvm::Value* function_emitter::emit_address(node_id node) {
        const auto& syntax = file.syntax.tree[node].value;
        if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return emit_address(group->expression);
        const auto& field = *file.expression_for(node);
        if (field.operation && field.operation->operation == dot && field.category == value_category::lvalue) {
            const auto& op = *field.operation;
            const bool indirect = is_struct_pointer(op.operand_type);
            const auto record = indirect ? pointee(op.operand_type) : op.operand_type;
            if (is_struct_type(record)) {
                llvm::Value* base;
                if (const auto* member = std::get_if<unary_expression>(&syntax))
                    base = indirect ? emit_expression(member->operand) : emit_address(member->operand);
                else {
                    const auto id = file.symbol_for(node).value();
                    base = indirect ? load(id, op.operand_type) : address(id);
                }
                const auto offset = compilation.declarations.layout_of(record).offsets.at(op.field_index);
                return builder.CreateConstGEP1_64(builder.getInt8Ty(), base, offset);
            }
        }
        if (is_fixed_array(field.type) && field.operation && field.operation->operation == dot) {
            // Field projections are values. Materialize a read-only snapshot
            // for a dynamic index, allocating the slot once in the entry block.
            auto& entry = function.getEntryBlock();
            llvm::IRBuilder<> start(&entry, entry.begin());
            auto* slot = start.CreateAlloca(llvm_type(module.getContext(), field.type, compilation));
            slot->setAlignment(llvm::Align(compilation.declarations.layout_of(field.type).alignment));
            builder.CreateStore(emit_expression(node), slot);
            return slot;
        }
        if (const auto* unary = std::get_if<unary_expression>(&syntax)) return emit_expression(unary->operand);
        if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
            const auto base = file.expression_for(item->array)->type;
            auto* ptr = is_fixed_array(base) ? emit_address(item->array) : emit_expression(item->array);
            auto* index = emit_expression(item->index);
            if (compilation.declarations.span_pointer(base) != type_symbol::error) {
                check_span_bounds(builder.CreateICmpULT(index, builder.CreateExtractValue(ptr, 1)));
                ptr = builder.CreateExtractValue(ptr, 0);
            }
            index = builder.CreateIntCast(index, builder.getIntNTy(integer_width(usize_type)), !is_unsigned_integer(file.expression_for(item->index)->type));
            return builder.CreateGEP(llvm_type(module.getContext(), file.expression_for(node)->type, compilation), ptr, index);
        }
        return address(file.symbol_for(node).value());
    }

    bool function_emitter::volatile_access(node_id node) const {
        const auto& syntax = file.syntax.tree[node].value;
        if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return volatile_access(group->expression);
        const auto& op = file.expression_for(node)->operation;
        if (op && op->operation == dot) {
            if (is_struct_pointer(op->operand_type)) return points_to_volatile(op->operand_type);
            const auto* member = std::get_if<unary_expression>(&syntax);
            return member && volatile_access(member->operand);
        }
        if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
            const auto base = file.expression_for(item->array)->type;
            if (is_fixed_array(base)) return volatile_access(item->array);
            return is_pointer(base) && points_to_volatile(base);
        }
        if (const auto* unary = std::get_if<unary_expression>(&syntax)) return points_to_volatile(file.expression_for(unary->operand)->type);
        return false;
    }

    // A tied input and output keep the same register without emitting an
    // instruction. Hide the 0/1 range from optimizations that could recognize
    // a mask as a select and later branch on its condition.
    static llvm::Value* opaque_boolean_word(llvm::IRBuilder<>& builder, llvm::Value* bit) {
        auto* word = builder.getInt32Ty();
        auto* signature = llvm::FunctionType::get(word, { word }, false);
        auto* barrier = llvm::InlineAsm::get(signature, "", "=r,0", true);
        return builder.CreateCall(signature, barrier, { builder.CreateZExt(bit, word) });
    }

    void function_emitter::emit_return_choice(llvm::Value* condition, compilation_unit_result::return_choice choice) {
        auto* yes = emit_expression(choice.when_true);
        auto* no = emit_expression(choice.when_false);
        auto* bit = builder.CreateZExtOrTrunc(opaque_boolean_word(builder, condition), yes->getType());
        auto* change = builder.CreateAnd(builder.CreateXor(yes, no), builder.CreateNeg(bit));
        builder.CreateRet(builder.CreateXor(no, change));
    }

    // The generic targets have no multiplier latency contract. Expand at
    // compile time using the low N bits of the product, signed or unsigned.
    static llvm::Value* fixed_product(llvm::IRBuilder<>& builder, llvm::Value* a, llvm::Value* b) {
        auto* type = a->getType();
        llvm::Value* result = llvm::ConstantInt::get(type, 0);
        for (unsigned i = 0; i < type->getIntegerBitWidth(); ++i) {
            auto* bit = builder.CreateTrunc(builder.CreateLShr(b, i), builder.getInt1Ty());
            auto* word = builder.CreateZExtOrTrunc(opaque_boolean_word(builder, bit), type);
            auto* term = builder.CreateAnd(builder.CreateShl(a, i), builder.CreateNeg(word));
            result = builder.CreateAdd(result, term);
        }
        return result;
    }

    llvm::Value* function_emitter::emit_value(node_id node, const bound_expression& bound) {
        const auto& syntax = file.syntax.tree[node].value;
        if (const auto address = file.source.function_addresses.find(node.index); address != file.source.function_addresses.end())
            return &declare_function(module, compilation, address->second, 0);
        if (std::holds_alternative<null_expression>(syntax)) return llvm::ConstantPointerNull::get(builder.getPtrTy());
        if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
            const auto owner = file.expression_for(item->array)->type;
            if (compilation.declarations.vector_element(owner) != type_symbol::error) return emit_vector_element(*item, bound);
            if (native_memory(owner))
                return builder.CreateAlignedLoad(llvm_type(module.getContext(), bound.type, compilation), emit_address(node), llvm::Align(1), volatile_access(node));
        }
        if (const auto* array = std::get_if<array_expression>(&syntax)) {
            if (is_fixed_array(bound.type)) {
                llvm::Value* result = llvm::Constant::getNullValue(llvm_type(module.getContext(), bound.type, compilation));
                for (unsigned i = 0; i < array->elements.size(); ++i)
                    result = builder.CreateInsertValue(result, emit_expression(array->elements[i]), i);
                return result;
            }
            return emit_array(element_type(bound.type), array->elements.size(), [&](std::size_t i) { return emit_expression(array->elements[i]); });
        }
        if (has_array_storage(bound.type) && std::holds_alternative<name_expression>(syntax)) {
            const auto id = file.symbol_for(node).value();
            if (locals.contains(id.index) || globals.contains(id.index)) return load(id, bound.type);
        }
        if ((is_struct_type(bound.type) || is_fixed_array(bound.type)) && std::holds_alternative<constant_array>(bound.constant))
            return emit_constant(bound.constant, bound.type);
        if (const auto* array = std::get_if<constant_array>(&bound.constant)) {
            array_values emitted;
            return emit_constant_array(**array, bound.type, emitted);
        }
        if (!std::holds_alternative<std::monostate>(bound.constant)) {
            const auto type = bound.conversion == implicit_conversion::borrow_text ? bound.converted_type() : bound.type;
            return emit_constant(bound.constant, type);
        }
        if (std::holds_alternative<caught_value>(syntax)) {
            auto* code = builder.CreateLoad(builder.getInt32Ty(), exception_address());
            return builder.CreateSub(code, builder.getInt32(compilation.declarations.definition(bound.type).first_exception));
        }
        if (const auto* attempt = std::get_if<try_expression>(&syntax)) return emit_try(*attempt, bound.type);
        if (const auto* selection = std::get_if<match_statement>(&syntax)) return emit_match(*selection, bound.type);
        if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
            if (is_text(file.expression_for(item->array)->type)) return emit_text_unit(*item);
            return emit_subscript(*item, bound.type);
        }
        if (bound.operation && bound.operation->operation == dot &&
            (is_struct_pointer(bound.operation->operand_type) ||
             (is_struct_type(bound.operation->operand_type) && bound.category == value_category::lvalue))) {
            return builder.CreateAlignedLoad(llvm_type(module.getContext(), bound.type, compilation), emit_address(node), llvm::Align(1), volatile_access(node));
        }
        if (std::holds_alternative<qualified_name_expression>(syntax)) {
            const auto id = file.symbol_for(node).value();
            if (is_class_type(bound.operation->operand_type)) {
                auto* object = builder.CreateLoad(builder.getPtrTy(), address(id));
                return read_class_field(object, *bound.operation);
            }
            auto* receiver = load(id, bound.operation->operand_type);
            if (is_struct_type(bound.operation->operand_type))
                return builder.CreateExtractValue(receiver, record_element(receiver->getType(), bound.operation->field_index));
            return emit_length(receiver);
        }
        if (std::holds_alternative<name_expression>(syntax)) {
            const auto id = file.symbol_for(node).value();
            if (bound.conversion == implicit_conversion::borrow_text) {
                // A mutable global may be replaced by a nested call. In that
                // case borrow the loaded value as a temporary snapshot.
                const auto* var = std::get_if<variable_symbol>(&compilation[id].value);
                if (!globals.contains(id.index) || (var && var->read_only))
                    return as_text_view(builder.CreateLoad(builder.getPtrTy(), address(id)));
            }
            return load(id, bound.type);
        }
        if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return emit_expression(group->expression);
        if (const auto* call = std::get_if<call_expression>(&syntax)) {
            if (call->optional_import) return emit_optional_import(node, *call);
            if (const auto target = file.source.indirect_calls.find(node.index); target != file.source.indirect_calls.end())
                return emit_indirect(*call, target->second);
            if (call->instruction == instruction_kind::indexed_iterator) return emit_indexed_iterator(*call, bound.type);
            if (iteration_instruction(call->instruction)) return emit_call(node, *call);
            if (vector_instruction(call->instruction))
                return emit_vector_method(*call, bound.type);
            if (bound.scalar && !file.symbol_for(node)) return emit_expression(call->arguments.front());
            if (is_class_type(bound.type) && !file.symbol_for(node)) return emit_class(bound.type, call->arguments);
            if (is_struct_type(bound.type) && !file.symbol_for(node)) {
                // Explicit padding is part of the stored value. Initialize it
                // along with the fields when constructing a record from scratch.
                llvm::Value* value = llvm::Constant::getNullValue(llvm_type(module.getContext(), bound.type, compilation));
                if (call->instruction == instruction_kind::span_array) {
                    const auto array = call->arguments.front();
                    const auto count = fixed_length(file.expression_for(array)->type);
                    value = builder.CreateInsertValue(value, emit_address(array), 0);
                    return builder.CreateInsertValue(value, builder.getIntN(integer_width(usize_type), count), 1);
                }
                if (call->instruction == instruction_kind::span_subspan) {
                    auto* source = emit_expression(call->arguments[0]);
                    auto* offset = emit_expression(call->arguments[1]);
                    auto* count = emit_expression(call->arguments[2]);
                    auto* length = builder.CreateExtractValue(source, 1);
                    check_span_bounds(builder.CreateAnd(builder.CreateICmpULE(offset, length),
                        builder.CreateICmpULE(count, builder.CreateSub(length, offset))));
                    const auto element = pointee(compilation.declarations.span_pointer(bound.type));
                    auto* start = builder.CreateGEP(llvm_type(module.getContext(), element, compilation),
                                                    builder.CreateExtractValue(source, 0), offset);
                    return builder.CreateInsertValue(builder.CreateInsertValue(value, start, 0), count, 1);
                }
                for (unsigned i = 0; i < call->arguments.size(); ++i)
                    value = builder.CreateInsertValue(value, emit_expression(call->arguments[i]), record_element(value->getType(), i));
                return value;
            }
            return emit_call(node, *call);
        }
        if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) return emit_assignment(*assignment, bound);
        if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
            if (unary->operation == ampersand) return emit_address(unary->operand);
            if (unary->operation == dot && is_class_type(bound.operation->operand_type))
                return read_class_field(borrow_handle(unary->operand), *bound.operation);
            auto* value = emit_expression(unary->operand);
            if (unary->operation == star)
                return builder.CreateAlignedLoad(llvm_type(module.getContext(), bound.type, compilation), value, llvm::Align(1), volatile_access(node));
            switch (unary->operation) {
                case dot:
                    if (is_struct_type(bound.operation->operand_type))
                        return builder.CreateExtractValue(value, record_element(value->getType(), bound.operation->field_index));
                    return emit_length(value);
                case open_parenthesis:
                    if (bound.type == type_symbol::real) return value;
                    if (bound.operation->operand_type == type_symbol::boolean) {
                        if (function.hasFnAttribute("jvav.constant_time")) value = opaque_boolean_word(builder, value);
                        return builder.CreateZExtOrTrunc(value, builder.getIntNTy(integer_width(bound.type)));
                    }
                    if (is_pointer(bound.type)) return value->getType()->isPointerTy() ? value : builder.CreateIntToPtr(value, builder.getPtrTy());
                    if (is_pointer(bound.operation->operand_type)) return builder.CreatePtrToInt(value, builder.getIntNTy(integer_width(bound.type)));
                    return builder.CreateIntCast(value, builder.getIntNTy(integer_width(bound.type)), !is_unsigned_integer(bound.operation->operand_type));
                case open_bracket:
                    value = builder.CreateLShr(value, bound.operation->bit_offset);
                    return builder.CreateZExtOrTrunc(value, builder.getIntNTy(integer_width(bound.type)));
                case plus: return value;
                case minus: return bound.type == type_symbol::real ? builder.CreateFNeg(value) : builder.CreateNeg(value);
                case bang:
                case tilde: return builder.CreateNot(value);
                default: break;
            }
        }
        throw std::logic_error(file.syntax.language(msg::emit_expression));
    }

    llvm::Value* function_emitter::emit_array(type_symbol type, std::size_t count, const std::function<llvm::Value*(std::size_t)>& element) {
        auto* storage = llvm_type(module.getContext(), type, compilation);
        auto* stride = llvm::ConstantExpr::getSizeOf(storage);
        auto make = module.getOrInsertFunction("std.detail.native.new_array", builder.getPtrTy(), builder.getInt32Ty(), builder.getInt64Ty(), builder.getInt32Ty());
        auto* array = builder.CreateCall(make, { builder.getInt32(count), stride, builder.getInt32(is_reference_type(type)) });
        if (!count) return array;
        pending_references.push_back(array);
        auto at = module.getOrInsertFunction("std.detail.native.array_at", builder.getPtrTy(), builder.getPtrTy(), builder.getInt32Ty(), builder.getInt64Ty());
        auto* data = builder.CreateCall(at, { array, builder.getInt32(0), stride });
        // The array releases every child, including slots whose initializer
        // was skipped when an earlier element raised an exception.
        if (is_reference_type(type) && (exception_output || !handlers.empty())) {
            auto* bytes = builder.CreateMul(stride, builder.getInt64(count));
            builder.CreateMemSetInline(data, llvm::Align(1), builder.getInt8(0), bytes);
        }
        for (std::size_t i = 0; i < count; ++i) {
            auto* value = element(i);
            auto* slot = builder.CreateInBoundsGEP(storage, data, builder.getInt64(i));
            builder.CreateAlignedStore(value, slot, llvm::Align(1));
        }
        pending_references.pop_back();
        return array;
    }

    const function_emitter::class_layout& function_emitter::layout_for(type_symbol type) {
        if (const auto found = class_layouts.find(type); found != class_layouts.end()) return found->second;
        const auto& fields = compilation.declarations.native_definition(type).fields;
        // Four native words match object_header. Keep owned handles together so
        // the runtime can release them in reverse order without a type table.
        std::vector<llvm::Type*> storage(class_header_words, builder.getIntNTy(integer_width(usize_type)));
        std::vector<unsigned> indices(fields.size());
        std::size_t references = 0;
        for (bool owned : { true, false }) {
            for (std::size_t i = 0; i < fields.size(); ++i) {
                const auto field = fields[i].second;
                if (is_reference_type(field) != owned) continue;
                indices[i] = static_cast<unsigned>(storage.size());
                storage.push_back(llvm_type(module.getContext(), field, compilation));
                if (owned) ++references;
            }
        }
        auto* record = llvm::StructType::get(module.getContext(), storage);
        return class_layouts.emplace(type, class_layout{ record, std::move(indices), references }).first->second;
    }

    llvm::Value* function_emitter::emit_class(type_symbol type, std::span<const node_id> arguments) {
        if (compilation.declarations.vector_element(type) != type_symbol::error)
            return create_vector(type, arguments.empty() ? nullptr : emit_expression(arguments.front()));
        const auto& layout = layout_for(type);
        const auto bytes = module.getDataLayout().getTypeAllocSize(layout.storage).getFixedValue();
        auto* word = builder.getIntNTy(integer_width(usize_type));
        auto make = module.getOrInsertFunction("std.detail.native.new_class", builder.getPtrTy(), word, word);
        auto* object = builder.CreateCall(make, { llvm::ConstantInt::get(word, bytes), llvm::ConstantInt::get(word, layout.references) });
        if (arguments.size() == layout.indices.size()) mark_class_allocation(*object, layout.storage);
        pending_references.push_back(object);
        // Initialization order follows the source even when layout differs.
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            auto* value = emit_expression(arguments[i]);
            auto* slot = builder.CreateStructGEP(layout.storage, object, layout.indices[i]);
            builder.CreateAlignedStore(value, slot, llvm::Align(1));
        }
        pending_references.pop_back();
        return object;
    }

    llvm::Value* function_emitter::class_field_slot(llvm::Value* object, const bound_operator& field) {
        const auto& layout = layout_for(field.operand_type);
        return builder.CreateStructGEP(layout.storage, object, layout.indices[field.field_index]);
    }

    bool function_emitter::stable_handle(symbol_id id) const {
        const auto& symbol = compilation[id].value;
        if (const auto* parameter = std::get_if<parameter_symbol>(&symbol)) return parameter->borrowed_handle();
        const auto* variable = std::get_if<variable_symbol>(&symbol);
        return variable && (variable->read_only || (!variable->reassigned && !globals.contains(id.index)));
    }

    llvm::Value* function_emitter::borrow_handle(node_id node) {
        while (const auto* group = std::get_if<parenthesized_expression>(&file.syntax.tree[node].value))
            node = group->expression;
        if (std::holds_alternative<name_expression>(file.syntax.tree[node].value)) {
            const auto id = file.symbol_for(node).value();
            if (stable_handle(id)) return builder.CreateLoad(builder.getPtrTy(), address(id));
        } else if (std::holds_alternative<qualified_name_expression>(file.syntax.tree[node].value)) {
            const auto& field = file.expression_for(node)->operation;
            if (field && is_class_type(field->operand_type) &&
                compilation.declarations.native_definition(field->operand_type).access.at(field->field_index) == field_access::val) {
                const auto id = file.symbol_for(node).value();
                if (stable_handle(id)) {
                    auto* object = builder.CreateLoad(builder.getPtrTy(), address(id));
                    return builder.CreateAlignedLoad(builder.getPtrTy(), class_field_slot(object, *field), llvm::Align(1));
                }
            }
        }
        // Another argument may replace a mutable slot. Protect the old object
        // across subsequent evaluation, including the exceptional path.
        auto* object = emit_expression(node);
        keep_until_expression_end(object);
        return object;
    }

    llvm::Value* function_emitter::read_class_field(llvm::Value* object, const bound_operator& field) {
        auto* slot = class_field_slot(object, field);
        auto* value = builder.CreateAlignedLoad(llvm_type(module.getContext(), field.result_type, compilation), slot, llvm::Align(1));
        if (is_reference_type(field.result_type)) retain(value);
        if (compilation.declarations.borrows_region(field.operand_type, field.result_type)) {
            retain(object);
            keep_until_expression_end(object);
        }
        return value;
    }

    llvm::Value* function_emitter::emit_length(llvm::Value* array) {
        auto length = module.getOrInsertFunction("std.detail.native.array_length", builder.getInt32Ty(), builder.getPtrTy());
        auto* result = builder.CreateCall(length, { array });
        release(array);
        return result;
    }

    llvm::Value* function_emitter::emit_subscript(const subscript_expression& item, type_symbol type) {
        auto* array = emit_expression(item.array);
        pending_references.push_back(array);
        auto* index = emit_expression(item.index);
        pending_references.pop_back();
        auto* storage = llvm_type(module.getContext(), type, compilation);
        auto at = module.getOrInsertFunction("std.detail.native.array_at", builder.getPtrTy(), builder.getPtrTy(), builder.getInt32Ty(), builder.getInt64Ty());
        auto* slot = builder.CreateCall(at, { array, index, llvm::ConstantExpr::getSizeOf(storage) });
        auto* result = builder.CreateAlignedLoad(storage, slot, llvm::Align(1));
        if (is_reference_type(type)) retain(result);
        release(array);
        return result;
    }

    llvm::Value* function_emitter::emit_constant_array(const array_value& array, type_symbol type, array_values& emitted) {
        // A constant such as { row, row } contains two references to one row.
        // The first reference keeps it alive until construction finishes.
        if (const auto found = emitted.find(&array); found != emitted.end()) {
            retain(found->second);
            return found->second;
        }
        const auto element = element_type(type);
        auto* result = emit_array(element, array.elements.size(), [&](std::size_t i) {
            const auto& item = array.elements[i];
            if (const auto* nested = std::get_if<constant_array>(&item)) return emit_constant_array(**nested, element, emitted);
            return emit_constant(item, element);
        });
        emitted.emplace(&array, result);
        return result;
    }

    llvm::Value* function_emitter::emit_constant(const constant_value& value, type_symbol type) {
        if (const auto* pointer = std::get_if<static_address>(&value)) {
            if (!pointer->file) return llvm::ConstantPointerNull::get(builder.getPtrTy());
            const auto name = ".template.global." + std::to_string(*pointer->file) + "." + std::to_string(pointer->symbol);
            return module.getOrInsertGlobal(name, llvm_type(module.getContext(), pointee(type), compilation));
        }
        if (is_fixed_array(type)) {
            const auto& items = std::get<constant_array>(value)->elements;
            llvm::Value* result = llvm::Constant::getNullValue(llvm_type(module.getContext(), type, compilation));
            for (unsigned i = 0; i < items.size(); ++i)
                result = builder.CreateInsertValue(result, emit_constant(items[i], fixed_element(type)), i);
            return result;
        }
        if (is_struct_type(type)) {
            const auto& fields = compilation.declarations.native_definition(type).fields;
            const auto& values = std::get<constant_array>(value)->elements;
            llvm::Value* result = llvm::Constant::getNullValue(llvm_type(module.getContext(), type, compilation));
            for (unsigned i = 0; i < fields.size(); ++i)
                result = builder.CreateInsertValue(result, emit_constant(values[i], fields[i].second), record_element(result->getType(), i));
            return result;
        }
        if (const auto* integer = std::get_if<std::int32_t>(&value)) return builder.getInt32(*integer);
        if (const auto* number = std::get_if<sized_integer>(&value)) {
            const auto bits = integer_width(number->type);
            return builder.getInt(llvm::APInt(bits, number->decimal, 10));
        }
        if (const auto* boolean = std::get_if<bool>(&value)) return builder.getInt1(*boolean);
        if (const auto* real = std::get_if<double>(&value)) return llvm::ConstantFP::get(builder.getDoubleTy(), *real);

        if (is_pointer(type)) {
            const auto& bytes = *std::get<constant_string>(value);
            auto* data = llvm::ConstantDataArray::getString(module.getContext(), bytes, false);
            auto* literal = new llvm::GlobalVariable(module, data->getType(), true,
                llvm::GlobalValue::PrivateLinkage, data, ".jvav.cstr");
            literal->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
            literal->setAlignment(llvm::Align(stride(pointee(type))));
            return literal;
        }
        return emit_text_literal(*std::get<constant_string>(value), type);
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

    llvm::Value* function_emitter::emit_match(const match_statement& selection, type_symbol type) {
        auto bind = [&](node_id node) {
            const auto id = file.symbol_for(node).value();
            const auto storage = std::get<variable_symbol>(compilation[id].value).type.value();
            llvm::IRBuilder<> entry(&function.getEntryBlock(), function.getEntryBlock().begin());
            auto* slot = entry.CreateAlloca(llvm_type(module.getContext(), storage, compilation));
            locals.insert_or_assign(id.index, slot);
            if (is_reference_type(storage)) {
                // An arm may be skipped or throw. The full expression owns
                // this slot, including views taken by a result or guard.
                entry.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), slot);
                temporary_owners.push_back(slot);
            }
            emit_operation(node);
        };
        if (selection.subject) bind(*selection.subject);
        auto block = [&](const char* name) { return llvm::BasicBlock::Create(builder.getContext(), name, &function); };
        auto* join = block("match.end");
        llvm::IRBuilder<> phi(join);
        auto* result = phi.CreatePHI(llvm_type(module.getContext(), type, compilation), selection.arms.size() + 1);
        auto finish = [&](node_id body) {
            auto* value = emit_expression(body);
            result->addIncoming(value, builder.GetInsertBlock());
            builder.CreateBr(join);
        };
        for (const auto& arm : selection.arms) {
            auto* miss = block("match.next");
            if (!arm.tests.empty()) {
                auto* hit = block("match.hit");
                for (const auto test : arm.tests) {
                    auto* failure = test.index == arm.tests.back().index ? miss : block("match.test");
                    auto* condition = emit_expression(test);
                    builder.CreateCondBr(condition, hit, failure);
                    builder.SetInsertPoint(failure);
                }
                builder.SetInsertPoint(hit);
            }
            for (auto field : arm.bindings) bind(field);
            if (arm.guard) {
                auto* body = block("match.body");
                auto* guard = emit_expression(*arm.guard);
                builder.CreateCondBr(guard, body, miss);
                builder.SetInsertPoint(body);
            }
            finish(arm.body);
            builder.SetInsertPoint(miss);
        }
        if (selection.fallback) finish(*selection.fallback);
        else {
            builder.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
            builder.CreateUnreachable();
        }
        builder.SetInsertPoint(join);
        return result;
    }

    llvm::Value* function_emitter::emit_try(const try_expression& attempt, type_symbol type) {
        const bool optional = attempt.kind == try_kind::optional;
        const bool forced = attempt.kind == try_kind::forced;
        std::vector<handler> targets;
        const auto count = optional || forced ? 1 : attempt.handlers.size();
        for (std::size_t i = 0; i < count; ++i) {
            auto* destination = llvm::BasicBlock::Create(builder.getContext(), "catch", &function);
            const auto pattern = optional || forced ? std::optional<node_id>{} : attempt.handlers[i].pattern;
            targets.push_back({ pattern, destination, pending_references.size(), temporary_owners.size() });
        }
        handlers.insert(handlers.begin(), targets.begin(), targets.end());
        auto* value = emit_expression(attempt.body);
        handlers.erase(handlers.begin(), handlers.begin() + targets.size());
        if (optional) value = emit_array(element_type(type), 1, [&](std::size_t) { return value; });

        auto* join = llvm::BasicBlock::Create(builder.getContext(), "try.end", &function);
        llvm::PHINode* result = nullptr;
        if (type != type_symbol::void_type) {
            llvm::IRBuilder<> phi(join);
            result = phi.CreatePHI(value->getType(), count + 1);
            result->addIncoming(value, builder.GetInsertBlock());
        }
        builder.CreateBr(join);
        for (std::size_t i = 0; i < count; ++i) {
            builder.SetInsertPoint(targets[i].destination);
            if (forced) {
                builder.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
                builder.CreateUnreachable();
                continue;
            }
            if (optional) {
                value = emit_array(element_type(type), 0, [](std::size_t) -> llvm::Value* { return nullptr; });
            } else {
                const auto& arm = attempt.handlers[i];
                if (arm.binding) {
                    const auto id = *file.symbol_for(*arm.binding);
                    {
                        llvm::IRBuilderBase::InsertPointGuard guard(builder);
                        builder.SetInsertPoint(&function.getEntryBlock(), function.getEntryBlock().begin());
                        allocate_local(id, file.expression_for(*arm.pattern)->type);
                    }
                    emit_operation(*arm.binding);
                }
                value = emit_expression(arm.body);
            }
            if (result) result->addIncoming(value, builder.GetInsertBlock());
            builder.CreateBr(join);
        }
        builder.SetInsertPoint(join);
        return result;
    }

    // The two kernels agree on the argument registers on each CPU.
    // Darwin reports errno with carry set and can overwrite a second result
    // register. Tie that register to its input and normalize errors to -errno.
    static llvm::Value* emit_syscall(llvm::IRBuilder<>& builder, llvm::Module& module,
                                      const language_pack& language, llvm::ArrayRef<llvm::Value*> arguments) {
        const llvm::Triple triple(module.getTargetTriple());
        const bool arm = triple.getArch() == llvm::Triple::aarch64;
        const bool darwin = triple.isMacOSX();
        if ((!arm && triple.getArch() != llvm::Triple::x86_64) || (!darwin && !triple.isOSLinux()) ||
            !arguments.front()->getType()->isIntegerTy(64))
            throw std::invalid_argument(language(msg::syscall_target));

        auto* word = builder.getInt64Ty();
        auto* pair = llvm::StructType::get(builder.getContext(), { word, word });
        const bool six = arguments.size() == 7;
        llvm::SmallVector<llvm::Type*, 7> parameters(arguments.size(), word);
        auto* signature = llvm::FunctionType::get(pair, parameters, false);
        llvm::InlineAsm* instruction;
        if (arm) {
            instruction = llvm::InlineAsm::get(signature,
                darwin ? "svc #0x80\n\tcneg x0, x0, cs" : "svc #0",
                std::string(darwin ? "={x0},={x1},{x16}" : "={x0},={x1},{x8}") +
                    (six ? ",0,1,{x2},{x3},{x4},{x5}" : ",0,1,{x2}") + ",~{memory},~{cc}", true);
        } else {
            instruction = llvm::InlineAsm::get(signature,
                darwin ? "syscall\n\tjnc 1f\n\tnegq %rax\n1:" : "syscall",
                six ? "={rax},={rdx},0,{rdi},{rsi},1,{r10},{r8},{r9},~{rcx},~{r11},~{memory},~{flags}"
                    : "={rax},={rdx},0,{rdi},{rsi},1,~{rcx},~{r11},~{memory},~{flags}", true);
        }
        auto* result = builder.CreateCall(signature, instruction, arguments);
        return builder.CreateExtractValue(result, 0);
    }

    llvm::Value* function_emitter::emit_indexed_iterator(const call_expression& call, type_symbol result) {
        const auto input = call.arguments.front();
        const auto type = file.expression_for(input)->type;
        if (is_array_type(type)) {
            auto* cursor = emit_class(result, call.arguments);
            auto* position = builder.CreateStructGEP(layout_for(result).storage, cursor, layout_for(result).indices[1]);
            builder.CreateAlignedStore(builder.getInt32(0), position, llvm::Align(1));
            return cursor;
        }
        auto* storage = llvm_type(module.getContext(), result, compilation);
        auto* cursor = llvm::Constant::getNullValue(storage);
        llvm::Value* view;
        if (is_fixed_array(type)) {
            auto* span = llvm_type(module.getContext(), compilation.declarations.native_definition(result).fields[0].second, compilation);
            view = builder.CreateInsertValue(llvm::Constant::getNullValue(span), emit_address(input), 0);
            view = builder.CreateInsertValue(view, builder.getIntN(integer_width(usize_type), fixed_length(type)), 1);
        } else view = emit_expression(input);
        return builder.CreateInsertValue(cursor, view, record_element(storage, 0));
    }

    // A synchronous block borrows caller slots. Its entry and the addresses
    // it uses travel together and cannot outlive the enclosing call.
    llvm::Value* function_emitter::emit_block(const call_expression& call, type_symbol callback) {
        const auto item = call.arguments.front();
        const auto body = call.arguments.back();
        const auto id = file.symbol_for(item).value();
        const auto& signature = compilation.declarations.signature(callback);
        auto* input = llvm_type(module.getContext(), signature.parameters.front(), compilation);
        auto* result = llvm_type(module.getContext(), signature.result, compilation);
        auto* ptr = builder.getPtrTy();
        auto* type = llvm::FunctionType::get(result, { ptr, input, ptr }, false);
        auto* entry = llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage, "block.invoke", module);
        function_emitter nested(*entry, compilation, file, globals, assembly);
        nested.builder.SetInsertPoint(llvm::BasicBlock::Create(module.getContext(), "entry", entry));
        nested.exception_output = entry->getArg(2);
        nested.builder.CreateStore(builder.getInt32(0), nested.exception_output);
        nested.allocate_local(id, signature.parameters.front());
        nested.builder.CreateStore(entry->getArg(1), nested.address(id));

        std::set<std::size_t> captures;
        auto capture = [&](std::optional<symbol_id> symbol) {
            if (symbol && symbol->file_index == id.file_index && locals.contains(symbol->index)) captures.insert(symbol->index);
        };
        for (auto i = item.index + 1; i <= body.index; ++i) {
            capture(file.symbol_for({ i }));
            if (auto it = file.source.indirect_calls.find(i); it != file.source.indirect_calls.end()) capture(it->second.binding);
        }
        llvm::IRBuilder<> prologue(&function.getEntryBlock(), function.getEntryBlock().begin());
        auto* environment = prologue.CreateAlloca(ptr, builder.getInt32(captures.size() + 1), "block.environment");
        builder.CreateStore(entry, environment);
        unsigned offset = 1;
        for (auto index : captures) {
            auto* slot = builder.CreateConstGEP1_64(ptr, environment, offset);
            builder.CreateStore(locals.at(index), slot);
            auto* address = nested.builder.CreateConstGEP1_64(ptr, entry->getArg(0), offset++);
            nested.locals.emplace(index, nested.builder.CreateLoad(ptr, address));
        }
        auto* value = nested.emit_expression(body);
        if (result->isVoidTy() && is_reference_type(file.expression_for(body)->converted_type())) nested.release(value);
        nested.release_temporaries();
        nested.release_locals();
        if (result->isVoidTy()) nested.builder.CreateRetVoid();
        else nested.builder.CreateRet(value);
        return environment;
    }

    llvm::Value* function_emitter::callback_address(const call_expression& call, const indirect_call& target) {
        if (target.binding) return load(*target.binding, target.type);
        const auto receiver = call.arguments.front();
        if (!target.field) return emit_expression(receiver);

        const auto& value = *file.expression_for(receiver);
        const auto field = *target.field;
        if (is_class_type(value.type)) {
            bound_operator access{ dot, value.type, target.type };
            access.field_index = field;
            return read_class_field(borrow_handle(receiver), access);
        }
        const bool indirect = is_struct_pointer(value.type);
        if (!indirect && value.category != value_category::lvalue) {
            auto* record = emit_expression(receiver);
            return builder.CreateExtractValue(record, record_element(record->getType(), field));
        }
        const auto owner = indirect ? pointee(value.type) : value.type;
        const auto offset = compilation.declarations.layout_of(owner).offsets.at(field);
        auto* base = indirect ? emit_expression(receiver) : emit_address(receiver);
        auto* slot = builder.CreateConstGEP1_64(builder.getInt8Ty(), base, offset);
        const bool is_volatile = indirect ? points_to_volatile(value.type) : volatile_access(receiver);
        return builder.CreateAlignedLoad(builder.getPtrTy(), slot, llvm::Align(1), is_volatile);
    }

    llvm::Value* function_emitter::emit_indirect(const call_expression& call, const indirect_call& target) {
        // Resolve the callee before evaluating arguments, which can replace a
        // field or global storing the callback. Only load its address once.
        if (target.binding) {
            const auto* param = std::get_if<parameter_symbol>(&compilation[*target.binding].value);
            if (param && param->inline_block) {
                auto* environment = builder.CreateLoad(builder.getPtrTy(), address(*target.binding));
                auto* entry = builder.CreateLoad(builder.getPtrTy(), environment);
                const auto& signature = compilation.declarations.signature(target.type);
                auto* result = llvm_type(module.getContext(), signature.result, compilation);
                auto* input = emit_expression(call.arguments.front());
                auto* type = llvm::FunctionType::get(result, { builder.getPtrTy(), input->getType(), builder.getPtrTy() }, false);
                auto* invocation = builder.CreateCall(type, entry, { environment, input, exception_address() });
                check_exception();
                return invocation;
            }
        }
        auto* callee = callback_address(call, target);
        const auto& signature = compilation.declarations.signature(target.type);
        llvm::SmallVector<llvm::Type*, 4> parameters;
        llvm::SmallVector<llvm::Value*, 4> arguments;
        for (const auto type : signature.parameters) parameters.push_back(llvm_type(module.getContext(), type, compilation));
        for (const auto input : std::span(call.arguments).subspan(target.binding ? 0 : 1))
            arguments.push_back(emit_expression(input));
        auto* missing = llvm::BasicBlock::Create(builder.getContext(), "callback.null", &function);
        auto* invoke = llvm::BasicBlock::Create(builder.getContext(), "callback.invoke", &function);
        builder.CreateCondBr(builder.CreateIsNull(callee), missing, invoke);
        builder.SetInsertPoint(missing);
        builder.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
        builder.CreateUnreachable();
        builder.SetInsertPoint(invoke);
        auto* result = llvm_type(module.getContext(), signature.result, compilation);
        auto* instruction = builder.CreateCall(llvm::FunctionType::get(result, parameters, false), callee, arguments);
        apply_callback_abi(*instruction, signature);
        return instruction;
    }

    llvm::Value* function_emitter::emit_optional_import(node_id node, const call_expression& call) {
        const auto id = *file.symbol_for(node);
        auto* address = builder.CreateCall(import_resolver(module, compilation, id));
        auto* present = llvm::BasicBlock::Create(builder.getContext(), "import.present", &function);
        auto* absent = llvm::BasicBlock::Create(builder.getContext(), "import.absent", &function);
        auto* join = llvm::BasicBlock::Create(builder.getContext(), "import.end", &function);
        builder.CreateCondBr(builder.CreateIsNull(address), absent, present);

        // The absent path skips argument evaluation, including defaults.
        builder.SetInsertPoint(present);
        auto* value = emit_call(node, call, {}, address);
        const auto type = std::get<function_symbol>(compilation[id].value).return_type;
        if (type != type_symbol::void_type)
            value = emit_array(type, 1, [&](std::size_t) { return value; });
        auto* end = builder.GetInsertBlock();
        builder.CreateBr(join);

        builder.SetInsertPoint(absent);
        llvm::Value* empty = nullptr;
        if (type != type_symbol::void_type)
            empty = emit_array(type, 0, [](std::size_t) -> llvm::Value* { return nullptr; });
        builder.CreateBr(join);
        builder.SetInsertPoint(join);
        if (!empty) return nullptr;
        auto* result = builder.CreatePHI(builder.getPtrTy(), 2);
        result->addIncoming(value, end);
        result->addIncoming(empty, absent);
        return result;
    }

    llvm::Value* function_emitter::emit_call(node_id node, const call_expression& call, std::span<llvm::Value* const> inputs, llvm::Value* resolved) {
        if (call.instruction == instruction_kind::native_syscall) {
            llvm::SmallVector<llvm::Value*, 4> words;
            for (auto arg : call.arguments) words.push_back(emit_expression(arg));
            return emit_syscall(builder, module, file.syntax.language, words);
        }
        if (text_instruction(call.instruction)) return emit_text_call(node, call);
        if (call.instruction == instruction_kind::exchange_acquire || call.instruction == instruction_kind::store_release) {
            auto* ptr = emit_expression(call.arguments[0]);
            auto* value = emit_expression(call.arguments[1]);
            if (call.instruction == instruction_kind::exchange_acquire)
                return builder.CreateAtomicRMW(llvm::AtomicRMWInst::Xchg, ptr, value, llvm::Align(4), llvm::AtomicOrdering::Acquire);
            auto* store = builder.CreateAlignedStore(value, ptr, llvm::Align(4));
            store->setAtomic(llvm::AtomicOrdering::Release);
            return nullptr;
        }
        if (call.instruction == instruction_kind::assume) {
            if (!ownership_assumption(file.syntax.tree.nodes, call.arguments.front()))
                builder.CreateAssumption(emit_expression(call.arguments.front()));
            return nullptr;
        }
        if (memory_predicate(call.instruction)) {
            auto* pointer = emit_expression(call.arguments.front());
            auto* amount = emit_expression(call.arguments.back());
            if (call.instruction == instruction_kind::aligned) {
                auto* address = builder.CreatePtrToInt(pointer, amount->getType());
                auto* mask = builder.CreateSub(amount, llvm::ConstantInt::get(amount->getType(), 1));
                return builder.CreateIsNull(builder.CreateAnd(address, mask));
            }
            // The binding pass tracks permissions and element bounds. LLVM
            // can also rely on non-nullness for a nonempty range.
            return builder.CreateOr(builder.CreateIsNull(amount), builder.CreateIsNotNull(pointer));
        }
        if (call.instruction == instruction_kind::assume_bounds) {
            auto* pointer = emit_expression(call.arguments.front());
            emit_expression(call.arguments.back());
            return pointer;
        }
        if (call.instruction == instruction_kind::fastfail) {
            builder.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
            return nullptr;
        }
        const auto id = file.symbol_for(node);
        if (call.instruction == instruction_kind::fence || compilation.is_fence_call(id.value())) {
            emit_thread_fence(call.arguments.front());
            return nullptr;
        }
        auto& target = declare_function(module, compilation, id.value(), file.callee_index(node));
        llvm::SmallVector<llvm::Value*, 4> arguments(call.arguments.size(), nullptr);
        const auto& parameters = compilation.function_syntax(*id).parameters;
        const auto live = pending_references.size();
        for (std::size_t step = 0; step < call.arguments.size(); ++step) {
            const auto i = call.parameter_at(step);
            if (i >= parameters.size()) {
                const auto arg = call.arguments[i];
                const auto type = file.expression_for(arg)->converted_type();
                auto* value = emit_expression(arg);
                if (value->getType()->isIntegerTy() && value->getType()->getIntegerBitWidth() < 32)
                    value = builder.CreateIntCast(value, builder.getInt32Ty(), type != type_symbol::boolean && !is_unsigned_integer(type));
                arguments[i] = value;
                continue;
            }
            if (parameters[i].requires_constant) continue;
            const auto& parameter = std::get<parameter_symbol>(compilation[
                std::get<function_symbol>(compilation[*id].value).parameters[i]].value);
            if (parameter.inline_block) {
                arguments[i] = emit_block(call, parameter.type);
                continue;
            }
            const auto arg = iteration_instruction(call.instruction)
                ? std::get<variable_declaration>(file.syntax.tree[call.arguments.front()].value).initializer : call.arguments[i];
            const auto copy = file.syntax.tree.copied_argument(arg);
            const auto* evaluate = file.syntax.tree.default_call(call, i);
            if (copy) arguments[i] = inputs.empty() ? arguments[*copy] : inputs[*copy];
            else if (parameter.borrowed_handle()) {
                if (evaluate) {
                    arguments[i] = emit_call(arg, *evaluate, arguments);
                    keep_until_expression_end(arguments[i]);
                } else arguments[i] = borrow_handle(arg);
            } else if (parameter.by_address()) {
                const bool materialize = evaluate || (parameter.implicit_borrow
                    ? !file.borrow_in_place(arg)
                    : iteration_instruction(call.instruction) && file.expression_for(arg)->category != value_category::lvalue);
                if (materialize) {
                    auto* value = evaluate ? emit_call(arg, *evaluate, arguments) : emit_expression(arg);
                    llvm::IRBuilder<> entry(&function.getEntryBlock(), function.getEntryBlock().begin());
                    auto* temporary = entry.CreateAlloca(value->getType());
                    builder.CreateStore(value, temporary);
                    arguments[i] = temporary;
                } else arguments[i] = emit_address(arg);
            } else arguments[i] = evaluate ? emit_call(arg, *evaluate, arguments) : emit_expression(arg);
            if (parameter.borrowed_handle()) continue;
            if (parameter.borrow == borrow_kind::none && is_reference_type(file.expression_for(arg)->converted_type())) {
                if (copy) retain(arguments[i]);
                pending_references.push_back(arguments[i]);
            }
        }
        arguments.erase(std::remove(arguments.begin(), arguments.end(), nullptr), arguments.end());
        pending_references.resize(live);
        const bool can_throw = iteration_instruction(call.instruction) || !std::get<function_symbol>(compilation[*id].value).is_noexcept();
        if (can_throw) arguments.push_back(exception_address());
        // The call must agree with the declaration on both convention and integer extension.
        auto* instruction = resolved ? builder.CreateCall(target.getFunctionType(), resolved, arguments) : builder.CreateCall(&target, arguments);
        instruction->setCallingConv(target.getCallingConv());
        instruction->setAttributes(target.getAttributes());
        if (can_throw) check_exception();
        return instruction;
    }

    void function_emitter::check_exception() {
        auto* code = builder.CreateLoad(builder.getInt32Ty(), exception_address());
        auto* success = llvm::BasicBlock::Create(builder.getContext(), "call.ok", &function);
        auto* failure = llvm::BasicBlock::Create(builder.getContext(), "call.failed", &function);
        builder.CreateCondBr(builder.CreateIsNull(code), success, failure);
        builder.SetInsertPoint(failure);
        propagate(code);
        builder.SetInsertPoint(success);
    }

    llvm::Value* function_emitter::emit_assignment(const assignment_expression& assignment, const bound_expression& bound) {
        if (const auto* item = std::get_if<subscript_expression>(&file.syntax.tree[assignment.target].value);
            item && compilation.declarations.vector_element(file.expression_for(item->array)->type) != type_symbol::error)
            return emit_vector_element(*item, bound, &assignment);
        const auto& field = file.expression_for(assignment.target)->operation;
        if (!file.symbol_for(assignment.target) || (field && field->operation == dot &&
            (is_struct_type(field->operand_type) || is_struct_pointer(field->operand_type)))) {
            auto* slot = emit_address(assignment.target);
            const bool device = volatile_access(assignment.target);
            auto* storage = llvm_type(module.getContext(), bound.type, compilation);
            auto* previous = bound.operation ? builder.CreateAlignedLoad(storage, slot, llvm::Align(1), device) : nullptr;
            auto* value = emit_expression(assignment.value);
            if (previous) value = emit_binary(*bound.operation, previous, value);
            builder.CreateAlignedStore(value, slot, llvm::Align(1), device);
            return value;
        }
        const auto id = file.symbol_for(assignment.target).value();
        if (field && field->operation == dot && is_class_type(field->operand_type)) {
            const bool borrowed = stable_handle(id);
            auto* object = builder.CreateLoad(builder.getPtrTy(), address(id));
            if (!borrowed) {
                retain(object);
                pending_references.push_back(object);
            }
            auto* slot = class_field_slot(object, *field);
            auto* type = llvm_type(module.getContext(), bound.type, compilation);
            auto* previous = bound.operation ? builder.CreateAlignedLoad(type, slot, llvm::Align(1)) : nullptr;
            if (previous && is_reference_type(bound.type)) {
                retain(previous);
                pending_references.push_back(previous);
            }
            auto* value = emit_expression(assignment.value);
            if (previous && is_reference_type(bound.type)) pending_references.pop_back();
            if (previous) value = emit_binary(*bound.operation, previous, value);
            if (is_reference_type(bound.type)) {
                release(builder.CreateAlignedLoad(type, slot, llvm::Align(1)));
                retain(value);
            }
            builder.CreateAlignedStore(value, slot, llvm::Align(1));
            if (!borrowed) {
                pending_references.pop_back();
                release(object);
            }
            return value;
        }
        auto* previous = bound.operation ? load(id, bound.type) : nullptr;
        if (previous && is_reference_type(bound.type)) pending_references.push_back(previous);
        auto* value = emit_expression(assignment.value);
        if (previous && is_reference_type(bound.type)) pending_references.pop_back();
        if (previous) value = emit_binary(*bound.operation, previous, value);

        store(id, value);
        if (is_reference_type(bound.type)) retain(value);
        return value;
    }

    llvm::Value* function_emitter::emit_fallback(const binary_expression& binary, llvm::Value* optional) {
        auto* present = llvm::BasicBlock::Create(builder.getContext(), "some", &function);
        auto* absent = llvm::BasicBlock::Create(builder.getContext(), "none", &function);
        auto* join = llvm::BasicBlock::Create(builder.getContext(), "optional.end", &function);
        auto length = module.getOrInsertFunction("std.detail.native.array_length", builder.getInt32Ty(), builder.getPtrTy());
        builder.CreateCondBr(builder.CreateIsNull(builder.CreateCall(length, { optional })), absent, present);
        builder.SetInsertPoint(present);
        const auto item = element_type(file.expression_for(binary.left)->type);
        auto* storage = llvm_type(builder.getContext(), item, compilation);
        auto at = module.getOrInsertFunction("std.detail.native.array_at", builder.getPtrTy(), builder.getPtrTy(), builder.getInt32Ty(), builder.getInt64Ty());
        auto* address = builder.CreateCall(at, { optional, builder.getInt32(0), llvm::ConstantExpr::getSizeOf(storage) });
        auto* value = builder.CreateAlignedLoad(storage, address, llvm::Align(1));
        if (is_reference_type(item)) retain(value);
        release(optional);
        builder.CreateBr(join);
        builder.SetInsertPoint(absent);
        release(optional);
        auto* fallback = emit_expression(binary.right);
        auto* end = builder.GetInsertBlock();
        builder.CreateBr(join);
        builder.SetInsertPoint(join);
        auto* result = builder.CreatePHI(storage, 2);
        result->addIncoming(value, present);
        result->addIncoming(fallback, end);
        return result;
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

    llvm::Value* function_emitter::emit_integer_division(bound_operator operation, llvm::Value* left, llvm::Value* right) {
        if (function.hasFnAttribute("jvav.constant_time")) {
            auto* type = left->getType();
            const auto word = integer_type(type->getIntegerBitWidth(), true);
            auto literal = [&](unsigned value) -> llvm::Value* { return llvm::ConstantInt::get(type, value); };
            auto binary = [&](token_kind op, llvm::Value* a, llvm::Value* b) -> llvm::Value* {
                if (op == greater_equals) {
                    auto* bit = opaque_boolean_word(builder, builder.CreateICmpUGE(a, b));
                    return builder.CreateZExtOrTrunc(bit, type);
                }
                return emit_binary({ op, word, word, word }, a, b);
            };
            return fixed_division(operation, left, right, literal, binary);
        }
        auto* zero = llvm::ConstantInt::get(right->getType(), 0);
        auto* trap = llvm::BasicBlock::Create(builder.getContext(), "division.zero", &function);
        auto* normal = llvm::BasicBlock::Create(builder.getContext(), "division.nonzero", &function);
        builder.CreateCondBr(builder.CreateICmpEQ(right, zero), trap, normal);
        builder.SetInsertPoint(trap);
        builder.CreateCall(module.getOrInsertFunction("llvm.trap", builder.getVoidTy()));
        builder.CreateUnreachable();
        builder.SetInsertPoint(normal);

        const bool remainder = operation.operation == percent;
        if (is_unsigned_integer(operation.operand_type)) {
            return remainder ? builder.CreateURem(left, right) : builder.CreateUDiv(left, right);
        }

        // Both sdiv and srem are undefined at MIN / -1. Replace the
        // divisor before performing either operation, even for constants.
        if (integer_width(operation.operand_type) == 1) return remainder ? zero : left;
        auto* minus_one = builder.CreateICmpEQ(right, llvm::ConstantInt::getAllOnesValue(right->getType()));
        auto* divisor = builder.CreateSelect(minus_one, llvm::ConstantInt::get(right->getType(), 1), right);
        if (remainder) return builder.CreateSRem(left, divisor);
        return builder.CreateSelect(minus_one, builder.CreateNeg(left), builder.CreateSDiv(left, divisor));
    }

    llvm::Value* function_emitter::emit_shift(bound_operator operation, llvm::Value* left, llvm::Value* right) {
        const auto width = integer_width(operation.operand_type);
        const bool signed_count = !is_unsigned_integer(operation.shift_count_type);
        const auto count_width = std::max(32u, integer_width(operation.shift_count_type));
        auto* count = builder.CreateIntCast(right, builder.getIntNTy(count_width), signed_count);
        auto* modulus = llvm::ConstantInt::get(count->getType(), width);
        if (std::has_single_bit(width)) {
            count = builder.CreateAnd(count, width - 1);
        } else if (signed_count) {
            auto* residue = builder.CreateSRem(count, modulus);
            auto* negative = builder.CreateICmpSLT(residue, llvm::ConstantInt::get(count->getType(), 0));
            count = builder.CreateSelect(negative, builder.CreateAdd(residue, modulus), residue);
        } else {
            count = builder.CreateURem(count, modulus);
        }
        count = builder.CreateZExtOrTrunc(count, left->getType());
        if (operation.operation == shift_left) return builder.CreateShl(left, count);
        return is_unsigned_integer(operation.operand_type) ? builder.CreateLShr(left, count) : builder.CreateAShr(left, count);
    }

    llvm::Value* function_emitter::emit_binary(bound_operator operation, llvm::Value* left, llvm::Value* right) {
        if (operation.operation == shift_left || operation.operation == shift_right) return emit_shift(operation, left, right);
        if ((operation.operation == slash || operation.operation == percent) && is_integer(operation.operand_type)) {
            return emit_integer_division(operation, left, right);
        }
        if (is_text(operation.operand_type)) {
            return emit_string_operation(operation.operation, left, right);
        }

        if (is_pointer(operation.operand_type) && (operation.operation == plus || operation.operation == minus)) {
            auto* element = llvm_type(module.getContext(), pointee(operation.operand_type), compilation);
            if (operation.result_type == isize_type)
                return builder.CreateIntCast(builder.CreatePtrDiff(element, left, right), builder.getIntNTy(integer_width(isize_type)), true);
            if (!left->getType()->isPointerTy()) std::swap(left, right);
            auto* offset = builder.CreateIntCast(right, builder.getIntNTy(integer_width(isize_type)), !is_unsigned_integer(operation.shift_count_type));
            if (operation.operation == minus) offset = builder.CreateNeg(offset);
            return builder.CreateGEP(element, left, offset);
        }
        if (is_unsigned_integer(operation.operand_type) || is_pointer(operation.operand_type)) {
            switch (operation.operation) {
                case less: return builder.CreateICmpULT(left, right);
                case less_equals: return builder.CreateICmpULE(left, right);
                case greater: return builder.CreateICmpUGT(left, right);
                case greater_equals: return builder.CreateICmpUGE(left, right);
                default: break;
            }
        }
        const bool real = operation.operand_type == type_symbol::real;
        switch (operation.operation) {
            case plus:  return real ? builder.CreateFAdd(left, right) : builder.CreateAdd(left, right);
            case minus: return real ? builder.CreateFSub(left, right) : builder.CreateSub(left, right);
            case star:
                if (function.hasFnAttribute("jvav.constant_time")) return fixed_product(builder, left, right);
                return real ? builder.CreateFMul(left, right) : builder.CreateMul(left, right);
            case slash: return builder.CreateFDiv(left, right);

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

} // namespace mamba::codegen
