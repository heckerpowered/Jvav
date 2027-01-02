#include "fault_access.h"
#include <native_abi.h>
#include <status_abi.h>
#include "async.h"
#include "class_storage.h"
#include "exception_abi.h"
#include <code_analysis/binding/allocation.h>
#include <code_analysis/assembly.h>
#include <code_analysis/binding/atomics.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/operations.h>
#include <code_analysis/binding/value_sources.h>
#include <code_analysis/parser/syntax_children.h>
#include <code_generation/fixed_division.h>
#include <code_generation/llvm/assembly.h>
#include <code_generation/llvm/debug_info.h>
#include <code_generation/llvm/emitter.h>
#include <code_generation/llvm/escape.h>
#include <code_generation/llvm/reference_elision.h>
#include <code_generation/source_error.h>
#include <messages.h>

#include <llvm/Support/SaveAndRestore.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/TargetParser/Triple.h>

#include <algorithm>
#include <bit>
#include <iterator>
#include <stdexcept>

namespace mamba::codegen {
    using enum token_kind;

    // Explicitly padded record types alternate fields and padding arrays.
    static unsigned record_element(llvm::Type* storage, unsigned field) {
        return llvm::cast<llvm::StructType>(storage)->isPacked() ? 2 * field : field;
    }

    static llvm::Value* extract_field(llvm::IRBuilder<>& builder, llvm::Value* receiver, const bound_operator& op) {
        auto* value = builder.CreateExtractValue(receiver, record_element(receiver->getType(), op.field_index));
        if (op.storage_path) {
            for (const auto& step : *op.storage_path) {
                const auto index = is_fixed_array(step.owner) ? static_cast<unsigned>(step.index) : record_element(value->getType(), step.index);
                value = builder.CreateExtractValue(value, index);
            }
        }
        return value;
    }

    // One extra sign bit represents the union of the int64 and uint64
    // domains. In particular a negative operand never wraps to unsigned.
    static llvm::Value* contract_test(llvm::IRBuilder<>& builder, const runtime_check& test, auto input) {
        auto* wide = builder.getIntNTy(65);
        auto operand = [&](const contract_operand& term) -> llvm::Value* {
            if (const auto* literal = std::get_if<decimal_bound>(&term)) {
                auto* value = llvm::ConstantInt::get(wide, literal->magnitude);
                return literal->negative ? builder.CreateNeg(value) : value;
            }
            const auto [value, type] = input(term);
            return builder.CreateIntCast(value, wide, !is_unsigned_integer(type));
        };
        auto* left = operand(test.left);
        auto* right = operand(test.right);
        switch (test.operation) {
            case less: return builder.CreateICmpSLT(left, right);
            case less_equals: return builder.CreateICmpSLE(left, right);
            case greater: return builder.CreateICmpSGT(left, right);
            case greater_equals: return builder.CreateICmpSGE(left, right);
            case double_equals: return builder.CreateICmpEQ(left, right);
            case bang_equals: return builder.CreateICmpNE(left, right);
            default: throw std::logic_error("invalid precondition comparison");
        }
    }

    void function_emitter::store_initial_value(llvm::Value* value, llvm::Value* destination) {
        // An indirect producer also exposes its result as an SSA value. Only
        // the immediate, nonvolatile read of this exact slot needs no store.
        auto* read = llvm::dyn_cast<llvm::LoadInst>(value);
        if (read && read->isSimple() && read->getPointerOperand() == destination &&
            read->getParent() == builder.GetInsertBlock() && std::next(read->getIterator()) == builder.GetInsertPoint()) return;
        builder.CreateAlignedStore(value, destination, llvm::Align(1));
    }

    void function_emitter::emit_initialization(node_id node, llvm::Value* destination) {
        auto* value = emit_expression(node, destination);
        if (value) store_initial_value(value, destination);
    }

    // A branch either initializes the shared destination or supplies a value
    // for a phi. Publish presence only on the successful edge.
    llvm::Value* function_emitter::emit_branch_result(node_id node, llvm::Value* destination, type_symbol wrap) {
        if (!destination) {
            auto* value = emit_expression(node);
            return wrap == type_symbol::error ? value : optional_some(wrap, value);
        }
        if (wrap != type_symbol::error && inline_optional(wrap)) {
            emit_initialization(node, payload_address(wrap, destination));
            builder.CreateAlignedStore(builder.getTrue(), destination, llvm::Align(1));
        } else emit_initialization(node, destination);
        return nullptr;
    }

    void function_emitter::initialize_member(const native_type& record, std::size_t index, node_id argument, llvm::Value* slot) {
        if (record.reference(index)) store_initial_value(emit_reference(argument), slot);
        else if (compilation.declarations.indirect_result(record.storage_type(index))) emit_initialization(argument, slot);
        else store_initial_value(emit_expression(argument), slot);
    }

    llvm::Value* function_emitter::emit_expression(node_id node, llvm::Value* destination) {
        // Evaluate long left-associative chains without recursing down their
        // left side. A folded subtree is already a complete value.
        llvm::SmallVector<node_id, 8> parents;
        while (std::holds_alternative<std::monostate>(file.expression_for(node)->constant)) {
            const auto* binary = std::get_if<binary_expression>(&file.syntax.tree[node].value);
            const auto& operation = file.expression_for(node)->operation;
            if (binary && binary->operation == coalesce && file.expression_for(node)->type == type_symbol::void_type) {
                emit_discarded_fallback(*binary);
                return nullptr;
            }
            if (!binary || file.expression_for(node)->transfer != value_transfer::none ||
                (operation && (operation->variant_test || is_class_type(operation->operand_type) ||
                    operation->presence_test))) break;
            parents.push_back(node);
            node = binary->left;
        }

        llvm::Value* value;
        const auto& input = *file.expression_for(node);
        auto* final_destination = destination;
        // A wrapping conversion changes the offset, not the lifetime of
        // its payload. Forward the final address through both wrappers.
        if (!parents.empty()) destination = nullptr;
        if (destination && input.conversion != implicit_conversion::identity) {
            auto type = input.converted_type();
            if (input.constructs_wrapper() && inline_optional(type)) {
                destination = payload_address(type, destination);
                type = element_type(type);
            }
            if (input.conversion == implicit_conversion::variant_wrap) {
                const auto index = compilation.declarations.native_definition(input.type).variant_index;
                destination = builder.CreateConstGEP1_64(builder.getInt8Ty(), destination, compilation.declarations.layout_of(type).offsets.at(index));
            } else if (input.conversion != implicit_conversion::optional_wrap || type != input.type) destination = nullptr;
        }
        // A non-relocatable payload must be born at the address kept by
        // the descriptor. A throwing initializer releases just the storage.
        const auto guard = temporary_owners.size();
        llvm::Value* external = nullptr;
        const bool dynamic_copy = input.conversion == implicit_conversion::interface_wrap &&
            input.transfer == value_transfer::copy && compilation.declarations.polymorphic_base(input.type);
        if (!dynamic_copy && input.conversion == implicit_conversion::interface_wrap && compilation.declarations.indirect_result(input.type))
            external = destination = prepare_erased_storage(input.type);
        if (dynamic_copy || input.conversion == implicit_conversion::borrow_erased) value = borrow_reference(node);
        else if (input.transfer != value_transfer::none && input.transfer != value_transfer::copy_payload) value = transfer_value(node, input, destination);
        else if (input.operation && input.operation->variant_test) {
            const auto& binary = std::get<binary_expression>(file.syntax.tree[node].value);
            if (compilation.declarations.is_variant(input.operation->operand_type)) value = builder.getTrue();
            else {
                auto* address = emit_reference(binary.left);
                auto* tag = builder.CreateAlignedLoad(builder.getInt32Ty(), address, llvm::Align(1));
                value = builder.CreateICmpEQ(tag, builder.getInt32(input.operation->field_index));
            }
        } else if (const auto* binary = std::get_if<binary_expression>(&file.syntax.tree[node].value);
            binary && input.operation && is_class_type(input.operation->operand_type)) {
            auto* left = borrow_handle(binary->left);
            auto* right = borrow_handle(binary->right);
            value = builder.CreateICmpEQ(left, right);
            if (binary->operation != double_equals) value = builder.CreateNot(value);
        } else if (const auto* comparison = std::get_if<binary_expression>(&file.syntax.tree[node].value);
            comparison && input.operation && input.operation->presence_test) {
            const auto operand = file.expression_for(comparison->left)->type == type_symbol::null_pointer ? comparison->right : comparison->left;
            value = emit_presence_test(operand, input.operation->operand_type);
            if (comparison->operation == double_equals) value = builder.CreateNot(value);
        } else if (input.narrowed_from != type_symbol::error) {
            auto original = input;
            original.type = input.narrowed_from;
            original.narrowed_from = type_symbol::error;
            original.constant = {};
            original.conversion = implicit_conversion::identity;
            value = emit_value(node, original);
        } else value = emit_value(node, input, destination);
        while (true) {
            const auto& bound = *file.expression_for(node);
            if (bound.noreturn && bound.converted_type() != type_symbol::void_type)
                value = llvm::PoisonValue::get(llvm_type(module.getContext(), bound.converted_type(), compilation));
            if (bound.narrowed_from != type_symbol::error && bound.transfer == value_transfer::none) {
                if (bound.throws_empty) check_presence(bound.narrowed_from, value, false, node);
                value = optional_payload(bound.narrowed_from, value);
            }
            for (const auto& test : file.source.checks_for(node)) {
                if (!test.range()) continue;
                auto* valid = contract_test(builder, test, [&](const auto&) { return std::pair{value, bound.type}; });
                require_value(valid, test.failure, node);
            }
            if (bound.conversion == implicit_conversion::interface_wrap || bound.conversion == implicit_conversion::borrow_erased) {
                if (external) temporary_owners.erase(temporary_owners.begin() + guard);
                value = dynamic_copy && &bound == &input ? copy_polymorphic(bound.type, value, bound.converted_type()) :
                    erase_value(bound, value, external);
                external = nullptr;
            } else if (bound.conversion == implicit_conversion::variant_wrap) {
                const auto type = bound.converted_type();
                value = wrap_variant(is_optional(type) ? element_type(type) : type, bound.type, value);
                if (is_optional(type)) value = optional_some(type, value);
            } else if (bound.conversion == implicit_conversion::optional_wrap) {
                const auto type = bound.converted_type();
                if (parents.empty() && destination && inline_optional(type) && &bound == &input) {
                    // The tag is published only after the payload constructor succeeds.
                    store_initial_value(value, destination);
                    builder.CreateAlignedStore(builder.getTrue(), final_destination, llvm::Align(1));
                    value = builder.CreateAlignedLoad(llvm_type(builder.getContext(), type, compilation), final_destination, llvm::Align(1));
                } else value = optional_some(type, value);
            } else if (bound.conversion == implicit_conversion::borrow_text) {
                if (value->getType()->isPointerTy()) {
                    keep_until_expression_end(value);
                    value = as_text_view(value);
                }
            } else if (bound.conversion == implicit_conversion::float_to_double) {
                value = builder.CreateFPExt(value, builder.getDoubleTy());
            } else if (bound.conversion == implicit_conversion::integer_to_double || bound.conversion == implicit_conversion::integer_to_float) {
                auto* target = llvm_type(builder.getContext(), bound.converted_type(), compilation);
                value = is_unsigned_integer(bound.type) ? builder.CreateUIToFP(value, target) : builder.CreateSIToFP(value, target);
            } else if (bound.conversion == implicit_conversion::integer_width_change) {
                const auto width = integer_width(bound.converted_type());
                value = builder.CreateIntCast(value, builder.getIntNTy(width), !is_unsigned_integer(bound.type));
            }
            if (parents.empty()) return value;

            node = parents.pop_back_val();
            const auto& binary = std::get<binary_expression>(file.syntax.tree[node].value);
            if (binary.operation == coalesce) {
                // Only the outermost fallback produces the requested result.
                // A nested left operand still needs its own optional storage.
                const auto& result = *file.expression_for(node);
                const bool direct = final_destination && parents.empty() && result.conversion == implicit_conversion::identity &&
                    result.narrowed_from == type_symbol::error && compilation.declarations.indirect_result(result.type);
                value = emit_fallback(binary, value, direct ? final_destination : nullptr);
            } else if (binary.operation == double_ampersand || binary.operation == double_pipe) {
                value = emit_short_circuit(binary, value);
            } else {
                const bool owns_left = owns_handle(file.expression_for(binary.left)->converted_type());
                if (owns_left) hold_operand(value);
                auto* right = current_input && current_input->value && current_input->node.index == binary.right.index
                    ? take_input(*current_input) : emit_expression(binary.right);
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
        if (protects_faults()) raise_fault(file.source.fault_accesses->out_of_range);
        else {
            builder.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
            builder.CreateUnreachable();
        }
        builder.SetInsertPoint(success);
    }

    // A binding owns its object until scope exit unless it can be rebound.
    // For a mutable source, keep the selected object alive across replacements.
    llvm::Value* function_emitter::borrow_object_address(node_id node) {
        while (const auto* group = std::get_if<parenthesized_expression>(&file.syntax.tree[node].value))
            node = group->expression;
        const auto id = file.symbol_for(node);
        auto* owner = borrow_handle(node);
        if (!id || !std::holds_alternative<name_expression>(file.syntax.tree[node].value) || !stable_handle(*id))
            keep_borrowed_owner(owner);
        return owner;
    }

    void function_emitter::keep_borrowed_owner(llvm::Value* owner) {
        if (!object_borrows) {
            llvm::IRBuilder<> entry(&function.getEntryBlock(), function.getEntryBlock().begin());
            object_borrows = entry.CreateAlloca(builder.getPtrTy(), nullptr, "object.borrows");
            entry.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), object_borrows);
        }
        auto* head = builder.CreateLoad(builder.getPtrTy(), object_borrows);
        builder.CreateStore(emit_allocation("borrow_object", { head, owner }), object_borrows);
    }

    // A returned span may refer to an array directly or through an owning object.
    void function_emitter::keep_span_owner(node_id input, type_symbol type, type_symbol result, llvm::Value* value, bool by_address) {
        if ((!is_array_type(type) && !is_class_type(type)) || !detail::span_view(compilation.declarations, result)) return;
        const auto binding = detail::span_storage_owner(compilation, file, input);
        if (binding && stable_handle(*binding)) return;
        keep_borrowed_owner(by_address ? builder.CreateAlignedLoad(builder.getPtrTy(), value, llvm::Align(1)) : value);
    }

    llvm::Value* function_emitter::emit_reference(node_id node) {
        const auto& value = *file.expression_for(node);
        if (value.constructs_wrapper()) {
            const auto type = value.converted_type();
            auto* slot = storage(type);
            auto* wrapped = emit_expression(node, slot);
            // A view of an existing enum case does not take ownership of its payload.
            if (!is_optional(type) && value.designates_storage() && value.transfer == value_transfer::none) {
                store_initial_value(wrapped, slot);
                return slot;
            }
            return keep_temporary(type, wrapped, slot);
        }
        if (value.conversion == implicit_conversion::borrow_erased) {
            auto* slot = storage(value.converted_type());
            builder.CreateStore(emit_expression(node), slot);
            return slot;
        }
        return borrow_reference(node);
    }

