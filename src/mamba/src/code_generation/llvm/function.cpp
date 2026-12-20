#include <code_generation/llvm/assembly.h>
#include <code_generation/native_libraries.h>
#include <code_generation/llvm/debug_info.h>
#include <code_generation/llvm/emitter.h>
#include <code_analysis/binding/exceptions.h>
#include <messages.h>

#include <llvm/IR/Attributes.h>
#include <llvm/IR/CallingConv.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/TargetParser/Triple.h>

#include <algorithm>
#include <stdexcept>

namespace mamba::codegen {
    static_assert(max_integer_width == llvm::IntegerType::MAX_INT_BITS);

    namespace {
        void apply_abi(auto& function, const llvm::Module& module, external_abi abi, type_symbol result, std::size_t count, auto parameter_type) {
            const llvm::Triple target(module.getTargetTriple());
            if (abi == external_abi::system && target.isOSWindows() && target.getArch() == llvm::Triple::x86) {
                function.setCallingConv(llvm::CallingConv::X86_StdCall);
            }
            // The host may consume the entire register on return, including
            // the high bits of a subword result. Use the same rule at calls.
            if (!target.isX86() && !target.isOSDarwin() && !target.isARM() && !target.isThumb()) return;
            auto extension = [&](type_symbol type) {
                if (type == type_symbol::boolean) return llvm::Attribute::ZExt;
                if (!is_integer(type) || integer_width(type) >= 32 || target.isOSWindows()) return llvm::Attribute::None;
                return is_unsigned_integer(type) ? llvm::Attribute::ZExt : llvm::Attribute::SExt;
            };
            if (const auto attr = extension(result); attr != llvm::Attribute::None) function.addRetAttr(attr);
            for (std::size_t i = 0; i < count; ++i) {
                const auto type = parameter_type(i);
                if (const auto attr = extension(type); attr != llvm::Attribute::None) function.addParamAttr(i, attr);
            }
        }
    } // namespace

    void apply_callback_abi(llvm::CallInst& call, const function_signature& signature) {
        apply_abi(call, *call.getModule(), signature.abi, signature.result, signature.parameters.size(),
            [&](std::size_t i) { return signature.parameters[i]; });
    }

    llvm::Type* llvm_type(llvm::LLVMContext& context, type_symbol type, const compilation_context& compilation) {
        if (is_struct_type(type)) {
            const auto& record = compilation.declarations.native_definition(type);
            const auto layout = compilation.declarations.layout_of(type);
            if (record.is_union) return llvm::ArrayType::get(llvm::Type::getInt8Ty(context), layout.size);
            std::vector<llvm::Type*> fields;
            for (std::size_t i = 0; i < record.fields.size(); ++i) {
                const auto field = record.fields[i].second;
                fields.push_back(llvm_type(context, field, compilation));
                if (!layout.explicit_padding) continue;
                // A padding slot follows every field, even when empty. This
                // keeps the field index stable for both values and addresses.
                const auto next = i + 1 < record.fields.size() ? layout.offsets[i + 1] : layout.size;
                const auto end = layout.offsets[i] + compilation.declarations.layout_of(field).size;
                fields.push_back(llvm::ArrayType::get(llvm::Type::getInt8Ty(context), next - end));
            }
            return llvm::StructType::get(context, fields, layout.explicit_padding);
        }
        const auto& language = compilation.files.front().syntax.language;
        if (is_integer(type)) return llvm::IntegerType::get(context, integer_width(type));
        if (is_fixed_array(type)) return llvm::ArrayType::get(llvm_type(context, fixed_element(type), compilation), fixed_length(type));
        if (has_array_storage(type) || is_pointer(type) || is_function_pointer(type) || is_class_type(type))
            return llvm::PointerType::getUnqual(context);
        if (is_enum_type(type)) type = type_symbol::integer;
        switch (type) {
            case type_symbol::char8:     return llvm::Type::getInt8Ty(context);
            case type_symbol::char16:    return llvm::Type::getInt16Ty(context);
            case type_symbol::char32:
            case type_symbol::integer:   return llvm::Type::getInt32Ty(context);
            case type_symbol::boolean:   return llvm::Type::getInt1Ty(context);
            case type_symbol::real:      return llvm::Type::getDoubleTy(context);
            case type_symbol::string_view:
            case type_symbol::string16_view:
            case type_symbol::string32_view: {
                auto* ptr = llvm::PointerType::getUnqual(context);
                return llvm::StructType::get(context, { ptr, llvm::IntegerType::get(context, integer_width(usize_type)) });
            }
            case type_symbol::string16:
            case type_symbol::string32:
            case type_symbol::null_pointer:
            case type_symbol::string:    return llvm::PointerType::getUnqual(context);
            case type_symbol::void_type: return llvm::Type::getVoidTy(context);
            case type_symbol::register_value:
            case type_symbol::machine_operand:
            case type_symbol::error:     throw std::logic_error(language(msg::invalid_type));
        }
        throw std::logic_error(language(msg::unrecognized_type));
    }

