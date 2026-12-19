#include <code_generation/llvm/emitter.h>
#include <messages.h>

#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Support/MemoryBufferRef.h>
#include <llvm/Support/ThreadPool.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

#include <deque>
#include <future>
#include <stdexcept>

namespace mamba::codegen {
    namespace {
        llvm::Function* procedure(llvm::Module& module, llvm::StringRef name, llvm::GlobalValue::LinkageTypes linkage) {
            auto* type = llvm::FunctionType::get(llvm::Type::getVoidTy(module.getContext()), false);
            return llvm::Function::Create(type, linkage, name, module);
        }

        std::string initializer_name(std::size_t index) {
            return ".jvav.init." + std::to_string(index);
        }

        void emit_cleanup(llvm::Module& module, const std::vector<llvm::GlobalVariable*>& strings) {
            if (strings.empty()) return;

            auto* cleanup = procedure(module, ".jvav.cleanup", llvm::GlobalValue::InternalLinkage);
            llvm::IRBuilder<> builder(llvm::BasicBlock::Create(module.getContext(), "entry", cleanup));
            auto release = module.getOrInsertFunction("jvav_rt_release", builder.getVoidTy(), builder.getPtrTy());
            for (auto* slot : strings) {
                auto* value = builder.CreateLoad(builder.getPtrTy(), slot);
                builder.CreateCall(release, { value });
            }
            builder.CreateRetVoid();
            llvm::appendToGlobalDtors(module, cleanup, 65535);
        }

        addresses declare_globals(llvm::Module& module, const compilation_unit_result& file, const compilation_unit& unit) {
            addresses globals;
            std::vector<llvm::GlobalVariable*> strings;
            for (const auto node : unit.members) {
                if (!std::holds_alternative<variable_declaration>(file.syntax.tree[node].value)) continue;

                const auto id = file.symbol_for(node).value();
                const auto& symbol = file.symbols[id.index];
                const auto type = std::get<variable_symbol>(symbol.value).type.value();
                auto* storage = llvm_type(module.getContext(), type, file.syntax.language);
                auto* global = new llvm::GlobalVariable(module, storage, false, llvm::GlobalValue::InternalLinkage,
                                                        llvm::Constant::getNullValue(storage), ".global." + symbol.name);
                globals.emplace(id.index, global);
                if (type == type_symbol::string) strings.push_back(global);
            }
            emit_cleanup(module, strings);
            return globals;
        }

        void emit_file(llvm::Module& module, const compilation_context& compilation, std::size_t index) {
            const auto& file = compilation.files[index];
            const auto& tree = file.syntax.tree;
            const auto& unit = std::get<compilation_unit>(tree[tree.root].value);
            const auto globals = declare_globals(module, file, unit);

            if (const auto* graph = file.flow_for(tree.root)) {
                // Keep the initializer visible to the linker until startup owns it.
                auto* initializer = procedure(module, initializer_name(index), llvm::GlobalValue::ExternalLinkage);
                function_emitter(*initializer, compilation, file, globals).emit(*graph);
            }

            for (const auto node : unit.members) {
                const auto* declaration = std::get_if<function_declaration>(&tree[node].value);
                if (!declaration) continue;

                const auto id = file.symbol_for(node).value();
                auto& function = declare_function(module, compilation, id);
                if (declaration->external()) continue;

                const auto& signature = std::get<function_symbol>(compilation[id].value);
                const auto& graph = file.control_flow.at(node.index);
                function_emitter(function, compilation, file, globals).emit(graph, signature.parameters);
            }
        }

