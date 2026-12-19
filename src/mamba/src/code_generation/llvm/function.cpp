#include <code_generation/llvm/emitter.h>
#include <messages.h>

#include <llvm/IR/Attributes.h>
#include <llvm/IR/CallingConv.h>
#include <llvm/TargetParser/Triple.h>

#include <stdexcept>

namespace mamba::codegen {
    namespace {
        void apply_external_abi(llvm::Function& function, external_abi abi) {
            const llvm::Triple target(function.getParent()->getTargetTriple());
            if (abi == external_abi::system && target.isOSWindows() && target.getArch() == llvm::Triple::x86) {
                function.setCallingConv(llvm::CallingConv::X86_StdCall);
            }

            // These C ABIs pass _Bool as a zero-extended i1.
            if (target.isX86() || target.isOSDarwin() || target.isARM() || target.isThumb()) {
                if (function.getReturnType()->isIntegerTy(1)) function.addRetAttr(llvm::Attribute::ZExt);
                for (const auto& parameter : function.args()) {
                    if (parameter.getType()->isIntegerTy(1)) {
                        function.addParamAttr(parameter.getArgNo(), llvm::Attribute::ZExt);
                    }
                }
            }
        }
    } // namespace

    llvm::Type* llvm_type(llvm::LLVMContext& context, type_symbol type, const language_pack& language) {
        if (is_enum_type(type)) type = type_symbol::integer;
        switch (type) {
            case type_symbol::integer:   return llvm::Type::getInt32Ty(context);
            case type_symbol::boolean:   return llvm::Type::getInt1Ty(context);
            case type_symbol::real:      return llvm::Type::getDoubleTy(context);
            case type_symbol::string:    return llvm::PointerType::getUnqual(context);
            case type_symbol::void_type: return llvm::Type::getVoidTy(context);
            case type_symbol::error:     throw std::logic_error(language(msg::invalid_type));
        }
        throw std::logic_error(language(msg::unrecognized_type));
    }