    llvm::Function& declare_function(llvm::Module& module, const compilation_context& compilation, symbol_id id, std::size_t index) {
        const auto& symbol = compilation[id];
        const auto* external = compilation.function_syntax(id).external();
        const auto linkage_name = external && external->dynamic() ? ".jvav.import." + symbol.name
            : external ? std::string(compilation.external_name(id)) : compilation.runtime_name(id, index);
        const bool dllimport = external && external->imported && !external->dynamic() &&
            llvm::Triple(module.getTargetTriple()).isOSWindows() && coff_import_image(external->imported->library);
        if (auto* existing = module.getFunction(linkage_name)) {
            if (dllimport) existing->setDLLStorageClass(llvm::GlobalValue::DLLImportStorageClass);
            return *existing;
        }

        const auto& signature = std::get<function_symbol>(symbol.value);
        auto& context = module.getContext();
        std::vector<llvm::Type*> parameters;
        const auto runtime_parameters = compilation.runtime_parameters(id);
        for (const auto parameter : runtime_parameters) {
            const auto& param = std::get<parameter_symbol>(compilation[parameter].value);
            parameters.push_back(!param.by_address() ? llvm_type(context, param.type, compilation) : llvm::PointerType::getUnqual(context));
        }

        // A borrowed block can throw at any call site, even when the default
        // method itself has no other source of exceptions.
        if (!signature.is_noexcept() || std::ranges::any_of(compilation.function_syntax(id).parameters, &parameter::inline_block))
            parameters.push_back(llvm::PointerType::getUnqual(context));
        auto* result = llvm_type(context, signature.return_type, compilation);
        auto* type = llvm::FunctionType::get(result, parameters, external && external->c_variadic);
        const auto linkage = compilation.function_syntax(id).contracts.file_private && !compilation.closure_layouts
            ? llvm::GlobalValue::InternalLinkage : llvm::GlobalValue::ExternalLinkage;
        auto* function = llvm::Function::Create(type, linkage, linkage_name, module);
        if (dllimport) function->setDLLStorageClass(llvm::GlobalValue::DLLImportStorageClass);
        if (!external && is_class_type(signature.return_type))
            function->addFnAttr("jvav.returns_owned_class");
        if (compilation.function_syntax(id).contracts.constant_time) {
            const llvm::Triple triple(module.getTargetTriple());
            if (triple.getArch() != llvm::Triple::x86_64 && triple.getArch() != llvm::Triple::aarch64)
                throw std::invalid_argument(compilation.files[id.file_index].syntax.language(msg::constant_time_target));
            // Keep the checked body separate from possibly branching callers.
            function->addFnAttr("jvav.constant_time");
            function->addFnAttr(llvm::Attribute::NoInline);
            function->addFnAttr(llvm::Attribute::OptimizeNone);
        }
        if (compilation.files[id.file_index].crypto_primitives && !compilation.function_syntax(id).contracts.constant_time) {
            function->addFnAttr("jvav.crypto_primitive");
            function->addFnAttr(llvm::Attribute::NoInline);
        }
        if (function->hasFnAttribute("jvav.constant_time") || function->hasFnAttribute("jvav.crypto_primitive")) {
            // Only the address and length travel across a call as public data.
            for (std::size_t i = 0; i < runtime_parameters.size(); ++i) {
                const auto& param = std::get<parameter_symbol>(compilation[runtime_parameters[i]].value);
                if (compilation.declarations.span_pointer(param.type) != type_symbol::error)
                    function->addParamAttr(i, llvm::Attribute::get(context, "jvav.span"));
            }
        }
        apply_abi(*function, module, external ? external->abi : external_abi::c, signature.return_type, runtime_parameters.size(), [&](std::size_t i) {
            const auto& parameter = std::get<parameter_symbol>(compilation[runtime_parameters[i]].value);
            return !parameter.by_address() ? parameter.type : pointer_to(type_symbol::void_type);
        });
        // A Jvav exception returns a status through the native ABI.
        if ((signature.noreturn || signature.inferred_noreturn) && signature.is_noexcept()) function->addFnAttr(llvm::Attribute::NoReturn);
        return *function;
    }

