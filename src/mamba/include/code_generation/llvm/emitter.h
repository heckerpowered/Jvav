#pragma once

#include <code_analysis/binding/field_relations.h>
#include <code_analysis/binding/exceptions.h>

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>

#include <utility>

namespace mamba { struct llvm_debug_report; struct llvm_observer; struct shell_global; }

namespace mamba::codegen {
    class native_assembly;
    class debug_info;
    enum class exception_breakpoints { none, uncaught, caught, all, runtime, selectable };
    struct module_options {
        bool specialize_loops = false;
        bool optimized = false;
        std::span<const std::string> debug_sources{};
        llvm_debug_report* report = nullptr;
        bool crash_dump = false;
        // Supply a process entry for a single file containing only top-level statements.
        bool script = false;
        // An engaged empty suite still replaces the application entry point.
        std::optional<std::span<const symbol_id>> tests{};
        std::span<const std::string> runtime_libraries{};
        bool preserve_sections = false;
        bool hosted = false;
        llvm_observer* progress = nullptr;
        std::vector<shell_global>* shell_globals = nullptr;
        std::span<const detail::field_relations> relations{};
        exception_breakpoints exceptions = exception_breakpoints::none;
    };
    void emit_module(llvm::Module& module, const compilation_context& compilation, const native_assembly& assembly, module_options options = {});
    llvm::Type* llvm_type(llvm::LLVMContext& context, type_symbol type, const compilation_context& compilation);
    llvm::Function& declare_function(llvm::Module& module, const compilation_context& compilation, symbol_id id, std::size_t index, bool guarded = false);
    void apply_callback_abi(llvm::CallInst& call, const function_signature& signature, const declaration_index& types);
    llvm::Function* import_resolver(llvm::Module& module, const compilation_context& compilation, symbol_id id);
    void lower_record_abi(llvm::Module& module, const compilation_context& compilation);
    void defer_text_materialization(llvm::Module& module);
    void forward_result_storage(llvm::Module& module);
    void emit_dynamic_imports(llvm::Module& module, const compilation_context& compilation, std::span<const std::string> runtime_libraries);
    void emit_crash_dump(llvm::Module& module, const language_pack& language);

    // By-value records with lifetime operations are constructed by the
    // caller, then owned by the callee at that same address.
    bool indirect_parameter(const compilation_context& compilation, const parameter_symbol& parameter);

    // Global addresses live for the module. A function owns its local slots.
    // All variable and parameter indices belong to the current file.
    using addresses = std::unordered_map<std::size_t, llvm::Value*>;

    class function_emitter {
    public:
        function_emitter(llvm::Function& function, const compilation_context& compilation, function_body file, const addresses& globals, const native_assembly& assembly, debug_info* debug = nullptr);

        void emit(const control_flow_graph& graph, std::span<const symbol_id> parameters = {}, const detail::field_relations* proofs = nullptr);
        void emit_coroutine_method(const function_symbol& signature);
        void emit_global_cleanup(std::span<const symbol_id> references);

