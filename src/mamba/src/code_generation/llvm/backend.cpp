#include <code_generation/llvm.h>
#include <messages.h>

#include <code_generation/llvm/assembly.h>
#include <code_generation/llvm/constant_time.h>
#include <code_generation/llvm/emitter.h>
#include <code_generation/llvm/lock_retention.h>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/IR/DiagnosticPrinter.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Passes/StandardInstrumentations.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Host.h>

#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace mamba::codegen {
    namespace {
        bool initialize_targets() {
            // Static distributions may contain only the host backend.
            const bool native = !llvm::InitializeNativeTarget() && !llvm::InitializeNativeTargetAsmPrinter() && !llvm::InitializeNativeTargetAsmParser();
#ifdef MAMBA_LLVM_AARCH64
            LLVMInitializeAArch64TargetInfo();
            LLVMInitializeAArch64Target();
            LLVMInitializeAArch64TargetMC();
            LLVMInitializeAArch64AsmPrinter();
            LLVMInitializeAArch64AsmParser();
#endif
#ifdef MAMBA_LLVM_X86
            LLVMInitializeX86TargetInfo();
            LLVMInitializeX86Target();
            LLVMInitializeX86TargetMC();
            LLVMInitializeX86AsmPrinter();
            LLVMInitializeX86AsmParser();
#endif
            return native;
        }

        llvm::Triple target_triple(std::string_view name, const language_pack& language) {
            llvm::Triple triple(llvm::sys::getDefaultTargetTriple());
            if (name.empty()) return triple;
            const bool arm = name.starts_with("aarch64");
            if (!arm && !name.starts_with("x86_64")) throw std::invalid_argument(language(msg::llvm_target, name));
            const auto platform = name.substr(arm ? 7 : 6);
            if (platform.empty()) {
                triple.setArch(arm ? llvm::Triple::aarch64 : llvm::Triple::x86_64);
                return triple;
            }
            if (platform == "_darwin") return llvm::Triple(arm ? "arm64-apple-macosx11.0" : "x86_64-apple-macosx11.0");
            if (platform == "_linux") return llvm::Triple(arm ? "aarch64-unknown-linux-gnu" : "x86_64-unknown-linux-gnu");
            if (platform == "_windows") return llvm::Triple(arm ? "aarch64-pc-windows-msvc" : "x86_64-pc-windows-msvc");
            throw std::invalid_argument(language(msg::llvm_target, name));
        }

        struct optimization_settings {
            llvm::OptimizationLevel ir;
            llvm::CodeGenOptLevel codegen;
        };

        optimization_settings settings_for(llvm_optimization level) {
            using ir = llvm::OptimizationLevel;
            using machine = llvm::CodeGenOptLevel;
            switch (level) {
                case llvm_optimization::unspecified: return { ir::O0, machine::Default };
                case llvm_optimization::O0: return { ir::O0, machine::None };
                case llvm_optimization::O1: return { ir::O1, machine::Less };
                case llvm_optimization::O2: return { ir::O2, machine::Default };
                case llvm_optimization::O3: return { ir::O3, machine::Aggressive };
#if LLVM_VERSION_MAJOR >= 23
                // LLVM 23 expresses the size preference through function attributes.
                case llvm_optimization::Os:
                case llvm_optimization::Oz: return { ir::O2, machine::Default };
#else
                case llvm_optimization::Os: return { ir::Os, machine::Default };
                case llvm_optimization::Oz: return { ir::Oz, machine::Default };
#endif
            }
            throw std::invalid_argument("invalid LLVM optimization level");
        }

        std::unique_ptr<llvm::TargetMachine> native_target(std::string_view name, std::span<const std::string_view> features,
            llvm::CodeGenOptLevel level, const language_pack& language) {
            static const bool native = initialize_targets();
            if (!native && name.empty()) throw std::runtime_error(language(msg::llvm_unavailable));
            auto triple = target_triple(name, language);
            std::string error;
            const auto* target = llvm::TargetRegistry::lookupTarget("", triple, error);
            if (!target) throw std::runtime_error(error);
            const auto flags = target_features(*target, triple, features, language);

#if LLVM_VERSION_MAJOR >= 21
            const auto& architecture = triple;
#else
            const auto& architecture = triple.str();
#endif
            auto* machine = target->createTargetMachine(architecture, "generic", flags, llvm::TargetOptions{},
                llvm::Reloc::PIC_, std::nullopt, level);
            if (!machine) throw std::runtime_error(language(msg::target_machine));
            return std::unique_ptr<llvm::TargetMachine>(machine);
        }

        void verify_module(const llvm::Module& module, const language_pack& language) {
            std::string details;
            llvm::raw_string_ostream diagnostics(details);
            if (llvm::verifyModule(module, &diagnostics))
                throw std::runtime_error(std::string(language(msg::invalid_module)) + '\n' + details);
            check_constant_time_ir(module, language);
        }

        using literal_map = llvm::DenseMap<llvm::StringRef, llvm::GlobalVariable*>;

        llvm::ConstantInt* stored_byte(llvm::StoreInst* store) {
            if (!store || !store->isSimple()) return nullptr;
            auto* value = llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
            return value && value->getType()->isIntegerTy(8) ? value : nullptr;
        }

        // After unrolling, a literal copy can be a sequence of constant byte
        // stores. Only their address calculations may intervene.
        void fold_literal_copies(llvm::BasicBlock& block, const literal_map& literals) {
            for (auto it = block.begin(); it != block.end();) {
                auto* first = llvm::dyn_cast<llvm::StoreInst>(&*it++);
                auto* byte = stored_byte(first);
                if (!byte) continue;

                auto* dst = first->getPointerOperand();
                llvm::SmallString<16> bytes;
                bytes.push_back(static_cast<char>(byte->getZExtValue()));
                llvm::SmallVector<llvm::StoreInst*, 16> stores{first};
                while (stores.size() < 16 && it != block.end()) {
                    auto* address = llvm::dyn_cast<llvm::GetElementPtrInst>(&*it);
                    if (!address || address->getPointerOperand() != dst || !address->getSourceElementType()->isIntegerTy(8)
                        || address->getNumIndices() != 1) break;
                    auto* offset = llvm::dyn_cast<llvm::ConstantInt>(address->getOperand(1));
                    if (!offset || offset->isNegative() || !offset->equalsInt(bytes.size())) break;
                    auto* store = llvm::dyn_cast<llvm::StoreInst>(address->getNextNode());
                    auto* value = stored_byte(store);
                    if (!value || store->getPointerOperand() != address) break;
                    bytes.push_back(static_cast<char>(value->getZExtValue()));
                    stores.push_back(store);
                    it = std::next(store->getIterator());
                }
                auto* src = literals.lookup(bytes.str());
                if (!src) continue;

                // The source is immutable. Inline memcpy lets the target choose
                // overlapping tail stores without requiring a runtime symbol.
                llvm::IRBuilder<> builder(first);
                builder.CreateMemCpyInline(dst, first->getAlign(), src, llvm::Align(1), builder.getInt64(bytes.size()));
                for (auto* store : stores) {
                    auto* ptr = store->getPointerOperand();
                    store->eraseFromParent();
                    if (ptr != dst && ptr->use_empty()) llvm::cast<llvm::Instruction>(ptr)->eraseFromParent();
                }
            }
        }

        void fold_literal_copies(llvm::Module& module) {
            // Reuse existing constants only. A partial second 64-bit word can
            // be copied with a pair of loads and stores entirely inside the range.
            literal_map literals;
            for (auto& global : module.globals()) {
                if (!global.isConstant() || !global.hasPrivateLinkage() || !global.hasInitializer()
                    || global.isThreadLocal() || global.getAddressSpace() != 0) continue;
                auto* data = llvm::dyn_cast<llvm::ConstantDataArray>(global.getInitializer());
                if (!data || !data->isString()) continue;
                auto bytes = data->getAsString();
                if (!bytes.empty() && bytes.back() == '\0') bytes = bytes.drop_back();
                if (bytes.size() > 8 && bytes.size() < 16) literals.try_emplace(bytes, &global);
            }
            if (literals.empty()) return;
            for (auto& function : module) {
                if (function.hasFnAttribute(llvm::Attribute::OptimizeNone) || function.hasFnAttribute("jvav.crypto_primitive")) continue;
                for (auto& block : function) fold_literal_copies(block, literals);
            }
        }

        void prepare_module(llvm::Module& module, llvm::TargetMachine& target, llvm::OptimizationLevel level,
            llvm_optimization optimization) {
            if (optimization == llvm_optimization::Os || optimization == llvm_optimization::Oz) {
                for (auto& function : module) {
                    if (function.isDeclaration() || function.hasFnAttribute(llvm::Attribute::OptimizeNone)) continue;
                    function.addFnAttr(llvm::Attribute::OptimizeForSize);
                    if (optimization == llvm_optimization::Oz) function.addFnAttr(llvm::Attribute::MinSize);
                }
            }

            // The new pass manager relies on this callback to honor optnone
            // on constant_time functions, even in optimized modules.
            llvm::PassInstrumentationCallbacks callbacks;
            llvm::OptNoneInstrumentation opt_none(false);
            opt_none.registerCallbacks(callbacks);

            // Proxies in the outer managers refer to the inner managers.
            llvm::LoopAnalysisManager loops;
            llvm::FunctionAnalysisManager functions;
            llvm::CGSCCAnalysisManager call_graph;
            llvm::ModuleAnalysisManager modules;
            llvm::PassBuilder builder(&target, llvm::PipelineTuningOptions{}, std::nullopt, &callbacks);
            // Jvav allows user-defined functions with C library names. Their
            // spelling alone cannot establish the C library's semantics.
            functions.registerPass([&] {
                llvm::TargetLibraryInfoImpl library(target.getTargetTriple());
                library.disableAllFunctions();
                return llvm::TargetLibraryAnalysis(std::move(library));
            });
            builder.registerModuleAnalyses(modules);
            builder.registerCGSCCAnalyses(call_graph);
            builder.registerFunctionAnalyses(functions);
            builder.registerLoopAnalyses(loops);
            builder.crossRegisterProxies(loops, functions, call_graph, modules);
            if (level == llvm::OptimizationLevel::O0) {
                canonicalize_lock_operations(module, functions);
            } else {
                auto pipeline = builder.buildPerModuleDefaultPipeline(level);
                pipeline.run(module, modules);
            }

            // The language permits lock retention at every optimization level.
            retain_adjacent_locks(module);
            if (optimization == llvm_optimization::O3 && target.getTargetTriple().isAArch64())
                fold_literal_copies(module);
        }

        // LLVM reports integrated-assembler failures through the context.
        // Retain the first error and stop before publishing any output bytes.
        struct emission_errors final : llvm::DiagnosticHandler {
            std::uint64_t cookie = 0;
            std::string message;

            bool handleDiagnostics(const llvm::DiagnosticInfo& diagnostic) override {
                if (diagnostic.getSeverity() != llvm::DS_Error) return false;
                if (!message.empty()) return true;
                if (const auto* source = llvm::dyn_cast<llvm::DiagnosticInfoSrcMgr>(&diagnostic)) {
                    cookie = source->getLocCookie();
                    message = source->getSMDiag().getMessage().str();
                } else if (const auto* code = llvm::dyn_cast<llvm::DiagnosticInfoInlineAsm>(&diagnostic)) {
                    cookie = code->getLocCookie();
                    message = code->getMsgStr().str();
                } else {
                    llvm::raw_string_ostream text(message);
                    llvm::DiagnosticPrinterRawOStream printer(text);
                    diagnostic.print(printer);
                }
                return true;
            }
        };

        void emit_object(llvm::Module& module, llvm::TargetMachine& target, llvm::SmallVectorImpl<char>& bytes, const native_assembly& assembly, const language_pack& language) {
            auto handler = std::make_unique<emission_errors>();
            const auto& errors = *handler;
            module.getContext().setDiagnosticHandler(std::move(handler));
            llvm::raw_svector_ostream buffer(bytes);
            run_object_passes(module, target, buffer, language);
            if (errors.message.empty()) return;
            if (const auto* location = assembly.locate(errors.cookie)) {
                throw source_error(location->file_index, location->span, language(msg::llvm_assembly, errors.message));
            }
            throw std::runtime_error(errors.message);
        }
    } // namespace
} // namespace mamba::codegen