    llvm::Value* function_emitter::borrow_reference(node_id node) {
        const auto& syntax = file.syntax.tree[node].value;
        if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return emit_reference(group->expression);
        const auto& bound = *file.expression_for(node);
        if ((bound.narrowed_from != type_symbol::error || (bound.operation && bound.operation->operation == dot)) &&
            bound.category == value_category::lvalue && std::holds_alternative<name_expression>(syntax))
            return emit_address(node);
        if (std::holds_alternative<name_expression>(syntax)) {
            const auto id = file.symbol_for(node);
            if (id && (locals.contains(id->index) || globals.contains(id->index))) return address(*id);
            const auto& value = *file.expression_for(node);
            return keep_temporary(value.type, emit_value(node, value));
        }
        const auto& value = *file.expression_for(node);
        if (value.reference_result) return emit_call(node, std::get<call_expression>(syntax));
        if (value.operation && value.operation->bit_projection()) return keep_temporary(value.type, emit_value(node, value));
        if (!std::holds_alternative<literal_expression>(syntax) &&
            (value.designates_storage() || (value.operation && (value.operation->operation == unwrap || value.operation->operation == safe_unwrap))))
            return emit_address(node);
        auto* slot = compilation.declarations.indirect_result(value.type) ? storage(value.type) : nullptr;
        auto* initial = value.conversion == implicit_conversion::borrow_erased ? emit_value(node, value, slot) : emit_expression(node, slot);
        return keep_temporary(value.type, initial, slot);
    }

    // Block emission order need not be dominance order. A slot lets the
    // optimizer promote this single computed base even across loop edges.
    llvm::Value* function_emitter::pointer_origin_slot(std::size_t index) {
        auto& slot = pointer_origins[index];
        if (!slot) {
            llvm::IRBuilder<> entry(&function.getEntryBlock(), function.getEntryBlock().begin());
            slot = entry.CreateAlloca(builder.getPtrTy(), nullptr, "range.begin");
        }
        return slot;
    }