        void expand_calls(llvm::Module& module, const compilation_context& compilation) {
            if (compilation.inline_order.empty()) return;
            std::unordered_map<llvm::Function*, symbol_id> available;
            auto expand = [&](llvm::Function& caller) {
                // Inlining splits blocks. Collect the original calls before changing them.
                llvm::SmallVector<llvm::WeakTrackingVH, 8> calls;
                for (auto& instruction : llvm::instructions(caller)) {
                    auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
                    if (call && available.contains(call->getCalledFunction())) calls.push_back(call);
                }
                for (auto& value : calls) {
                    if (!value) continue;
                    auto& call = *llvm::cast<llvm::CallBase>(value);
                    const auto id = available.at(call.getCalledFunction());
                    llvm::InlineFunctionInfo info;
                    if (llvm::InlineFunction(call, info).isSuccess()) continue;
                    if (compilation.function_syntax(id).inlining == inline_policy::required) {
                        const auto& language = compilation.files[id.file_index].syntax.language;
                        throw std::runtime_error(language(msg::forceinline_failed, compilation[id].name));
                    }
                }
            };

            for (const auto id : compilation.inline_order) {
                auto& function = declare_function(module, compilation, id);
                expand(function);
                available.emplace(&function, id);
            }
            for (auto& function : module) {
                if (!function.isDeclaration() && !available.contains(&function)) expand(function);
            }
        }

        void emit_startup(llvm::Module& module, std::size_t file_count) {
            // A single constructor makes top-level effects follow input order.
            std::vector<llvm::Function*> initializers;
            for (std::size_t i = 0; i < file_count; ++i) {
                if (auto* initializer = module.getFunction(initializer_name(i))) {
                    initializer->setLinkage(llvm::GlobalValue::InternalLinkage);
                    initializers.push_back(initializer);
                }
            }
            if (initializers.empty()) return;

            auto* startup = procedure(module, ".jvav.startup", llvm::GlobalValue::InternalLinkage);
            llvm::IRBuilder<> builder(llvm::BasicBlock::Create(module.getContext(), "entry", startup));
            for (auto* initializer : initializers) builder.CreateCall(initializer);
            builder.CreateRetVoid();
            llvm::appendToGlobalCtors(module, startup, 65535);
        }

        using bitcode = llvm::SmallVector<char, 0>;

        void emit_files_in_parallel(llvm::Module& module, const compilation_context& compilation) {
            // LLVM values cannot cross contexts. Only the linking thread touches
            // the destination module. Workers publish complete bitcode buffers.
            const auto triple = module.getTargetTriple();
            const auto layout = module.getDataLayout();
            auto generate = [&](std::size_t index) {
                llvm::LLVMContext context;
                llvm::Module part("jvav." + std::to_string(index), context);
                part.setTargetTriple(triple);
                part.setDataLayout(layout);
                emit_file(part, compilation, index);

                bitcode bytes;
                llvm::raw_svector_ostream stream(bytes);
                llvm::WriteBitcodeToFile(part, stream);
                return bytes;
            };

            llvm::DefaultThreadPool workers;
            llvm::Linker linker(module);
            std::deque<std::shared_future<bitcode>> pending;
            std::size_t next = 0;
            while (next < compilation.files.size() || !pending.empty()) {
                // Bound the number of finished files waiting behind a slow file.
                while (next < compilation.files.size() && pending.size() < workers.getMaxConcurrency()) {
                    pending.push_back(workers.async(generate, next));
                    ++next;
                }

                const auto& bytes = pending.front().get();
                llvm::MemoryBufferRef buffer({ bytes.data(), bytes.size() }, "jvav");
                auto part = llvm::parseBitcodeFile(buffer, module.getContext());
                if (!part) throw std::runtime_error(llvm::toString(part.takeError()));
                if (linker.linkInModule(std::move(*part))) throw std::runtime_error(compilation.files.front().syntax.language(msg::link_failed));
                pending.pop_front();
            }
        }
    } // namespace

    void emit_module(llvm::Module& module, const compilation_context& compilation) {
        if (compilation.files.size() == 1) {
            emit_file(module, compilation, 0);
        } else if (!compilation.files.empty()) {
            emit_files_in_parallel(module, compilation);
        }
        expand_calls(module, compilation);
        emit_startup(module, compilation.files.size());
    }
} // namespace mamba::codegen