    private:
        llvm::Function& function;
        llvm::Module& module;
        llvm::IRBuilder<> builder;
        const compilation_context& compilation;
        function_body file;
        const addresses& globals;
        const native_assembly& assembly;
        debug_info* debug;
        const detail::field_relations* relations = nullptr;
        addresses locals;
        std::vector<symbol_id> local_references;
        friend void emit_resumable(llvm::Function&, const compilation_context&, symbol_id, function_body, const control_flow_graph&, const addresses&, const native_assembly&, debug_info*, bool);
        llvm::Value* read_record_result(type_symbol type, llvm::Value* owner, llvm::Value* destination, value_transfer operation);
        llvm::Value* result_slot = nullptr;
        llvm::Value* yield_slot = nullptr;
        llvm::Value* class_destination = nullptr;
        type_symbol constructing_type = type_symbol::error;
        llvm::Value* base_ready = nullptr;
        llvm::Value* dispatch_address(type_symbol type, llvm::Value* object);
        llvm::Constant* type_descriptor(type_symbol type);
        void set_dispatch(type_symbol type, llvm::Value* object);
        llvm::Value* virtual_target(symbol_id method, llvm::Value* receiver);
        llvm::Value* emit_allocation(llvm::StringRef operation, llvm::ArrayRef<llvm::Value*> arguments, llvm::ArrayRef<llvm::Value*> operands = {});
        llvm::Value* allocate_class(type_symbol type);
        llvm::Value* construct_class(type_symbol type);
        void initialize_base(node_id node, const call_expression& call);
        llvm::Value* erased_payload(llvm::Value* slot);
        llvm::Value* borrow_reference(node_id node);
        llvm::Constant* type_identity(type_symbol type);
        llvm::Value* same_identity(llvm::Value* actual, type_symbol expected);
        llvm::Constant* contract_tables(type_symbol type);
        llvm::Function* interface_entry(symbol_id requirement, symbol_id witness);
        llvm::Value* find_contract(llvm::Value* tables, type_symbol target);
        llvm::Function* erased_operation(type_symbol type, bool copy, bool borrowed);
        void copy_erased(llvm::Value* from, llvm::Value* to);
        void drop_erased(llvm::Value* slot);
        llvm::Function* slot_target(type_symbol type, std::size_t slot, symbol_id id);
        symbol_id slot_declaration(type_symbol type, std::size_t slot) const;
        llvm::Value* prepare_erased_storage(type_symbol type);
        void discard_erased_storage(type_symbol type, llvm::Value* storage);
        llvm::Value* copy_polymorphic(type_symbol type, llvm::Value* object, type_symbol target);
        llvm::Value* erase_value(const bound_expression& input, llvm::Value* value, llvm::Value* destination);
        llvm::Constant* erased_descriptor(type_symbol type, bool borrowed);
        llvm::Value* dynamic_type(type_symbol type, llvm::Value* receiver);
        std::optional<symbol_id> class_receiver;
        llvm::Value* test_type(llvm::Value* descriptor, type_symbol target, bool receiver_cast);
        llvm::Value* build_erased(llvm::Value* descriptor, llvm::Value* value);
        std::optional<symbol_id> constructing;
        addresses active_locals;
        addresses active_fields;
        llvm::Value* initialized_count = nullptr;
        llvm::Value* order_address(type_symbol type, llvm::Value* object);
        void record_initialization(std::size_t index);
        void store_default_order(type_symbol type, llvm::Value* object);
        void visit_field_order(type_symbol type, llvm::Value* object, llvm::Value* size, bool reverse, const std::function<void(std::size_t, llvm::Value*)>& visit);
        void drop_fields(type_symbol type, llvm::Value* object, bool incomplete, llvm::Value* completed = nullptr);
        struct owner {
            type_symbol type;
            llvm::Value* slot;
            llvm::Value* active = nullptr;
            // Only the completed prefix of a field-wise copy can need rollback.
            llvm::Value* completed = nullptr;
            // On failure only the allocation is live, not the payload.
            bool raw_payload = false;
        };
        llvm::Value* storage(type_symbol type);
        llvm::Value* active_flag();
        void drop(type_symbol type, llvm::Value* slot);
        void release_owner(const owner& value);
        void release_local(symbol_id id);
        void disarm(symbol_id id);
        void transfer(type_symbol type, llvm::Value* source, llvm::Value* target, value_transfer operation);
        llvm::Value* transfer_value(node_id node, const bound_expression& input, llvm::Value* destination);
        llvm::Value* keep_temporary(type_symbol type, llvm::Value* value, llvm::Value* slot = nullptr);
        bool finalizable(type_symbol type) const;
        void mark_complete_class(llvm::CallInst& object, type_symbol type);
        llvm::Function* finalizer(type_symbol type);
        void prepare_field_write(llvm::Value* slot, node_id target, type_symbol type);
        void write_field(llvm::Value* slot, node_id target, type_symbol type, llvm::Value* value);
        llvm::Value* object_borrows = nullptr;
        std::vector<llvm::BasicBlock*> blocks;
        struct loop_target {
            const control_flow_graph* graph;
            llvm::BasicBlock* exit;
            llvm::BasicBlock* resume;
            llvm::Value* result;
            type_symbol type;
            bool optional;
            std::size_t keep;
            std::size_t keep_owners;
        };
        std::unordered_map<std::size_t, loop_target> loop_targets;
        llvm::Value* emit_control(node_id node, const control_expression& control, const bound_expression& value, llvm::Value* destination);
        void emit_transfer(node_id statement);
        void prepare_blocks(const control_flow_graph& graph);
        void emit_blocks(const control_flow_graph& graph, llvm::Value* result = nullptr, const bound_expression* value = nullptr);