    llvm::Value* function_emitter::emit_address(node_id node, bool borrow) {
        const auto& syntax = file.syntax.tree[node].value;
        if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return emit_address(group->expression, borrow);
        const auto& field = *file.expression_for(node);
        if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) {
            llvm::Value* slot = nullptr;
            auto* result = emit_assignment(node, *assignment, field, &slot);
            if (owns_handle(field.type)) release(result);
            return slot;
        }
        // An optional projection refers to its active payload. Materializing
        // another owner from the bits would destroy the same value twice.
        if (field.operation && (field.operation->operation == unwrap || field.operation->operation == safe_unwrap)) {
            const auto type = field.operation->operand_type;
            auto* slot = emit_reference(std::get<unary_expression>(syntax).operand);
            auto* storage = llvm_type(builder.getContext(), type, compilation);
            if (field.throws_empty || field.operation->operation == safe_unwrap)
                check_presence(type, builder.CreateAlignedLoad(storage, slot, llvm::Align(1)), field.operation->operation == safe_unwrap, node);
            return payload_address(type, slot);
        }
        if (field.narrowed_from != type_symbol::error && std::holds_alternative<name_expression>(syntax)) {
            auto* slot = address(*file.symbol_for(node));
            const auto type = field.narrowed_from;
            auto* storage = llvm_type(builder.getContext(), type, compilation);
            if (field.throws_empty) check_presence(type, builder.CreateAlignedLoad(storage, slot, llvm::Align(1)), false, node);
            return payload_address(type, slot);
        }
        // A value transfer needs the original referent, before any surrounding
        // conversion constructs a new object in the destination.
        if (field.reference_result) return borrow_reference(node);
        if (field.operation && field.operation->operation == plus && is_struct_type(field.type))
            return emit_reference(std::get<unary_expression>(syntax).operand);
        if (field.operation && field.operation->operation == dot && is_class_type(field.operation->operand_type)) {
            const auto* member = std::get_if<unary_expression>(&syntax);
            if (member) return class_field_slot(borrow_object_address(member->operand), *field.operation);
            // A qualified name binds directly to its receiver. Pin the
            // containing object, even when the field itself is a handle.
            const auto id = file.symbol_for(node).value();
            auto* owner = builder.CreateLoad(builder.getPtrTy(), address(id));
            if (!stable_handle(id)) keep_borrowed_owner(owner);
            return class_field_slot(owner, *field.operation);
        }
        if (field.operation && field.operation->operation == dot) {
            const auto& op = *field.operation;
            const bool indirect = is_struct_pointer(op.operand_type);
            const auto record = indirect ? pointee(op.operand_type) : op.operand_type;
            if (is_struct_type(record)) {
                llvm::Value* base;
                if (const auto* member = std::get_if<unary_expression>(&syntax))
                    base = indirect ? emit_expression(member->operand) : emit_reference(member->operand);
                else {
                    const auto id = file.symbol_for(node).value();
                    base = indirect ? load(id, op.operand_type) : address(id);
                }
                auto offset = compilation.declarations.layout_of(record).offsets.at(op.field_index);
                if (op.storage_path) offset += compilation.declarations.storage_offset(*op.storage_path);
                auto* slot = builder.CreateConstGEP1_64(builder.getInt8Ty(), base, offset);
                if (compilation.declarations.native_definition(record).reference(op.field_index) && !field.initializes_field())
                    return builder.CreateAlignedLoad(builder.getPtrTy(), slot, llvm::Align(1));
                return slot;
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
            if (is_array_type(base)) {
                auto* array = borrow_handle(item->array);
                if (borrow) {
                    const auto binding = file.symbol_for(item->array);
                    if (!binding || !std::holds_alternative<name_expression>(file.syntax.tree[item->array].value) || !stable_handle(*binding))
                        keep_borrowed_owner(array);
                }
                auto* index = emit_expression(item->index);
                if (protects_faults()) check_array_bounds(array, index);
                auto* storage = llvm_type(module.getContext(), field.type, compilation);
                auto at = module.getOrInsertFunction(native_abi::array_at, builder.getPtrTy(), builder.getPtrTy(), builder.getInt32Ty(), builder.getInt64Ty());
                if (file.evaluated.pointer_origins.contains(node.index)) builder.CreateStore(array, pointer_origin_slot(node.index));
                return builder.CreateCall(at, { array, index, llvm::ConstantExpr::getSizeOf(storage) });
            }
            auto* ptr = is_fixed_array(base) ? emit_reference(item->array) : emit_expression(item->array);
            if (file.evaluated.pointer_origins.contains(node.index)) builder.CreateStore(ptr, pointer_origin_slot(node.index));
            auto* index = emit_expression(item->index);
            if (compilation.declarations.span_pointer(base) != type_symbol::error) {
                if (!file.evaluated.proven_span_indices.contains(node.index))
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
    static llvm::Value* opaque_word(llvm::IRBuilder<>& builder, llvm::Value* value) {
        auto* word = value->getType();
        auto* signature = llvm::FunctionType::get(word, { word }, false);
        auto* barrier = llvm::InlineAsm::get(signature, "", "=r,0", true);
        return builder.CreateCall(signature, barrier, { value });
    }

    static llvm::Value* opaque_boolean_word(llvm::IRBuilder<>& builder, llvm::Value* bit) {
        return opaque_word(builder, builder.CreateZExt(bit, builder.getInt32Ty()));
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
        // Only skip bits known at compile time. In particular a widened
        // 32-bit limb needs just 32 terms even for a 64-bit product.
        auto bits = [](llvm::Value* value) {
            if (auto* literal = llvm::dyn_cast<llvm::ConstantInt>(value)) return literal->getValue().getActiveBits();
            if (auto* ext = llvm::dyn_cast<llvm::ZExtInst>(value)) return ext->getSrcTy()->getIntegerBitWidth();
            if (auto* op = llvm::dyn_cast<llvm::BinaryOperator>(value); op && op->getOpcode() == llvm::Instruction::And) {
                for (auto& operand : op->operands()) {
                    if (auto* mask = llvm::dyn_cast<llvm::ConstantInt>(operand.get())) return mask->getValue().getActiveBits();
                }
            }
            return value->getType()->getIntegerBitWidth();
        };
        if (llvm::isa<llvm::ConstantInt>(a) || (!llvm::isa<llvm::ConstantInt>(b) && bits(a) < bits(b))) std::swap(a, b);
        const auto count = bits(b);
        for (unsigned i = 0; i < count; ++i) {
            if (auto* literal = llvm::dyn_cast<llvm::ConstantInt>(b)) {
                if (literal->getValue()[i]) result = builder.CreateAdd(result, builder.CreateShl(a, i));
                continue;
            }
            auto* bit = builder.CreateTrunc(builder.CreateLShr(b, i), builder.getInt1Ty());
            // Hide the full mask, so a signed bit-field extract can produce
            // it directly. Mask first to allow a shifted add on AArch64.
            auto* word = type->isIntegerTy(64) ? builder.getInt64Ty() : builder.getInt32Ty();
            auto* mask = opaque_word(builder, builder.CreateSExt(bit, word));
            auto* term = builder.CreateShl(builder.CreateAnd(a, builder.CreateSExtOrTrunc(mask, type)), i);
            result = builder.CreateAdd(result, term);
        }
        return result;
    }

    // Only the source-level address is eligible for recovery. The leaf table
    // distinguishes its access from the compiler-owned temporary on the stack.
    llvm::Value* function_emitter::emit_fault_access(node_id node, llvm::Value* address, type_symbol type, llvm::Value* input) {
        const auto& faults = *file.source.fault_accesses;
        auto* representation = llvm_type(builder.getContext(), type, compilation);
        const auto* assignment = std::get_if<assignment_expression>(&file.syntax.tree[node].value);
        // Preserve a volatile access as one instruction of its original
        // width. A byte-copy leaf could change observable device operations.
        if (volatile_access(assignment ? assignment->target : node)) {
            if (!input) return protect_native(builder.CreateAlignedLoad(representation, address, llvm::Align(1), true));
            protect_native(builder.CreateAlignedStore(input, address, llvm::Align(1), true));
            return input;
        }
        auto* slot = storage(type);
        auto* word = builder.getIntNTy(integer_width(usize_type));
        auto* size = llvm::ConstantInt::get(word, module.getDataLayout().getTypeStoreSize(representation).getFixedValue());
        if (input) builder.CreateAlignedStore(input, slot, llvm::Align(1));
        auto transfer = module.getOrInsertFunction(input ? ".jvav.fault.write" : ".jvav.fault.read", word,
                                                   builder.getPtrTy(), builder.getPtrTy(), word);
        auto* status = builder.CreateCall(transfer, {input ? address : slot, input ? slot : address, size});
        auto* success = llvm::BasicBlock::Create(builder.getContext(), "access.ok", &function);
        auto* failure = llvm::BasicBlock::Create(builder.getContext(), "access.failed", &function);
        builder.CreateCondBr(builder.CreateIsNull(status), success, failure);
        builder.SetInsertPoint(failure);
        auto code = [&](exception_value value) { return builder.getInt32(exception_code(compilation, value)); };
        auto* unavailable = builder.CreateICmpEQ(status, llvm::ConstantInt::getAllOnesValue(word));
        llvm::Value* identity = code(faults.page);
        llvm::Value* cause = status;
        const llvm::Triple target(module.getTargetTriple());
        if (uses_kernel_faults(target)) {
            identity = builder.CreateCall(native_fault_decoder(module, compilation, faults), {builder.CreateTrunc(status, builder.getInt32Ty())});
            cause = llvm::ConstantInt::get(word, 0);
        } else if (target.isOSWindows()) {
            // An access violation is returned untagged. An underlying I/O
            // status with the same bits remains an in-page error.
            auto* access = builder.CreateICmpEQ(status, llvm::ConstantInt::get(word, 0xc0000005));
            identity = builder.CreateSelect(access, code(faults.violation), identity);
            cause = builder.CreateOr(status, llvm::ConstantInt::get(word, std::uint64_t{jvav::host::windows_fault.marker()} << 32));
        } else if (word->getBitWidth() == 64) {
            auto* segv = builder.CreateICmpEQ(builder.CreateLShr(status, 32), builder.getInt64(jvav::host::segmentation_fault.marker()));
            auto* missing = builder.CreateICmpEQ(builder.CreateTrunc(status, builder.getInt32Ty()), builder.getInt32(1));
            identity = builder.CreateSelect(segv, builder.CreateSelect(missing, code(faults.unmapped), code(faults.protection)), identity);
        }
        identity = builder.CreateSelect(unavailable, code(faults.unavailable), identity);
        if (debug) identity = debug->check_failure(builder, identity, faults.page.type, file.syntax.tree[node].span);
        propagate(identity, builder.CreateSelect(unavailable, llvm::ConstantInt::get(word, 0), cause), true);
        builder.SetInsertPoint(success);
        if (input) return input;
        return builder.CreateAlignedLoad(representation, slot, llvm::Align(1));
    }

    llvm::Value* function_emitter::emit_value(node_id node, const bound_expression& bound, llvm::Value* destination) {
        const auto& syntax = file.syntax.tree[node].value;
        if (bound.operation && bound.operation->operation == dot && bound.operation->bit_projection() &&
            std::holds_alternative<std::monostate>(bound.constant)) {
            // Use the ordinary field path for class handles, packed records,
            // pointers, and temporaries. Only the extracted value is narrower.
            auto raw = bound;
            raw.type = raw.operation->result_type = raw.operation->bit_storage;
            raw.operation->bit_storage = type_symbol::error;
            auto* bits = emit_value(node, raw, nullptr);
            return builder.CreateZExtOrTrunc(builder.CreateLShr(bits, bound.operation->bit_offset), llvm_type(module.getContext(), bound.type, compilation));
        }
        if (file.source.protects_access(node, fault_output != nullptr) && !std::holds_alternative<assignment_expression>(syntax))
            return emit_fault_access(node, emit_address(node), bound.type);
        if (bound.reference_result) {
            // Load the original slot before wrapping the value. emit_reference
            // would materialize the converted optional by evaluating this node again.
            auto* value = load_owned_slot(borrow_reference(node), bound.type);
            if (current_index && current_index->getter.index == node.index) current_index->previous = value;
            return value;
        }
        if (bound.variant_index)
            return llvm::Constant::getNullValue(llvm_type(builder.getContext(), bound.type, compilation));
        if (const auto address = file.source.function_addresses.find(node.index); address != file.source.function_addresses.end())
            return &declare_function(module, compilation, address->second, 0);
        if (std::holds_alternative<null_expression>(syntax))
            return is_optional(bound.type) ? optional_none(bound.type) : llvm::ConstantPointerNull::get(builder.getPtrTy());
        if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
            const auto owner = file.expression_for(item->array)->type;
            if (native_memory(owner)) return load_owned_slot(emit_address(node), bound.type, volatile_access(node));
        }
        if (const auto* array = std::get_if<array_expression>(&syntax)) {
            if (is_fixed_array(bound.type)) {
                if (compilation.declarations.indirect_result(bound.type)) {
                    auto* slot = destination ? destination : storage(bound.type);
                    initialize_fixed_array(bound.type, slot, *array);
                    return builder.CreateAlignedLoad(llvm_type(module.getContext(), bound.type, compilation), slot, llvm::Align(1));
                }
                llvm::Value* result = llvm::Constant::getNullValue(llvm_type(module.getContext(), bound.type, compilation));
                for (unsigned i = 0; i < array->elements.size(); ++i)
                    result = builder.CreateInsertValue(result, emit_expression(array->elements[i]), i);
                return result;
            }
            return emit_array(element_type(bound.type), array->elements.size(), [&](std::size_t i, auto* slot) { return emit_expression(array->elements[i], slot); });
        }
        if (has_array_storage(bound.type) && std::holds_alternative<name_expression>(syntax)) {
            const auto id = file.symbol_for(node).value();
            if (locals.contains(id.index) || globals.contains(id.index)) return load(id, bound.type);
        }
        if (!std::holds_alternative<std::monostate>(bound.constant)) {
            const auto type = bound.conversion == implicit_conversion::borrow_text ? bound.converted_type() : bound.type;
            array_values emitted;
            return emit_constant(bound.constant, type, emitted);
        }
        if (std::holds_alternative<caught_value>(syntax)) {
            auto* code = builder.CreateLoad(builder.getInt32Ty(), exception_address());
            if (bound.type == type_symbol::exception_type) {
                auto* status = builder.CreateLoad(status_type(builder.getContext()), exception_address());
                return exception_value_for(code, builder.CreateExtractValue(status, 1));
            }
            return builder.CreateSub(code, builder.getInt32(compilation.declarations.definition(bound.type).first_exception));
        }
        if (const auto* control = std::get_if<control_expression>(&syntax)) return emit_control(node, *control, bound, destination);
        if (const auto* attempt = std::get_if<try_expression>(&syntax)) return emit_try(*attempt, bound.type, destination);
        if (const auto* selection = std::get_if<match_statement>(&syntax)) return emit_match(*selection, bound.type, destination);
        if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
            if (is_text(file.expression_for(item->array)->type)) return emit_text_unit(*item);
            return emit_subscript(*item, bound.type);
        }
        if (bound.operation && bound.operation->operation == dot &&
            (is_struct_pointer(bound.operation->operand_type) ||
             (is_struct_type(bound.operation->operand_type) && (bound.category == value_category::lvalue ||
                 compilation.declarations.indirect_result(bound.operation->operand_type) || compilation.declarations.contains_reference(bound.operation->operand_type))))) {
            return load_owned_slot(emit_address(node), bound.type, volatile_access(node));
        }
        // A string view can refer to an immutable field with its receiver.
        // Mutable slots still need an owned snapshot across later arguments.
        auto read_field = [&](llvm::Value* object, bool stable_receiver) -> llvm::Value* {
            const auto& field = *bound.operation;
            if (stable_receiver && bound.conversion == implicit_conversion::borrow_text && !field.storage_path &&
                compilation.declarations.native_definition(field.operand_type).access.at(field.field_index) == field_access::val) {
                auto* value = builder.CreateAlignedLoad(builder.getPtrTy(), class_field_slot(object, field), llvm::Align(1));
                return as_text_view(value);
            }
            return read_class_field(object, field);
        };
        if (std::holds_alternative<qualified_name_expression>(syntax)) {
            const auto id = file.symbol_for(node).value();
            if (is_class_type(bound.operation->operand_type)) {
                auto* object = builder.CreateLoad(builder.getPtrTy(), address(id));
                // A qualified name reads its receiver directly. If a later
                // argument can replace it, pin the storage behind the span.
                // Other field reads go through borrow_handle, which already
                // keeps the selected receiver alive for the full expression.
                const bool stable = stable_handle(id);
                if (!stable && compilation.declarations.borrows_region(bound.operation->operand_type, bound.operation->result_type)) {
                    retain(object);
                    keep_until_expression_end(object);
                }
                return read_field(object, stable);
            }
            auto* receiver = load(id, bound.operation->operand_type);
            if (is_optional(bound.operation->operand_type)) return optional_present(bound.operation->operand_type, receiver, true);
            if (is_struct_type(bound.operation->operand_type))
                return extract_field(builder, receiver, *bound.operation);
            return emit_length(receiver);
        }
        if (std::holds_alternative<name_expression>(syntax)) {
            const auto id = file.symbol_for(node).value();
            if (bound.conversion == implicit_conversion::borrow_text) {
                // A mutable global may be replaced by a nested call. In that
                // case use the loaded value as a temporary snapshot.
                const auto* var = std::get_if<variable_symbol>(&compilation[id].value);
                if (!globals.contains(id.index) || (var && var->read_only))
                    return as_text_view(builder.CreateLoad(builder.getPtrTy(), address(id)));
            }
            return load(id, bound.type);
        }
        if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return emit_expression(group->expression, destination);
        if (const auto* call = std::get_if<call_expression>(&syntax)) {
            if (call->base_copy) {
                auto* source = emit_reference(call->arguments.front());
                auto* result = destination ? destination : storage(bound.type);
                transfer(bound.type, source, result, value_transfer::copy);
                return builder.CreateLoad(llvm_type(builder.getContext(), bound.type, compilation), result);
            }
            if (call->copy_construction) return emit_expression(call->arguments.front(), destination);
            if (call->optional_import) return emit_optional_import(node, *call, destination);
            if (const auto target = file.source.indirect_calls.find(node.index); target != file.source.indirect_calls.end())
                return emit_indirect(*call, target->second, destination);

            if (call->instruction == instruction_kind::array_construct) {
                auto* count = emit_expression(call->arguments.front());
                auto* size = builder.getIntNTy(integer_width(usize_type));
                if (file.expression_for(call->arguments.front())->converted_type() == type_symbol::integer) {
                    check_span_bounds(builder.CreateICmpSGE(count, builder.getInt32(0)));
                    count = builder.CreateZExtOrTrunc(count, size);
                }
                auto* storage = llvm_type(builder.getContext(), element_type(bound.type), compilation);
                auto* stride = builder.CreateZExtOrTrunc(llvm::ConstantExpr::getSizeOf(storage), size);
                return emit_allocation("new_zeroed_array", { count, stride });
            }
            if (iteration_instruction(call->instruction)) return emit_call(node, *call);
            if (bound.distinct_construction) return emit_expression(call->arguments.front());
            if (compilation.declarations.erased(bound.type) && !file.symbol_for(node))
                return emit_expression(call->arguments.front());
            if (is_class_type(bound.type) && !file.symbol_for(node)) {
                // A synthesized field constructor returns the assembly expression
                // directly, without a local 'this'. It must still initialize
                // the base subobject supplied by a derived constructor.
                if (call->assemble_fields && class_destination && !constructing) constructing_type = bound.type;
                auto* prepared = call->assemble_fields && function.hasFnAttribute("jvav.field_destination") ? class_destination : nullptr;
                return emit_class(bound.type, call->arguments, call->evaluation_order, !call->uninitialized, prepared);
            }
            if (is_struct_type(bound.type) && !file.symbol_for(node)) {
                // Explicit padding is part of the stored value. Initialize it
                // along with the fields when constructing a record from scratch.
                llvm::Value* value = llvm::Constant::getNullValue(llvm_type(module.getContext(), bound.type, compilation));
                if (call->instruction == instruction_kind::text_as_bytes) {
                    auto* view = as_text_view(emit_expression(call->arguments.front()));
                    value = builder.CreateInsertValue(value, builder.CreateExtractValue(view, 0), record_element(value->getType(), 0));
                    return builder.CreateInsertValue(value, builder.CreateExtractValue(view, 1), record_element(value->getType(), 1));
                }
                if (call->instruction == instruction_kind::span_array) {
                    const auto array = call->arguments.front();
                    if (is_array_type(file.expression_for(array)->type)) {
                        auto* owner = borrow_object_address(array);
                        auto* ptr = builder.getPtrTy();
                        auto* data = builder.CreateCall(module.getOrInsertFunction(native_abi::payload, ptr, ptr), { owner });
                        if (element_type(file.expression_for(array)->type) == type_symbol::byte_type)
                            data->setMetadata("jvav.byte_span", llvm::MDNode::get(builder.getContext(), {}));
                        auto* size = builder.getIntNTy(integer_width(usize_type));
                        auto* count = builder.CreateCall(module.getOrInsertFunction(native_abi::array_size, size, ptr), { owner });
                        return builder.CreateInsertValue(builder.CreateInsertValue(value, data, 0), count, 1);
                    }
                    const auto count = fixed_length(file.expression_for(array)->type);
                    value = builder.CreateInsertValue(value, emit_address(array), 0);
                    return builder.CreateInsertValue(value, builder.getIntN(integer_width(usize_type), count), 1);
                }
                const auto& record = compilation.declarations.native_definition(bound.type);
                const auto prefix = record.base != type_symbol::error || record.polymorphic;
                const bool direct = destination && compilation.declarations.indirect_result(bound.type);
                const auto layout = direct ? compilation.declarations.layout_of(bound.type) : storage_layout{};
                // Preserve primary fields already constructed by the caller.
                const bool prepared = call->uninitialized && call->assemble_fields && function.hasFnAttribute("jvav.field_destination");
                if (direct && !prepared) store_initial_value(value, destination);
                std::vector<std::size_t> guards;
                for (std::size_t step = 0; step < call->arguments.size(); ++step) {
                    const auto i = call->parameter_at(step);
                    const auto field = record.storage_type(i);
                    if (direct) {
                        const auto offset = layout.offsets.at(i);
                        auto* slot = builder.CreateConstGEP1_64(builder.getInt8Ty(), destination, offset);
                        initialize_member(record, i, call->arguments[i], slot);
                        if (compilation.declarations.needs_drop(field)) {
                            guards.push_back(temporary_owners.size());
                            temporary_owners.push_back({ field, slot });
                        }
                        continue;
                    }
                    auto* member = record.reference(i) ? emit_reference(call->arguments[i]) : emit_expression(call->arguments[i]);
                    if (compilation.declarations.needs_drop(field)) {
                        guards.push_back(temporary_owners.size());
                        keep_temporary(field, member);
                    }
                    value = builder.CreateInsertValue(value, member, record_element(value->getType(), i + prefix));
                }
                for (auto index : std::views::reverse(guards)) temporary_owners.erase(temporary_owners.begin() + index);
                if (direct || record.polymorphic || (!call->uninitialized && compilation.declarations.initialization_order(bound.type).bytes())) {
                    auto* object = destination ? destination : storage(bound.type);
                    if (!direct) store_initial_value(value, object);
                    set_dispatch(bound.type, object);
                    if (!call->uninitialized) store_default_order(bound.type, object);
                    value = builder.CreateAlignedLoad(value->getType(), object, llvm::Align(1));
                }
                return value;
            }
            return emit_call(node, *call, {}, nullptr, nullptr, destination);
        }
        if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) return emit_assignment(node, *assignment, bound);
        if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
            if (unary->operation == yield_pause || unary->operation == yield_value) {
                auto* value = unary->operation == yield_value ? emit_expression(unary->operand, yield_slot) : nullptr;
                if (yield_slot && value) {
                    builder.CreateStore(value, yield_slot);
                    value = nullptr;
                }
                auto* signature = value ? llvm::FunctionType::get(builder.getInt1Ty(), {value->getType()}, false) : llvm::FunctionType::get(builder.getInt1Ty(), false);
                auto* marker = llvm::Function::Create(signature, llvm::GlobalValue::ExternalLinkage, ".jvav.yield", module);
                auto* closing = value ? builder.CreateCall(marker, {value}) : builder.CreateCall(marker);
                auto* cleanup = llvm::BasicBlock::Create(builder.getContext(), "yield.close", &function);
                auto* resume = llvm::BasicBlock::Create(builder.getContext(), "yield.resume", &function);
                builder.CreateCondBr(closing, cleanup, resume);
                builder.SetInsertPoint(cleanup);
                abandon_operands();
                release_locals();
                if (function.getReturnType()->isVoidTy()) builder.CreateRetVoid();
                else builder.CreateRet(llvm::Constant::getNullValue(function.getReturnType()));
                builder.SetInsertPoint(resume);
                return nullptr;
            }
            if (unary->operation == await_expression) {
                auto* task = emit_expression(unary->operand);
                auto* ptr = builder.getPtrTy();
                // The state machine owns this reference until either exit.
                auto marker = module.getOrInsertFunction(".jvav.await", builder.getVoidTy(), ptr);
                builder.CreateCall(marker, {task});
                auto* resume = llvm::BasicBlock::Create(builder.getContext(), "await.resume", &function);
                builder.CreateBr(resume);
                builder.SetInsertPoint(resume);
                auto* error = builder.CreateCall(module.getOrInsertFunction(native_abi::async_error, ptr, ptr), {task});
                auto* status = builder.CreateLoad(status_type(builder.getContext()), error);
                auto* code = builder.CreateExtractValue(status, 0);
                auto* ok = llvm::BasicBlock::Create(builder.getContext(), "await.ready", &function);
                auto* failed = llvm::BasicBlock::Create(builder.getContext(), "await.failed", &function);
                builder.CreateCondBr(builder.CreateIsNull(code), ok, failed);
                builder.SetInsertPoint(failed);
                release(task);
                propagate(code, builder.CreateExtractValue(status, 1));
                builder.SetInsertPoint(ok);
                llvm::Value* result = nullptr;
                if (async_record_result(bound.type)) {
                    hold_operand(task);
                    result = read_record_result(bound.type, task, destination, value_transfer::copy);
                    pending_references.pop_back();
                } else if (bound.type != type_symbol::void_type) {
                    auto* value = builder.CreateCall(module.getOrInsertFunction(native_abi::payload, ptr, ptr), {task});
                    result = builder.CreateLoad(llvm_type(builder.getContext(), bound.type, compilation), value);
                    if (owns_handle(bound.type)) retain(result);
                }
                release(task);
                return result;
            }
            if (unary->operation == safe_chain) return emit_safe_chain(unary->operand, bound.type, destination);
            if (unary->operation == ampersand) {
                auto* pointer = emit_address(unary->operand, true);
                if (file.evaluated.pointer_origins.contains(node.index)) builder.CreateStore(pointer, pointer_origin_slot(node.index));
                return pointer;
            }
            if (unary->operation == plus && is_struct_type(bound.type))
                return load_owned_slot(emit_address(node), bound.type);
            if (unary->operation == dot && is_fixed_array(bound.operation->operand_type)) {
                emit_reference(unary->operand);
                return builder.getIntN(integer_width(usize_type), fixed_length(bound.operation->operand_type));
            }
            if (unary->operation == dot && is_class_type(bound.operation->operand_type))
                return read_field(borrow_handle(unary->operand), true);
            if (bound.operation && bound.operation->operation == enum_member_name)
                return emit_enum_name(unary->operand, bound.operation->operand_type);
            if (unary->operation == dot && bound.operation->operand_type == type_symbol::exception_type)
                return emit_exception_text(emit_expression(unary->operand), static_cast<exception_property>(bound.operation->field_index));
            if (unary->operation == open_parenthesis && is_enum_type(bound.operation->exception_enum)) {
                const auto& type = compilation.declarations.definition(bound.operation->exception_enum);
                auto* offset = builder.CreateSub(exception_identity(emit_expression(unary->operand)), builder.getInt32(type.first_exception));
                auto* matches = builder.CreateICmpULT(offset, builder.getInt32(type.members.size()));
                return unary->cast == cast_kind::negated_test ? builder.CreateNot(matches) : matches;
            }
            if (unary->operation == open_parenthesis && bound.operation->dynamic_target != type_symbol::error)
                return emit_runtime_cast(unary->operand, bound.operation->dynamic_target, unary->cast, destination);
            if (unary->operation == dot && is_optional(bound.operation->operand_type))
                return emit_presence_test(unary->operand, bound.operation->operand_type);
            auto* value = emit_expression(unary->operand);
            if (unary->operation == unwrap || unary->operation == safe_unwrap) {
                const auto type = bound.operation->operand_type;
                if (bound.throws_empty || unary->operation == safe_unwrap) check_presence(type, value, unary->operation == safe_unwrap, node);
                return nullable_pointer(type) ? value : optional_payload(type, value);
            }
            if (unary->operation == star) return load_owned_slot(value, bound.type, volatile_access(node));
            switch (unary->operation) {
                case dot:
                    if (is_struct_type(bound.operation->operand_type))
                        return extract_field(builder, value, *bound.operation);
                    return emit_length(value);
                case open_parenthesis:
                    if (bound.operation->operand_type == type_symbol::boolean && function.hasFnAttribute("jvav.constant_time"))
                        value = opaque_boolean_word(builder, value);
                    return emit_cast(node, *bound.operation, value);
                case open_bracket:
                    value = builder.CreateLShr(value, bound.operation->bit_offset);
                    return builder.CreateZExtOrTrunc(value, llvm_type(module.getContext(), bound.type, compilation));
                // ordering is less, equal, greater, unordered. Compare
                // unsigned ordinals so unordered fails every relation.
                case less: return builder.CreateICmpEQ(value, builder.getInt32(0));
                case greater: return builder.CreateICmpEQ(value, builder.getInt32(2));
                case less_equals: return builder.CreateICmpULE(value, builder.getInt32(1));
                case greater_equals: return builder.CreateICmpULE(builder.CreateSub(value, builder.getInt32(1)), builder.getInt32(1));
                case plus: return value;
                case minus: return is_floating(bound.type) ? builder.CreateFNeg(value) : builder.CreateNeg(value);
                case bang:
                case tilde: return builder.CreateNot(value);
                default: break;
            }
        }
        throw std::logic_error(file.syntax.language(msg::emit_expression));
    }

    void function_emitter::check_presence(type_symbol type, llvm::Value* value, bool safe, node_id node) {
        // A closed dispatcher record always has a target. Only the optional
        // wrapper around it can be absent.
        if (is_struct_type(type) && compilation.declarations.native_definition(type).closure_environment) return;
        auto* present = nullable_pointer(type) ? builder.CreateIsNotNull(value) : optional_present(type, value);
        if (!safe) return require_value(present, empty_optional, node);
        auto* next = llvm::BasicBlock::Create(builder.getContext(), "chain.next", &function);
        builder.CreateCondBr(present, next, skipped_chains.back());
        builder.SetInsertPoint(next);
    }

    llvm::Value* function_emitter::emit_safe_chain(node_id body, type_symbol type, llvm::Value* destination) {
        auto* skipped = llvm::BasicBlock::Create(builder.getContext(), "chain.empty", &function);
        auto* join = llvm::BasicBlock::Create(builder.getContext(), "chain.end", &function);
        skipped_chains.push_back(skipped);
        const bool wrap = type != type_symbol::void_type && !is_optional(file.expression_for(body)->converted_type());
        const bool direct = destination && compilation.declarations.indirect_result(type);
        auto* value = emit_branch_result(body, direct ? destination : nullptr, wrap ? type : type_symbol::error);
        skipped_chains.pop_back();
        auto* success = builder.GetInsertBlock();
        builder.CreateBr(join);
        builder.SetInsertPoint(skipped);
        auto* empty = type == type_symbol::void_type ? nullptr : optional_none(type);
        if (direct) store_initial_value(empty, destination);
        builder.CreateBr(join);
        builder.SetInsertPoint(join);
        if (!empty) return nullptr;
        if (direct) return builder.CreateAlignedLoad(empty->getType(), destination, llvm::Align(1));
        auto* result = builder.CreatePHI(value->getType(), 2);
        result->addIncoming(value, success);
        result->addIncoming(empty, skipped);
        return result;
    }

    llvm::Value* function_emitter::payload_address(type_symbol type, llvm::Value* slot) {
        if (!slot || !inline_optional(type)) return slot;
        return builder.CreateStructGEP(llvm_type(builder.getContext(), type, compilation), slot, 1);
    }

    llvm::Constant* function_emitter::optional_none(type_symbol type) {
        if (inline_optional(type)) return llvm::Constant::getNullValue(llvm_type(builder.getContext(), type, compilation));
        return absent_handle(module, element_type(type));
    }

    llvm::Value* function_emitter::optional_some(type_symbol type, llvm::Value* value) {
        if (!inline_optional(type)) return value;
        auto* some = builder.CreateInsertValue(optional_none(type), builder.getTrue(), 0);
        return builder.CreateInsertValue(some, value, 1);
    }

    llvm::Value* function_emitter::emit_presence_test(node_id operand, type_symbol type) {
        // A test observes only the discriminator. Keep any materialized
        // resource alive until the full expression ends, just like a field read.
        if (inline_optional(type) && compilation.declarations.indirect_result(type) && !file.syntax.tree[operand].move_prefix)
            return builder.CreateAlignedLoad(builder.getInt1Ty(), emit_reference(operand), llvm::Align(1), volatile_access(operand));
        auto* value = emit_expression(operand);
        if (inline_optional(type) && compilation.declarations.needs_drop(type)) keep_temporary(type, value);
        return optional_present(type, value, true);
    }

    llvm::Value* function_emitter::optional_present(type_symbol type, llvm::Value* value, bool consume) {
        if (inline_optional(type)) return builder.CreateExtractValue(value, 0);
        auto* present = builder.CreateICmpNE(value, optional_none(type));
        if (consume) release(value);
        return present;
    }

    llvm::Value* function_emitter::optional_payload(type_symbol type, llvm::Value* value) {
        return inline_optional(type) ? builder.CreateExtractValue(value, 1) : value;
    }

    void function_emitter::initialize_fixed_array(type_symbol type, llvm::Value* slot, const array_expression& array, bool native_symbol) {
        auto* layout = llvm_type(module.getContext(), type, compilation);
        if (array.elements.empty()) {
            // The empty state of a nullable handle may need a sentinel.
            const auto element = fixed_element(type);
            if (is_optional(element) && owns_handle(element) && !is_class_type(element_type(element))) {
                auto* marker = optional_none(element);
                auto* empty = llvm::ConstantArray::get(llvm::cast<llvm::ArrayType>(layout), std::vector<llvm::Constant*>(fixed_length(type), marker));
                if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(slot)) global->setInitializer(empty);
                else builder.CreateAlignedStore(empty, slot, llvm::Align(1));
                return;
            }
            // Static storage is zeroed before any module runs. Replaying it
            // at startup could erase writes by an earlier initializer.
            if (!llvm::isa<llvm::GlobalVariable>(slot)) {
                const auto bytes = module.getDataLayout().getTypeAllocSize(layout).getFixedValue();
                builder.CreateMemSetInline(slot, llvm::Align(1), builder.getInt8(0), builder.getInt64(bytes));
            }
            return;
        }
        const auto item = fixed_element(type);
        const bool indirect = compilation.declarations.indirect_result(item);
        const bool rollback = compilation.declarations.needs_drop(item);
        // Keep the original stores if any element needs runtime evaluation.
        // A partially initialized array must still unwind in source order.
        bool static_data = native_symbol && !indirect && !rollback;
        llvm::SmallVector<llvm::StoreInst*, 8> stores;
        llvm::SmallVector<llvm::Constant*, 8> constants;
        std::vector<std::size_t> guards;
        for (std::size_t i = 0; i < array.elements.size(); ++i) {
            auto* target = builder.CreateGEP(layout, slot, { builder.getInt32(0), builder.getInt32(i) });
            auto* value = emit_expression(array.elements[i], indirect ? target : nullptr);
            if (static_data) {
                auto* store = builder.CreateAlignedStore(value, target, llvm::Align(1));
                auto* constant = llvm::dyn_cast<llvm::Constant>(value);
                if (!constant || std::holds_alternative<std::monostate>(file.expression_for(array.elements[i])->constant)) {
                    static_data = false;
                } else {
                    stores.push_back(store);
                    constants.push_back(constant);
                }
            } else store_initial_value(value, target);
            if (rollback) {
                guards.push_back(temporary_owners.size());
                temporary_owners.push_back({ item, target });
            }
        }
        if (static_data && constants.size() == fixed_length(type)) {
            llvm::cast<llvm::GlobalVariable>(slot)->setInitializer(llvm::ConstantArray::get(llvm::cast<llvm::ArrayType>(layout), constants));
            for (auto* store : stores) store->eraseFromParent();
        }
        for (auto guard : std::views::reverse(guards)) temporary_owners.erase(temporary_owners.begin() + guard);
    }

    llvm::Value* function_emitter::emit_array(type_symbol type, std::size_t count, const std::function<llvm::Value*(std::size_t, llvm::Value*)>& element) {
        auto* storage = llvm_type(module.getContext(), type, compilation);
        auto* ptr = builder.getPtrTy();
        auto* stride = builder.getInt64(std::max<std::uint64_t>(1, module.getDataLayout().getTypeAllocSize(storage).getFixedValue()));
        const bool finalized = !owns_handle(type) && compilation.declarations.needs_drop(type);
        const bool indirect = compilation.declarations.indirect_result(type);
        llvm::Value* array;
        if (finalized) {
            array = emit_allocation("new_finalizable_array", { builder.getInt32(count), stride, element_operation(type, false) });
        } else {
            array = emit_allocation("new_array", { builder.getInt32(count), stride, builder.getInt32(owns_handle(type)) });
        }
        if (!count) return array;
        hold_operand(array);
        auto* data = builder.CreateCall(module.getOrInsertFunction(native_abi::payload, ptr, ptr), { array });
        for (std::size_t i = 0; i < count; ++i) {
            if (finalized || owns_handle(type)) pending_references.back().array_prefix = i;
            auto* slot = builder.CreateInBoundsGEP(storage, data, builder.getInt64(i));
            store_initial_value(element(i, indirect ? slot : nullptr), slot);
        }
        pending_references.pop_back();
        return array;
    }

    const function_emitter::class_layout& function_emitter::layout_for(type_symbol type) {
        if (const auto found = class_layouts.find(type); found != class_layouts.end()) return found->second;
        const auto& definition = compilation.declarations.native_definition(type);
        const auto& fields = definition.fields;
        const auto& data = module.getDataLayout();
        // Put owned handles first so destruction needs only their count.
        std::vector<llvm::Type*> storage;
        std::vector<unsigned> indices(fields.size());
        std::size_t references = 0;
        auto append_order = [&] {
            const auto bytes = compilation.declarations.initialization_order(type).bytes();
            if (bytes) storage.push_back(llvm::ArrayType::get(builder.getInt8Ty(), bytes));
        };
        if (definition.hierarchy()) {
            // The complete base is the prefix of every derived object. Register
            // fields with the level that initialized them, including handles.
            const auto word = data.getPointerSize();
            const auto header = (class_dispatch_index + 1) * word;
            if (definition.base == type_symbol::error) storage.push_back(llvm::ArrayType::get(builder.getInt8Ty(), header));
            else storage.push_back(layout_for(definition.base).storage);
            for (std::size_t i = 0; i < fields.size(); ++i) {
                indices[i] = storage.size();
                storage.push_back(llvm_type(module.getContext(), definition.storage_type(i), compilation));
            }
            append_order();
            auto* record = llvm::StructType::get(module.getContext(), storage);
            const auto alignment = std::max<std::uint64_t>(word, data.getABITypeAlign(record).value());
            return class_layouts.emplace(type, class_layout{ record, std::move(indices), 0, header, alignment }).first->second;
        }
        for (bool owned : { true, false }) {
            for (std::size_t i = 0; i < fields.size(); ++i) {
                const auto field = definition.storage_type(i);
                if (owns_handle(field) != owned) continue;
                indices[i] = static_cast<unsigned>(storage.size()) + class_header_fields;
                storage.push_back(llvm_type(module.getContext(), field, compilation));
                if (owned) ++references;
            }
        }
        // All instances addressable as C* need the same displacement, even
        // across modules. Only the private escape pass can remove this prefix.
        auto& context = module.getContext();
        append_order();
        auto* payload = llvm::StructType::get(context, storage);
        const auto bytes = data.getTypeAllocSize(payload).getFixedValue();
        const auto align = data.getABITypeAlign(payload).value();
        const auto word = data.getPointerSize();
        // The compact layout encodes 8- or 16-byte alignment in a spare
        // size bit. Keep any alignment padding before the first owned slot.
        std::uint64_t prefix = std::max<std::uint64_t>(8, align);
        std::uint64_t alignment = prefix;
        if (definition.opaque_class) {
            // These handles refer to runtime regions.
            prefix = 4 * word;
            alignment = word;
        } else if (finalizable(type)) {
            // An extended header followed by the destructor callback.
            alignment = std::max<std::uint64_t>(word, align);
            prefix = llvm::alignTo(5 * word, alignment);
        } else if (!references && align <= 4 && bytes <= 248) {
            prefix = alignment = 4;
        } else if (align > 16 || llvm::alignTo(bytes + prefix, alignment) > 0xfffff || references > 0xfff) {
            alignment = std::max<std::uint64_t>(word, align);
            prefix = llvm::alignTo(4 * word, alignment);
        }
        const bool side = prefix == 8 && use_side_counts(data, payload, references) && supports_class_pages(compilation, module);
        if (side) prefix = 1;
        storage.insert(storage.begin(), llvm::ArrayType::get(builder.getInt8Ty(), prefix));
        auto* record = llvm::StructType::get(context, storage, side);
        return class_layouts.emplace(type, class_layout{ record, std::move(indices), references, prefix, alignment }).first->second;
    }

    llvm::Value* function_emitter::wrap_variant(type_symbol type, type_symbol member, llvm::Value* payload) {
        const auto index = compilation.declarations.native_definition(member).variant_index;
        auto* slot = storage(type);
        auto* sum = llvm_type(builder.getContext(), type, compilation);
        builder.CreateStore(llvm::Constant::getNullValue(sum), slot);
        builder.CreateAlignedStore(builder.getInt32(index), slot, llvm::Align(1));
        auto* value = builder.CreateConstGEP1_64(builder.getInt8Ty(), slot, compilation.declarations.layout_of(type).offsets.at(index));
        builder.CreateAlignedStore(payload, value, llvm::Align(1));
        return builder.CreateLoad(sum, slot);
    }

    llvm::Value* function_emitter::emit_class(type_symbol type, std::span<const node_id> arguments, std::span<const std::size_t> order, bool complete, llvm::Value* prepared) {
        const auto& layout = layout_for(type);
        llvm::Value* object;
        if (prepared) {
            object = prepared;
            set_dispatch(type, object);
        } else if (compilation.declarations.native_definition(type).hierarchy()) object = construct_class(type);
        else {
            object = allocate_class(type);
            // A constructor may populate every field with subsequent writes.
            // Its fresh handle is eligible for the same caller-local storage
            // as an aggregate initialized directly from these arguments.
            if (!compilation.allocation_error) {
                if (!finalizable(type)) mark_class_allocation(*llvm::cast<llvm::CallInst>(object), layout.storage);
                else if (compilation.class_destructors.contains(type)) {
                    if (!layout.references) mark_class_allocation(*llvm::cast<llvm::CallInst>(object), layout.storage, finalizer(type));
                }
            }
        }
        std::vector<std::size_t> guards;
        const bool rollback = !arguments.empty() && (exception_output || !handlers.empty());
        if (rollback) {
            guards.push_back(temporary_owners.size());
            keep_temporary(type, object);
        }
        // Initialization order follows the source even when layout differs.
        for (std::size_t step = 0; step < arguments.size(); ++step) {
            const auto i = order.empty() ? step : order[step];
            const auto& record = compilation.declarations.native_definition(type);
            const auto field = record.storage_type(i);
            auto* slot = builder.CreateStructGEP(layout.storage, object, layout.indices[i]);
            initialize_member(record, i, arguments[i], slot);
            if (rollback && compilation.declarations.needs_drop(field)) {
                guards.push_back(temporary_owners.size());
                temporary_owners.push_back({ field, slot });
            }
        }
        for (auto index : std::views::reverse(guards)) temporary_owners.erase(temporary_owners.begin() + index);
        if (complete) {
            store_default_order(type, object);
            finish_construction(object, type);
            if (!prepared && compilation.declarations.native_definition(type).hierarchy()) {
                if (auto* allocation = llvm::dyn_cast<llvm::CallInst>(object)) mark_complete_class(*allocation, type);
            }
        }
        return object;
    }

    void function_emitter::finish_construction(llvm::Value* object, type_symbol type) {
        if (!finalizable(type)) return;
        // The callback stays null until all initializers have succeeded.
        auto* slot = builder.CreateConstGEP1_64(builder.getPtrTy(), object, class_finalizer_index);
        builder.CreateStore(finalizer(type), slot);
    }

    llvm::Value* function_emitter::class_field_slot(llvm::Value* object, const bound_operator& field) {
        const auto& layout = layout_for(field.operand_type);
        auto* slot = builder.CreateStructGEP(layout.storage, object, layout.indices[field.field_index]);
        if (!field.storage_path) {
            // Preserve the distinction between disjoint object layouts when
            // inlining erases the source-level receiver type.
            auto* address = llvm::dyn_cast<llvm::GetElementPtrInst>(slot);
            if (address && !compilation.declarations.native_definition(field.operand_type).opaque_class) {
                const auto kind = finalizable(field.operand_type) ? finalizable_field : plain_field;
                address->setMetadata(kind, llvm::MDNode::get(builder.getContext(), {}));
            }
            return slot;
        }
        return builder.CreateConstGEP1_64(builder.getInt8Ty(), slot, compilation.declarations.storage_offset(*field.storage_path));
    }

    bool function_emitter::stable_handle(symbol_id id) const {
        // A compile-time array is materialized at each use and has no addressable slot.
        if (!locals.contains(id.index) && !globals.contains(id.index)) return false;
        const auto& symbol = compilation[id].value;
        if (const auto* parameter = std::get_if<parameter_symbol>(&symbol))
            return parameter->borrowed_handle() || (is_array_type(parameter->type) && !parameter->by_address());
        const auto* variable = std::get_if<variable_symbol>(&symbol);
        return variable && (variable->read_only || (!variable->reassigned && !globals.contains(id.index)));
    }

    llvm::Value* function_emitter::borrow_handle(node_id node) {
        const auto conversion = file.expression_for(node)->conversion;
        if (conversion == implicit_conversion::interface_wrap || conversion == implicit_conversion::optional_wrap ||
            file.expression_for(node)->throws_empty) {
            auto* handle = emit_expression(node);
            keep_until_expression_end(handle);
            return handle;
        }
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

    llvm::Value* function_emitter::load_owned_slot(llvm::Value* slot, type_symbol type, bool device) {
        auto* value = builder.CreateAlignedLoad(llvm_type(module.getContext(), type, compilation), slot, llvm::Align(1), device);
        if (is_class_type(type) && !device) {
            value->setMetadata(class_handle_load, llvm::MDNode::get(builder.getContext(), {}));
            if (!compilation.declarations.native_definition(type).opaque_class) {
                mark_class_family(*value, type);
                mark_count_layout(*value, layout_for(type).header_bytes == 1);
            }
        } else if (!device && is_optional(type) && is_class_type(optional_base(type))) {
            value->setMetadata(optional_class_load, llvm::MDNode::get(builder.getContext(), {}));
        }
        if (owns_handle(type)) retain(value);
        return value;
    }

    function_emitter::assignment_input function_emitter::prepare_input(node_id expression, bool compound, bool move) {
        auto node = expression;
        if (compound) {
            const auto& syntax = file.syntax.tree[expression].value;
            if (const auto* binary = std::get_if<binary_expression>(&syntax)) node = binary->right;
            else {
                const auto& call = std::get<call_expression>(syntax);
                node = call.arguments.back();
                const auto& fn = std::get<function_symbol>(compilation[*file.symbol_for(expression)].value);
                const auto& parameter = std::get<parameter_symbol>(compilation[fn.parameters.back()].value);
                if (parameter.requires_constant) return {};
                if (parameter.borrowed_handle()) return { node, borrow_handle(node) };
                if (parameter.by_address()) return { node, emit_reference(node) };
            }
        }
        const auto type = file.expression_for(node)->converted_type();
        auto* slot = move ? prepare_move(node, type) : nullptr;
        auto* value = slot ? builder.CreateAlignedLoad(llvm_type(builder.getContext(), type, compilation), slot, llvm::Align(1))
                           : emit_expression(node);
        assignment_input input{ node, move ? slot : value };
        if (compilation.declarations.needs_drop(type)) {
            // A throwing receiver or index must release the right operand.
            // Keep the guard in place so nested handlers retain their indices.
            input.guard = keep_temporary(type, value, slot);
            input.active = temporary_owners.back().active;
        }
        return input;
    }

    llvm::Value* function_emitter::take_input(assignment_input& input) {
        if (input.active) builder.CreateStore(builder.getFalse(), input.active);
        else if (input.guard) builder.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), input.guard);
        return std::exchange(input.value, nullptr);
    }

    llvm::Value* function_emitter::assignment_value(const assignment_expression& assignment, const bound_expression& bound, llvm::Value* previous) {
        // The destination address is already known. Feed its snapshot directly
        // to the call, including when an index or a receiver has side effects.
        if (assignment.overloaded_compound()) {
            const auto& call = std::get<call_expression>(file.syntax.tree[assignment.value].value);
            return emit_call(assignment.value, call, {}, nullptr, previous);
        }
        if (previous && owns_handle(bound.type)) hold_operand(previous);
        auto* value = current_input && current_input->value && current_input->node.index == assignment.value.index
            ? take_input(*current_input) : emit_expression(assignment.value);
        if (previous && owns_handle(bound.type)) pending_references.pop_back();
        return previous ? emit_binary(*bound.operation, previous, value) : value;
    }

    llvm::Value* function_emitter::assign_owned_slot(llvm::Value* slot, const assignment_expression& assignment, const bound_expression& bound, const std::function<llvm::Value*()>& relocate, llvm::Value** stored_at) {
        const auto& target = *file.expression_for(assignment.target);
        if (assignment.operation == equals && !target.initializes_field() && compilation.declarations.custom_move(bound.type)) {
            llvm::Value* source;
            if (assignment.overloaded_compound()) {
                source = storage(bound.type);
                const auto& call = std::get<call_expression>(file.syntax.tree[assignment.value].value);
                auto* previous = load_owned_slot(slot, bound.type, volatile_access(assignment.target));
                auto* updated = emit_call(assignment.value, call, {}, nullptr, previous, source);
                builder.CreateAlignedStore(updated, source, llvm::Align(1));
            } else if (current_input && current_input->value && current_input->node.index == assignment.value.index) {
                source = take_input(*current_input);
            } else source = prepare_move(assignment.value, bound.type);
            if (relocate) slot = relocate();
            if (stored_at) *stored_at = slot;
            if (target.operation && target.operation->operation == dot) prepare_field_write(slot, assignment.target, bound.type);
            else if (compilation.declarations.needs_drop(bound.type)) drop(bound.type, slot);
            transfer(bound.type, source, slot, value_transfer::move);
            return builder.CreateAlignedLoad(llvm_type(builder.getContext(), bound.type, compilation), slot, llvm::Align(1));
        }
        const bool device = volatile_access(assignment.target);
        auto* previous = bound.operation || assignment.overloaded_compound() ? load_owned_slot(slot, bound.type, device) : nullptr;
        auto* value = assignment_value(assignment, bound, previous);

        if (relocate) slot = relocate();
        if (stored_at) *stored_at = slot;
        if (target.write != field_write::assignment && owns_handle(bound.type)) {
            retain(value);
            write_field(slot, assignment.target, bound.type, value);
            return value;
        }
        if (!owns_handle(bound.type) && compilation.declarations.needs_drop(bound.type)) {
            if (target.operation && target.operation->operation == dot) write_field(slot, assignment.target, bound.type, value);
            else {
                drop(bound.type, slot);
                builder.CreateAlignedStore(value, slot, llvm::Align(1), device);
            }
            return value;
        }
        llvm::Value* replaced = nullptr;
        if (owns_handle(bound.type)) {
            replaced = builder.CreateAlignedLoad(builder.getPtrTy(), slot, llvm::Align(1), device);
            if (!device && is_class_type(bound.type) && !compilation.declarations.native_definition(bound.type).opaque_class)
                mark_count_layout(*llvm::cast<llvm::LoadInst>(replaced), layout_for(bound.type).header_bytes == 1);
            retain(value);
        }
        auto* write = builder.CreateAlignedStore(value, slot, llvm::Align(1), device);
        const bool class_field = target.operation && target.operation->operation == dot && is_class_type(target.operation->operand_type);
        // A runtime region, a class hierarchy or recursive field cleanup can
        // run arbitrary code on the last release of the displaced handle.
        if (!device && class_field && is_class_type(bound.type) && !compilation.declarations.native_definition(bound.type).opaque_class &&
            !finalizable(bound.type) && layout_for(bound.type).references == 0) {
            write->setMetadata(leaf_field_replacement, llvm::MDNode::get(builder.getContext(), {}));
        }
        // A consuming assignment may donate its temporary only if dropping
        // the previous value cannot run a callback that writes the slot again.
        if (replaced && !device && is_class_type(bound.type) && detail::uses_native_heap(compilation)) {
            unsigned budget = 64;
            auto plain = [&](this auto&& self, type_symbol type) -> bool {
                if (!budget || !is_class_type(type)) return false;
                --budget;
                const auto& record = compilation.declarations.native_definition(type);
                if (record.opaque_class || finalizable(type)) return false;
                for (std::size_t i = 0; i < record.fields.size(); ++i) {
                    const auto field = record.storage_type(i);
                    if (owns_handle(field) && !self(field)) return false;
                }
                return true;
            };
            if (plain(bound.type)) write->setMetadata(nonreentrant_replacement, llvm::MDNode::get(builder.getContext(), {}));
        }
        if (replaced) release(replaced);
        return assignment.postfix ? previous : value;
    }

    llvm::Value* function_emitter::read_class_field(llvm::Value* object, const bound_operator& field) {
        return load_owned_slot(class_field_slot(object, field), field.result_type);
    }

    void function_emitter::check_array_bounds(llvm::Value* array, llvm::Value* index) {
        auto length = module.getOrInsertFunction(native_abi::array_length, builder.getInt32Ty(), builder.getPtrTy());
        check_span_bounds(builder.CreateICmpULT(index, builder.CreateCall(length, {array})));
    }

    llvm::Value* function_emitter::emit_length(llvm::Value* array) {
        auto length = module.getOrInsertFunction(native_abi::array_length, builder.getInt32Ty(), builder.getPtrTy());
        auto* result = builder.CreateCall(length, { array });
        release(array);
        return result;
    }

    llvm::Value* function_emitter::emit_subscript(const subscript_expression& item, type_symbol type) {
        auto* array = emit_expression(item.array);
        hold_operand(array);
        auto* index = emit_expression(item.index);
        if (protects_faults()) check_array_bounds(array, index);
        pending_references.pop_back();
        auto* storage = llvm_type(module.getContext(), type, compilation);
        auto at = module.getOrInsertFunction(native_abi::array_at, builder.getPtrTy(), builder.getPtrTy(), builder.getInt32Ty(), builder.getInt64Ty());
        auto* slot = builder.CreateCall(at, { array, index, llvm::ConstantExpr::getSizeOf(storage) });
        auto* result = load_owned_slot(slot, type);
        release(array);
        return result;
    }

    llvm::Value* function_emitter::emit_constant(const constant_value& value, type_symbol type, array_values& emitted) {
        if (is_optional(type)) {
            const auto& items = std::get<constant_array>(value)->elements;
            if (items.empty()) return optional_none(type);
            return optional_some(type, emit_constant(items.front(), element_type(type), emitted));
        }
        if (is_array_type(type)) {
            // A repeated array constant can appear anywhere in one aggregate.
            // Its first slot keeps the storage alive throughout construction.
            const auto& array = *std::get<constant_array>(value);
            if (const auto found = emitted.find(&array); found != emitted.end()) {
                retain(found->second);
                return found->second;
            }
            const auto element = element_type(type);
            auto* result = emit_array(element, array.elements.size(), [&](std::size_t i, llvm::Value*) {
                return emit_constant(array.elements[i], element, emitted);
            });
            emitted.emplace(&array, result);
            return result;
        }
        if (const auto* pointer = std::get_if<static_address>(&value)) {
            if (!pointer->file) return llvm::ConstantPointerNull::get(builder.getPtrTy());
            if (is_function_pointer(type)) return &declare_function(module, compilation, { *pointer->file, pointer->symbol }, 0);
            const auto name = ".template.global." + std::to_string(*pointer->file) + "." + std::to_string(pointer->symbol);
            return module.getOrInsertGlobal(name, llvm_type(module.getContext(), pointee(type), compilation));
        }
        if (is_fixed_array(type)) {
            const auto& items = std::get<constant_array>(value)->elements;
            llvm::Value* result = llvm::Constant::getNullValue(llvm_type(module.getContext(), type, compilation));
            for (unsigned i = 0; i < items.size(); ++i)
                result = builder.CreateInsertValue(result, emit_constant(items[i], fixed_element(type), emitted), i);
            return result;
        }
        if (is_struct_type(type)) {
            const auto& fields = compilation.declarations.native_definition(type).fields;
            const auto& values = std::get<constant_array>(value)->elements;
            llvm::Value* result = llvm::Constant::getNullValue(llvm_type(module.getContext(), type, compilation));
            for (unsigned i = 0; i < fields.size(); ++i)
                result = builder.CreateInsertValue(result, emit_constant(values[i], fields[i].second, emitted), record_element(result->getType(), i));
            return result;
        }
        if (const auto* integer = std::get_if<std::int32_t>(&value)) {
            if (type == type_symbol::exception_type) return exception_value_for(builder.getInt32(*integer), builder.getIntN(integer_width(usize_type), 0));
            return builder.getInt32(*integer);
        }
        if (const auto* number = std::get_if<sized_integer>(&value)) {
            const auto bits = integer_width(number->type);
            return builder.getInt(llvm::APInt(bits, number->decimal, 10));
        }
        if (const auto* boolean = std::get_if<bool>(&value)) return builder.getInt1(*boolean);
        if (const auto* single = std::get_if<float>(&value)) return llvm::ConstantFP::get(builder.getFloatTy(), *single);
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

    static llvm::AtomicOrdering atomic_ordering(fence_order order) {
        using A = llvm::AtomicOrdering;
        switch (order) {
            case fence_order::relaxed: return A::Monotonic;
            case fence_order::acquire: return A::Acquire;
            case fence_order::release: return A::Release;
            case fence_order::acquire_release: return A::AcquireRelease;
            case fence_order::sequentially_consistent: return A::SequentiallyConsistent;
        }
        throw std::logic_error("invalid atomic order");
    }

    llvm::Value* function_emitter::emit_atomic(const call_expression& call) {
        using enum instruction_kind;
        using RMW = llvm::AtomicRMWInst;
        const auto op = call.instruction;
        const auto& args = call.arguments;
        const bool compare = op == atomic_compare_exchange;
        const auto type = pointee(file.expression_for(args.front())->type);
        const bool flag = type == type_symbol::boolean;
        // LLVM requires a whole number of bytes even for a boolean atomic.
        auto* storage = flag ? builder.getInt8Ty() : llvm_type(builder.getContext(), type, compilation);
        const llvm::Align alignment(flag ? 1 : stride(type));
        auto* address = emit_expression(args[0]);
        auto operand = [&](node_id arg) -> llvm::Value* {
            auto* value = emit_expression(arg);
            return flag ? builder.CreateZExt(value, storage) : value;
        };
        auto* value = op == atomic_load ? nullptr : operand(args[1]);
        auto* desired = compare ? operand(args[2]) : nullptr;
        auto* order = emit_expression(args[args.size() - (compare ? 2 : 1)]);
        auto* failure = compare ? emit_expression(args.back()) : builder.getInt32(0);

        auto emit_operation = [&](fence_order success, fence_order failed) -> llvm::Value* {
            const auto ordering = atomic_ordering(success);
            if (op == atomic_load) {
                auto* load = builder.CreateAlignedLoad(storage, address, alignment);
                load->setAtomic(ordering);
                return protect_native(load);
            }
            if (op == atomic_store) {
                auto* store = builder.CreateAlignedStore(value, address, alignment);
                store->setAtomic(ordering);
                protect_native(store);
                return nullptr;
            }
            if (compare) {
                auto* pair = builder.CreateAtomicCmpXchg(address, value, desired, alignment, ordering, atomic_ordering(failed));
                return builder.CreateExtractValue(protect_native(pair), 0);
            }
            RMW::BinOp operation;
            switch (op) {
                case atomic_exchange: operation = RMW::Xchg; break;
                case atomic_fetch_add: operation = RMW::Add; break;
                case atomic_fetch_sub: operation = RMW::Sub; break;
                case atomic_fetch_and: operation = RMW::And; break;
                case atomic_fetch_or: operation = RMW::Or; break;
                case atomic_fetch_xor: operation = RMW::Xor; break;
                default: throw std::logic_error("invalid atomic instruction");
            }
            return protect_native(builder.CreateAtomicRMW(operation, address, value, alignment, ordering));
        };

        // Order operands may be computed at runtime. Evaluate all arguments once,
        // then select an instruction with literal orderings. Invalid pairs trap.
        const auto* known = llvm::dyn_cast<llvm::ConstantInt>(order);
        const auto* known_failure = llvm::dyn_cast<llvm::ConstantInt>(failure);
        if (known && known_failure) {
            const auto a = static_cast<fence_order>(known->getSExtValue());
            const auto b = static_cast<fence_order>(known_failure->getSExtValue());
            if (valid_atomic_order(op, a, b)) {
                auto* result = emit_operation(a, b);
                return flag && result ? builder.CreateTrunc(result, builder.getInt1Ty()) : result;
            }
        }
        auto* invalid = llvm::BasicBlock::Create(builder.getContext(), "atomic.invalid", &function);
        auto* done = llvm::BasicBlock::Create(builder.getContext(), "atomic.end", &function);
        auto* key = compare ? builder.CreateOr(builder.CreateShl(builder.CreateZExt(order, builder.getInt64Ty()), 32),
                                               builder.CreateZExt(failure, builder.getInt64Ty())) : order;
        auto* dispatch = builder.CreateSwitch(key, invalid);
        builder.SetInsertPoint(invalid);
        builder.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
        builder.CreateUnreachable();
        builder.SetInsertPoint(done);
        auto* result = op == atomic_store ? nullptr : builder.CreatePHI(storage, 5);
        constexpr auto last = static_cast<unsigned>(fence_order::sequentially_consistent);
        for (unsigned i = 0; i <= last; ++i) {
            for (unsigned j = 0; j <= (compare ? last : 0); ++j) {
                const auto a = static_cast<fence_order>(i);
                const auto b = static_cast<fence_order>(j);
                if (!valid_atomic_order(op, a, b)) continue;
                auto* block = llvm::BasicBlock::Create(builder.getContext(), "atomic", &function, done);
                dispatch->addCase(compare ? builder.getInt64((std::uint64_t{i} << 32) | j) : builder.getInt32(i), block);
                builder.SetInsertPoint(block);
                auto* previous = emit_operation(a, b);
                if (result) result->addIncoming(previous, builder.GetInsertBlock());
                builder.CreateBr(done);
            }
        }
        builder.SetInsertPoint(done);
        return flag && result ? builder.CreateTrunc(result, builder.getInt1Ty()) : result;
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

    llvm::Value* function_emitter::emit_match(const match_statement& selection, type_symbol type, llvm::Value* destination) {
        auto bind = [&](node_id node) {
            const auto id = file.symbol_for(node).value();
            const auto& variable = std::get<variable_symbol>(compilation[id].value);
            if (variable.borrowed_from) return;
            const auto type = *variable.type;
            if (variable.borrowed_field) {
                llvm::IRBuilder<> entry(&function.getEntryBlock(), function.getEntryBlock().begin());
                locals.insert_or_assign(id.index, entry.CreateAlloca(builder.getPtrTy()));
            } else {
                auto* slot = storage(type);
                locals.insert_or_assign(id.index, slot);
                if (owns_handle(type)) {
                    auto* allocation = llvm::cast<llvm::AllocaInst>(slot);
                    llvm::IRBuilder<> entry(&function.getEntryBlock(), std::next(allocation->getIterator()));
                    entry.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), slot);
                    temporary_owners.push_back({ type, slot });
                } else if (compilation.declarations.needs_drop(type)) {
                    auto* active = active_flag();
                    active_locals.insert_or_assign(id.index, active);
                    temporary_owners.push_back({ type, slot, active });
                }
            }
            emit_operation(node);
        };
        if (selection.subject) bind(*selection.subject);
        auto block = [&](const char* name) { return llvm::BasicBlock::Create(builder.getContext(), name, &function); };
        auto* join = block("match.end");
        llvm::IRBuilder<> phi(join);
        const bool direct = destination && compilation.declarations.indirect_result(type);
        auto* result = direct || type == type_symbol::void_type ? nullptr :
            phi.CreatePHI(llvm_type(module.getContext(), type, compilation), selection.arms.size() + 1);
        auto finish = [&](node_id body) {
            auto* value = emit_branch_result(body, direct ? destination : nullptr);
            if (result) result->addIncoming(value, builder.GetInsertBlock());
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
        if (direct) return builder.CreateAlignedLoad(llvm_type(module.getContext(), type, compilation), destination, llvm::Align(1));
        return result;
    }

    llvm::Value* function_emitter::emit_try(const try_expression& attempt, type_symbol type, llvm::Value* destination) {
        const bool optional = attempt.kind == try_kind::optional;
        const bool wrap = optional && type != type_symbol::void_type;
        const bool forced = attempt.kind == try_kind::forced;
        std::vector<handler> targets;
        const auto count = optional || forced ? 1 : attempt.handlers.size();
        std::vector<std::size_t> first;
        for (std::size_t i = 0; i < count; ++i) {
            auto* destination = llvm::BasicBlock::Create(builder.getContext(), "catch", &function);
            first.push_back(targets.size());
            const bool guarded = !optional && !forced && attempt.handlers[i].guard && file.source.fault_accesses;
            auto* origin = guarded ? active_flag() : nullptr;
            auto target = [&](auto pattern) { targets.push_back({ pattern, destination, pending_references.size(), temporary_owners.size(), origin }); };
            if (optional || forced) target(std::optional<node_id>{});
            else attempt.handlers[i].for_each_pattern(target);
        }
        handlers.insert(handlers.begin(), targets.begin(), targets.end());
        const bool direct = destination && compilation.declarations.indirect_result(type);
        auto* value = emit_branch_result(attempt.body, direct ? destination : nullptr, wrap ? type : type_symbol::error);
        handlers.erase(handlers.begin(), handlers.begin() + targets.size());

        auto* join = llvm::BasicBlock::Create(builder.getContext(), "try.end", &function);
        llvm::PHINode* result = nullptr;
        if (!direct && type != type_symbol::void_type) {
            llvm::IRBuilder<> phi(join);
            result = phi.CreatePHI(value->getType(), count + 1);
            result->addIncoming(value, builder.GetInsertBlock());
        }
        builder.CreateBr(join);
        for (std::size_t i = 0; i < count; ++i) {
            builder.SetInsertPoint(targets[first[i]].destination);
            if (forced) {
                builder.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
                builder.CreateUnreachable();
                continue;
            }
            if (optional) {
                if (direct) store_initial_value(optional_none(type), destination);
                else if (wrap) value = optional_none(type);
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
                if (arm.guard) {
                    auto* original = builder.CreateLoad(status_type(builder.getContext()), exception_address());
                    auto* accepted = llvm::BasicBlock::Create(builder.getContext(), "catch.accept", &function);
                    auto* retry = llvm::BasicBlock::Create(builder.getContext(), "catch.resume", &function);
                    auto* condition = emit_expression(*arm.guard);
                    builder.CreateCondBr(condition, accepted, retry);
                    builder.SetInsertPoint(retry);
                    const auto next = first[i] + 1 + arm.alternatives.size();
                    handlers.insert(handlers.begin(), targets.begin() + next, targets.end());
                    resume_exception(builder.CreateExtractValue(original, 0), builder.CreateExtractValue(original, 1), targets[first[i]].fault_origin);
                    handlers.erase(handlers.begin(), handlers.begin() + (targets.size() - next));
                    builder.SetInsertPoint(accepted);
                }
                if (debug) debug->enter_catch(builder, arm.catch_site);
                value = emit_branch_result(arm.body, direct ? destination : nullptr);
            }
            if (result) result->addIncoming(value, builder.GetInsertBlock());
            builder.CreateBr(join);
        }
        builder.SetInsertPoint(join);
        if (direct) return builder.CreateAlignedLoad(llvm_type(module.getContext(), type, compilation), destination, llvm::Align(1));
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
        return builder.CreateCall(signature, instruction, arguments);
    }

    // A synchronous block accesses caller slots directly. Its entry and the addresses
    // it uses travel together and cannot outlive the enclosing call.
    llvm::Value* function_emitter::emit_block(const call_expression& call, type_symbol callback, bool guarded) {
        const auto item = call.arguments.front();
        const auto body = call.arguments.back();
        const auto id = file.symbol_for(item).value();
        const auto& signature = compilation.declarations.signature(callback);
        auto* input = llvm_type(module.getContext(), signature.parameters.front(), compilation);
        auto* result = llvm_type(module.getContext(), signature.result, compilation);
        auto* ptr = builder.getPtrTy();
        llvm::SmallVector<llvm::Type*, 4> parameters{ptr, input, ptr};
        if (guarded) parameters.push_back(ptr);
        auto* type = llvm::FunctionType::get(result, parameters, false);
        auto* entry = llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage, "block.invoke", module);
        function_emitter nested(*entry, compilation, file, globals, assembly);
        nested.builder.SetInsertPoint(llvm::BasicBlock::Create(module.getContext(), "entry", entry));
        nested.exception_output = entry->getArg(2);
        nested.builder.CreateStore(empty_status(builder.getContext()), nested.exception_output);
        if (guarded) {
            nested.fault_output = entry->getArg(3);
            nested.builder.CreateStore(empty_status(builder.getContext()), nested.fault_output);
        }
        nested.allocate_local(id, signature.parameters.front());
        nested.builder.CreateStore(entry->getArg(1), nested.address(id));

        std::set<std::size_t> captures;
        auto capture = [&](std::optional<symbol_id> symbol) {
            if (symbol && symbol->file_index == id.file_index && locals.contains(symbol->index)) captures.insert(symbol->index);
        };
        // Binding can turn a trailing lambda into a synchronous block, and
        // lowering can append capture reads outside the parsed body range.
        llvm::SmallVector<node_id, 16> pending{ body };
        while (!pending.empty()) {
            const auto node = pending.pop_back_val();
            capture(file.symbol_for(node));
            if (auto it = file.source.indirect_calls.find(node.index); it != file.source.indirect_calls.end()) capture(it->second.binding);
            detail::visit_children(file.syntax.tree[node].value, [&](node_id child) { pending.push_back(child); });
        }
        llvm::IRBuilder<> prologue(&function.getEntryBlock(), function.getEntryBlock().begin());
        auto* environment = prologue.CreateAlloca(ptr, builder.getInt32(captures.size() + 1), "block.environment");
        // The first word is immutable for this environment, including
        // repeated evaluations of the same block in a loop.
        environment->setMetadata("jvav.block.entry", llvm::MDNode::get(builder.getContext(), llvm::ConstantAsMetadata::get(entry)));
        builder.CreateStore(entry, environment);
        unsigned offset = 1;
        for (auto index : captures) {
            auto* slot = builder.CreateConstGEP1_64(ptr, environment, offset);
            builder.CreateStore(locals.at(index), slot);
            auto* address = nested.builder.CreateConstGEP1_64(ptr, entry->getArg(0), offset++);
            nested.locals.emplace(index, nested.builder.CreateLoad(ptr, address));
        }
        auto* value = nested.emit_expression(body);
        if (result->isVoidTy() && owns_handle(file.expression_for(body)->converted_type())) nested.release(value);
        nested.release_temporaries();
        nested.release_locals();
        if (result->isVoidTy()) nested.builder.CreateRetVoid();
        else nested.builder.CreateRet(value);
        return environment;
    }

    llvm::Value* function_emitter::callback_address(const call_expression& call, const indirect_call& target) {
        if (target.binding) {
            if (const auto* value = file.constant_argument(*target.binding)) {
                array_values emitted;
                return emit_constant(*value, target.type, emitted);
            }
            return load(*target.binding, target.type);
        }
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
        if (!indirect && !value.designates_storage()) {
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

    llvm::Value* function_emitter::emit_indirect(const call_expression& call, const indirect_call& target, llvm::Value* destination) {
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
                // A borrowed block is created and invoked under the same
                // iterator ABI, including its separate fault result.
                llvm::SmallVector<llvm::Value*, 4> arguments{environment, input, exception_address()};
                llvm::SmallVector<llvm::Type*, 4> parameters{builder.getPtrTy(), input->getType(), builder.getPtrTy()};
                if (fault_output) {
                    arguments.push_back(fault_address());
                    parameters.push_back(builder.getPtrTy());
                }
                auto* invocation = builder.CreateCall(llvm::FunctionType::get(result, parameters, false), entry, arguments);
                if (fault_output) check_fault();
                check_exception();
                return invocation;
            }
        }
        auto* callee = callback_address(call, target);
        const auto& signature = compilation.declarations.signature(target.type);
        llvm::SmallVector<llvm::Type*, 4> parameters;
        llvm::SmallVector<llvm::Value*, 4> arguments;
        const auto live = pending_references.size();
        llvm::SmallVector<std::size_t, 4> transfers;
        const auto& types = compilation.declarations;
        for (const auto input : std::span(call.arguments).subspan(target.binding ? 0 : 1)) {
            const auto type = signature.parameters.at(arguments.size());
            auto* slot = types.indirect_result(type) ? storage(type) : nullptr;
            auto* value = is_class_type(type) ? borrow_handle(input) : emit_expression(input, slot);
            // Keep earlier arguments live if a later argument throws. Only
            // the target does not retain class handles.
            if (!is_class_type(type) && owns_handle(type)) hold_operand(value);
            else if (slot && types.needs_drop(type)) {
                transfers.push_back(temporary_owners.size());
                keep_temporary(type, value, slot);
            } else if (slot) store_initial_value(value, slot);
            keep_span_owner(input, type, signature.result, value, false);
            parameters.push_back(slot ? builder.getPtrTy() : llvm_type(module.getContext(), type, compilation));
            arguments.push_back(slot ? slot : value);
        }
        for (auto index : std::views::reverse(transfers)) temporary_owners.erase(temporary_owners.begin() + index);
        pending_references.resize(live);
        auto* missing = llvm::BasicBlock::Create(builder.getContext(), "callback.null", &function);
        auto* invoke = llvm::BasicBlock::Create(builder.getContext(), "callback.invoke", &function);
        builder.CreateCondBr(builder.CreateIsNull(callee), missing, invoke);
        builder.SetInsertPoint(missing);
        builder.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
        builder.CreateUnreachable();
        builder.SetInsertPoint(invoke);
        auto* result = llvm_type(module.getContext(), signature.result, compilation);
        const bool indirect = types.indirect_result(signature.result);
        if (indirect) {
            if (!destination) destination = storage(signature.result);
            parameters.push_back(builder.getPtrTy());
            arguments.push_back(destination);
        }
        auto* instruction = builder.CreateCall(llvm::FunctionType::get(indirect ? builder.getVoidTy() : result, parameters, false), callee, arguments);
        apply_callback_abi(*instruction, signature, types);
        auto* returned = protect_native(instruction);
        if (indirect) return builder.CreateAlignedLoad(result, destination, llvm::Align(1));
        return returned;
    }

    llvm::Value* function_emitter::emit_optional_import(node_id node, const call_expression& call, llvm::Value* destination) {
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
        if (type != type_symbol::void_type) {
            if (compilation.function_syntax(id).result_reference != borrow_kind::none)
                value = copy_reference_result(type, value, payload_address(optional_of(type), destination));
            value = optional_some(optional_of(type), value);
        }
        auto* end = builder.GetInsertBlock();
        builder.CreateBr(join);

        builder.SetInsertPoint(absent);
        llvm::Value* empty = nullptr;
        if (type != type_symbol::void_type)
            empty = optional_none(optional_of(type));
        builder.CreateBr(join);
        builder.SetInsertPoint(join);
        if (!empty) return nullptr;
        auto* result = builder.CreatePHI(value->getType(), 2);
        result->addIncoming(value, end);
        result->addIncoming(empty, absent);
        return result;
    }

    llvm::Value* function_emitter::emit_call(node_id node, const call_expression& call, std::span<llvm::Value* const> inputs, llvm::Value* resolved, llvm::Value* captured_left, llvm::Value* destination) {
        if (call.instruction == instruction_kind::object_address) {
            const auto input = call.arguments.front();
            auto* owner = borrow_object_address(input);
            // A header projection is visible to escape analysis. It must
            // never be rewritten as a field of a headerless allocation.
            return builder.CreateStructGEP(layout_for(file.expression_for(input)->type).storage, owner, 0);
        }
        if (call.instruction == instruction_kind::system_error) {
            auto [code, cause] = emit_system_error(call);
            return exception_value_for(code, cause);
        }
        if (call.instruction == instruction_kind::fault_transfer) {
            auto* dst = emit_expression(call.arguments[0]);
            auto* src = emit_expression(call.arguments[1]);
            auto* count = emit_expression(call.arguments[2]);
            auto transfer = module.getOrInsertFunction(".jvav.fault.transfer", count->getType(), builder.getPtrTy(), builder.getPtrTy(), count->getType());
            return builder.CreateCall(transfer, {dst, src, count});
        }
        if (call.instruction == instruction_kind::native_syscall) {
            llvm::SmallVector<llvm::Value*, 4> words;
            for (auto arg : call.arguments) words.push_back(emit_expression(arg));
            auto* result = emit_syscall(builder, module, file.syntax.language, words);
            return builder.CreateExtractValue(protect_native(llvm::cast<llvm::Instruction>(result)), 0);
        }
        if (text_instruction(call.instruction)) return emit_text_call(node, call);
        if (atomic_instruction(call.instruction)) return emit_atomic(call);
        if (call.instruction == instruction_kind::exchange_acquire || call.instruction == instruction_kind::store_release) {
            auto* ptr = emit_expression(call.arguments[0]);
            auto* value = emit_expression(call.arguments[1]);
            if (call.instruction == instruction_kind::exchange_acquire)
                return protect_native(builder.CreateAtomicRMW(llvm::AtomicRMWInst::Xchg, ptr, value, llvm::Align(4), llvm::AtomicOrdering::Acquire));
            auto* store = builder.CreateAlignedStore(value, ptr, llvm::Align(4));
            store->setAtomic(llvm::AtomicOrdering::Release);
            protect_native(store);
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
        if (call.instruction == instruction_kind::entry_address) {
            // Resolve the invocation just like a call, but only take the
            // specialization's address. No native entry may run here.
            const auto invocation = call.arguments.front();
            auto& entry = declare_function(module, compilation, *file.symbol_for(invocation), file.callee_index(invocation));
            return builder.CreatePtrToInt(&entry, builder.getIntPtrTy(module.getDataLayout()));
        }
        if (call.instruction == instruction_kind::link_address) {
            const auto* name = std::get_if<constant_string>(&file.expression_for(call.arguments.front())->constant);
            if (!name || !*name || (*name)->empty() || (*name)->starts_with("llvm.") ||
                std::ranges::any_of(**name, [](unsigned char c) { return c <= 32 || c == 127; }))
                throw source_error(file.source.scope.file_index, call.name, file.syntax.language(msg::link_symbol));
            // A linker symbol designates an address, not a stored integer.
            // Resolve the public name after all translation units publish their exports.
            const auto reference = ".jvav.link_address." + **name;
            auto* symbol = module.getNamedValue(reference);
            if (!symbol) symbol = new llvm::GlobalVariable(module, builder.getInt8Ty(), false, llvm::GlobalValue::ExternalLinkage, nullptr, reference);
            return builder.CreatePtrToInt(symbol, builder.getIntPtrTy(module.getDataLayout()));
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
        const bool guarded = !resolved && file.source.protects_call(node, fault_output != nullptr);
        auto& target = declare_function(module, compilation, id.value(), file.callee_index(node), guarded);
        llvm::SmallVector<llvm::Value*, 4> arguments(call.arguments.size(), nullptr);
        const auto& declaration = compilation.function_syntax(*id);
        const auto& parameters = declaration.parameters;
        const auto& fn = std::get<function_symbol>(compilation[*id].value);
        const bool indirect = target.hasFnAttribute("jvav.indirect_result");
        if (indirect && call.checked_conversion) destination = payload_address(optional_of(fn.return_type), destination);
        if (indirect && !destination) destination = storage(fn.return_type);
        // A stored primary parameter can itself be address-sensitive. Its
        // constructor must see the final field address during argument evaluation.
        const bool prepare_fields = target.hasFnAttribute("jvav.field_destination");
        const bool field_storage = prepare_fields && is_class_type(fn.return_type);
        if (prepare_fields && !field_storage) {
            auto* layout = llvm_type(builder.getContext(), fn.return_type, compilation);
            builder.CreateAlignedStore(llvm::Constant::getNullValue(layout), destination, llvm::Align(1));
        }
        const auto owner_guard = temporary_owners.size();
        if (field_storage && !call.base_init) {
            destination = allocate_class(fn.return_type);
            keep_temporary(fn.return_type, destination);
        }
        const auto live = pending_references.size();
        llvm::SmallVector<std::size_t, 4> transfers;
        llvm::SmallVector<symbol_id, 2> forwarded;
        const bool reading_index = current_index && current_index->getter.index == node.index;
        index_access update{ call.read_modify_write.value_or(node), {} };
        assignment_input input;
        if (call.read_modify_write && !call.conditional_write) input = prepare_input(call.arguments.back(), true);
        llvm::SaveAndRestore<assignment_input*> restore_input(current_input, input.value ? &input : current_input);
        for (std::size_t step = 0; step < call.arguments.size(); ++step) {
            const auto i = call.parameter_at(step);
            if (i >= parameters.size()) {
                const auto arg = call.arguments[i];
                const auto type = file.expression_for(arg)->converted_type();
                auto* value = emit_expression(arg);
                if (type == type_symbol::single) value = builder.CreateFPExt(value, builder.getDoubleTy());
                if (value->getType()->isIntegerTy() && value->getType()->getIntegerBitWidth() < 32)
                    value = builder.CreateIntCast(value, builder.getInt32Ty(), type != type_symbol::boolean && !is_unsigned_integer(type));
                arguments[i] = value;
                continue;
            }
            if (parameters[i].requires_constant) continue;
            const auto& parameter = std::get<parameter_symbol>(compilation[fn.parameters[i]].value);
            llvm::Value* slot = nullptr;
            const bool supplied = indirect_parameter(compilation, parameter);
            // A closure dispatcher hands the initialized argument slot to
            // the body. Its address must survive even for immovable records.
            const auto* input_value = supplied ? file.expression_for(call.arguments[i]) : nullptr;
            if (input_value && input_value->transfer == value_transfer::relocate) {
                const auto source = *file.symbol_for(call.arguments[i]);
                arguments[i] = address(source);
                forwarded.push_back(source);
                continue;
            }
            if (supplied && prepare_fields && parameters[i].primary_field) {
                const auto field = *parameters[i].primary_field;
                if (is_class_type(fn.return_type)) {
                    const auto& layout = layout_for(fn.return_type);
                    slot = builder.CreateStructGEP(layout.storage, destination, layout.indices.at(field));
                } else {
                    const auto offset = compilation.declarations.layout_of(fn.return_type).offsets.at(field);
                    slot = builder.CreateConstGEP1_64(builder.getInt8Ty(), destination, offset);
                }
            } else if (supplied) {
                // The allocator's target is already uninitialized storage.
                slot = fn.allocation == allocation_effect::construct_at && i == 2 && arguments[1] ? arguments[1] : storage(parameter.type);
            }
            if (parameter.inline_block) {
                arguments[i] = emit_block(call, parameter.type, guarded);
                continue;
            }
            const auto arg = iteration_instruction(call.instruction)
                ? std::get<variable_declaration>(file.syntax.tree[call.arguments.front()].value).initializer : call.arguments[i];
            const auto copy = file.syntax.tree.copied_argument(arg);
            const auto* evaluate = file.syntax.tree.default_call(call, i);
            if (reading_index) {
                arguments[i] = current_index->arguments[i];
                if (!parameter.by_address() && !parameter.borrowed_handle() && owns_handle(parameter.type)) retain(arguments[i]);
                continue;
            }
            // A consuming parameter can own a named caller slot directly.
            // Wait until the last evaluation so a later argument cannot throw
            // or reinitialize the original storage before the call.
            const bool prepared = current_input && current_input->value && current_input->node.index == arg.index;
            if (!prepared && supplied && parameters[i].move_parameter && fn.allocation != allocation_effect::construct_at &&
                step + 1 == call.arguments.size() &&
                !copy && !evaluate && !call.read_modify_write && file.syntax.tree[arg].move_prefix &&
                std::holds_alternative<name_expression>(file.syntax.tree[arg].value) &&
                file.expression_for(arg)->type == parameter.type) {
                arguments[i] = prepare_move(arg, parameter.type);
                continue;
            }
            if (call.read_modify_write && i + 1 == call.arguments.size()) {
                update.arguments = std::span(arguments.data(), i);
                auto* previous = std::exchange(current_index, &update);
                arguments[i] = emit_expression(arg);
                current_index = previous;
            } else if (prepared) arguments[i] = take_input(*current_input);
            else if (i == 0 && captured_left) arguments[i] = parameter.by_address() ? keep_temporary(parameter.type, captured_left) : captured_left;
            else if (copy) arguments[i] = inputs.empty() ? arguments[*copy] : inputs[*copy];
            else if (parameter.borrowed_handle()) {
                if (evaluate) {
                    arguments[i] = emit_call(arg, *evaluate, arguments);
                    keep_until_expression_end(arguments[i]);
                } else arguments[i] = borrow_handle(arg);
            } else if (parameter.by_address()) {
                if (evaluate) arguments[i] = keep_temporary(parameter.type, emit_call(arg, *evaluate, arguments));
                else arguments[i] = emit_reference(arg);
            } else arguments[i] = evaluate ? emit_call(arg, *evaluate, arguments, nullptr, nullptr, slot) : emit_expression(arg, slot);
            const bool owned = !parameter.borrowed_handle() && parameter.borrow == borrow_kind::none && owns_handle(file.expression_for(arg)->converted_type());
            if (owned) {
                if (copy) retain(arguments[i]);
                hold_operand(arguments[i]);
            }
            keep_span_owner(arg, parameter.type, fn.return_type, arguments[i], parameter.by_address());
            if (parameter.borrowed_handle()) continue;
            if (!owned && !parameter.by_address() && compilation.declarations.needs_drop(parameter.type)) {
                // If a later argument throws, the callee never takes ownership.
                transfers.push_back(temporary_owners.size());
                keep_temporary(parameter.type, arguments[i], slot);
            } else if (supplied) store_initial_value(arguments[i], slot);
            if (supplied) arguments[i] = slot;
        }
        // The caller still owns all temporaries until every check passes.
        for (const auto& test : file.source.checks_for(node)) {
            if (test.range()) continue;
            auto argument = [&](std::size_t i) {
                if (arguments[i]) return arguments[i];
                // Constant parameters have no physical argument slot.
                return emit_expression(call.arguments[i]);
            };
            auto* valid = contract_test(builder, test, [&](const contract_operand& term) {
                const auto i = std::get<std::size_t>(term);
                return std::pair{argument(i), std::get<parameter_symbol>(compilation[fn.parameters[i]].value).type};
            });
            if (test.guard) {
                auto* flag = argument(test.guard->parameter);
                valid = builder.CreateOr(valid, test.guard->when_true ? builder.CreateNot(flag) : flag);
            }
            require_value(valid, test.failure, node);
        }
        for (auto index : std::views::reverse(transfers)) temporary_owners.erase(temporary_owners.begin() + index);
        for (const auto source : forwarded) disarm(source);
        arguments.erase(std::remove(arguments.begin(), arguments.end(), nullptr), arguments.end());
        pending_references.resize(live);
        if (indirect) arguments.push_back(destination);
        if (field_storage) {
            if (call.base_init) retain(destination);
            else temporary_owners.erase(temporary_owners.begin() + owner_guard);
        }
        if (target.hasFnAttribute("jvav.class_destination"))
            arguments.push_back(call.base_init || field_storage ? destination : llvm::ConstantPointerNull::get(builder.getPtrTy()));
        const bool can_throw = iteration_instruction(call.instruction) || !fn.is_noexcept();
        if (can_throw) arguments.push_back(exception_address());
        if (guarded) arguments.push_back(fault_address());
        auto* signature = target.getFunctionType();
        if (!resolved && call.method && !call.super_call && declaration.has_receiver() && declaration.modifiers.dispatch()) {
            const auto receiver = std::get<parameter_symbol>(compilation[fn.parameters.front()].value).type;
            if (guarded) resolved = guarded_dispatch(*id, target);
            else if (compilation.declarations.erased(receiver)) {
                if (!declaration.dynamic_dispatch) resolved = interface_dispatch(*id);
            } else if (const auto& record = compilation.declarations.native_definition(receiver);
                       fn.virtual_slot && !declaration.modifiers.final_ && !record.final_ && (record.polymorphic || record.has_derived)) {
                // An erased value can carry a subclass defined in another module.
                resolved = virtual_target(*id, arguments.front());
                const auto base = slot_declaration(receiver, *fn.virtual_slot);
                signature = declare_function(module, compilation, base, 0).getFunctionType();
                if (signature->getNumParams() > arguments.size()) arguments.push_back(exception_address());
            }
        }
        assignment_input snapshot;
        const auto result_type = call.increment_result ? file.expression_for(node)->type : type_symbol::void_type;
        if (call.increment_result && call.postfix) {
            snapshot.value = copy_reference_result(result_type, arguments.front(), destination);
            if (compilation.declarations.needs_drop(result_type)) {
                snapshot.guard = keep_temporary(result_type, snapshot.value);
                snapshot.active = temporary_owners.back().active;
            }
        }
        // The authenticated allocator primitive only relocates the indirect
        // argument. Its lifetime has already started here in the final slot.
        if (!resolved && fn.allocation == allocation_effect::construct_at && arguments.size() == 3 &&
            arguments[1] == arguments[2] &&
            indirect_parameter(compilation, std::get<parameter_symbol>(compilation[fn.parameters[2]].value)))
            return nullptr;

        // The call must agree with the declaration on both convention and integer extension.
        auto* instruction = resolved ? builder.CreateCall(signature, resolved, arguments) : builder.CreateCall(&target, arguments);
        instruction->setCallingConv(target.getCallingConv());
        instruction->setAttributes(target.getAttributes());
        if (!resolved && call.method && !call.super_call && !call.base_init && declaration.has_receiver() && !declaration.extension && !declaration.external()) {
            const auto receiver = file.expression_for(call.arguments.front())->type;
            const auto owner = std::get<parameter_symbol>(compilation[fn.parameters.front()].value).type;
            if (is_class_type(receiver) && is_class_type(owner) && receiver != owner && compilation.declarations.derives(receiver, owner)) {
                auto* type = llvm::ConstantAsMetadata::get(builder.getInt64(static_cast<std::size_t>(receiver)));
                instruction->setMetadata("jvav.receiver.type", llvm::MDNode::get(builder.getContext(), type));
            }
        }
        if (!resolved && declaration.external()) {
            const auto op = detail::operation(compilation, *id, "native_instruction");
            if (!op.empty()) instruction->setMetadata("jvav.native_instruction", llvm::MDNode::get(builder.getContext(), llvm::MDString::get(builder.getContext(), op)));
        }
        if (!resolved && relations) {
            const auto guard = relations->false_at_call.find(node.index);
            if (guard != relations->false_at_call.end())
                instruction->setMetadata("jvav.field.guard", llvm::MDNode::get(builder.getContext(), llvm::MDString::get(builder.getContext(), std::to_string(guard->second))));
        }
        if (!compilation.allocation_error && !call.base_init && target.hasFnAttribute("jvav.class_destination") && compilation.declarations.native_definition(fn.return_type).hierarchy())
            mark_complete_class(*instruction, fn.return_type);
        llvm::Value* returned = instruction;
        if (!guarded && protects_faults()) {
            const auto* leaf = instruction_body(compilation, *id);
            const llvm::Triple triple(module.getTargetTriple());
            if (uses_kernel_faults(triple)) {
                if (leaf && assembly.inline_fault_leaf(*instruction, *leaf)) returned = protect_native(instruction);
            } else if (declaration.external() || leaf) returned = protect_native(instruction);
        }
        if (guarded) check_fault();
        if (call.checked_conversion) {
            const auto type = fn.return_type;
            const bool reference = declaration.result_reference != borrow_kind::none;
            auto convert = [&]() -> llvm::Value* {
                if (reference) return copy_reference_result(type, returned, payload_address(optional_of(type), destination));
                if (indirect) return builder.CreateAlignedLoad(llvm_type(builder.getContext(), type, compilation), destination, llvm::Align(1));
                return returned;
            };
            if (!can_throw && !(reference && compilation.declarations.indirect_result(type))) return optional_some(optional_of(type), convert());
            auto* succeeded = can_throw ? builder.CreateIsNull(builder.CreateLoad(builder.getInt32Ty(), exception_address())) : builder.getTrue();
            return emit_checked_result(type, succeeded, convert);
        }
        if (can_throw) {
            const auto* ext = declaration.external();
            if (debug && ext && ext->dynamic() && !ext->fallback) check_exception(node);
            else check_exception();
        }
        if (indirect) return builder.CreateAlignedLoad(llvm_type(builder.getContext(), fn.return_type, compilation), destination, llvm::Align(1));
        if (call.increment_result)
            return call.postfix ? take_input(snapshot) : copy_reference_result(result_type, arguments.front(), destination);
        if (reading_index && call.read_modify_write == std::nullopt && declaration.result_reference == borrow_kind::none)
            current_index->previous = returned;
        if (call.read_modify_write && fn.return_type == type_symbol::void_type && file.expression_for(node)->type != type_symbol::void_type)
            return call.postfix ? update.previous : arguments[call.arguments.size() - 1];
        return returned;
    }

    llvm::Value* function_emitter::fault_address() {
        if (!fault_slot) {
            llvm::IRBuilder<> entry(&function.getEntryBlock(), function.getEntryBlock().begin());
            fault_slot = entry.CreateAlloca(status_type(builder.getContext()), nullptr, "call.fault");
        }
        return fault_slot;
    }

    void function_emitter::check_fault() {
        auto* status = builder.CreateLoad(status_type(builder.getContext()), fault_slot);
        auto* code = builder.CreateExtractValue(status, 0);
        auto* success = llvm::BasicBlock::Create(builder.getContext(), "fault.ok", &function);
        auto* failure = llvm::BasicBlock::Create(builder.getContext(), "fault.forward", &function);
        builder.CreateCondBr(builder.CreateIsNull(code), success, failure);
        builder.SetInsertPoint(failure);
        propagate(code, builder.CreateExtractValue(status, 1), true);
        builder.SetInsertPoint(success);
    }

    void function_emitter::check_exception(std::optional<node_id> import_site) {
        auto* code = builder.CreateLoad(builder.getInt32Ty(), exception_address());
        auto* success = llvm::BasicBlock::Create(builder.getContext(), "call.ok", &function);
        auto* failure = llvm::BasicBlock::Create(builder.getContext(), "call.failed", &function);
        builder.CreateCondBr(builder.CreateIsNull(code), success, failure);
        builder.SetInsertPoint(failure);
        if (import_site) propagate(debug->check_failure(builder, import_failure_code, file.syntax.tree[*import_site].span));
        else {
            auto* status = builder.CreateLoad(status_type(builder.getContext()), exception_address());
            propagate(code, builder.CreateExtractValue(status, 1));
        }
        builder.SetInsertPoint(success);
    }

    llvm::Value* function_emitter::emit_assignment(node_id node, const assignment_expression& assignment, const bound_expression& bound, llvm::Value** stored_at) {
        const auto& target = *file.expression_for(assignment.target);
        const auto& field = target.operation;
        assignment_input input;
        // Construction uses the final field address as its destination.
        // Conditional writes must reach the receiver check before the source.
        if (!assignment.conditional_write && !target.initializes_field() && !assignment.increment) {
            const bool move = assignment.operation == equals && !assignment.overloaded_compound() && compilation.declarations.custom_move(bound.type);
            input = prepare_input(assignment.value, assignment.overloaded_compound(), move);
        }
        llvm::SaveAndRestore<assignment_input*> restore_input(current_input, &input);
        const bool protect = file.source.protects_access(node, fault_output != nullptr);
        if (field && field->bit_projection()) {
            const auto storage_node = field->operation == dot ? assignment.target :
                std::get<unary_expression>(file.syntax.tree[assignment.target].value).operand;
            auto* slot = emit_address(storage_node);
            const bool device = volatile_access(storage_node);
            auto* storage = llvm_type(module.getContext(), field->bit_storage, compilation);
            auto* part = llvm_type(module.getContext(), target.type, compilation);
            const auto offset = field->bit_offset;
            auto read = [&]() -> llvm::Value* {
                if (protect) return emit_fault_access(node, slot, field->bit_storage);
                return builder.CreateAlignedLoad(storage, slot, llvm::Align(1), device);
            };
            llvm::Value* previous = nullptr;
            if (bound.operation || assignment.overloaded_compound())
                previous = builder.CreateZExtOrTrunc(builder.CreateLShr(read(), offset), part);
            auto* value = assignment_value(assignment, bound, previous);
            // The RHS can update other bits of this same word. Merge into
            // the current value, without evaluating the receiver a second time.
            const auto mask = llvm::APInt::getBitsSet(integer_width(field->bit_storage), offset, offset + part->getIntegerBitWidth());
            auto* merged = builder.CreateShl(builder.CreateZExtOrTrunc(value, storage), offset);
            if (!mask.isAllOnes()) merged = builder.CreateOr(builder.CreateAnd(read(), ~mask), merged);
            if (protect) emit_fault_access(node, slot, field->bit_storage, merged);
            else builder.CreateAlignedStore(merged, slot, llvm::Align(1), device);
            auto* result = assignment.postfix ? previous : value;
            if (stored_at) *stored_at = keep_temporary(target.type, result);
            return result;
        }
        if (protect) {
            auto* slot = emit_address(assignment.target);
            if (stored_at) *stored_at = slot;
            auto* previous = bound.operation || assignment.overloaded_compound() ? emit_fault_access(node, slot, bound.type) : nullptr;
            auto* value = assignment_value(assignment, bound, previous);
            emit_fault_access(node, slot, bound.type, value);
            return assignment.postfix ? previous : value;
        }
        // First writes initialize storage; replacement must keep the old value
        // available until the right operand has completed successfully.
        if (target.initializes_field() && field && field->operation == dot) {
            const auto owner = is_struct_pointer(field->operand_type) ? pointee(field->operand_type) : field->operand_type;
            const auto& record = compilation.declarations.native_definition(owner);
            if (record.reference(field->field_index)) {
                auto* slot = emit_address(assignment.target);
                if (stored_at) *stored_at = slot;
                auto* source = emit_reference(assignment.value);
                store_initial_value(source, slot);
                return load_owned_slot(source, bound.type);
            }
            if (compilation.declarations.indirect_result(bound.type)) {
                auto* slot = emit_address(assignment.target);
                if (stored_at) *stored_at = slot;
                emit_initialization(assignment.value, slot);
                record_initialization(field->field_index);
                return builder.CreateAlignedLoad(llvm_type(builder.getContext(), bound.type, compilation), slot, llvm::Align(1));
            }
        }
        if (compilation.declarations.needs_drop(bound.type)) {
            const auto* item = std::get_if<subscript_expression>(&file.syntax.tree[assignment.target].value);
            const auto* unary = std::get_if<unary_expression>(&file.syntax.tree[assignment.target].value);
            if (item || (unary && unary->operation == star) ||
                (field && (field->operation == unwrap || field->operation == safe_unwrap)))
                return assign_owned_slot(emit_address(assignment.target), assignment, bound, {}, stored_at);
        }
        if (assignment.operation == equals && !target.initializes_field() && compilation.declarations.custom_move(bound.type) &&
            !(field && field->operation == dot && is_class_type(field->operand_type)))
            return assign_owned_slot(emit_address(assignment.target), assignment, bound, {}, stored_at);
        if (field && field->operation == dot && is_class_type(field->operand_type)) {
            if (const auto* member = std::get_if<unary_expression>(&file.syntax.tree[assignment.target].value)) {
                auto* owner = borrow_handle(member->operand);
                return assign_owned_slot(class_field_slot(owner, *field), assignment, bound, {}, stored_at);
            }
        }
        if (!file.symbol_for(assignment.target) || file.expression_for(assignment.target)->reference_result || (field && field->operation == dot &&
            (is_struct_type(field->operand_type) || is_struct_pointer(field->operand_type)))) {
            auto* slot = emit_address(assignment.target);
            if (stored_at) *stored_at = slot;
            const bool device = volatile_access(assignment.target);
            auto* storage = llvm_type(module.getContext(), bound.type, compilation);
            auto* previous = bound.operation || assignment.overloaded_compound() ? builder.CreateAlignedLoad(storage, slot, llvm::Align(1), device) : nullptr;
            auto* value = assignment_value(assignment, bound, previous);
            if (target.reference_result && compilation.declarations.needs_drop(bound.type)) {
                if (owns_handle(bound.type)) retain(value);
                drop(bound.type, slot);
                builder.CreateAlignedStore(value, slot, llvm::Align(1));
            } else if (target.operation && target.operation->operation == dot && (compilation.declarations.needs_drop(bound.type) ||
                       (target.write != field_write::assignment && active_fields.contains(target.operation->field_index)))) {
                if (owns_handle(bound.type)) retain(value);
                write_field(slot, assignment.target, bound.type, value);
            } else builder.CreateAlignedStore(value, slot, llvm::Align(1), device);
            return assignment.postfix ? previous : value;
        }
        const auto id = file.symbol_for(assignment.target).value();
        if (field && field->operation == dot && is_class_type(field->operand_type)) {
            const bool borrowed = stable_handle(id);
            auto* object = builder.CreateLoad(builder.getPtrTy(), address(id));
            if (!borrowed) {
                retain(object);
                hold_operand(object);
            }
            auto* value = assign_owned_slot(class_field_slot(object, *field), assignment, bound, {}, stored_at);
            if (!borrowed) {
                pending_references.pop_back();
                release(object);
            }
            return value;
        }
        auto* previous = bound.operation || assignment.overloaded_compound() ? load(id, bound.type) : nullptr;
        auto* value = assignment_value(assignment, bound, previous);

        // Protect the expression result if destruction reassigns the same slot.
        if (owns_handle(bound.type)) retain(value);
        store(id, value);
        if (stored_at) *stored_at = address(id);
        return assignment.postfix ? previous : value;
    }

    llvm::Value* function_emitter::emit_fallback(const binary_expression& binary, llvm::Value* left, llvm::Value* destination) {
        auto* present = llvm::BasicBlock::Create(builder.getContext(), "some", &function);
        auto* absent = llvm::BasicBlock::Create(builder.getContext(), "none", &function);
        auto* join = llvm::BasicBlock::Create(builder.getContext(), "optional.end", &function);
        const auto type = file.expression_for(binary.left)->converted_type();
        const bool pointer = nullable_pointer(type);
        builder.CreateCondBr(pointer ? builder.CreateIsNotNull(left) : optional_present(type, left), present, absent);
        builder.SetInsertPoint(present);
        auto* value = pointer || type == file.expression_for(binary.right)->converted_type() ? left : optional_payload(type, left);
        auto* storage = value->getType();
        builder.CreateBr(join);
        builder.SetInsertPoint(absent);
        auto* fallback = emit_expression(binary.right, destination);
        auto* end = builder.GetInsertBlock();
        builder.CreateBr(join);
        builder.SetInsertPoint(join);
        auto* result = builder.CreatePHI(storage, 2);
        result->addIncoming(value, present);
        result->addIncoming(fallback, end);
        return result;
    }

    void function_emitter::emit_discarded_fallback(const binary_expression& binary) {
        // Test the tag without copying or moving the payload. Only
        // temporaries created on the absent edge are cleaned up here.
        const auto type = file.expression_for(binary.left)->converted_type();
        auto* present = nullable_pointer(type) ? builder.CreateIsNotNull(emit_expression(binary.left)) :
            emit_presence_test(binary.left, type);
        auto* absent = llvm::BasicBlock::Create(builder.getContext(), "none", &function);
        auto* join = llvm::BasicBlock::Create(builder.getContext(), "optional.end", &function);
        builder.CreateCondBr(present, join, absent);
        builder.SetInsertPoint(absent);
        const auto keep = temporary_owners.size();
        emit_operation(binary.right);
        release_temporaries(keep);
        temporary_owners.resize(keep);
        builder.CreateBr(join);
        builder.SetInsertPoint(join);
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
        if (protects_faults()) raise_fault(file.source.fault_accesses->divide_by_zero);
        else {
            builder.CreateCall(module.getOrInsertFunction("llvm.trap", builder.getVoidTy()));
            builder.CreateUnreachable();
        }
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
        if (is_optional(operation.operand_type)) {
            // Both operands have been evaluated. An empty optional has no
            // readable payload, and an owning handle may be a sentinel.
            const auto type = operation.operand_type;
            auto* a = optional_present(type, left);
            auto* b = optional_present(type, right);
            auto* some = llvm::BasicBlock::Create(builder.getContext(), "optional.compare", &function);
            auto* empty = llvm::BasicBlock::Create(builder.getContext(), "optional.tags", &function);
            auto* done = llvm::BasicBlock::Create(builder.getContext(), "optional.end", &function);
            builder.CreateCondBr(builder.CreateAnd(a, b), some, empty);
            builder.SetInsertPoint(empty);
            auto* tags = builder.CreateICmpEQ(a, b);
            if (owns_handle(type)) {
                release(left);
                release(right);
            }
            builder.CreateBr(done);
            builder.SetInsertPoint(some);
            const auto payload = element_type(type);
            const auto comparison = payload == type_symbol::exception_type ? payload : compilation.declarations.representation(payload);
            auto* equal = emit_binary({double_equals, comparison, type_symbol::boolean}, optional_payload(type, left), optional_payload(type, right));
            if (is_class_type(payload)) {
                release(left);
                release(right);
            }
            auto* end = builder.GetInsertBlock();
            builder.CreateBr(done);
            builder.SetInsertPoint(done);
            auto* result = builder.CreatePHI(builder.getInt1Ty(), 2);
            result->addIncoming(tags, empty);
            result->addIncoming(equal, end);
            return operation.operation == double_equals ? result : builder.CreateNot(result);
        }
        if (operation.operand_type == type_symbol::exception_type && (operation.operation == double_equals || operation.operation == bang_equals)) {
            if (left->getType()->isStructTy()) left = exception_identity(left);
            if (right->getType()->isStructTy()) right = exception_identity(right);
            if (is_enum_type(operation.exception_enum)) {
                auto*& ordinal = operation.enum_on_left ? left : right;
                ordinal = builder.CreateAdd(ordinal, builder.getInt32(compilation.declarations.definition(operation.exception_enum).first_exception));
            }
            return operation.operation == double_equals ? builder.CreateICmpEQ(left, right) : builder.CreateICmpNE(left, right);
        }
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
        if (is_floating(operation.operand_type) && protects_faults()) {
            llvm::IRBuilderBase::FastMathFlagGuard saved(builder);
            builder.setIsFPConstrained(true);
            builder.setDefaultConstrainedExcept(llvm::fp::ebStrict);
            builder.setDefaultConstrainedRounding(llvm::RoundingMode::Dynamic);
            builder.setConstrainedFPFunctionAttr();
            auto* value = emit_scalar_binary(operation, left, right);
            return protect_native(llvm::cast<llvm::Instruction>(value));
        }
        return emit_scalar_binary(operation, left, right);
    }

    llvm::Value* function_emitter::emit_scalar_binary(bound_operator operation, llvm::Value* left, llvm::Value* right) {
        const bool real = is_floating(operation.operand_type);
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
