#pragma once

#include <code_generation/llvm/emitter.h>

namespace mamba::codegen {
    // Results larger than the shared frame's inline word use aligned storage.
    inline bool async_record_result(type_symbol type) {
        return is_struct_type(type) || type == type_symbol::exception_type;
    }

    void fold_ready_results(llvm::Module& module, const compilation_context& compilation);
    bool is_scalar_coroutine(const llvm::Function& body);
    void fold_local_coroutines(llvm::Module& module);
    void emit_resumable(llvm::Function& entry, const compilation_context& compilation, symbol_id id, function_body body, const control_flow_graph& graph, const addresses& globals, const native_assembly& assembly, debug_info* debug, bool optimized);
}
