#include "exception_abi.h"
#include <code_analysis/binding/exceptions.h>
#include <code_generation/llvm/emitter.h>
#include <messages.h>

#include <llvm/IR/CFG.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/Metadata.h>
#include <llvm/TargetParser/Triple.h>

#include <algorithm>
#include <stdexcept>
#include <type_traits>

namespace mamba::codegen {
    namespace {
        using builder = llvm::IRBuilder<>;
        using linkage = llvm::GlobalValue;

        llvm::Function* resolver(llvm::Module& module, const std::string& name) {
            if (auto* existing = module.getFunction(name)) return existing;
            auto& context = module.getContext();
            auto* type = llvm::FunctionType::get(llvm::PointerType::getUnqual(context), false);
            return llvm::Function::Create(type, linkage::ExternalLinkage, name, module);
        }

        // A null cell is cold. Its own address denotes a cached miss. Publish
        // only after returning from the loader, which can reenter application code.
        template<class Lookup, class Discard>
        void cache_lookup(llvm::Function& function, Lookup lookup, Discard discard) {
            auto& module = *function.getParent();
            auto& context = module.getContext();
            auto block = [&](auto name) { return llvm::BasicBlock::Create(context, name, &function); };
            builder ir(block("entry"));
            auto* cold = block("resolve");
            auto* done = block("cached");
            auto* ptr = ir.getPtrTy();
            auto* null = llvm::ConstantPointerNull::get(ptr);
            auto* cell = new llvm::GlobalVariable(module, ptr, false, linkage::InternalLinkage, null, function.getName() + ".cache");
            const auto alignment = module.getDataLayout().getPointerABIAlignment(0);
            cell->setAlignment(alignment);
            auto* cached = ir.CreateAlignedLoad(ptr, cell, alignment);
            cached->setAtomic(llvm::AtomicOrdering::Acquire);
            ir.CreateCondBr(ir.CreateIsNull(cached), cold, done);

            ir.SetInsertPoint(cold);
            auto* value = lookup(ir);
            auto* candidate = ir.CreateSelect(ir.CreateIsNull(value), cell, value);
            auto* publish = ir.CreateAtomicCmpXchg(cell, null, candidate, alignment,
                llvm::AtomicOrdering::AcquireRelease, llvm::AtomicOrdering::Acquire);
            auto* won = ir.CreateExtractValue(publish, 1);
            auto* result = ir.CreateSelect(won, candidate, ir.CreateExtractValue(publish, 0));
            if constexpr (!std::is_same_v<Discard, std::nullptr_t>) {
                auto* release = block("discard.duplicate");
                ir.CreateCondBr(ir.CreateAnd(ir.CreateNot(won), ir.CreateIsNotNull(value)), release, done);
                ir.SetInsertPoint(release);
                discard(ir, value);
                ir.CreateBr(done);
            } else {
                ir.CreateBr(done);
            }

            ir.SetInsertPoint(done);
            auto* selected = ir.CreatePHI(ptr, 3);
            for (auto* predecessor : llvm::predecessors(done))
                selected->addIncoming(predecessor == &function.getEntryBlock() ? static_cast<llvm::Value*>(cached) : result, predecessor);
            ir.CreateRet(ir.CreateSelect(ir.CreateICmpEQ(selected, cell), null, selected));
            function.setLinkage(linkage::InternalLinkage);
        }

