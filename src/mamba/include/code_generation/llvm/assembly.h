#pragma once

#include <code_analysis/compilation.h>

#include <llvm/IR/IRBuilder.h>

#include <type_traits>
#include <unordered_set>

namespace llvm {
    class Target;
    class TargetMachine;
}

namespace mamba::codegen {
    // Older LLVM releases return pointers to the target's MC tables.
    template<class T>
    const auto& mc_table(const T& value) {
        if constexpr (std::is_pointer_v<T>) return *value;
        else return value;
    }

    // The assembled source and its line map are immutable while the file
    // workers build IR in independent LLVM contexts.
    class native_assembly {
    public:
        struct location {
            std::size_t file_index;
            source_span span;
        };

        native_assembly(const compilation_context& compilation, const llvm::TargetMachine& target, std::span<const std::string_view> features);
        bool emit_body(llvm::IRBuilder<>& builder, llvm::Function& function, const control_flow_graph& graph) const;
        void prepare_caller(llvm::IRBuilder<>& builder, const control_flow_graph& graph) const;
        bool emit(llvm::IRBuilder<>& builder, const assembly_expression& expression) const;
        bool inline_fault_leaf(llvm::CallInst& call, const assembly_expression& expression) const;
        const location* locate(std::uint64_t cookie) const;

    private:
        struct sequence {
            std::string text;
            std::string constraints;
            std::string leaf_clobbers;
            std::string features;
            std::vector<unsigned> lines;
            std::vector<std::size_t> callback_indices;
            unsigned alignment = 1;
            bool intel = false;
            bool calls = false;
            bool recoverable = false;
        };

        const compilation_context& context;
        std::unordered_map<std::string, std::vector<symbol_id>> callbacks;
        void emit_sequence(llvm::IRBuilder<>& builder, const sequence& code, std::span<const symbol_id> targets) const;
        std::vector<location> locations;
        std::unordered_map<const assembly_expression*, sequence> sequences;
        std::unordered_map<const control_flow_graph*, const assembly_expression*> bodies;
        std::unordered_set<const control_flow_graph*> native_callers;
        std::string feature_flags;

        void collect_callers(const compilation_context& compilation, std::vector<symbol_id> pending);
    };

    void finalize_native_assembly(llvm::Module& module);
    std::string target_features(const llvm::Target& target, const llvm::Triple& triple, std::span<const std::string_view> features, const language_pack& language);
}
