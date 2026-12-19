#pragma once

#include <code_analysis/compilation.h>

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>

namespace mamba::codegen {
    void emit_module(llvm::Module& module, const compilation_context& compilation);
    llvm::Type* llvm_type(llvm::LLVMContext& context, type_symbol type, const language_pack& language);
    llvm::Function& declare_function(llvm::Module& module, const compilation_context& compilation, symbol_id id);

    // Global addresses live for the module. A function owns its local slots.
    // All variable and parameter indices belong to the current file.
    using addresses = std::unordered_map<std::size_t, llvm::Value*>;

    class function_emitter {
    public:
        function_emitter(llvm::Function& function, const compilation_context& compilation,
                         const compilation_unit_result& file, const addresses& globals);

        void emit(const control_flow_graph& graph, std::span<const symbol_id> parameters = {});

    private:
        llvm::Function& function;
        llvm::Module& module;
        llvm::IRBuilder<> builder;
        const compilation_context& compilation;
        const compilation_unit_result& file;
        const addresses& globals;
        addresses locals;
        std::vector<llvm::Value*> local_strings;
        std::vector<llvm::BasicBlock*> blocks;

        void allocate_local(symbol_id id, type_symbol type);
        void emit_operation(node_id node);
        void emit_terminator(const block_terminator& terminator);
        llvm::Value* address(symbol_id id) const;

        // A string-valued expression transfers one reference to its consumer.
        llvm::Value* emit_expression(node_id node);
        llvm::Value* emit_value(node_id node, const bound_expression& bound);
        llvm::Value* emit_constant(const constant_value& value);
        void emit_thread_fence(node_id argument);
        llvm::Value* emit_call(node_id node, const call_expression& call);
        llvm::Value* emit_assignment(const assignment_expression& assignment, const bound_expression& bound);
        llvm::Value* emit_short_circuit(const binary_expression& binary, llvm::Value* left);
        llvm::Value* emit_binary(bound_operator operation, llvm::Value* left, llvm::Value* right);
        llvm::Value* emit_string_operation(token_kind operation, llvm::Value* left, llvm::Value* right);

        llvm::Value* load(symbol_id id, type_symbol type);
        void store(symbol_id id, llvm::Value* value);
        void retain(llvm::Value* value);
        void release(llvm::Value* value);
    };
} // namespace mamba::codegen