        llvm::Function* library_resolver(llvm::Module& module, const llvm::Triple& target, const std::string& name) {
            auto* function = resolver(module, ".jvav.library." + name);
            if (!function->empty()) return function;
            const bool windows = target.isOSWindows();
            const bool kernel = windows && llvm::StringRef(name).equals_insensitive("kernel32.dll");
            auto open = [&](builder& ir) -> llvm::Value* {
                auto* ptr = ir.getPtrTy();
                if (windows) {
                    // Library filenames are ASCII. Keep the UTF-16 terminator
                    // in the same constant, including its high byte.
                    std::string wide;
                    for (char c : name) {
                        wide.push_back(c);
                        wide.push_back(0);
                    }
                    wide.push_back(0);
                    auto* path = ir.CreateGlobalString(wide, ".library");
                    path->setAlignment(llvm::Align(2));
                    if (kernel) {
                        // Already resident, including on Windows 7 without KB2533623.
                        auto* word = ir.getIntPtrTy(module.getDataLayout());
                        auto get = module.getOrInsertFunction("GetModuleHandleW", word, ptr);
                        return ir.CreateIntToPtr(ir.CreateCall(get, { path }), ptr);
                    }
                    auto load = module.getOrInsertFunction("LoadLibraryExW", ptr, ptr, ptr, ir.getInt32Ty());
                    // LOAD_LIBRARY_SEARCH_DEFAULT_DIRS excludes the working directory.
                    return ir.CreateCall(load, { path, llvm::ConstantPointerNull::get(ptr), ir.getInt32(0x1000) });
                }
                auto load = module.getOrInsertFunction("dlopen", ptr, ptr, ir.getInt32Ty());
                const auto flags = target.isOSDarwin() ? 6 : 2; // RTLD_NOW | RTLD_LOCAL
                return ir.CreateCall(load, { ir.CreateGlobalString(name, ".library"), ir.getInt32(flags) });
            };
            if (kernel) cache_lookup(*function, open, nullptr);
            else cache_lookup(*function, open, [&](builder& ir, llvm::Value* handle) {
                auto close = module.getOrInsertFunction(windows ? "FreeLibrary" : "dlclose", ir.getInt32Ty(), ir.getPtrTy());
                ir.CreateCall(close, { handle });
            });
            return function;
        }

        void define_resolver(llvm::Function& function, const llvm::Triple& target, const std::string& library, std::string_view symbol) {
            auto& module = *function.getParent();
            auto* load = library_resolver(module, target, library);
            cache_lookup(function, [&](builder& ir) -> llvm::Value* {
                auto* handle = ir.CreateCall(load);
                auto* lookup = llvm::BasicBlock::Create(module.getContext(), "lookup", &function);
                auto* missing = llvm::BasicBlock::Create(module.getContext(), "no.library", &function);
                ir.CreateCondBr(ir.CreateIsNull(handle), missing, lookup);
                ir.SetInsertPoint(missing);
                ir.CreateRet(llvm::ConstantPointerNull::get(ir.getPtrTy()));
                ir.SetInsertPoint(lookup);
                auto* name = ir.CreateGlobalString(llvm::StringRef(symbol), ".symbol");
                if (target.isOSWindows()) {
                    auto* word = ir.getIntPtrTy(module.getDataLayout());
                    auto get = module.getOrInsertFunction("GetProcAddress", ir.getPtrTy(), word, ir.getPtrTy());
                    return ir.CreateCall(get, { ir.CreatePtrToInt(handle, word), name });
                }
                auto get = module.getOrInsertFunction("dlsym", ir.getPtrTy(), ir.getPtrTy(), ir.getPtrTy());
                return ir.CreateCall(get, { handle, name });
            }, nullptr);
        }

