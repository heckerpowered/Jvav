#include <native_abi.h>
#include <code_analysis/binding/operations.h>
#include <code_analysis/binding/library_dependencies.h>
#include <code_analysis/binding/allocation.h>
#include <code_generation/llvm/emitter.h>
#include "exception_cause.h"
#include <code_generation/llvm.h>
#include "async.h"
#include <code_analysis/binding/exceptions.h>
#include "exception_abi.h"
#include <code_generation/llvm/debug_info.h>
#include <code_generation/llvm/escape.h>
#include <code_generation/llvm/lock_retention.h>
#include <code_generation/llvm/loop_specialization.h>
#include <code_generation/native_libraries.h>
#include <code_generation/source_error.h>
#include <messages.h>

#include <llvm/ADT/SmallVector.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Metadata.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/Local.h>
#include <llvm/Support/MemoryBufferRef.h>
#include <llvm/Support/ThreadPool.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

#include <cstdlib>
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

        void apply_native_attributes(llvm::GlobalObject& object, const compilation_unit_result& file, source_span name) {
            const auto found = file.native_symbols.find(name.offset);
            if (found == file.native_symbols.end()) return;
            const auto& attrs = found->second;
            auto& module = *object.getParent();
            const llvm::Triple triple(module.getTargetTriple());
            if (!attrs.section.empty()) {
                std::string section = attrs.section;
                if (triple.isOSBinFormatMachO()) {
                    // Mach-O requires a segment even when only the section was specified.
                    if (!section.contains(','))
                        section = (llvm::isa<llvm::Function>(object) ? "__TEXT," : "__DATA,") + section;
                    const auto comma = section.find(',');
                    if (comma == 0 || comma > 16 || comma + 1 == section.size() ||
                        section.size() - comma - 1 > 16 || section.find(',', comma + 1) != section.npos)
                        throw source_error(file.scope.file_index, attrs.site, file.syntax.language(msg::native_attr_section, attrs.section));
                }
                object.setSection(section);
            } else if (attrs.keep && attrs.export_name.empty() && triple.isOSBinFormatCOFF()) {
                // COFF /INCLUDE cannot refer to local symbols. Explicit sections
                // keep these definitions out of discardable per-symbol COMDATs.
                object.setSection(llvm::isa<llvm::Function>(object) ? ".text$jvav_keep" : ".data$jvav_keep");
            }
            if (attrs.keep || !attrs.export_name.empty()) llvm::appendToUsed(module, {&object});
            if (!attrs.export_name.empty()) {
                // Cross-file calls and ABI lowering still look up the Jvav linkage name.
                auto& context = module.getContext();
                object.setMetadata("jvav.export", llvm::MDNode::get(context, llvm::MDString::get(context, attrs.export_name)));
            }
        }

        void publish_exports(llvm::Module& module, const language_pack& language) {
            for (auto& object : module.global_objects()) {
                const auto* metadata = object.getMetadata("jvav.export");
                if (!metadata) continue;
                const auto name = llvm::cast<llvm::MDString>(metadata->getOperand(0))->getString();
                if (const auto* existing = module.getNamedValue(name); existing && existing != &object)
                    throw std::invalid_argument(language(msg::native_attr_conflict, name.str()));
                object.setName(name);
                object.setLinkage(llvm::GlobalValue::ExternalLinkage);
                object.setVisibility(llvm::GlobalValue::DefaultVisibility);
                if (llvm::Triple(module.getTargetTriple()).isOSWindows())
                    object.setDLLStorageClass(llvm::GlobalValue::DLLExportStorageClass);
            }
            // Symbols supplied by a native library or linker script need an
            // external declaration. Reuse any declaration already in this module.
            for (auto& reference : llvm::make_early_inc_range(module.globals())) {
                auto name = reference.getName();
                if (!reference.isDeclaration() || !name.consume_front(".jvav.link_address.")) continue;
                if (auto* definition = module.getNamedValue(name)) {
                    reference.replaceAllUsesWith(definition);
                    reference.eraseFromParent();
                } else {
                    reference.setName(name);
                    // A standalone ELF has no dynamic interposition. Use a direct
                    // relocation so addressing a boundary needs no GOT entry.
                    if (llvm::Triple(module.getTargetTriple()).isOSUnknown()) reference.setDSOLocal(true);
                }
            }
        }

        addresses declare_globals(llvm::Module& module, const compilation_context& compilation, const compilation_unit_result& file, const compilation_unit& unit, const native_assembly& assembly, debug_info* debug, std::vector<shell_global>* session) {
            addresses globals;
            std::vector<symbol_id> references;
            std::size_t slot = 0;
            for (const auto node : unit.members) {
                const auto* variable = std::get_if<variable_declaration>(&file.syntax.tree[node].value);
                if (!variable || variable->requires_constant) continue;

                const auto id = file.symbol_for(node).value();
                const auto& symbol = file.symbols[id.index];
                const auto type = std::get<variable_symbol>(symbol.value).type.value();
                auto* storage = llvm_type(module.getContext(), type, compilation);
                const bool addressed = file.address_arguments.contains(id.index);
                if (session) {
                    const auto& layout = module.getDataLayout();
                    shell_global binding{symbol.name, compilation.declarations.spelling(type), layout.getTypeAllocSize(storage).getFixedValue(), layout.getABITypeAlign(storage).value()};
                    if (slot < session->size()) {
                        const auto& old = session->at(slot++);
                        if (!old.address || old.name != binding.name || old.type != binding.type || old.bytes != binding.bytes || old.alignment != binding.alignment || addressed)
                            throw std::invalid_argument(file.syntax.language(msg::jvav_changed_binding, symbol.name));
                        llvm::IRBuilder<> ir(module.getContext());
                        globals.emplace(id.index, ir.CreateIntToPtr(llvm::ConstantInt::get(ir.getIntPtrTy(layout), reinterpret_cast<std::uintptr_t>(old.address)), ir.getPtrTy()));
                        continue;
                    }
                    session->push_back(std::move(binding));
                    ++slot;
                }
                const auto name = addressed ? ".template.global." + std::to_string(id.file_index) + "." + std::to_string(id.index)
                                            : ".global." + symbol.name;
                auto* global = new llvm::GlobalVariable(module, storage, false,
                    addressed ? llvm::GlobalValue::ExternalLinkage : llvm::GlobalValue::InternalLinkage,
                    llvm::Constant::getNullValue(storage), name);
                if (is_struct_type(type) || is_fixed_array(type))
                    global->setAlignment(llvm::Align(compilation.declarations.layout_of(type).alignment));
                if (addressed) global->setVisibility(llvm::GlobalValue::HiddenVisibility);
                apply_native_attributes(*global, file, variable->name);
                if (session) {
                    global->setName("jvav_shell_global_" + std::to_string(slot - 1));
                    global->setLinkage(llvm::GlobalValue::ExternalLinkage);
                    global->setVisibility(llvm::GlobalValue::DefaultVisibility);
                    if (llvm::Triple(module.getTargetTriple()).isOSWindows()) global->setDLLStorageClass(llvm::GlobalValue::DLLExportStorageClass);
                }
                if (debug) debug->declare_global(*global, id, type);
                globals.emplace(id.index, global);
                if (compilation.declarations.needs_drop(type)) references.push_back(id);
            }
            if (!references.empty()) {
                auto* cleanup = procedure(module, ".jvav.cleanup", llvm::GlobalValue::InternalLinkage);
                function_emitter(*cleanup, compilation, file, globals, assembly).emit_global_cleanup(references);
                llvm::appendToGlobalDtors(module, cleanup, 65535);
            }
            return globals;
        }

        // A variant has the same native ABI as its source body. Select it
        // only when no replacement library or throwing allocation can change
        // the contract. Constant evaluation never reaches this lowering.
        bool emit_native_variant(llvm::Function& function, const compilation_context& compilation, symbol_id id) {
            const auto entry = detail::operation(compilation, id, "native_variant");
            if (entry.empty() || !std::get<function_symbol>(compilation[id].value).is_noexcept() || !detail::uses_native_heap(compilation)) return false;
            static constexpr std::pair<std::string_view, std::string_view> imports[] = {
#include <variant_imports.inc>
            };
            std::vector<std::string_view> dependencies;
            for (const auto& [variant, name] : imports)
                if (variant == entry) dependencies.push_back(name);
            auto original = [&](std::size_t index) { return compilation.module(index) == "$std"; };
            if (!detail::original_library_dependencies(compilation, compilation.files[id.file_index].scope, original, dependencies)) return false;
            auto* module = function.getParent();
            auto callee = module->getOrInsertFunction(qualify(native_abi::scope, entry), function.getFunctionType());
            llvm::IRBuilder<> ir(llvm::BasicBlock::Create(function.getContext(), "entry", &function));
            llvm::SmallVector<llvm::Value*, 4> arguments;
            for (auto& argument : function.args()) arguments.push_back(&argument);
            auto* call = ir.CreateCall(callee, arguments);
            if (function.getReturnType()->isVoidTy()) ir.CreateRetVoid();
            else ir.CreateRet(call);
            function.addFnAttr(llvm::Attribute::AlwaysInline);
            return true;
        }

        // The original library source specifies which ranges may overlap.
        // Only hosted builds may introduce a call to the platform byte routines.
        bool emit_byte_operation(llvm::Function& function, std::string_view operation) {
            if (operation != "copy" && operation != "move" && operation != "fill") return false;
            if (function.arg_size() != 3 || !function.getReturnType()->isVoidTy() || !function.getArg(0)->getType()->isPointerTy() ||
                !function.getArg(2)->getType()->isIntegerTy() || (operation == "fill" ? !function.getArg(1)->getType()->isIntegerTy(8) :
                !function.getArg(1)->getType()->isPointerTy())) return false;
            llvm::IRBuilder<> ir(llvm::BasicBlock::Create(function.getContext(), "entry", &function));
            auto* dst = function.getArg(0);
            auto* value = function.getArg(1);
            auto* count = function.getArg(2);
            if (operation == "fill") {
                auto* fill = ir.CreateMemSet(dst, value, count, llvm::Align(1));
                fill->setMetadata("jvav.byte_fill", llvm::MDNode::get(function.getContext(), {}));
            } else if (operation == "move") {
                auto* move = ir.CreateMemMove(dst, llvm::Align(1), value, llvm::Align(1), count);
                move->setMetadata("jvav.byte_move", llvm::MDNode::get(function.getContext(), {}));
            } else {
                // copy_bytes, unlike move_bytes, requires disjoint ranges.
                auto* copy = ir.CreateMemCpy(dst, llvm::Align(1), value, llvm::Align(1), count);
                copy->setMetadata("jvav.disjoint_copy", llvm::MDNode::get(function.getContext(), {}));
            }
            ir.CreateRetVoid();
            return true;
        }

        void emit_file(llvm::Module& module, const compilation_context& compilation, const native_assembly& assembly, std::size_t index, module_options options) {
            if (options.progress) options.progress->emitting(index, {});
            const auto& file = compilation.files[index];
            const auto& tree = file.syntax.tree;
            const auto& unit = std::get<compilation_unit>(tree[tree.root].value);
            // An embedded library can catch an exception from a user callback
            // even when the library itself has no source-level debug info.
            if (options.exceptions == exception_breakpoints::uncaught || options.exceptions == exception_breakpoints::selectable)
                debug_info::declare_exception_decoder(module);
            std::unique_ptr<debug_info> debug;
            if (index < options.debug_sources.size())
                debug = std::make_unique<debug_info>(module, compilation, index, options.debug_sources[index], options.optimized, options.exceptions);
            const auto globals = declare_globals(module, compilation, file, unit, assembly, debug.get(), index == 0 ? options.shell_globals : nullptr);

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
                    if (options.progress) options.progress->emitting(index, std::string_view(function.getName()));
                    apply_native_attributes(function, file, declaration->name);
                    if (const auto action = file.operation(declaration->name, "heap_operation"); !action.empty())
                        function.addFnAttr("jvav.heap", action);
                    const auto& allocation = detail::allocation_for(compilation, id);
                    if (function.getReturnType()->isPointerTy() && !function.isInterposable()) {
                        if (allocation.fresh) function.addRetAttr(llvm::Attribute::NoAlias);
                        const auto& fn = std::get<function_symbol>(compilation[id].value);
                        if (function.arg_size() == fn.parameters.size()) {
                            if (allocation.alias && function.getArg(*allocation.alias)->getType() == function.getReturnType())
                                function.addParamAttr(*allocation.alias, llvm::Attribute::Returned);
                            if (allocation.bytes && function.getArg(*allocation.bytes)->getType()->isIntegerTy())
                                function.addFnAttr(llvm::Attribute::getWithAllocSizeArgs(module.getContext(), *allocation.bytes, std::nullopt));
                        }
                    }
                    if (file.fault_accesses && file.fault_accesses->functions.contains(id.index)) {
                        auto& guarded = declare_function(module, compilation, id, instance, true);
                        const auto body = compilation.runtime_body(id, instance);
                        const auto& graph = *body.flow_for(node);
                        const auto parameters = compilation.runtime_parameters(id);
                        if (debug) debug->begin_function(guarded, id, parameters, graph);
                        function_emitter(guarded, compilation, body, globals, assembly, debug.get()).emit(graph, parameters);
                    }
                    if (options.optimized && !debug && !file.operations.empty()) {
                        if (options.hosted && detail::operation(compilation, id, "native_policy") == "readonly_query" &&
                            detail::original_library_dependencies(compilation, file.scope, [&](auto origin) { return compilation.module(origin) == "$std"; }))
                            function.addFnAttr("jvav.readonly_query");
                    }
                    if (options.hosted && options.optimized && !debug && !file.operations.empty()) {
                        if (emit_byte_operation(function, detail::operation(compilation, id, "memory_operation"))) continue;
                        if (emit_native_variant(function, compilation, id)) continue;
                    }
                    // Keep compiler hooks alive until the per-file modules link.
                    const bool private_test = options.tests && declaration->contracts.file_private && std::ranges::contains(*options.tests, id);
                    if (file.main_cleanup == id || file.main_arguments == id || declaration->contracts.batch || private_test) function.setLinkage(llvm::GlobalValue::ExternalLinkage);
                    const auto body = compilation.runtime_body(id, instance);
                    const auto& graph = *body.flow_for(node);
                    const auto parameters = compilation.runtime_parameters(id);
                    const auto& signature = std::get<function_symbol>(compilation[id].value);
                    if (signature.frame) {
                        function_emitter(function, compilation, body, globals, assembly).emit_coroutine_method(signature);
                        continue;
                    }
                    if (declaration->resumable()) {
                        emit_resumable(function, compilation, id, body, graph, globals, assembly, debug.get(), options.optimized && options.debug_sources.empty());
                        continue;
                    }
                    if (debug) debug->begin_function(function, id, parameters, graph);
                    function_emitter(function, compilation, body, globals, assembly, debug.get()).emit(graph, parameters, options.relations.empty() ? nullptr : &options.relations[index]);
                    mark_mutex_operations(function, declaration->contracts);
                }
            }
            if (debug) debug->finalize();
            if (options.preserve_sections) {
                // KEEP and ENTRY are resolved by LLD. Preserve sectioned definitions
                // through IR optimization without marking their sections SHF_GNU_RETAIN.
                llvm::SmallVector<llvm::GlobalValue*, 16> placed;
                for (auto& object : module.global_objects())
                    if (!object.isDeclaration() && object.hasSection() && !object.getName().starts_with("llvm."))
                        placed.push_back(&object);
                if (!placed.empty()) llvm::appendToCompilerUsed(module, placed);
            }
            if (options.progress) options.progress->emitted(index);
        }

        // Base<T> can also be instantiated directly or inherited by a sibling of T.
        // Only a direct call on a known subtype of T proves that "this as T" succeeds.
        void specialize_receiver_casts(llvm::Module& module, const compilation_context& compilation, bool optimized) {
            std::map<llvm::Function*, std::vector<std::pair<llvm::Instruction*, type_symbol>>> checks;
            std::vector<std::pair<llvm::CallInst*, type_symbol>> sites;
            for (auto& function : module) {
                for (auto& op : llvm::instructions(function)) {
                    if (!op.hasMetadataOtherThanDebugLoc()) continue;
                    if (auto* tag = op.getMetadata("jvav.receiver.cast")) {
                        const auto type = llvm::mdconst::extract<llvm::ConstantInt>(tag->getOperand(0))->getZExtValue();
                        checks[&function].emplace_back(&op, static_cast<type_symbol>(type));
                        op.setMetadata("jvav.receiver.cast", nullptr);
                    }
                    if (auto* tag = op.getMetadata("jvav.receiver.type")) {
                        const auto type = llvm::mdconst::extract<llvm::ConstantInt>(tag->getOperand(0))->getZExtValue();
                        sites.emplace_back(llvm::cast<llvm::CallInst>(&op), static_cast<type_symbol>(type));
                        op.setMetadata("jvav.receiver.type", nullptr);
                    }
                }
            }
            if (!optimized || checks.empty()) return;
            std::map<std::pair<llvm::Function*, type_symbol>, llvm::Function*> variants;
            const auto& types = compilation.declarations;
            for (const auto& [site, receiver] : sites) {
                auto* callee = site->getCalledFunction();
                const auto found = checks.find(callee);
                if (found == checks.end() || callee->isInterposable()) continue;
                // Share one body for all subclasses proving the same set of casts.
                auto proven = type_symbol::error;
                for (const auto& [check, target] : found->second)
                    if (types.derives(receiver, target) && !types.derives(proven, target)) proven = target;
                if (proven == type_symbol::error) continue;
                auto*& variant = variants[{ callee, proven }];
                if (!variant) {
                    llvm::ValueToValueMapTy mapping;
                    variant = llvm::CloneFunction(callee, mapping);
                    variant->setDLLStorageClass(llvm::GlobalValue::DefaultStorageClass);
                    variant->setLinkage(llvm::GlobalValue::InternalLinkage);
                    variant->setDSOLocal(true);
                    variant->setComdat(nullptr);
                    variant->setName(callee->getName() + ".receiver");
                    for (const auto& [check, target] : found->second) {
                        if (!types.derives(proven, target)) continue;
                        auto* predicate = llvm::cast<llvm::Instruction>(mapping.lookup(check));
                        predicate->replaceAllUsesWith(llvm::ConstantInt::getTrue(module.getContext()));
                        predicate->eraseFromParent();
                    }
                }
                site->setCalledFunction(variant);
            }
        }

        // File emission can be parallel. Match proof sites only after linking,
        // when calls and definitions belong to the same LLVM context.
        void specialize_field_guards(llvm::Module& module) {
#if LLVM_VERSION_MAJOR >= 23
            using conditional_branch = llvm::CondBrInst;
#else
            using conditional_branch = llvm::BranchInst;
#endif
            using key = std::pair<llvm::Function*, llvm::MDNode*>;
            std::map<key, conditional_branch*> guards;
            std::vector<std::pair<llvm::CallInst*, key>> sites;
            for (auto& function : module) {
                for (auto& op : llvm::instructions(function)) {
                    auto* tag = op.getMetadata("jvav.field.guard");
                    if (!tag) continue;
                    op.setMetadata("jvav.field.guard", nullptr);
                    if (auto* test = llvm::dyn_cast<conditional_branch>(&op)) guards[{ &function, tag }] = test;
                    if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op)) sites.emplace_back(call, key{ call->getCalledFunction(), tag });
                }
            }
            std::map<key, llvm::Function*> variants;
            for (auto& [site, id] : sites) {
                const auto found = guards.find(id);
                if (found == guards.end() || id.first->isInterposable()) continue;
                auto*& variant = variants[id];
                if (!variant) {
                    llvm::ValueToValueMapTy mapping;
                    variant = llvm::CloneFunction(id.first, mapping);
                    variant->setLinkage(llvm::GlobalValue::InternalLinkage);
                    variant->setDSOLocal(true);
                    variant->setComdat(nullptr);
                    variant->setName(id.first->getName() + ".bounded");
                    auto* branch = llvm::cast<conditional_branch>(mapping.lookup(found->second));
                    // The source induction proves both operands nonnegative
                    // and ordered, a stronger fact than just inequality.
                    if (auto* test = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition())) {
                        llvm::IRBuilder<> ir(branch);
                        ir.CreateAssumption(ir.CreateICmpULT(test->getOperand(0), test->getOperand(1)));
                    }
                    branch->setCondition(llvm::ConstantInt::getFalse(module.getContext()));
                    llvm::ConstantFoldTerminator(branch->getParent(), true);
                    llvm::removeUnreachableBlocks(*variant);
                }
                site->setCalledFunction(variant);
            }
        }

        // Source zero is the script. Start it after the imported libraries
        // (including the stdout buffer), exactly once even if main recurses.
        void emit_script_entry(llvm::Module& module, const compilation_context& compilation, bool cell) {
            const auto& language = compilation.files.front().syntax.language;
            auto* main = cell ? nullptr : module.getFunction("main");
            if (main) {
                if (main->isDeclaration() || !main->arg_empty() || main->isVarArg() ||
                    !(main->getReturnType()->isIntegerTy(32) || main->getReturnType()->isVoidTy()))
                    throw std::invalid_argument(language(msg::jvav_entry));
                main->setName(".jvav.script.main");
                main->setLinkage(llvm::GlobalValue::InternalLinkage);
            }

            auto& context = module.getContext();
            const auto name = cell ? "jvav_shell_execute" : "main";
            if (module.getNamedValue(name)) throw std::invalid_argument(language(msg::native_attr_conflict, name));
            auto* type = llvm::FunctionType::get(llvm::Type::getInt32Ty(context), false);
            auto* entry = llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage, name, module);
            if (cell && llvm::Triple(module.getTargetTriple()).isOSWindows())
                entry->setDLLStorageClass(llvm::GlobalValue::DLLExportStorageClass);
            llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "entry", entry));
            if (auto* init = module.getFunction(initializer_name(0))) {
                init->setLinkage(llvm::GlobalValue::InternalLinkage);
                ir.CreateCall(init);
            }
            if (main) {
                auto* result = ir.CreateCall(main);
                if (!result->getType()->isVoidTy()) {
                    ir.CreateRet(result);
                    return;
                }
            } else {
                // Without an application main there is no normal return site
                // for emit_main_cleanup to attach the stream flush to.
                for (const auto& file : compilation.files)
                    if (file.main_cleanup) ir.CreateCall(module.getFunction(compilation.runtime_name(*file.main_cleanup, 0)));
            }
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

        void emit_exception_exit(llvm::IRBuilder<>& ir, const compilation_context& compilation, const exception_set& exceptions, llvm::Value* slot, llvm::Value* result) {
            auto* entry = ir.GetInsertBlock()->getParent();
            auto& module = *entry->getParent();
            auto& context = module.getContext();
            const auto& language = compilation.files.front().syntax.language;
            auto* code = ir.CreateLoad(ir.getInt32Ty(), slot);
            auto* normal = llvm::BasicBlock::Create(context, "normal", entry);
            auto* unknown = llvm::BasicBlock::Create(context, "unknown", entry);
            const auto escaping = exceptions.upper_bound().expand(compilation);
            auto* dispatch = ir.CreateSwitch(debug_info::uncaught_code(ir, code), unknown, escaping.size() + 1);
            dispatch->addCase(ir.getInt32(0), normal);
            ir.SetInsertPoint(normal);
            if (!result || result->getType()->isVoidTy()) ir.CreateRet(ir.getInt32(0));
            else ir.CreateRet(result);

            auto* size = ir.getIntPtrTy(module.getDataLayout());
            auto report = module.getOrInsertFunction(native_abi::report_uncaught_exception, ir.getVoidTy(), ir.getPtrTy(), size);
            const llvm::Triple target(module.getTargetTriple());
            auto* detail = llvm::BasicBlock::Create(context, "error.detail", entry);
            auto fail = [&](llvm::BasicBlock* block, const std::string& name, std::string_view description = {}) {
                ir.SetInsertPoint(block);
                auto message = language(msg::uncaught_exception, name) + "\n";
                if (!description.empty()) message.append(description).push_back('\n');
                ir.CreateCall(report, { ir.CreateGlobalString(message), llvm::ConstantInt::get(size, message.size()) });
                ir.CreateBr(detail);
            };
            for (const auto value : escaping) {
                auto* block = llvm::BasicBlock::Create(context, "uncaught", entry);
                dispatch->addCase(ir.getInt32(exception_code(compilation, value)), block);
                fail(block, exception_name(compilation, value), exception_description(compilation, value));
            }
            fail(unknown, "?");
            ir.SetInsertPoint(detail);
            if ((target.isMacOSX() || target.isOSLinux() || target.isOSWindows()) && module.getNamedMetadata("jvav.system_error")) {
                auto* cause = ir.CreateExtractValue(ir.CreateLoad(status_type(context), slot), 1);
                const auto native = decode_cause(ir, compilation, target, code, cause);
                auto print = module.getOrInsertFunction(native_abi::report_system_error, ir.getVoidTy(), cause->getType(), ir.getInt32Ty());
                ir.CreateCall(print, {native.code, native.provider});
            }
            ir.CreateRet(ir.getInt32(1));
        }

        bool async_main(llvm::Module& module, const compilation_context& compilation) {
            const auto id = compilation.find_function("main");
            if (!id || !compilation.function_syntax(*id).asynchronous) return false;
            auto* body = module.getFunction("main");
            body->setName(".jvav.async.main");
            body->setLinkage(llvm::GlobalValue::InternalLinkage);
            const auto& signature = std::get<function_symbol>(compilation[*id].value);
            auto& context = module.getContext();
            auto* type = llvm::FunctionType::get(llvm::Type::getInt32Ty(context), false);
            auto* entry = llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage, "main", module);
            llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "entry", entry));
            auto* error = ir.CreateAlloca(status_type(context));
            auto* task = signature.is_noexcept() ? ir.CreateCall(body) : ir.CreateCall(body, {error});
            auto* ptr = ir.getPtrTy();
            if (compilation.allocation_error) {
                auto* failed = llvm::BasicBlock::Create(context, "allocation.failed", entry);
                auto* ready = llvm::BasicBlock::Create(context, "created", entry);
                ir.CreateCondBr(ir.CreateIsNull(task), failed, ready);
                ir.SetInsertPoint(failed);
                emit_exception_exit(ir, compilation, signature.exceptions, error, ir.getInt32(0));
                ir.SetInsertPoint(ready);
            }
            ir.CreateCall(module.getOrInsertFunction(native_abi::async_run, ir.getVoidTy(), ptr), {task});
            auto* slot = ir.CreateCall(module.getOrInsertFunction(native_abi::async_error, ptr, ptr), {task});
            ir.CreateStore(ir.CreateLoad(status_type(context), slot), error);
            llvm::Value* status = ir.getInt32(0);
            if (compilation.declarations.awaited_type(signature.return_type) == type_symbol::integer) {
                auto* result = ir.CreateCall(module.getOrInsertFunction(native_abi::payload, ptr, ptr), {task});
                status = ir.CreateLoad(ir.getInt32Ty(), result);
            }
            ir.CreateCall(module.getOrInsertFunction(native_abi::release, ir.getVoidTy(), ptr), {task});
            if (signature.is_noexcept()) ir.CreateRet(status);
            else emit_exception_exit(ir, compilation, signature.exceptions, error, status);
            return true;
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
            auto* slot = ir.CreateAlloca(status_type(context), nullptr, "exception");
            llvm::SmallVector<llvm::Value*, 3> arguments;
            for (auto& argument : entry->args()) arguments.push_back(&argument);
            arguments.push_back(slot);
            auto* result = ir.CreateCall(body, arguments);
            emit_exception_exit(ir, compilation, signature.exceptions, slot, result);
        }

        void emit_test_entry(llvm::Module& module, const compilation_context& compilation, std::span<const symbol_id> tests) {
            auto& context = module.getContext();
            const auto& language = compilation.files.front().syntax.language;
            llvm::Function* select = nullptr;
            for (const auto& [name, id] : compilation.functions) {
                if (detail::operation(compilation, id, "entry_hook") != "select_test") continue;
                select = module.getFunction(compilation.runtime_name(id, 0));
                break;
            }
            if (!select || select->isDeclaration() || !select->arg_empty() || !select->getReturnType()->isIntegerTy(32))
                throw std::invalid_argument(language(msg::test_runner));

            // Existing calls to the application's main retain their original destination.
            if (auto* body = module.getFunction("main")) {
                body->setName(".jvav.application.main");
                if (!body->isDeclaration()) body->setLinkage(llvm::GlobalValue::InternalLinkage);
                if (auto* debug = body->getSubprogram())
                    debug->replaceLinkageName(llvm::MDString::get(context, body->getName()));
            }
            auto* entry = llvm::Function::Create(select->getFunctionType(), llvm::GlobalValue::ExternalLinkage, "main", module);
            llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "entry", entry));
            auto* slot = ir.CreateAlloca(status_type(context), nullptr, "exception");
            ir.CreateStore(empty_status(context), slot);
            auto* invalid = llvm::BasicBlock::Create(context, "invalid", entry);
            auto* done = llvm::BasicBlock::Create(context, "done", entry);
            auto* dispatch = ir.CreateSwitch(ir.CreateCall(select), invalid, tests.size());
            ir.SetInsertPoint(invalid);
            ir.CreateRet(ir.getInt32(2));

            exception_set exceptions;
            for (std::size_t index = 0; index < tests.size(); ++index) {
                const auto id = tests[index];
                auto* body = module.getFunction(compilation.runtime_name(id, 0));
                const auto& signature = std::get<function_symbol>(compilation[id].value);
                if (!body || body->isDeclaration() || body->arg_size() != (signature.is_noexcept() ? 0u : 1u))
                    throw source_error(id.file_index, compilation[id].name_span, language(msg::test_signature));
                if (compilation.function_syntax(id).contracts.file_private) body->setLinkage(llvm::GlobalValue::InternalLinkage);
                auto* block = llvm::BasicBlock::Create(context, "test", entry);
                dispatch->addCase(ir.getInt32(index), block);
                ir.SetInsertPoint(block);
                if (signature.is_noexcept()) ir.CreateCall(body);
                else {
                    ir.CreateCall(body, {slot});
                    exceptions.fixed.unite(signature.exceptions.upper_bound());
                }
                ir.CreateBr(done);
            }
            ir.SetInsertPoint(done);
            if (exceptions.empty()) ir.CreateRet(ir.getInt32(0));
            else emit_exception_exit(ir, compilation, exceptions, slot, nullptr);
        }

        // Add the process ABI outside the exception and script wrappers. Calls to
        // the original Jvav main (including recursion) keep their source ABI.
        void emit_argument_entry(llvm::Module& module, const compilation_context& compilation) {
            for (const auto& file : compilation.files) {
                if (!file.main_arguments) continue;
                auto* capture = module.getFunction(compilation.runtime_name(*file.main_arguments, 0));
                capture->setLinkage(llvm::GlobalValue::InternalLinkage);
                auto* main = module.getFunction("main");
                if (!main || main->isDeclaration()) return;
                auto& context = module.getContext();
                auto* type = llvm::FunctionType::get(llvm::Type::getInt32Ty(context), capture->getFunctionType()->params(), false);
                if (main->isVarArg() || (!main->arg_empty() && main->getFunctionType()->params() != type->params()) ||
                    !(main->getReturnType()->isIntegerTy(32) || main->getReturnType()->isVoidTy()))
                    throw std::invalid_argument(file.syntax.language(msg::posix_entry));
                main->setName(".jvav.command_line.main");
                main->setLinkage(llvm::GlobalValue::InternalLinkage);
                auto* entry = llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage, "main", module);
                llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "entry", entry));
                llvm::SmallVector<llvm::Value*, 2> args{entry->getArg(0), entry->getArg(1)};
                ir.CreateCall(capture, args);
                if (main->arg_empty()) args.clear();
                llvm::Value* status = ir.CreateCall(main, args);
                ir.CreateRet(status->getType()->isVoidTy() ? ir.getInt32(0) : status);
                return;
            }
        }

        void expand_calls(llvm::Module& module, const compilation_context& compilation, const module_options& options) {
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
                    auto* callee = call.getCalledFunction();
                    const auto id = available.at(callee);
                    // InlineFunction erases the call on success.
                    const auto site = call.getDebugLoc();
                    llvm::InlineFunctionInfo info;
                    if (llvm::InlineFunction(call, info).isSuccess()) {
                        if (options.report) record_optimization(*options.report, site, llvm_debug_change::inlined);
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
                    // Linking can discard an unused private inline definition.
                    // Recreating it here would leave an invalid internal declaration.
                    auto* function = module.getFunction(compilation.runtime_name(id, instance));
                    if (!function || function->isDeclaration()) continue;
                    expand(*function);
                    if (!function->hasFnAttribute(llvm::Attribute::Naked)) available.emplace(function, id);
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
                if (target.isOSBinFormatMachO()) {
                    llvm::SmallVector<llvm::Metadata*, 2> arguments;
                    for (const auto& arg : macho_linker_arguments(library))
                        arguments.push_back(llvm::MDString::get(context, arg));
                    options->addOperand(llvm::MDNode::get(context, arguments));
                    continue;
                }
                const auto option = target.isOSBinFormatCOFF() ? coff_library_option(library) : library;
                options->addOperand(llvm::MDNode::get(context, llvm::MDString::get(context, option)));
            }
        }

        void emit_startup(llvm::Module& module, std::size_t file_count, bool script) {
            // A single constructor makes top-level effects follow input order.
            std::vector<llvm::Function*> initializers;
            for (std::size_t i = script ? 1 : 0; i < file_count; ++i) {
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
            const bool driver = module.getModuleFlag("jvav.driver") != nullptr;
            auto generate = [&](std::size_t index) {
                llvm::LLVMContext context;
                llvm::Module part("jvav." + std::to_string(index), context);
                part.setTargetTriple(triple);
                part.setDataLayout(layout);
                if (driver) part.addModuleFlag(llvm::Module::Error, "jvav.driver", 1);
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
        // Editors request just one mode so ordinary line breakpoints do not
        // also hit hooks for other modes. Standalone LLDB can choose at launch.
        if (!options.optimized && !options.debug_sources.empty()) {
            const auto* request = std::getenv("MAMBA_DEBUG_EXCEPTIONS");
            const std::string_view mode = request ? request : "";
            if (mode == "uncaught") options.exceptions = exception_breakpoints::uncaught;
            else if (mode == "caught") options.exceptions = exception_breakpoints::caught;
            else if (mode == "all") options.exceptions = exception_breakpoints::all;
            else if (mode == "runtime") options.exceptions = exception_breakpoints::runtime;
            else if (mode != "none") options.exceptions = exception_breakpoints::selectable;
        }
        std::vector<detail::field_relations> relations;
        if (options.optimized && options.debug_sources.empty()) {
            relations = detail::infer_field_relations(compilation);
            options.relations = relations;
        }
        if (compilation.files.size() == 1) {
            emit_file(module, compilation, assembly, 0, options);
        } else if (!compilation.files.empty()) {
            emit_files_in_parallel(module, compilation, assembly, options);
        }
        if (options.optimized && options.debug_sources.empty()) {
            fold_ready_results(module, compilation);
            fold_local_coroutines(module);
        }
        // Compiler-generated calls, including private template instances,
        // can cross file boundaries. Internalize them after linking.
        for (const auto& [name, id] : compilation.functions) {
            const auto& contracts = compilation.function_syntax(id).contracts;
            if (!contracts.batch && !std::get<function_symbol>(compilation[id].value).default_inputs &&
                !(contracts.file_private && (compilation.closure_layouts || compilation.files[id.file_index].address_arguments.contains(id.index) || compilation.files[id.file_index].function_arguments.contains(id.index)))) continue;
            for (const auto instance : compilation.runtime_instances(id))
                declare_function(module, compilation, id, instance).setLinkage(llvm::GlobalValue::InternalLinkage);
        }
        for (auto& function : module)
            if (function.hasFnAttribute("jvav.fault_out") && !function.isDeclaration()) function.setLinkage(llvm::GlobalValue::InternalLinkage);
        if (options.tests) emit_test_entry(module, compilation, *options.tests);
        const bool async_entry = !options.tests && async_main(module, compilation);
        emit_main_cleanup(module, compilation);
        if (compilation.has_dynamic_imports) emit_dynamic_imports(module, compilation, options.runtime_libraries);
        // A wrapper may promise that its sole external query observes
        // ambient state. Do not extend that promise to a replacement body
        // supplied at link time, or to another call added to the wrapper.
        for (auto& query : module) {
            if (!query.hasFnAttribute("jvav.readonly_query")) continue;
            query.removeFnAttr("jvav.readonly_query");
            if (!query.arg_empty()) continue;
            llvm::CallInst* observed = nullptr;
            for (auto& instruction : llvm::instructions(query)) {
                auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
                if (!call || call->getIntrinsicID() != llvm::Intrinsic::not_intrinsic) continue;
                auto* target = call->getCalledFunction();
                if (observed || !target || !target->isDeclaration() || !call->arg_empty() || call->hasOperandBundles()) {
                    observed = nullptr;
                    break;
                }
                observed = llvm::dyn_cast<llvm::CallInst>(call);
                if (!observed) break;
            }
            if (!observed) continue;
            observed->setOnlyReadsMemory();
            observed->setDoesNotThrow();
            observed->addFnAttr(llvm::Attribute::WillReturn);
        }
        specialize_receiver_casts(module, compilation, options.optimized);
        // Match the resolved scalar operations before inlining erases their identity.
        if (options.specialize_loops) specialize_counted_loops(module, compilation, options.report);
        if (!relations.empty()) specialize_field_guards(module);
        if (options.optimized) defer_text_materialization(module);
        expand_calls(module, compilation, options);
        if (options.optimized) forward_result_storage(module);
        lower_record_abi(module, compilation);
        if (!options.tests && !async_entry) emit_main_wrapper(module, compilation);
        if (!options.optimized && !options.debug_sources.empty()) debug_info::link_exception_sites(module);
        if (options.script || options.shell_globals) emit_script_entry(module, compilation, options.shell_globals != nullptr);
        emit_argument_entry(module, compilation);
        emit_native_libraries(module, compilation.native_libraries);
        if (options.crash_dump) emit_crash_dump(module, compilation.files.at(0).syntax.language);
        emit_startup(module, compilation.files.size(), options.script || options.shell_globals);
        if (!compilation.files.empty()) publish_exports(module, compilation.files.front().syntax.language);
    }
} // namespace mamba::codegen