    function_emitter::function_emitter(llvm::Function& function, const compilation_context& compilation, function_body file, const addresses& globals, const native_assembly& assembly, debug_info* debug) :
        function(function), module(*function.getParent()), builder(module.getContext()),
        compilation(compilation), file(file), globals(globals), assembly(assembly), debug(debug) {}

    void function_emitter::emit(const control_flow_graph& graph, std::span<const symbol_id> parameters) {
        if (assembly.emit_body(builder, function, graph)) return;

        // Use a separate prologue so all stack slots dominate every use, even
        // when the graph stores a join block before one of its predecessors.
        auto* entry = llvm::BasicBlock::Create(module.getContext(), "entry", &function);
        builder.SetInsertPoint(entry);
        for (auto& argument : function.args()) {
            if (argument.getArgNo() == parameters.size()) {
                exception_output = &argument;
                argument.setName("exception.out");
                builder.CreateStore(builder.getInt32(0), exception_output);
                continue;
            }
            const auto id = parameters[argument.getArgNo()];
            const auto& parameter = compilation[id];
            argument.setName(parameter.name);
            const auto& param = std::get<parameter_symbol>(parameter.value);
            if (param.by_address()) {
                locals.emplace(id.index, &argument);
            } else {
                allocate_local(id, param.type);
                builder.CreateStore(&argument, address(id));
            }
            if (debug) debug->declare_local(builder, address(id), id, param.type, argument.getArgNo() + 1);
        }

        std::vector<symbol_id> fields;
        blocks.resize(graph.blocks.size());
        for (std::size_t i = 0; i < graph.blocks.size(); ++i) {
            const auto& block = graph.blocks[i];
            if (!block.reachable) continue;

            blocks[i] = llvm::BasicBlock::Create(module.getContext(), "block." + std::to_string(i), &function);
            for (const auto node : block.operations) {
                if (!std::holds_alternative<variable_declaration>(file.syntax.tree[node].value)) continue;
                const auto id = file.symbol_for(node).value();
                if (globals.contains(id.index)) continue;

                const auto& variable = std::get<variable_symbol>(compilation[id].value);
                if (variable.borrowed_field) fields.push_back(id);
                else allocate_local(id, variable.type.value());
            }
        }
        // Field aliases are fixed offsets into enclosing storage. Compute
        // addresses in declaration order, before branching into the body.
        std::ranges::sort(fields, {}, &symbol_id::index);
        for (auto id : fields)
            locals.emplace(id.index, emit_address(*std::get<variable_symbol>(compilation[id].value).borrowed_field));
        // The CFG can allocate a join before either arm. Symbol indices
        // follow declarations, so exits unwind initialized slots in reverse.
        std::ranges::sort(local_references, std::greater{}, &symbol_id::index);
        builder.CreateBr(blocks[graph.entry.index]);

        for (std::size_t i = 0; i < graph.blocks.size(); ++i) {
            if (!blocks[i]) continue;
            builder.SetInsertPoint(blocks[i]);
            if (debug) builder.SetCurrentDebugLocation(llvm::DILocation::get(module.getContext(), 0, 0, function.getSubprogram()));
            const auto& leaving = graph.blocks[i].release_on_entry;
            for (auto it = leaving.rbegin(); it != leaving.rend(); ++it) {
                const auto id = file.symbol_for(*it).value();
                const auto slot = locals.find(id.index);
                if (slot == locals.end()) continue; // Global or unreachable declaration.
                release(builder.CreateLoad(builder.getPtrTy(), slot->second));
                builder.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), slot->second);
            }
            handlers.clear();
            for (const auto& target : graph.blocks[i].handlers) handlers.push_back({ target.pattern, blocks[target.target.index], 0 });
            for (const auto node : graph.blocks[i].operations) {
                emit_operation(node);
                release_temporaries();
                temporary_owners.clear();
            }
            emit_terminator(graph.blocks[i].terminator);
            temporary_owners.clear();
        }
    }

    llvm::Value* function_emitter::exception_address() {
        if (!exception_slot) {
            llvm::IRBuilderBase::InsertPointGuard guard(builder);
            builder.SetInsertPoint(&function.getEntryBlock(), function.getEntryBlock().begin());
            exception_slot = builder.CreateAlloca(builder.getInt32Ty(), nullptr, "exception");
        }
        return exception_slot;
    }

    void function_emitter::propagate(llvm::Value* code) {
        builder.CreateStore(code, exception_address());
        // An expression handler resumes with the operands evaluated outside
        // the protected expression still alive. A statement handler keeps none.
        auto live = pending_references.size();
        auto owners_live = temporary_owners.size();
        for (const auto& target : handlers) {
            while (live > target.keep) release(pending_references[--live]);
            if (target.keep_owners < owners_live) {
                release_temporaries(target.keep_owners);
                owners_live = target.keep_owners;
            }
            if (!target.pattern) {
                builder.CreateBr(target.destination);
                return;
            }
            const auto range = exception_pattern(compilation, file.source, target.pattern);
            auto* offset = builder.CreateSub(code, builder.getInt32(range.first));
            auto* matches = builder.CreateICmpULE(offset, builder.getInt32(range.last - range.first));
            auto* next = llvm::BasicBlock::Create(builder.getContext(), "catch.next", &function);
            builder.CreateCondBr(matches, target.destination, next);
            builder.SetInsertPoint(next);
        }
        if (!exception_output) {
            // Static analysis proved that the preceding handlers are exhaustive.
            builder.CreateUnreachable();
            return;
        }
        while (live) release(pending_references[--live]);
        if (owners_live) release_temporaries();
        release_locals();
        builder.CreateStore(code, exception_output);
        if (function.getReturnType()->isVoidTy()) builder.CreateRetVoid();
        else builder.CreateRet(llvm::Constant::getNullValue(function.getReturnType()));
    }

    void function_emitter::allocate_local(symbol_id id, type_symbol type) {
        auto* storage_type = llvm_type(module.getContext(), type, compilation);
        auto* slot = builder.CreateAlloca(storage_type, nullptr, compilation[id].name + ".addr");
        if (is_struct_type(type) || is_fixed_array(type))
            slot->setAlignment(llvm::Align(compilation.declarations.layout_of(type).alignment));
        locals.emplace(id.index, slot);
        const auto* parameter = std::get_if<parameter_symbol>(&compilation[id].value);
        if (is_reference_type(type) && !(parameter && parameter->borrowed_handle())) {
            // Exits can bypass the declaration, or a loop can initialize it again.
            builder.CreateStore(llvm::Constant::getNullValue(storage_type), slot);
            local_references.push_back(id);
        }
    }

    // A temporary owner can back a call argument until the full expression
    // finishes. Entry slots also cover skipped branches and exception edges.
    void function_emitter::keep_until_expression_end(llvm::Value* value) {
        llvm::IRBuilder<> entry(&function.getEntryBlock(), function.getEntryBlock().begin());
        auto* slot = entry.CreateAlloca(builder.getPtrTy(), nullptr, "temporary.owner");
        entry.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), slot);
        builder.CreateStore(value, slot);
        temporary_owners.push_back(slot);
    }

    void function_emitter::release_temporaries(std::size_t keep) {
        for (auto i = temporary_owners.size(); i > keep; --i) {
            auto* slot = temporary_owners[i - 1];
            release(builder.CreateLoad(builder.getPtrTy(), slot));
            builder.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), slot);
        }
    }

    void function_emitter::release_locals() {
        for (auto id : local_references) release(builder.CreateLoad(builder.getPtrTy(), address(id)));
    }

    llvm::Value* function_emitter::address(symbol_id id) const {
        if (const auto found = locals.find(id.index); found != locals.end()) return found->second;
        return globals.at(id.index);
    }

    void function_emitter::emit_bound_instruction(node_id node, const assembly_expression& code) {
        const auto& op = code.instructions.front();
        const auto& bindings = file.source.instruction_values;
        const bool arm = code.target == instruction_set::aarch64;
        const bool tied = !arm && op.mnemonic != "mov";
        llvm::SmallVector<llvm::Type*> types;
        llvm::SmallVector<llvm::Value*> inputs;
        llvm::Type* result = builder.getVoidTy();
        std::optional<symbol_id> output;
        std::string text = op.mnemonic, constraints;
        bool control = false;
        for (std::size_t i = 0; i < op.operands.size(); ++i) {
            text += i ? ", " : " ";
            const auto binding = bindings.find({node.index, i});
            if (binding == bindings.end()) {
                // The binder permits only fixed control register names here.
                text += op.operands[i];
                control = true;
                continue;
            }
            const auto id = binding->second;
            const auto& symbol = compilation[id].value;
            const auto* param = std::get_if<parameter_symbol>(&symbol);
            const auto type = param ? param->type : *std::get<variable_symbol>(symbol).type;
            const auto index = std::to_string(inputs.size() + output.has_value());
            text += arm && integer_width(type) == 32 ? "${" + index + ":w}" : "$" + index;
            if (!i) {
                output = id;
                result = llvm_type(module.getContext(), type, compilation);
                constraints = "=r";
                if (!tied) continue;
            }
            if (!constraints.empty()) constraints += ',';
            constraints += i ? "r" : "0";
            inputs.push_back(load(id, type));
            types.push_back(inputs.back()->getType());
        }
        if (control) constraints += ",~{memory}";
        if (tied) constraints += ",~{flags}";
        auto* signature = llvm::FunctionType::get(result, types, false);
        auto* instruction = llvm::InlineAsm::get(signature, text, constraints, true, false,
            arm ? llvm::InlineAsm::AD_ATT : llvm::InlineAsm::AD_Intel);
        auto* value = builder.CreateCall(instruction, inputs);
        if (output) store(*output, value);
    }

    void function_emitter::emit_operation(node_id node) {
        if (debug) debug->mark(builder, file.syntax.tree[node].span);
        const auto& syntax = file.syntax.tree[node].value;
        if (const auto* code = std::get_if<assembly_expression>(&syntax)) {
            if (code->bound_operands) emit_bound_instruction(node, *code);
            else assembly.emit(builder, *code);
            return;
        }
        if (const auto* expr = file.expression_for(node); expr && expr->evaluated_void) return;
        if (const auto* declaration = std::get_if<variable_declaration>(&syntax)) {
            const auto type = file.expression_for(declaration->initializer)->type;
            const auto id = file.symbol_for(node).value();
            if (debug && !globals.contains(id.index))
                debug->declare_local(builder, address(id), id, std::get<variable_symbol>(compilation[id].value).type.value());
            if (std::get<variable_symbol>(compilation[id].value).borrowed_field) return;
            if (is_fixed_array(type)) {
                auto* slot = address(id);
                const auto& items = std::get<array_expression>(file.syntax.tree[declaration->initializer].value).elements;
                auto* storage = llvm_type(module.getContext(), type, compilation);
                // An aggregate zero store can turn into a libc memset even
                // in an otherwise freestanding program using only byte I/O.
                if (items.empty() && !llvm::isa<llvm::GlobalVariable>(slot)) {
                    // Static arrays already have a zero initializer. Replaying
                    // it at startup could erase allocations made by an earlier module.
                    const auto bytes = module.getDataLayout().getTypeAllocSize(storage).getFixedValue();
                    builder.CreateMemSetInline(slot, llvm::Align(1), builder.getInt8(0), builder.getInt64(bytes));
                }
                for (std::size_t i = 0; i < items.size(); ++i) {
                    auto* target = builder.CreateGEP(storage, slot, { builder.getInt32(0), builder.getInt32(i) });
                    builder.CreateStore(emit_expression(items[i]), target);
                }
                return;
            }
            auto* initial = emit_expression(declaration->initializer);
            store(id, initial);
            return;
        }

        auto* discarded = emit_expression(node);
        if (discarded && is_reference_type(file.expression_for(node)->converted_type())) release(discarded);
    }

    void function_emitter::emit_terminator(const block_terminator& terminator) {
        if (const auto* raised = std::get_if<throw_terminator>(&terminator)) {
            if (debug) debug->mark(builder, file.syntax.tree[raised->expression].span);
            auto* ordinal = emit_expression(raised->expression);
            const auto type = file.expression_for(raised->expression)->type;
            propagate(builder.CreateAdd(ordinal, builder.getInt32(compilation.declarations.definition(type).first_exception)));
            return;
        }
        if (const auto* end = std::get_if<unreachable_terminator>(&terminator)) {
            if (end->trap) builder.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
            builder.CreateUnreachable();
            return;
        }
        if (const auto* edge = std::get_if<jump>(&terminator)) {
            builder.CreateBr(blocks[edge->target.index]);
            return;
        }
        if (const auto* branch = std::get_if<conditional_jump>(&terminator)) {
            if (debug) debug->mark(builder, file.syntax.tree[branch->condition].span);
            auto* condition = emit_expression(branch->condition);
            release_temporaries();
            if (function.hasFnAttribute("jvav.constant_time")) {
                const auto index = branch->condition.index;
                const auto choice = file.source.constant_time_choices.find(index);
                if (choice != file.source.constant_time_choices.end())
                    return emit_return_choice(condition, choice->second);
                if (!file.source.constant_time_loops.contains(index))
                    throw std::invalid_argument(file.syntax.language(msg::constant_time_control));
                auto* test = builder.CreateCondBr(condition, blocks[branch->if_true.index], blocks[branch->if_false.index]);
                test->setMetadata("jvav.public", llvm::MDNode::get(builder.getContext(), {}));
                return;
            }
            builder.CreateCondBr(condition, blocks[branch->if_true.index], blocks[branch->if_false.index]);
            return;
        }

        // Evaluate the result while every local is still alive. A reference result
        // carries its own reference across the return boundary.
        llvm::Value* result = nullptr;
        if (const auto* exit = std::get_if<return_terminator>(&terminator)) {
            if (debug) debug->mark(builder, file.syntax.tree[exit->statement].span);
            const auto& statement = std::get<return_statement>(file.syntax.tree[exit->statement].value);
            if (statement.expression) {
                const auto node = *statement.expression;
                const auto id = file.symbol_for(node);
                // Move a local owner out before unwinding. A borrowed parameter or
                // global needs a separate owning reference across the return.
                if (id && is_class_type(file.expression_for(node)->type) &&
                    std::holds_alternative<name_expression>(file.syntax.tree[node].value) &&
                    std::ranges::find(local_references, *id) != local_references.end()) {
                    result = builder.CreateLoad(builder.getPtrTy(), address(*id));
                    builder.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), address(*id));
                } else result = emit_expression(node);
            }
        }
        release_temporaries();
        release_locals();
        if (result) builder.CreateRet(result);
        else builder.CreateRetVoid();
    }

    llvm::Value* function_emitter::load(symbol_id id, type_symbol type) {
        auto* value = builder.CreateLoad(llvm_type(module.getContext(), type, compilation), address(id), compilation[id].name);
        const auto& symbol = compilation[id].value;
        const auto* param = std::get_if<parameter_symbol>(&symbol);
        if (param ? param->by_address() : std::get<variable_symbol>(symbol).borrowed_field.has_value())
            value->setAlignment(llvm::Align(1));
        if (is_reference_type(type)) retain(value);
        return value;
    }

    void function_emitter::store(symbol_id id, llvm::Value* value) {
        auto* slot = address(id);
        const auto& symbol = compilation[id].value;
        const auto* param = std::get_if<parameter_symbol>(&symbol);
        const auto type = param ? param->type : *std::get<variable_symbol>(symbol).type;
        if (is_reference_type(type)) release(builder.CreateLoad(builder.getPtrTy(), slot));
        auto* write = builder.CreateStore(value, slot);
        if (param ? param->by_address() : std::get<variable_symbol>(symbol).borrowed_field.has_value()) write->setAlignment(llvm::Align(1));
    }

    void function_emitter::retain(llvm::Value* value) {
        auto helper = module.getOrInsertFunction("std.detail.native.retain", builder.getVoidTy(), builder.getPtrTy());
        builder.CreateCall(helper, { value });
    }

    void function_emitter::release(llvm::Value* value) {
        auto helper = module.getOrInsertFunction("std.detail.native.release", builder.getVoidTy(), builder.getPtrTy());
        builder.CreateCall(helper, { value });
    }
} // namespace mamba::codegen