namespace mamba {
    void emit_llvm(const compilation_context& compilation, llvm_output format, std::string_view output, std::string_view target_name, std::span<const std::string_view> cpu_features) {
        emit_llvm(compilation, format, output, target_name, cpu_features, llvm_optimization::unspecified);
    }

    void emit_llvm(const compilation_context& compilation, llvm_output format, std::string_view output,
        std::string_view target_name, std::span<const std::string_view> cpu_features, llvm_optimization optimization) {
        compilation.require_portable_calls();
        for (const auto& file : compilation.files) {
            for (const auto& diagnostic : diagnostics_for(file)) {
                if (diagnostic.severity == diagnostic_severity::error) {
                    throw std::invalid_argument(file.syntax.language(msg::frontend_errors));
                }
            }
        }

        const auto language = compilation.files.empty() ? language_pack{} : compilation.files.front().syntax.language;
        const auto settings = codegen::settings_for(optimization);
        auto target = codegen::native_target(target_name, cpu_features, settings.codegen, language);
        llvm::LLVMContext context;
        llvm::Module module("jvav", context);
#if LLVM_VERSION_MAJOR >= 21
        module.setTargetTriple(target->getTargetTriple());
#else
        module.setTargetTriple(target->getTargetTriple().str());
#endif
        module.setDataLayout(target->createDataLayout());
        const auto& layout = module.getDataLayout();
        if (layout.getPointerSizeInBits() != integer_width(usize_type) ||
            layout.getPointerABIAlignment(0).value() != alignof(void*) ||
            layout.getABITypeAlign(llvm::Type::getDoubleTy(context)).value() != alignof(double) ||
            layout.getABITypeAlign(llvm::Type::getInt64Ty(context)).value() != alignof(std::uint64_t)) {
            compilation.require_portable_storage();
        }
        const codegen::native_assembly assembly(compilation, *target, cpu_features);
        codegen::emit_module(module, compilation, assembly);

        codegen::verify_module(module, language);
        codegen::prepare_module(module, *target, settings.ir, optimization);
        codegen::verify_module(module, language);

        llvm::SmallVector<char, 0> bytes;
        if (format == llvm_output::object) codegen::emit_object(module, *target, bytes, assembly, language);
        auto error = llvm::writeToOutput(llvm::StringRef(output), [&](llvm::raw_ostream& stream) -> llvm::Error {
            if (format == llvm_output::object) stream.write(bytes.data(), bytes.size());
            else module.print(stream, nullptr);
            return llvm::Error::success();
        });
        if (error) throw std::runtime_error(llvm::toString(std::move(error)));
    }
} // namespace mamba
