#pragma once

#include <code_generation/llvm.h>

#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/IRBuilder.h>

#include <map>
#include <unordered_map>

namespace mamba::codegen {
    void record_optimization(llvm_debug_report& report, const llvm::DebugLoc& location, llvm_debug_change change);

    // One instance per source module. Workers never share LLVM metadata.
    class debug_info {
    public:
        debug_info(llvm::Module& module, const compilation_context& compilation, std::size_t index, const std::string& path, bool optimized);

        void begin_function(llvm::Function& function, std::optional<symbol_id> id, std::span<const symbol_id> parameters, const control_flow_graph& graph);
        void declare_global(llvm::GlobalVariable& storage, symbol_id id, type_symbol type);
        void declare_local(llvm::IRBuilderBase& builder, llvm::Value* storage, symbol_id id, type_symbol type, unsigned argument = 0);
        void mark(llvm::IRBuilderBase& builder, source_span span) const;
        void finalize();

    private:
        llvm::Module& module;
        llvm::DIBuilder symbols;
        const compilation_context& compilation;
        const syntax_tree& tree;
        const std::vector<std::size_t>& lines;
        llvm::DIFile* file;
        llvm::DISubprogram* function = nullptr;
        bool optimized;
        std::unordered_map<type_symbol, llvm::DIType*> types;
        std::unordered_map<std::size_t, std::size_t> scope_ends;
        std::map<std::size_t, llvm::DILocalScope*> scopes;

        void index_declarations();
        void create_scopes(const control_flow_graph& graph);
        llvm::DILocalScope* scope_at(std::size_t offset) const;
        unsigned line(std::size_t offset) const;
        llvm::DILocation* location(source_span span, llvm::DILocalScope* scope) const;
        llvm::DIType* describe(type_symbol type);
        llvm::DIType* describe_record(type_symbol type);
    };
} // namespace mamba::codegen