    llvm::Function& declare_function(llvm::Module& module, const compilation_context& compilation, symbol_id id) {
        const auto& symbol = compilation[id];
        // Keep source spellings except where a runtime helper could collide.
        const auto name = compilation.function_syntax(id).external() ? std::string(short_name(symbol.name)) : symbol.name;
        const auto linkage_name = name.starts_with("jvav_rt_") ? "jvav." + name : name;
        if (auto* existing = module.getFunction(linkage_name)) return *existing;

        const auto& signature = std::get<function_symbol>(symbol.value);
        const auto& language = compilation.files[id.file_index].syntax.language;
        auto& context = module.getContext();
        std::vector<llvm::Type*> parameters;
        for (const auto parameter : signature.parameters) {
            const auto type = std::get<parameter_symbol>(compilation[parameter].value).type;
            parameters.push_back(llvm_type(context, type, language));
        }

        auto* result = llvm_type(context, signature.return_type, language);
        auto* type = llvm::FunctionType::get(result, parameters, false);
        auto* function = llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage, linkage_name, module);
        if (const auto* external = compilation.function_syntax(id).external()) {
            apply_external_abi(*function, external->abi);
        }
        return *function;
    }

    function_emitter::function_emitter(llvm::Function& function, const compilation_context& compilation,
                                       const compilation_unit_result& file, const addresses& globals) :
        function(function), module(*function.getParent()), builder(module.getContext()),
        compilation(compilation), file(file), globals(globals) {}

    void function_emitter::emit(const control_flow_graph& graph, std::span<const symbol_id> parameters) {
        // Use a separate prologue so all stack slots dominate every use, even
        // when the graph stores a join block before one of its predecessors.
        auto* entry = llvm::BasicBlock::Create(module.getContext(), "entry", &function);
        builder.SetInsertPoint(entry);
        for (auto& argument : function.args()) {
            const auto id = parameters[argument.getArgNo()];
            const auto& parameter = compilation[id];
            argument.setName(parameter.name);
            allocate_local(id, std::get<parameter_symbol>(parameter.value).type);
            builder.CreateStore(&argument, address(id));
        }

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
                allocate_local(id, variable.type.value());
            }
        }
        builder.CreateBr(blocks[graph.entry.index]);

        for (std::size_t i = 0; i < graph.blocks.size(); ++i) {
            if (!blocks[i]) continue;
            builder.SetInsertPoint(blocks[i]);
            for (const auto node : graph.blocks[i].operations) {
                emit_operation(node);
            }
            emit_terminator(graph.blocks[i].terminator);
        }
    }

    void function_emitter::allocate_local(symbol_id id, type_symbol type) {
        auto* storage_type = llvm_type(module.getContext(), type, file.syntax.language);
        auto* slot = builder.CreateAlloca(storage_type, nullptr, compilation[id].name + ".addr");
        locals.emplace(id.index, slot);
        if (type == type_symbol::string) {
            // Exits can bypass the declaration, or a loop can initialize it again.
            builder.CreateStore(llvm::Constant::getNullValue(storage_type), slot);
            local_strings.push_back(slot);
        }
    }

    llvm::Value* function_emitter::address(symbol_id id) const {
        if (const auto found = locals.find(id.index); found != locals.end()) return found->second;
        return globals.at(id.index);
    }

    void function_emitter::emit_operation(node_id node) {
        const auto& syntax = file.syntax.tree[node].value;
        if (const auto* declaration = std::get_if<variable_declaration>(&syntax)) {
            auto* initial = emit_expression(declaration->initializer);
            store(file.symbol_for(node).value(), initial);
            return;
        }

        auto* discarded = emit_expression(node);
        if (discarded && discarded->getType()->isPointerTy()) release(discarded);
    }

    void function_emitter::emit_terminator(const block_terminator& terminator) {
        if (const auto* edge = std::get_if<jump>(&terminator)) {
            builder.CreateBr(blocks[edge->target.index]);
            return;
        }
        if (const auto* branch = std::get_if<conditional_jump>(&terminator)) {
            auto* condition = emit_expression(branch->condition);
            builder.CreateCondBr(condition, blocks[branch->if_true.index], blocks[branch->if_false.index]);
            return;
        }

        // Evaluate the result while every local is still alive. A string result
        // carries its own reference across the return boundary.
        llvm::Value* result = nullptr;
        if (const auto* exit = std::get_if<return_terminator>(&terminator)) {
            const auto& statement = std::get<return_statement>(file.syntax.tree[exit->statement].value);
            if (statement.expression) result = emit_expression(*statement.expression);
        }
        for (auto* slot : local_strings) {
            release(builder.CreateLoad(builder.getPtrTy(), slot));
        }
        if (result) builder.CreateRet(result);
        else builder.CreateRetVoid();
    }

    llvm::Value* function_emitter::load(symbol_id id, type_symbol type) {
        auto* value = builder.CreateLoad(llvm_type(module.getContext(), type, file.syntax.language), address(id), compilation[id].name);
        if (type == type_symbol::string) retain(value);
        return value;
    }

    void function_emitter::store(symbol_id id, llvm::Value* value) {
        auto* slot = address(id);
        if (value->getType()->isPointerTy()) release(builder.CreateLoad(builder.getPtrTy(), slot));
        builder.CreateStore(value, slot);
    }

    void function_emitter::retain(llvm::Value* value) {
        auto helper = module.getOrInsertFunction("jvav_rt_retain", builder.getVoidTy(), builder.getPtrTy());
        builder.CreateCall(helper, { value });
    }

    void function_emitter::release(llvm::Value* value) {
        auto helper = module.getOrInsertFunction("jvav_rt_release", builder.getVoidTy(), builder.getPtrTy());
        builder.CreateCall(helper, { value });
    }
} // namespace mamba::codegen
