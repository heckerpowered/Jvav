#pragma once

#include <code_generation/llvm/emitter.h>

namespace mamba::codegen {
    void fold_ready_results(llvm::Module& module, const compilation_context& compilation);
    bool is_scalar_coroutine(const llvm::Function& body);
    void fold_local_coroutines(llvm::Module& module);
    void emit_resumable(llvm::Function& entry, const compilation_context& compilation, symbol_id id, function_body body, const control_flow_graph& graph, const addresses& globals, const native_assembly& assembly, debug_info* debug, bool optimized);
}
