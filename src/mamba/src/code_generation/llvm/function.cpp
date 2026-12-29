#include "exception_abi.h"
#include <code_generation/llvm/assembly.h>
#include <code_generation/native_libraries.h>
#include <code_generation/llvm/debug_info.h>
#include <code_generation/llvm/emitter.h>
#include <code_generation/llvm/reference_elision.h>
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
        void apply_abi(auto& function, const llvm::Module& module, const declaration_index& types, external_abi abi, type_symbol result, std::size_t count, auto parameter_type) {
            const llvm::Triple target(module.getTargetTriple());
            if (abi == external_abi::system && target.isOSWindows() && target.getArch() == llvm::Triple::x86) {
                function.setCallingConv(llvm::CallingConv::X86_StdCall);
            }
            // The host may consume the entire register on return, including
            // the high bits of a subword result. Use the same rule at calls.
            if (!target.isX86() && !target.isOSDarwin() && !target.isARM() && !target.isThumb()) return;
            auto extension = [&](type_symbol type) {
                type = types.representation(type);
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

    void apply_callback_abi(llvm::CallInst& call, const function_signature& signature, const declaration_index& types) {
        apply_abi(call, *call.getModule(), types, signature.abi, signature.result, signature.parameters.size(),
            [&](std::size_t i) { return signature.parameters[i]; });
    }

    llvm::Type* llvm_type(llvm::LLVMContext& context, type_symbol type, const compilation_context& compilation) {
        type = compilation.declarations.representation(type);
        if (is_struct_type(type)) {
            const auto& record = compilation.declarations.native_definition(type);
            const auto layout = compilation.declarations.layout_of(type);
            if (!record.variants.empty()) {
                auto* word = llvm::IntegerType::get(context, 8 * std::min<std::size_t>(layout.alignment, 8));
                return llvm::ArrayType::get(word, layout.size / (word->getBitWidth() / 8));
            }
            if (record.is_union || (!record.enum_owner.empty() && record.fields.empty())) return llvm::ArrayType::get(llvm::Type::getInt8Ty(context), layout.size);
            auto* pointer = llvm::PointerType::getUnqual(context);
            if (record.erased()) return llvm::StructType::get(context, { pointer, pointer });
            std::vector<llvm::Type*> fields;
            if (record.base != type_symbol::error || record.polymorphic) {
                auto* prefix = record.base != type_symbol::error ? llvm_type(context, record.base, compilation) : pointer;
                fields.push_back(prefix);
                if (layout.explicit_padding) {
                    const auto bytes = record.base != type_symbol::error ? compilation.declarations.layout_of(record.base).size : sizeof(void*);
                    const auto next = record.fields.empty() ? layout.size : layout.offsets.front();
                    fields.push_back(llvm::ArrayType::get(llvm::Type::getInt8Ty(context), next - bytes));
                }
            }
            for (std::size_t i = 0; i < record.fields.size(); ++i) {
                const auto field = record.storage_type(i);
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
        if (inline_optional(type))
            return llvm::StructType::get(context, { llvm::Type::getInt1Ty(context), llvm_type(context, element_type(type), compilation) });
        if (has_array_storage(type) || is_pointer(type) || is_function_pointer(type) || is_class_type(type))
            return llvm::PointerType::getUnqual(context);
        if (is_enum_type(type)) type = type_symbol::integer;
        switch (type) {
            case type_symbol::byte_type:
            case type_symbol::char8:     return llvm::Type::getInt8Ty(context);
            case type_symbol::char16:    return llvm::Type::getInt16Ty(context);
            case type_symbol::char32:
            case type_symbol::exception_type:
            case type_symbol::integer:   return llvm::Type::getInt32Ty(context);
            case type_symbol::boolean:   return llvm::Type::getInt1Ty(context);
            case type_symbol::single:    return llvm::Type::getFloatTy(context);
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
            case type_symbol::reflection:
            case type_symbol::error:     throw std::logic_error(language(msg::invalid_type));
        }
        throw std::logic_error(language(msg::unrecognized_type));
    }

    bool indirect_parameter(const compilation_context& compilation, const parameter_symbol& parameter) {
        return !parameter.by_address() && compilation.declarations.indirect_result(parameter.type) &&
            !compilation.function_syntax(parameter.function).external();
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
            parameters.push_back(param.by_address() || indirect_parameter(compilation, param) ? llvm::PointerType::getUnqual(context) : llvm_type(context, param.type, compilation));
        }

        // Return address-sensitive values directly in the caller's storage.
        const bool indirect = !external && compilation.function_syntax(id).result_reference == borrow_kind::none &&
            compilation.declarations.indirect_result(signature.return_type);
        const auto& syntax = compilation.function_syntax(id);
        const bool constructs_class = is_class_type(signature.return_type) && syntax.constructor != constructor_kind::none;
        const bool field_storage = syntax.constructor != constructor_kind::none && std::ranges::any_of(syntax.parameters, [&](const auto& parameter) {
            return parameter.primary_field && compilation.declarations.indirect_result(compilation.declarations.native_definition(signature.return_type).storage_type(*parameter.primary_field));
        });
        const bool class_constructor = constructs_class && (field_storage || compilation.declarations.native_definition(signature.return_type).hierarchy());
        if (indirect || class_constructor) parameters.push_back(llvm::PointerType::getUnqual(context));
        // A borrowed block can throw at any call site, even when the default
        // method itself has no other source of exceptions.
        const bool borrowed_block = std::ranges::any_of(syntax.parameters, &parameter::inline_block);
        if (!signature.is_noexcept() || borrowed_block)
            parameters.push_back(llvm::PointerType::getUnqual(context));
        const bool reference = compilation.function_syntax(id).result_reference != borrow_kind::none;
        auto* result = reference ? llvm::PointerType::getUnqual(context) :
            indirect ? llvm::Type::getVoidTy(context) : llvm_type(context, signature.return_type, compilation);
        auto* type = llvm::FunctionType::get(result, parameters, external && external->c_variadic);
        const auto linkage = compilation.function_syntax(id).contracts.file_private && !compilation.closure_layouts &&
            !compilation.files[id.file_index].address_arguments.contains(id.index) && !compilation.files[id.file_index].function_arguments.contains(id.index)
            ? llvm::GlobalValue::InternalLinkage : llvm::GlobalValue::ExternalLinkage;
        auto* function = llvm::Function::Create(type, linkage, linkage_name, module);
        for (std::size_t i = 0; i < runtime_parameters.size(); ++i) {
            const auto& parameter = std::get<parameter_symbol>(compilation[runtime_parameters[i]].value);
            if (parameter.borrowed_handle()) function->addParamAttr(i, llvm::Attribute::get(context, borrowed_class));
            if (i == 0 && (signature.coroutine_method == "done" || signature.coroutine_method == "result") &&
                compilation.declarations.awaited_type(parameter.type) != type_symbol::error && !parameter.by_address())
                function->addFnAttr("jvav.completion", signature.coroutine_method);
        }
        if (indirect) function->addFnAttr("jvav.indirect_result");
        if (class_constructor) function->addFnAttr("jvav.class_destination");
        if (field_storage) function->addFnAttr("jvav.field_destination");
        if (dllimport) function->setDLLStorageClass(llvm::GlobalValue::DLLImportStorageClass);
        if (reference) function->addFnAttr("jvav.reference_result");
        if (!reference && !external && is_class_type(signature.return_type))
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
        apply_abi(*function, module, compilation.declarations, external ? external->abi : external_abi::c, reference ? pointer_to(type_symbol::void_type) : signature.return_type, runtime_parameters.size(), [&](std::size_t i) {
            const auto& parameter = std::get<parameter_symbol>(compilation[runtime_parameters[i]].value);
            return parameter.by_address() || indirect_parameter(compilation, parameter) ? pointer_to(type_symbol::void_type) : parameter.type;
        });
        // Keep the logical exception parameter through closure and coroutine lowering.
        // Virtual calls and foreign boundaries require their original function type.
        if (!external && !signature.is_noexcept() && !syntax.resumable() && !signature.virtual_slot && !syntax.modifiers.dispatch()) {
            function->addFnAttr("jvav.exception_out");
            if (!borrowed_block && signature.exceptions.size() == 1 && result->isPointerTy())
                mark_single_exception(*function, signature.return_type, exception_code(compilation, *signature.exceptions.begin()));
        }
        if (!syntax.resumable() && (signature.noreturn || signature.inferred_noreturn) && signature.is_noexcept()) function->addFnAttr(llvm::Attribute::NoReturn);
        return *function;
    }

    function_emitter::function_emitter(llvm::Function& function, const compilation_context& compilation, function_body file, const addresses& globals, const native_assembly& assembly, debug_info* debug) :
        function(function), module(*function.getParent()), builder(module.getContext()),
        compilation(compilation), file(file), globals(globals), assembly(assembly), debug(debug) {}

    void function_emitter::emit(const control_flow_graph& graph, std::span<const symbol_id> parameters, const detail::field_relations* proofs) {
        relations = proofs;
        if (assembly.emit_body(builder, function, graph)) return;

        // Use a separate prologue so all stack slots dominate every use, even
        // when the graph stores a join block before one of its predecessors.
        auto* entry = llvm::BasicBlock::Create(module.getContext(), "entry", &function);
        builder.SetInsertPoint(entry);
        if (!parameters.empty()) {
            const auto& first = std::get<parameter_symbol>(compilation[parameters.front()].value);
            const auto& signature = std::get<function_symbol>(compilation[first.function].value);
            const auto effect = signature.allocation;
            if (effect == allocation_effect::construct_at || effect == allocation_effect::destroy_at) {
                // These are the two lifetime boundaries for uninitialized
                // allocator storage. Starting a lifetime never drops old bits.
                const auto type = pointee(std::get<parameter_symbol>(compilation[parameters[1]].value).type);
                auto* address = function.getArg(1);
                if (effect == allocation_effect::destroy_at) drop(type, address);
                else if (indirect_parameter(compilation, std::get<parameter_symbol>(compilation[parameters[2]].value))) {
                    function.addFnAttr("jvav.relocate");
                    transfer(type, function.getArg(2), address, value_transfer::relocate);
                } else builder.CreateAlignedStore(function.getArg(2), address, llvm::Align(1));
                builder.CreateRetVoid();
                return;
            }
            if (compilation.function_syntax(first.function).dynamic_dispatch) {
                if (compilation.declarations.erased(first.type)) emit_dispatch(first);
                else builder.CreateUnreachable();
                return;
            }
        }
        assembly.prepare_caller(builder, graph);
        for (auto& argument : function.args()) {
            if (argument.getArgNo() == parameters.size() && function.hasFnAttribute("jvav.class_destination")) {
                class_destination = &argument;
                class_destination->setName("this.storage");
                continue;
            }
            if (&argument == yield_slot) continue;
            if (argument.getArgNo() == parameters.size() && function.hasFnAttribute("jvav.indirect_result")) {
                result_slot = &argument;
                result_slot->setName("result.out");
                continue;
            }
            if (argument.getArgNo() >= parameters.size()) {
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
                const bool supplied = indirect_parameter(compilation, param);
                allocate_local(id, param.type, supplied ? &argument : nullptr);
                if (!supplied) builder.CreateStore(&argument, address(id));
                if (active_locals.contains(id.index)) builder.CreateStore(builder.getTrue(), active_locals.at(id.index));
            }
            if (debug) debug->declare_local(builder, address(id), id, param.type, argument.getArgNo() + 1);
        }

        prepare_blocks(graph);
        emit_blocks(graph);
        // A later block can be the first to request a borrow. Cover all
        // normal and exceptional returns, including ones emitted earlier.
        if (object_borrows) {
            auto end = module.getOrInsertFunction("std.detail.native.end_object_borrows", builder.getVoidTy(), builder.getPtrTy());
            for (auto& block : function) {
                if (auto* exit = llvm::dyn_cast_or_null<llvm::ReturnInst>(block.getTerminator())) {
                    builder.SetInsertPoint(exit);
                    builder.CreateCall(end, { builder.CreateLoad(builder.getPtrTy(), object_borrows) });
                }
            }
        }
    }

    void function_emitter::prepare_blocks(const control_flow_graph& graph) {
        blocks.resize(graph.blocks.size());
        for (std::size_t i = 0; i < graph.blocks.size(); ++i) {
            const auto& block = graph.blocks[i];
            if (!block.reachable) continue;

            blocks[i] = llvm::BasicBlock::Create(module.getContext(), "block." + std::to_string(i), &function);
            for (const auto node : block.operations) {
                if (!std::holds_alternative<variable_declaration>(file.syntax.tree[node].value)) continue;
                const auto id = file.symbol_for(node).value();
                if (globals.contains(id.index) || locals.contains(id.index)) continue;

                const auto& variable = std::get<variable_symbol>(compilation[id].value);
                const auto& decl = std::get<variable_declaration>(file.syntax.tree[node].value);
                if (decl.constructing) {
                    const auto* call = std::get_if<call_expression>(&file.syntax.tree[decl.initializer].value);
                    if (call && call->uninitialized) {
                        constructing = id;
                        const auto type = variable.type.value();
                        const auto& record = compilation.declarations.native_definition(type);
                        constructing_type = type;
                        if (is_struct_type(record.base) && compilation.declarations.needs_drop(record.base)) base_ready = active_flag();
                        const auto order = compilation.declarations.initialization_order(type);
                        for (auto j : order.fields) active_fields.emplace(j, active_flag());
                        if (order.bytes()) {
                            llvm::IRBuilder<> entry(&function.getEntryBlock(), function.getEntryBlock().begin());
                            initialized_count = entry.CreateAlloca(builder.getInt32Ty(), nullptr, "initialized.count");
                            entry.CreateStore(builder.getInt32(0), initialized_count);
                        }
                    }
                }
                if (variable.borrowed_from) continue;
                if (variable.borrowed_field) {
                    locals.emplace(id.index, storage(pointer_to(type_symbol::void_type)));
                    local_references.push_back(id);
                } else allocate_local(id, variable.type.value());
            }
        }
        // The CFG can allocate a join before either arm. Symbol indices
        // follow declarations, so exits unwind initialized slots in reverse.
        std::ranges::sort(local_references, std::greater{}, &symbol_id::index);
    }

    void function_emitter::emit_blocks(const control_flow_graph& graph, llvm::Value* result, const bound_expression* value) {
        const auto outer = handlers;
        const auto keep = temporary_owners.size();
        for (const auto& loop : graph.loops)
            loop_targets[loop.owner.index] = { &graph, blocks[loop.exit.index], blocks[loop.resume.index], loop.yields ? result : nullptr,
                value && loop.yields ? value->type : type_symbol::void_type, loop.yields && value && value->optional_exit, pending_references.size(), keep };
        builder.CreateBr(blocks[graph.entry.index]);

        for (std::size_t i = 0; i < graph.blocks.size(); ++i) {
            if (!blocks[i] || (value && i == graph.fallthrough.index)) continue;
            builder.SetInsertPoint(blocks[i]);
            if (debug) builder.SetCurrentDebugLocation(llvm::DILocation::get(module.getContext(), 0, 0, function.getSubprogram()));
            const auto& leaving = graph.blocks[i].release_on_entry;
            for (auto it = leaving.rbegin(); it != leaving.rend(); ++it) {
                const auto id = file.symbol_for(*it).value();
                const auto slot = locals.find(id.index);
                if (slot == locals.end()) continue; // Global or unreachable declaration.
                release_local(id);
            }
            handlers.clear();
            for (const auto& target : graph.blocks[i].handlers)
                handlers.push_back({ target.pattern, blocks[target.target.index], pending_references.size(), keep });
            handlers.insert(handlers.end(), outer.begin(), outer.end());
            for (const auto node : graph.blocks[i].operations) {
                emit_operation(node);
                release_temporaries(keep);
                temporary_owners.resize(keep);
            }
            if (const auto yielded = graph.blocks[i].yielded) {
                auto* payload = emit_expression(*yielded, value && value->optional_exit ? payload_address(value->type, result) : result);
                if (result && payload) builder.CreateStore(value->optional_exit ? optional_some(value->type, payload) : payload, result);
            }
            if (graph.blocks[i].loop_exit && std::holds_alternative<unreachable_terminator>(graph.blocks[i].terminator))
                emit_transfer(*graph.blocks[i].loop_exit);
            else emit_terminator(graph.blocks[i].terminator, keep);
            temporary_owners.resize(keep);
        }
        handlers = outer;
        for (const auto& loop : graph.loops) loop_targets.erase(loop.owner.index);
    }

    void function_emitter::emit_transfer(node_id statement) {
        const auto& syntax = file.syntax.tree[statement].value;
        if (const auto* raised = std::get_if<throw_statement>(&syntax))
            return emit_terminator(throw_terminator{ raised->expression });
        if (std::holds_alternative<return_statement>(syntax))
            return emit_terminator(return_terminator{ statement });
        const auto target = file.source.loop_targets.at(statement.index);
        const auto& loop = loop_targets.at(target.index);
        const auto* exit = std::get_if<break_statement>(&syntax);
        if (exit && exit->expression) {
            if (!loop.result) emit_operation(*exit->expression);
            else {
                auto* value = emit_expression(*exit->expression, loop.optional ? payload_address(loop.type, loop.result) : loop.result);
                builder.CreateStore(loop.optional ? optional_some(loop.type, value) : value, loop.result);
            }
        }
        abandon_operands(loop.keep, loop.keep_owners);
        if (const auto* edge = loop.graph->transfer(statement)) {
            for (const auto declaration : llvm::reverse(edge->releases)) {
                const auto id = file.symbol_for(declaration).value();
                if (locals.contains(id.index)) release_local(id);
            }
        }
        if (auto* destination = exit ? loop.exit : loop.resume) builder.CreateBr(destination);
        else builder.CreateUnreachable();
    }

    llvm::Value* function_emitter::emit_control(node_id node, const control_expression& control, const bound_expression& value, llvm::Value* destination) {
        auto* storage = llvm_type(module.getContext(), value.noreturn ? value.converted_type() : value.type, compilation);
        if (control.kind == control_kind::transfer) {
            emit_transfer(control.statement);
            // The rest of the containing expression has no incoming edge.
            builder.SetInsertPoint(llvm::BasicBlock::Create(module.getContext(), "after.transfer", &function));
            return storage->isVoidTy() ? nullptr : llvm::PoisonValue::get(storage);
        }
        const auto& graph = *file.flow_for(node);
        auto outer = std::exchange(blocks, {});
        llvm::Value* result = nullptr;
        {
            llvm::IRBuilderBase::InsertPointGuard guard(builder);
            builder.SetInsertPoint(&function.getEntryBlock(), function.getEntryBlock().begin());
            prepare_blocks(graph);
            if (!storage->isVoidTy()) result = destination ? destination : builder.CreateAlloca(storage, nullptr, "block.result");
        }
        if (value.optional_exit) builder.CreateStore(optional_none(value.type), result);
        emit_blocks(graph, result, &value);
        auto* end = blocks[graph.fallthrough.index];
        blocks = std::move(outer);
        if (!end) end = llvm::BasicBlock::Create(module.getContext(), "after.transfer", &function);
        builder.SetInsertPoint(end);
        return result ? builder.CreateLoad(storage, result) : nullptr;
    }

    llvm::Value* function_emitter::emit_allocation(llvm::StringRef operation, llvm::ArrayRef<llvm::Value*> arguments, llvm::ArrayRef<llvm::Value*> operands) {
        const bool checked = compilation.allocation_error && (exception_output || !handlers.empty());
        llvm::SmallVector<llvm::Value*, 5> inputs(arguments);
        if (checked) {
            builder.CreateStore(builder.getInt32(0), exception_address());
            inputs.push_back(exception_address());
        }
        llvm::SmallVector<llvm::Type*, 5> types;
        for (auto* input : inputs) types.push_back(input->getType());
        auto* signature = llvm::FunctionType::get(builder.getPtrTy(), types, false);
        const auto name = (llvm::Twine(checked ? "std.detail.native.try_" : "std.detail.native.") + operation).str();
        auto* result = builder.CreateCall(module.getOrInsertFunction(name, signature), inputs);
        for (auto* operand : operands) if (operand->getType()->isPointerTy()) release(operand);
        if (checked) {
            // Native helpers use one-based allocation_error ordinals. Exception
            // codes belong to this program, not the separately linked library.
            auto* status = builder.CreateLoad(builder.getInt32Ty(), exception_address());
            auto* success = llvm::BasicBlock::Create(builder.getContext(), "allocation.ok", &function);
            auto* failure = llvm::BasicBlock::Create(builder.getContext(), "allocation.failed", &function);
            builder.CreateCondBr(builder.CreateIsNull(status), success, failure);
            builder.SetInsertPoint(failure);
            const auto first = exception_code(compilation, { *compilation.allocation_error, 0 });
            propagate(builder.CreateAdd(status, builder.getInt32(first - 1)));
            builder.SetInsertPoint(success);
        }
        return result;
    }

    llvm::Value* function_emitter::exception_address() {
        if (!exception_slot) {
            llvm::IRBuilderBase::InsertPointGuard guard(builder);
            builder.SetInsertPoint(&function.getEntryBlock(), function.getEntryBlock().begin());
            exception_slot = builder.CreateAlloca(builder.getInt32Ty(), nullptr, "exception");
        }
        return exception_slot;
    }

    void function_emitter::hold_operand(llvm::Value* value) {
        pending_references.push_back({ value, temporary_owners.size() });
    }

    // The current expression may leave through several nested handlers.
    // Release each interval once, in reverse evaluation order. Objects that
    // support an enclosing expression stay alive across an inner branch.
    void function_emitter::abandon_operands(std::size_t& live, std::size_t& owners, std::size_t keep, std::size_t keep_owners) {
        while (live > keep) {
            const auto& operand = pending_references[--live];
            while (owners > operand.keep_owners && owners > keep_owners) release_owner(temporary_owners[--owners]);
            if (operand.manual_transfer)
                builder.CreateCall(module.getOrInsertFunction("std.detail.native.coroutine_end_transfer", builder.getVoidTy(), builder.getPtrTy()), {operand.value});
            if (operand.array_prefix) {
                auto rollback = module.getOrInsertFunction("std.detail.native.discard_array", builder.getVoidTy(), builder.getPtrTy(), builder.getInt32Ty());
                builder.CreateCall(rollback, { operand.value, builder.getInt32(*operand.array_prefix) });
            } else release(operand.value);
        }
        while (owners > keep_owners) release_owner(temporary_owners[--owners]);
    }

    void function_emitter::abandon_operands(std::size_t keep, std::size_t keep_owners) {
        auto live = pending_references.size();
        auto owners = temporary_owners.size();
        abandon_operands(live, owners, keep, keep_owners);
    }

    void function_emitter::propagate(llvm::Value* status) {
        // Handlers inspect the enum value. Forward the original status if none match.
        auto* code = handlers.empty() ? status : debug_info::caught_code(builder, status);
        builder.CreateStore(code, exception_address());
        // An expression handler resumes with the operands evaluated outside
        // the protected expression still alive. A statement handler keeps none.
        auto live = pending_references.size();
        auto owners_live = temporary_owners.size();
        for (const auto& target : handlers) {
            abandon_operands(live, owners_live, target.keep, target.keep_owners);
            if (catches_all(file.source, target.pattern)) {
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
        abandon_operands(live, owners_live, 0, 0);
        release_locals();
        builder.CreateStore(status, exception_output);
        if (function.getReturnType()->isVoidTy()) builder.CreateRetVoid();
        else {
            auto* exit = builder.CreateRet(llvm::Constant::getNullValue(function.getReturnType()));
            // Class promotion must distinguish a failed factory from a nullable
            // return even when more than one exception code is possible.
            if (function.getMetadata("jvav.single_exception") || (function.hasFnAttribute("jvav.returns_owned_class") && function.hasFnAttribute("jvav.exception_out")))
                exit->setMetadata("jvav.exception_exit", llvm::MDNode::get(builder.getContext(), {}));
        }
    }

    void function_emitter::allocate_local(symbol_id id, type_symbol type, llvm::Value* incoming) {
        const auto* variable = std::get_if<variable_symbol>(&compilation[id].value);
        const bool direct = result_slot && variable && (variable->return_slot || std::get<variable_declaration>(file.syntax.tree[variable->declaration].value).constructing);
        auto* slot = incoming ? incoming : direct ? result_slot : storage(type);
        if (!direct && !incoming) slot->setName(compilation[id].name + ".addr");
        locals.emplace(id.index, slot);
        const auto* parameter = std::get_if<parameter_symbol>(&compilation[id].value);
        if (parameter && parameter->borrowed_handle()) return;
        if (!compilation.declarations.needs_drop(type)) return;
        if (owns_handle(type)) {
            auto* instruction = llvm::cast<llvm::AllocaInst>(slot);
            llvm::IRBuilder<> entry(&function.getEntryBlock(), std::next(instruction->getIterator()));
            entry.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), slot);
        } else active_locals.emplace(id.index, active_flag());
        local_references.push_back(id);
    }

    // A temporary owner can back a call argument until the full expression
    // finishes. Entry slots also cover skipped branches and exception edges.
    void function_emitter::keep_until_expression_end(llvm::Value* value) {
        llvm::IRBuilder<> entry(&function.getEntryBlock(), function.getEntryBlock().begin());
        auto* slot = entry.CreateAlloca(builder.getPtrTy(), nullptr, "temporary.owner");
        entry.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), slot);
        builder.CreateStore(value, slot);
        temporary_owners.push_back({ type_symbol::string, slot });
    }

    void function_emitter::release_temporaries(std::size_t keep) {
        for (auto i = temporary_owners.size(); i > keep; --i) release_owner(temporary_owners[i - 1]);
    }

    void function_emitter::release_locals() {
        for (auto id : local_references) release_local(id);
    }

    llvm::Value* function_emitter::address(symbol_id id) {
        if (const auto found = locals.find(id.index); found != locals.end()) {
            const auto* var = std::get_if<variable_symbol>(&compilation[id].value);
            if (var && var->borrowed_field) return builder.CreateLoad(builder.getPtrTy(), found->second);
            return found->second;
        }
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
            const auto id = file.symbol_for(node).value();
            const auto& variable = std::get<variable_symbol>(compilation[id].value);
            if (variable.borrowed_from) return;
            const auto type = *variable.type;
            if (variable.borrowed_field) {
                const auto keep = temporary_owners.size();
                auto* location = emit_reference(*variable.borrowed_field);
                builder.CreateStore(location, locals.at(id.index));
                // Extending a borrow also extends each temporary supporting it.
                reference_owners[id.index].assign(temporary_owners.begin() + keep, temporary_owners.end());
                temporary_owners.resize(keep);
            }
            if (debug && !globals.contains(id.index)) debug->declare_local(builder, address(id), id, *variable.type);
            if (variable.borrowed_field) return;
            // The loader may inspect native symbols before module constructors run.
            auto* global = file.source.native_symbols.contains(declaration->name.offset) && globals.contains(id.index)
                ? llvm::cast<llvm::GlobalVariable>(address(id)) : nullptr;
            if (is_fixed_array(type)) {
                const auto& array = std::get<array_expression>(file.syntax.tree[declaration->initializer].value);
                initialize_fixed_array(type, address(id), array, global != nullptr);
                if (active_locals.contains(id.index)) builder.CreateStore(builder.getTrue(), active_locals.at(id.index));
                return;
            }
            // Success gives the unnamed output its only source-level name.
            // An immutable string can take its handle directly. On failure
            // this statement is skipped and the temporary keeps ownership.
            if (!debug && !global && variable.read_only && !variable.reassigned && type == type_symbol::string &&
                std::holds_alternative<name_expression>(file.syntax.tree[declaration->initializer].value)) {
                const auto from = file.symbol_for(declaration->initializer);
                const auto* local = from && locals.contains(from->index) ? std::get_if<variable_symbol>(&compilation[*from].value) : nullptr;
                const auto* origin = local && local->type == type ? std::get_if<variable_declaration>(&file.syntax.tree[local->declaration].value) : nullptr;
                if (origin && origin->argument_storage) {
                    auto* slot = address(*from);
                    auto* value = builder.CreateAlignedLoad(builder.getPtrTy(), slot, llvm::Align(1));
                    builder.CreateAlignedStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), slot, llvm::Align(1));
                    store(id, value);
                    return;
                }
            }
            auto* destination = compilation.declarations.indirect_result(type) ? address(id) : nullptr;
            auto* initial = emit_expression(declaration->initializer, destination);
            if (global && !destination && !compilation.declarations.needs_drop(type) && llvm::isa<llvm::Constant>(initial) &&
                !std::holds_alternative<std::monostate>(file.expression_for(declaration->initializer)->constant)) {
                global->setInitializer(llvm::cast<llvm::Constant>(initial));
                return;
            }
            if (!destination) store(id, initial);
            else {
                builder.CreateStore(initial, destination);
                if (active_locals.contains(id.index)) builder.CreateStore(builder.getTrue(), active_locals.at(id.index));
            }
            return;
        }

        if (const auto* call = std::get_if<call_expression>(&syntax); call && call->base_init) {
            initialize_base(node, *call);
            return;
        }
        const auto& bound = *file.expression_for(node);
        const auto type = bound.converted_type();
        // A plain binding consumes the owned RHS. Only a caller that
        // uses the assignment result needs a second reference to it.
        if (const auto* assign = std::get_if<assignment_expression>(&syntax);
            assign && assign->operation == token_kind::equals && !assign->conditional_write &&
            !assign->overloaded_compound() && bound.transfer == value_transfer::none &&
            !bound.operation && bound.conversion == implicit_conversion::identity && is_text(type) && owns_handle(type) &&
            std::holds_alternative<name_expression>(file.syntax.tree[assign->target].value)) {
            const auto& target = *file.expression_for(assign->target);
            const auto id = file.symbol_for(assign->target);
            if (id && !target.operation && !target.reference_result && !target.initializes_field()) {
                store(*id, emit_expression(assign->value));
                return;
            }
        }
        const bool materialize = !owns_handle(type) && compilation.declarations.needs_drop(type) &&
            !std::holds_alternative<assignment_expression>(syntax) && (bound.category != value_category::lvalue || bound.transfer != value_transfer::none);
        auto* slot = materialize ? storage(type) : nullptr;
        auto* discarded = emit_expression(node, slot);
        if (discarded && owns_handle(type)) release(discarded);
        else if (discarded && materialize) keep_temporary(type, discarded, slot);
    }

    void function_emitter::emit_terminator(const block_terminator& terminator, std::size_t keep_owners) {
        if (const auto* raised = std::get_if<throw_terminator>(&terminator)) {
            if (debug) debug->mark(builder, file.syntax.tree[raised->expression].span);
            auto* ordinal = emit_expression(raised->expression);
            const auto type = file.expression_for(raised->expression)->type;
            if (type == type_symbol::exception_type) return propagate(ordinal);
            const auto& definition = compilation.declarations.definition(type);
            auto* code = builder.CreateAdd(ordinal, builder.getInt32(definition.first_exception));
            if (debug) code = debug->raise(builder, code, file.syntax.tree[raised->expression].span, definition.first_exception, definition.members.size());
            propagate(code);
            return;
        }
        if (const auto* end = std::get_if<unreachable_terminator>(&terminator)) {
            if (end->trap) builder.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, {});
            builder.CreateUnreachable();
            return;
        }
        if (const auto* edge = std::get_if<jump>(&terminator)) {
            release_temporaries(keep_owners);
            builder.CreateBr(blocks[edge->target.index]);
            return;
        }
        if (const auto* branch = std::get_if<conditional_jump>(&terminator)) {
            if (debug) debug->mark(builder, file.syntax.tree[branch->condition].span);
            auto* condition = emit_expression(branch->condition);
            release_temporaries(keep_owners);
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
            auto* test = builder.CreateCondBr(condition, blocks[branch->if_true.index], blocks[branch->if_false.index]);
            if (relations && relations->conditions.contains(branch->condition.index))
                test->setMetadata("jvav.field.guard", llvm::MDNode::get(builder.getContext(), llvm::MDString::get(builder.getContext(), std::to_string(branch->condition.index))));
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
                const auto& expression = *file.expression_for(node);
                const auto can_transfer = [&] {
                    if (!id || expression.conversion != implicit_conversion::identity ||
                        !std::holds_alternative<name_expression>(file.syntax.tree[node].value)) return false;
                    const auto* local = std::get_if<variable_symbol>(&compilation[*id].value);
                    if (local && local->alias()) return false;
                    if (is_class_type(expression.type)) return std::ranges::find(local_references, *id) != local_references.end();
                    // Fold the return retain into the first local release. No
                    // operand or destructor may observe a cleared slot in between.
                    return local && local->type == expression.type && is_text(expression.type) && owns_handle(expression.type) &&
                        pending_references.empty() && temporary_owners.empty() &&
                        !local_references.empty() && local_references.front() == *id;
                };
                if (expression.type == type_symbol::void_type) emit_operation(node);
                else if (function.hasFnAttribute("jvav.reference_result")) result = emit_reference(node);
                else if (can_transfer()) {
                    result = builder.CreateLoad(builder.getPtrTy(), address(*id));
                    disarm(*id);
                } else result = emit_expression(node, result_slot);
                if (result_slot && result) {
                    builder.CreateStore(result, result_slot);
                    result = nullptr;
                }
                if (statement.completes_construction && is_class_type(file.expression_for(node)->type))
                    finish_construction(result, file.expression_for(node)->type);
            }
        }
        abandon_operands();
        release_locals();
        if (result) builder.CreateRet(result);
        else builder.CreateRetVoid();
    }

    llvm::Value* function_emitter::load(symbol_id id, type_symbol type) {
        auto* value = builder.CreateLoad(llvm_type(module.getContext(), type, compilation), address(id), compilation[id].name);
        const auto& symbol = compilation[id].value;
        const auto* param = std::get_if<parameter_symbol>(&symbol);
        if (param ? param->by_address() || indirect_parameter(compilation, *param) : std::get<variable_symbol>(symbol).borrowed_field.has_value())
            value->setAlignment(llvm::Align(1));
        if (owns_handle(type)) retain(value);
        return value;
    }

    void function_emitter::store(symbol_id id, llvm::Value* value) {
        auto* slot = address(id);
        const auto& symbol = compilation[id].value;
        const auto* param = std::get_if<parameter_symbol>(&symbol);
        const auto type = param ? param->type : *std::get<variable_symbol>(symbol).type;
        llvm::Value* replaced = nullptr;
        if (owns_handle(type)) {
            auto* prior = builder.CreateLoad(builder.getPtrTy(), slot);
            // User cleanup can re-enter code which reads or replaces this binding.
            // Keep the ordinary release/store pattern for the escape pass otherwise.
            if (compilation.class_destructors.empty()) release(prior);
            else replaced = prior;
        }
        if (!owns_handle(type) && compilation.declarations.needs_drop(type)) {
            if (active_locals.contains(id.index)) {
                release_local(id);
                builder.CreateStore(builder.getTrue(), active_locals.at(id.index));
            } else drop(type, slot);
        }
        auto* write = builder.CreateStore(value, slot);
        if (param ? param->by_address() || indirect_parameter(compilation, *param) : std::get<variable_symbol>(symbol).borrowed_field.has_value()) write->setAlignment(llvm::Align(1));
        if (replaced) release(replaced);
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
