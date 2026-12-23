#pragma once

#include <code_generation/llvm/emitter.h>

namespace mamba::codegen {
    void emit_coroutine_method(llvm::Function& entry, const compilation_context& compilation, const function_symbol& signature);
    void emit_resumable(llvm::Function& entry, const compilation_context& compilation, symbol_id id, function_body body, const control_flow_graph& graph, const addresses& globals, const native_assembly& assembly, debug_info* debug);
}
