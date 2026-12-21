#pragma once

#include <code_analysis/compilation.h>

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>

namespace mamba { struct llvm_debug_report; }

namespace mamba::codegen {
    class native_assembly;
    class debug_info;
    struct module_options {
        bool specialize_loops = false;
        bool optimized = false;
        std::span<const std::string> debug_sources{};
        llvm_debug_report* report = nullptr;
        bool crash_dump = false;
        // Supply a process entry for a single file containing only top-level statements.
        bool script = false;
    };
    void emit_module(llvm::Module& module, const compilation_context& compilation, const native_assembly& assembly, module_options options = {});
    llvm::Type* llvm_type(llvm::LLVMContext& context, type_symbol type, const compilation_context& compilation);
    llvm::Function& declare_function(llvm::Module& module, const compilation_context& compilation, symbol_id id, std::size_t index);
    void apply_callback_abi(llvm::CallInst& call, const function_signature& signature);
    llvm::Function* import_resolver(llvm::Module& module, const compilation_context& compilation, symbol_id id);
    void lower_record_abi(llvm::Module& module, const compilation_context& compilation);
    void emit_dynamic_imports(llvm::Module& module, const compilation_context& compilation);
    void emit_crash_dump(llvm::Module& module, const language_pack& language);

    // Global addresses live for the module. A function owns its local slots.
    // All variable and parameter indices belong to the current file.
    using addresses = std::unordered_map<std::size_t, llvm::Value*>;

    class function_emitter {
    public:
        function_emitter(llvm::Function& function, const compilation_context& compilation, function_body file, const addresses& globals, const native_assembly& assembly, debug_info* debug = nullptr);

        void emit(const control_flow_graph& graph, std::span<const symbol_id> parameters = {});

    private:
        llvm::Function& function;
        llvm::Module& module;
        llvm::IRBuilder<> builder;
        const compilation_context& compilation;
        function_body file;
        const addresses& globals;
        const native_assembly& assembly;
        debug_info* debug;
        addresses locals;
        std::vector<symbol_id> local_references;
        std::vector<llvm::BasicBlock*> blocks;

        struct handler {
            std::optional<node_id> pattern;
            llvm::BasicBlock* destination;
            std::size_t keep;
            std::size_t keep_owners = 0;
        };
        std::vector<handler> handlers;
        std::vector<llvm::Value*> pending_references;
        llvm::Value* exception_output = nullptr;
        llvm::Value* exception_slot = nullptr;

        llvm::Value* exception_address();
        void propagate(llvm::Value* code);
        llvm::Value* emit_try(const try_expression& attempt, type_symbol type);
        llvm::Value* emit_match(const match_statement& selection, type_symbol type);
        void allocate_local(symbol_id id, type_symbol type);
        void release_locals();
        void emit_operation(node_id node);
        void emit_bound_instruction(node_id node, const assembly_expression& code);
        void emit_terminator(const block_terminator& terminator);
        void emit_return_choice(llvm::Value* condition, compilation_unit_result::return_choice choice);
        llvm::Value* address(symbol_id id) const;

        // A reference-valued expression transfers one reference to its consumer.
        llvm::Value* emit_expression(node_id node);
        llvm::Value* emit_address(node_id node);
        void check_span_bounds(llvm::Value* valid);
        bool volatile_access(node_id node) const;
        llvm::Value* emit_value(node_id node, const bound_expression& bound);
        using array_values = std::unordered_map<const array_value*, llvm::Value*>;
        llvm::Value* emit_constant(const constant_value& value, type_symbol type);
        llvm::Value* emit_text_literal(const std::string& bytes, type_symbol type);
        llvm::Value* as_text_view(llvm::Value* value);
        // Only owning temporaries borrowed during the current full expression.
        std::vector<llvm::Value*> temporary_owners;
        void keep_until_expression_end(llvm::Value* value);
        void release_temporaries(std::size_t keep = 0);
        llvm::Value* emit_text_call(node_id node, const call_expression& call);
        llvm::Value* emit_text_unit(const subscript_expression& item);
        llvm::Value* emit_constant_array(const array_value& array, type_symbol type, array_values& emitted);
        llvm::Value* emit_array(type_symbol type, std::size_t count, const std::function<llvm::Value*(std::size_t)>& element);
        struct class_layout {
            llvm::StructType* storage;
            std::vector<unsigned> indices;
            std::size_t references;
        };
        std::unordered_map<type_symbol, class_layout> class_layouts;
        const class_layout& layout_for(type_symbol type);
        llvm::Value* emit_class(type_symbol type, std::span<const node_id> arguments);
        llvm::Value* create_vector(type_symbol type, llvm::Value* allocator);
        llvm::Value* emit_vector_method(const call_expression& call, type_symbol result);
        llvm::Value* emit_indexed_iterator(const call_expression& call, type_symbol result);
        llvm::Value* emit_block(const call_expression& call, type_symbol callback);
        void check_exception();
        llvm::Value* emit_vector_element(const subscript_expression& item, const bound_expression& bound,
                                         const assignment_expression* assignment = nullptr);
        llvm::Value* class_field_slot(llvm::Value* object, const bound_operator& field);
        bool stable_handle(symbol_id id) const;
        llvm::Value* borrow_handle(node_id node);
        llvm::Value* read_class_field(llvm::Value* object, const bound_operator& field);
        llvm::Value* emit_length(llvm::Value* array);
        llvm::Value* emit_subscript(const subscript_expression& item, type_symbol type);
        void emit_thread_fence(node_id argument);
        llvm::Value* emit_optional_import(node_id node, const call_expression& call);
        llvm::Value* emit_call(node_id node, const call_expression& call, std::span<llvm::Value* const> inputs = {}, llvm::Value* resolved = nullptr);
        llvm::Value* callback_address(const call_expression& call, const indirect_call& target);
        llvm::Value* emit_indirect(const call_expression& call, const indirect_call& target);
        llvm::Value* emit_assignment(const assignment_expression& assignment, const bound_expression& bound);
        llvm::Value* emit_fallback(const binary_expression& binary, llvm::Value* optional);
        llvm::Value* emit_short_circuit(const binary_expression& binary, llvm::Value* left);
        llvm::Value* emit_integer_division(bound_operator operation, llvm::Value* left, llvm::Value* right);
        llvm::Value* emit_shift(bound_operator operation, llvm::Value* left, llvm::Value* right);
        llvm::Value* emit_binary(bound_operator operation, llvm::Value* left, llvm::Value* right);
        llvm::Value* emit_string_operation(token_kind operation, llvm::Value* left, llvm::Value* right);

        llvm::Value* load(symbol_id id, type_symbol type);
        void store(symbol_id id, llvm::Value* value);
        void retain(llvm::Value* value);
        void release(llvm::Value* value);
    };
} // namespace mamba::codegen