        // The original entry, if present, contains just the Jvav fallback.
        // Keep the exception status argument on this side of the foreign ABI.
        void emit_dispatch(llvm::Function& function, llvm::Function* resolve, const compilation_context& compilation, symbol_id id) {
            auto& context = function.getContext();
            const auto& signature = std::get<function_symbol>(compilation[id].value);
            auto* fallback = function.empty() ? nullptr : &function.getEntryBlock();
            auto* entry = llvm::BasicBlock::Create(context, "dispatch", &function, fallback);
            auto* found = llvm::BasicBlock::Create(context, "native", &function, fallback);
            builder ir(entry);
            if (auto* scope = function.getSubprogram())
                ir.SetCurrentDebugLocation(llvm::DILocation::get(context, scope->getLine(), 0, scope));
            auto* address = ir.CreateCall(resolve);
            if (!fallback) {
                fallback = llvm::BasicBlock::Create(context, "missing", &function);
                builder fail(fallback);
                fail.CreateStore(make_status(fail, fail.getInt32(import_failure_code)), function.getArg(signature.parameters.size()));
                if (function.getReturnType()->isVoidTy()) fail.CreateRetVoid();
                else fail.CreateRet(llvm::Constant::getNullValue(function.getReturnType()));
            }
            ir.CreateCondBr(ir.CreateIsNull(address), fallback, found);
            ir.SetInsertPoint(found);
            if (!signature.is_noexcept()) ir.CreateStore(empty_status(context), function.getArg(signature.parameters.size()));
            function_signature native;
            const auto& declaration = compilation.function_syntax(id);
            native.abi = declaration.external()->abi;
            constexpr auto address_type = pointer_to(type_symbol::void_type);
            native.result = declaration.result_reference != borrow_kind::none ? address_type : signature.return_type;
            llvm::SmallVector<llvm::Value*> args;
            for (const auto param : signature.parameters) {
                const auto& parameter = std::get<parameter_symbol>(compilation[param].value);
                native.parameters.push_back(parameter.reference ? address_type : parameter.type);
                args.push_back(function.getArg(args.size()));
            }
            auto* type = llvm::FunctionType::get(function.getReturnType(), function.getFunctionType()->params().take_front(args.size()), false);
            auto* call = ir.CreateCall(type, address, args);
            apply_callback_abi(*call, native, compilation.declarations);
            if (type->getReturnType()->isVoidTy()) ir.CreateRetVoid();
            else ir.CreateRet(call);
            function.setLinkage(linkage::InternalLinkage);
        }
    }

    llvm::Function* import_resolver(llvm::Module& module, const compilation_context& compilation, symbol_id id) {
        const auto& spec = *compilation.function_syntax(id).external()->imported;
        return resolver(module, ".jvav.resolve." + spec.library + "!" + std::string(compilation.external_name(id)));
    }

    void emit_dynamic_imports(llvm::Module& module, const compilation_context& compilation, std::span<const std::string> runtime_libraries) {
        const llvm::Triple target(module.getTargetTriple());
        if (!target.isOSWindows() && !target.isOSLinux() && !target.isOSDarwin())
            throw std::invalid_argument(compilation.files.front().syntax.language(msg::dynamic_import_target));
        // Emit caches after the per-file IR has been linked. Every declaration
        // of a given library and symbol then shares the same resolution result.
        for (const auto& [name, id] : compilation.functions) {
            const auto* ext = compilation.function_syntax(id).external();
            if (!ext || !ext->dynamic()) continue;
            auto* resolve = import_resolver(module, compilation, id);
            auto& wrapper = declare_function(module, compilation, id, 0);
            if (ext->optional()) {
                // Optional calls use only the prototype's ABI. The resolver
                // supplies the callee and no link-time declaration is needed.
                if (wrapper.use_empty()) wrapper.eraseFromParent();
            } else emit_dispatch(wrapper, resolve, compilation, id);
            if (!resolve->empty()) continue;
            auto library = ext->imported->library;
            // Windows already searches the application directory. Restrict relative
            // loading on POSIX to the libraries staged for this particular build.
            if (!target.isOSWindows() && std::ranges::find(runtime_libraries, library) != runtime_libraries.end())
                library = (target.isOSDarwin() ? "@loader_path/" : "$ORIGIN/") + library;
            define_resolver(*resolve, target, library, compilation.external_name(id));
        }
        if (target.isOSLinux() || target.isOSWindows()) {
            auto& context = module.getContext();
            auto* metadata = module.getOrInsertNamedMetadata(target.isOSLinux() ? "llvm.dependent-libraries" : "llvm.linker.options");
            auto* name = llvm::MDString::get(context, target.isOSLinux() ? "dl" : "/DEFAULTLIB:kernel32.lib");
            metadata->addOperand(llvm::MDNode::get(context, name));
        }
    }
}