        struct handler {
            std::optional<node_id> pattern;
            llvm::BasicBlock* destination;
            std::size_t keep;
            std::size_t keep_owners = 0;
            llvm::Value* fault_origin = nullptr;
        };
        std::vector<handler> handlers;
        struct pending_operand {
            llvm::Value* value;
            std::size_t keep_owners;
            std::optional<std::size_t> array_prefix{};
            bool manual_transfer = false;
        };
        std::vector<pending_operand> pending_references;
        void hold_operand(llvm::Value* value);
        void abandon_operands(std::size_t& live, std::size_t& owners, std::size_t keep, std::size_t keep_owners);
        void abandon_operands(std::size_t keep = 0, std::size_t keep_owners = 0);
        // A compound write can lower to a getter, a binary call and a setter.
        // Keep its source live while the target is being evaluated.
        struct assignment_input {
            node_id node{};
            llvm::Value* value = nullptr;
            llvm::Value* guard = nullptr;
            llvm::Value* active = nullptr;
        };
        assignment_input prepare_input(node_id expression, bool compound, bool move = false);
        llvm::Value* take_input(assignment_input& input);
        assignment_input* current_input = nullptr;

        // Getter operands are the already evaluated prefix of its setter.
        struct index_access {
            node_id getter;
            std::span<llvm::Value* const> arguments;
            llvm::Value* previous = nullptr;
        };
        index_access* current_index = nullptr;
        llvm::Value* exception_output = nullptr;
        llvm::Value* exception_slot = nullptr;

        llvm::Value* exception_address();
        llvm::Value* fault_output = nullptr;
        llvm::Value* fault_slot = nullptr;
        addresses fault_origins;
        llvm::Value* fault_origin(node_id saved);
        bool protects_faults() const;
        void propagate(llvm::Value* code, llvm::Value* payload = nullptr, bool fault = false);
        void resume_exception(llvm::Value* code, llvm::Value* payload, llvm::Value* origin);
        void raise_fault(exception_value fault);
        llvm::Value* fault_address();
        void check_fault();
        llvm::Value* protect_native(llvm::Instruction* operation);
        std::pair<llvm::Value*, llvm::Value*> emit_system_error(const call_expression& call);
        llvm::Value* exception_value_for(llvm::Value* code, llvm::Value* payload);
        llvm::Value* exception_identity(llvm::Value* value);
        llvm::Value* emit_try(const try_expression& attempt, type_symbol type, llvm::Value* destination);
        llvm::Value* emit_match(const match_statement& selection, type_symbol type, llvm::Value* destination);
        void allocate_local(symbol_id id, type_symbol type, llvm::Value* incoming = nullptr);
        void release_locals();
        void emit_operation(node_id node);
        void emit_bound_instruction(node_id node, const assembly_expression& code);
        void emit_terminator(const block_terminator& terminator, std::size_t keep_owners = 0);
        void emit_return_choice(llvm::Value* condition, compilation_unit_result::return_choice choice);
        llvm::Value* address(symbol_id id);
        llvm::Value* emit_reference(node_id node);

