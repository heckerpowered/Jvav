#include <code_generation/llvm/emitter.h>
#include <code_analysis/binding/exceptions.h>
#include <code_generation/llvm/debug_info.h>
#include <code_generation/llvm/lock_retention.h>
#include <code_generation/llvm/loop_specialization.h>
#include <code_generation/native_libraries.h>
#include <code_generation/source_error.h>
#include <messages.h>

#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Metadata.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Support/MemoryBufferRef.h>
#include <llvm/Support/ThreadPool.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Triple.h>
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

        void emit_cleanup(llvm::Module& module, const std::vector<llvm::GlobalVariable*>& references) {
            if (references.empty()) return;

            auto* cleanup = procedure(module, ".jvav.cleanup", llvm::GlobalValue::InternalLinkage);
            llvm::IRBuilder<> builder(llvm::BasicBlock::Create(module.getContext(), "entry", cleanup));
            auto release = module.getOrInsertFunction("std.detail.native.release", builder.getVoidTy(), builder.getPtrTy());
            for (auto it = references.rbegin(); it != references.rend(); ++it) {
                auto* value = builder.CreateLoad(builder.getPtrTy(), *it);
                builder.CreateCall(release, { value });
            }
            builder.CreateRetVoid();
            llvm::appendToGlobalDtors(module, cleanup, 65535);
        }

        addresses declare_globals(llvm::Module& module, const compilation_context& compilation, const compilation_unit_result& file, const compilation_unit& unit, debug_info* debug) {
            addresses globals;
            std::vector<llvm::GlobalVariable*> references;
            for (const auto node : unit.members) {
                const auto* variable = std::get_if<variable_declaration>(&file.syntax.tree[node].value);
                if (!variable || variable->requires_constant) continue;

                const auto id = file.symbol_for(node).value();
                const auto& symbol = file.symbols[id.index];
                const auto type = std::get<variable_symbol>(symbol.value).type.value();
                auto* storage = llvm_type(module.getContext(), type, compilation);
                const bool addressed = file.address_arguments.contains(id.index);
                const auto name = addressed ? ".template.global." + std::to_string(id.file_index) + "." + std::to_string(id.index)
                                            : ".global." + symbol.name;
                auto* global = new llvm::GlobalVariable(module, storage, false,
                    addressed ? llvm::GlobalValue::ExternalLinkage : llvm::GlobalValue::InternalLinkage,
                    llvm::Constant::getNullValue(storage), name);
                if (is_struct_type(type) || is_fixed_array(type))
                    global->setAlignment(llvm::Align(compilation.declarations.layout_of(type).alignment));
                if (addressed) global->setVisibility(llvm::GlobalValue::HiddenVisibility);
                if (debug) debug->declare_global(*global, id, type);
                globals.emplace(id.index, global);
                if (is_reference_type(type)) references.push_back(global);
            }
            emit_cleanup(module, references);
            return globals;
        }

        void emit_file(llvm::Module& module, const compilation_context& compilation, const native_assembly& assembly, std::size_t index, module_options options) {
            const auto& file = compilation.files[index];
            const auto& tree = file.syntax.tree;
            const auto& unit = std::get<compilation_unit>(tree[tree.root].value);
            std::unique_ptr<debug_info> debug;
            if (index < options.debug_sources.size())
                debug = std::make_unique<debug_info>(module, compilation, index, options.debug_sources[index], options.optimized);
            const auto globals = declare_globals(module, compilation, file, unit, debug.get());

            if (const auto* graph = function_body(file).initializer()) {
                // Keep the initializer visible to the linker until startup owns it.
                auto* initializer = procedure(module, initializer_name(index), llvm::GlobalValue::ExternalLinkage);
                if (debug) debug->begin_function(*initializer, std::nullopt, {}, *graph);
                function_emitter(*initializer, compilation, file, globals, assembly, debug.get()).emit(*graph);
            }

            for (const auto node : unit.members) {
                const auto* declaration = std::get_if<function_declaration>(&tree[node].value);
                if (!declaration) continue;
                const auto id = file.symbol_for(node).value();
                for (const auto instance : compilation.runtime_instances(id)) {
                    auto& function = declare_function(module, compilation, id, instance);
                    if (!declaration->body()) continue;
                    // Keep compiler hooks alive until the per-file modules link.
                    if (file.main_cleanup == id || declaration->contracts.batch) function.setLinkage(llvm::GlobalValue::ExternalLinkage);
                    const auto body = compilation.runtime_body(id, instance);
                    const auto& graph = *body.flow_for(node);
                    const auto parameters = compilation.runtime_parameters(id);
                    if (debug) debug->begin_function(function, id, parameters, graph);
                    function_emitter(function, compilation, body, globals, assembly, debug.get()).emit(graph, parameters);
                    mark_mutex_operations(function, declaration->contracts);
                }
            }
            if (debug) debug->finalize();
        }

        void emit_script_entry(llvm::Module& module, const language_pack& language) {
            auto* main = module.getFunction("main");
            if (main) {
                if (main->isDeclaration() || !main->arg_empty() || main->isVarArg() ||
                    !(main->getReturnType()->isIntegerTy(32) || main->getReturnType()->isVoidTy()))
                    throw std::invalid_argument(language(msg::jvav_entry));
                if (main->getReturnType()->isIntegerTy(32)) return;
                main->setName(".jvav.script.main");
                main->setLinkage(llvm::GlobalValue::InternalLinkage);
            }

            // Top-level statements already run in the module constructor.
            auto& context = module.getContext();
            auto* type = llvm::FunctionType::get(llvm::Type::getInt32Ty(context), false);
            auto* entry = llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage, "main", module);
            llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "entry", entry));
            if (main) ir.CreateCall(main);
            ir.CreateRet(ir.getInt32(0));
        }

        void emit_main_cleanup(llvm::Module& module, const compilation_context& compilation) {
            auto* main = module.getFunction("main");
            for (const auto& file : compilation.files) {
                if (!file.main_cleanup) continue;
                auto* cleanup = module.getFunction(compilation.runtime_name(*file.main_cleanup, 0));
                cleanup->setLinkage(llvm::GlobalValue::InternalLinkage);
                if (!main || main->isDeclaration()) continue;
                for (auto& block : *main) {
                    auto* exit = block.getTerminator();
                    if (llvm::isa<llvm::ReturnInst>(exit)) llvm::IRBuilder<>(exit).CreateCall(cleanup);
                }
            }
        }

        void emit_main_wrapper(llvm::Module& module, const compilation_context& compilation) {
            const auto id = compilation.find_function("main");
            auto* body = module.getFunction("main");
            if (!id || !body || body->isDeclaration() || compilation.function_syntax(*id).external()) return;
            const auto& signature = std::get<function_symbol>(compilation[*id].value);
            if (signature.is_noexcept()) return;
            const auto& language = compilation.files[id->file_index].syntax.language;
            if (!body->getReturnType()->isIntegerTy(32) && !body->getReturnType()->isVoidTy())
                throw source_error(id->file_index, compilation[*id].name_span, language(msg::machine_entry, "main"));

            // Existing Jvav calls keep the throwing ABI, including recursive calls.
            // The host supplies only the source parameters, never exception.out.
            auto& context = module.getContext();
            body->setName(".jvav.main");
            body->setLinkage(llvm::GlobalValue::InternalLinkage);
            if (auto* debug = body->getSubprogram())
                debug->replaceLinkageName(llvm::MDString::get(context, body->getName()));
            auto* type = llvm::FunctionType::get(llvm::Type::getInt32Ty(context), body->getFunctionType()->params().drop_back(), false);
            auto* entry = llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage, "main", module);
            llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "entry", entry));
            auto* slot = ir.CreateAlloca(ir.getInt32Ty(), nullptr, "exception");
            llvm::SmallVector<llvm::Value*, 3> arguments;
            for (auto& argument : entry->args()) arguments.push_back(&argument);
            arguments.push_back(slot);
            auto* result = ir.CreateCall(body, arguments);
            auto* code = ir.CreateLoad(ir.getInt32Ty(), slot);
            auto* normal = llvm::BasicBlock::Create(context, "normal", entry);
            auto* unknown = llvm::BasicBlock::Create(context, "unknown", entry);
            auto* dispatch = ir.CreateSwitch(code, unknown, signature.exceptions.size() + 1);
            dispatch->addCase(ir.getInt32(0), normal);
            ir.SetInsertPoint(normal);
            if (result->getType()->isVoidTy()) ir.CreateRet(ir.getInt32(0));
            else ir.CreateRet(result);

            auto* size = ir.getIntPtrTy(module.getDataLayout());
            auto report = module.getOrInsertFunction("std.detail.native.report_uncaught_exception", ir.getVoidTy(), ir.getPtrTy(), size);
            auto fail = [&](llvm::BasicBlock* block, const std::string& name) {
                ir.SetInsertPoint(block);
                const auto message = language(msg::uncaught_exception, name) + "\n";
                ir.CreateCall(report, { ir.CreateGlobalString(message), llvm::ConstantInt::get(size, message.size()) });
                ir.CreateRet(ir.getInt32(1));
            };
            for (const auto value : signature.exceptions) {
                auto* block = llvm::BasicBlock::Create(context, "uncaught", entry);
                dispatch->addCase(ir.getInt32(exception_code(compilation, value)), block);
                fail(block, exception_name(compilation, value));
            }
            fail(unknown, "?");
        }

        void expand_calls(llvm::Module& module, const compilation_context& compilation, llvm_debug_report* report) {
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
                    // InlineFunction erases the call on success.
                    const auto site = call.getDebugLoc();
                    llvm::InlineFunctionInfo info;
                    if (llvm::InlineFunction(call, info).isSuccess()) {
                        if (report) record_optimization(*report, site, llvm_debug_change::inlined);
                        continue;
                    }
                    if (compilation.function_syntax(id).inlining == inline_policy::required) {
                        const auto& language = compilation.files[id.file_index].syntax.language;
                        throw std::runtime_error(language(msg::forceinline_failed, compilation[id].name));
                    }
                }
            };

            for (const auto id : compilation.inline_order) {
                for (const auto instance : compilation.runtime_instances(id)) {
                    auto& function = declare_function(module, compilation, id, instance);
                    expand(function);
                    if (!function.hasFnAttribute(llvm::Attribute::Naked)) available.emplace(&function, id);
                }
            }
            for (auto& function : module) {
                if (!function.isDeclaration() && !available.contains(&function)) expand(function);
            }
        }

        void emit_native_libraries(llvm::Module& module, std::span<const std::string> libraries) {
            if (libraries.empty()) return;
            const llvm::Triple target(module.getTargetTriple());
            auto& context = module.getContext();
            auto* options = module.getOrInsertNamedMetadata(target.isOSBinFormatELF() ? "llvm.dependent-libraries" : "llvm.linker.options");
            for (const auto& library : libraries) {
                const auto option = target.isOSBinFormatCOFF() ? coff_library_option(library)
                    : target.isOSBinFormatMachO() ? macho_library_option(library) : library;
                options->addOperand(llvm::MDNode::get(context, llvm::MDString::get(context, option)));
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

        void emit_files_in_parallel(llvm::Module& module, const compilation_context& compilation, const native_assembly& assembly, module_options options) {
            // LLVM values cannot cross contexts. Only the linking thread touches
            // the destination module. Workers publish complete bitcode buffers.
            const auto triple = module.getTargetTriple();
            const auto layout = module.getDataLayout();
            auto generate = [&](std::size_t index) {
                llvm::LLVMContext context;
                llvm::Module part("jvav." + std::to_string(index), context);
                part.setTargetTriple(triple);
                part.setDataLayout(layout);
                emit_file(part, compilation, assembly, index, options);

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

    void emit_module(llvm::Module& module, const compilation_context& compilation, const native_assembly& assembly, module_options options) {
        if (compilation.files.size() == 1) {
            emit_file(module, compilation, assembly, 0, options);
        } else if (!compilation.files.empty()) {
            emit_files_in_parallel(module, compilation, assembly, options);
        }
        // Defaults, closure dispatchers and batch rules can introduce cross-file
        // calls to private functions. Internalize them after linking.
        for (const auto& [name, id] : compilation.functions) {
            const auto& contracts = compilation.function_syntax(id).contracts;
            if (!contracts.batch && !std::get<function_symbol>(compilation[id].value).default_inputs &&
                !(compilation.closure_layouts && contracts.file_private)) continue;
            for (const auto instance : compilation.runtime_instances(id))
                declare_function(module, compilation, id, instance).setLinkage(llvm::GlobalValue::InternalLinkage);
        }
        emit_main_cleanup(module, compilation);
        if (compilation.has_dynamic_imports) emit_dynamic_imports(module, compilation);
        // Match the resolved scalar operations before inlining erases their identity.
        if (options.specialize_loops) specialize_counted_loops(module, compilation, options.report);
        expand_calls(module, compilation, options.report);
        lower_record_abi(module, compilation);
        emit_main_wrapper(module, compilation);
        if (options.script) emit_script_entry(module, compilation.files.at(0).syntax.language);
        emit_native_libraries(module, compilation.native_libraries);
        if (options.crash_dump) emit_crash_dump(module, compilation.files.at(0).syntax.language);
        emit_startup(module, compilation.files.size());
    }
} // namespace mamba::codegen