        // A destination denotes uninitialized storage for the converted result.
        // An address returned by ref instead denotes a live source.
        void emit_initialization(node_id node, llvm::Value* destination);
        llvm::Value* emit_branch_result(node_id node, llvm::Value* destination, type_symbol wrap = type_symbol::error);
        void initialize_member(const native_type& record, std::size_t index, node_id argument, llvm::Value* slot);
        void store_initial_value(llvm::Value* value, llvm::Value* destination);
        llvm::Value* emit_expression(node_id node, llvm::Value* destination = nullptr);
        llvm::Value* emit_address(node_id node, bool borrow = false);
        void keep_borrowed_owner(llvm::Value* owner);
        void keep_span_owner(node_id input, type_symbol type, type_symbol result, llvm::Value* value, bool by_address);
        addresses pointer_origins;
        llvm::Value* pointer_origin_slot(std::size_t index);
        llvm::Value* borrow_object_address(node_id node);
        void check_array_bounds(llvm::Value* array, llvm::Value* index);
        void check_span_bounds(llvm::Value* valid);
        bool volatile_access(node_id node) const;
        llvm::Value* emit_value(node_id node, const bound_expression& bound, llvm::Value* destination = nullptr);
        using array_values = std::unordered_map<const array_value*, llvm::Value*>;
        llvm::Value* emit_constant(const constant_value& value, type_symbol type, array_values& emitted);
        llvm::Value* emit_enum_name(node_id input, type_symbol type);
        llvm::Value* emit_exception_text(llvm::Value* status, exception_property property);
        llvm::Value* emit_text_literal(const std::string& bytes, type_symbol type);
        llvm::Value* as_text_view(llvm::Value* value);
        // Only owning temporaries accessed by reference during the current full expression.
        std::vector<owner> temporary_owners;
        std::unordered_map<std::size_t, std::vector<owner>> reference_owners;
        void keep_until_expression_end(llvm::Value* value);
        void release_temporaries(std::size_t keep = 0);
        llvm::Value* emit_text_call(node_id node, const call_expression& call);
        llvm::Value* emit_text_unit(const subscript_expression& item);
        std::vector<llvm::BasicBlock*> skipped_chains;
        llvm::Value* emit_safe_chain(node_id body, type_symbol type, llvm::Value* destination);
        void check_presence(type_symbol type, llvm::Value* value, bool safe, node_id node);
        llvm::Constant* optional_none(type_symbol type);
        llvm::Value* optional_some(type_symbol type, llvm::Value* value);
        llvm::Value* emit_presence_test(node_id operand, type_symbol type);
        llvm::Value* optional_present(type_symbol type, llvm::Value* value, bool consume = false);
        llvm::Value* optional_payload(type_symbol type, llvm::Value* value);
        llvm::Value* payload_address(type_symbol type, llvm::Value* slot);
        void initialize_fixed_array(type_symbol type, llvm::Value* slot, const array_expression& array, bool native_symbol = false);
        llvm::Function* element_operation(type_symbol type, bool move);
        llvm::Value* emit_array(type_symbol type, std::size_t count, const std::function<llvm::Value*(std::size_t, llvm::Value*)>& element);
        struct class_layout {
            llvm::StructType* storage;
            std::vector<unsigned> indices;
            std::size_t references;
            std::uint64_t header_bytes;
            std::uint64_t alignment;
        };
        std::unordered_map<type_symbol, class_layout> class_layouts;
        const class_layout& layout_for(type_symbol type);
        llvm::Function* guarded_dispatch(symbol_id method, llvm::Function& contract);
        llvm::Function* interface_dispatch(symbol_id id);
        void emit_dispatch(const parameter_symbol& receiver);
        llvm::Value* emit_class(type_symbol type, std::span<const node_id> arguments, std::span<const std::size_t> order = {}, bool complete = true, llvm::Value* prepared = nullptr);
        llvm::Value* wrap_variant(type_symbol type, type_symbol member, llvm::Value* payload);
        void visit_variant(type_symbol type, llvm::Value* source, llvm::Value* destination, value_transfer operation);
        void finish_construction(llvm::Value* object, type_symbol type);
        llvm::Value* prepare_move(node_id node, type_symbol type);

        llvm::Value* emit_block(const call_expression& call, type_symbol callback, bool guarded);
        void check_exception(std::optional<node_id> import_site = {});
        llvm::Value* class_field_slot(llvm::Value* object, const bound_operator& field);
        bool stable_handle(symbol_id id) const;
        llvm::Value* borrow_handle(node_id node);
        llvm::Value* load_owned_slot(llvm::Value* slot, type_symbol type, bool device = false);
        llvm::Value* assign_owned_slot(llvm::Value* slot, const assignment_expression& assignment, const bound_expression& bound, const std::function<llvm::Value*()>& relocate = {}, llvm::Value** stored_at = nullptr);
        llvm::Value* read_class_field(llvm::Value* object, const bound_operator& field);
        llvm::Value* emit_length(llvm::Value* array);
        llvm::Value* emit_subscript(const subscript_expression& item, type_symbol type);
        void emit_thread_fence(node_id argument);
        llvm::Value* emit_atomic(const call_expression& call);
        llvm::Value* emit_optional_import(node_id node, const call_expression& call, llvm::Value* destination);
        llvm::Value* emit_call(node_id node, const call_expression& call, std::span<llvm::Value* const> inputs = {}, llvm::Value* resolved = nullptr, llvm::Value* captured_left = nullptr, llvm::Value* destination = nullptr);
        llvm::Value* callback_address(const call_expression& call, const indirect_call& target);
        llvm::Value* emit_indirect(const call_expression& call, const indirect_call& target, llvm::Value* destination);
        llvm::Value* emit_fault_access(node_id node, llvm::Value* address, type_symbol type, llvm::Value* input = nullptr);
        llvm::Value* emit_assignment(node_id node, const assignment_expression& assignment, const bound_expression& bound, llvm::Value** stored_at = nullptr);
        llvm::Value* assignment_value(const assignment_expression& assignment, const bound_expression& bound, llvm::Value* previous);
        void require_value(llvm::Value* condition, exception_value failure, node_id node);
        llvm::Value* emit_cast(node_id node, const bound_operator& op, llvm::Value* value);
        llvm::Value* emit_runtime_cast(node_id argument, type_symbol target, cast_kind kind, llvm::Value* destination);
        llvm::Value* emit_checked_result(type_symbol target, llvm::Value* matches, const std::function<llvm::Value*()>& convert);
        llvm::Value* copy_reference_result(type_symbol type, llvm::Value* source, llvm::Value* destination);
        llvm::Value* emit_fallback(const binary_expression& binary, llvm::Value* left, llvm::Value* destination);
        void emit_discarded_fallback(const binary_expression& binary);
        llvm::Value* emit_short_circuit(const binary_expression& binary, llvm::Value* left);
        llvm::Value* emit_integer_division(bound_operator operation, llvm::Value* left, llvm::Value* right);
        llvm::Value* emit_shift(bound_operator operation, llvm::Value* left, llvm::Value* right);
        llvm::Value* emit_scalar_binary(bound_operator operation, llvm::Value* left, llvm::Value* right);
        llvm::Value* emit_binary(bound_operator operation, llvm::Value* left, llvm::Value* right);
        llvm::Value* emit_string_operation(token_kind operation, llvm::Value* left, llvm::Value* right);

        llvm::Value* load(symbol_id id, type_symbol type);
        void store(symbol_id id, llvm::Value* value);
        void retain(llvm::Value* value);
        void release(llvm::Value* value);
    };
} // namespace mamba::codegen
