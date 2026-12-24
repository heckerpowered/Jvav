#include <code_generation/llvm.h>
#include <code_analysis/flow/closures.h>
#include <code_analysis/standard_library.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>
#include <algorithm>
#include <messages.h>

#include <code_generation/llvm/assembly.h>
#include <code_generation/llvm/constant_time.h>
#include <code_generation/llvm/debug_info.h>
#include <code_generation/llvm/emitter.h>
#include <code_generation/llvm/escape.h>
#include <code_generation/llvm/lock_retention.h>
#include <code_generation/llvm/loop_specialization.h>
#include <code_generation/llvm/reference_elision.h>
#include "executable.h"
#include <llvm/Transforms/IPO/GlobalDCE.h>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/IR/DiagnosticPrinter.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/ValueHandle.h>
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
        // Build the implementation in a separate name scope. Only definitions
        // required by this program cross the module boundary, including calls
        // from generated retain/release operations and opaque I/O owners.
        void link_native_library(llvm::Module& module, const llvm::TargetMachine& target,
                                 std::span<const std::string_view> features, source_target platform,
                                 const language_pack& language, bool standalone_bytes) {
            const auto needed = [](const llvm::Function& fn) {
                const auto name = fn.getName();
                return fn.isDeclaration() && !fn.use_empty() &&
                    (name.starts_with("std.detail.native.") || name == "jvav_io_storage" || name == "jvav_crypto_storage" ||
                     name == "jvav_cpp_region" || name == "jvav_open_file_mapping" || name == "jvav_create_file" ||
                     name == "jvav_close_output_file" || name == "jvav_write_file");
            };
            const bool freestanding = platform == source_target::provider || platform == source_target::uefi || standalone_bytes;
            if (!freestanding && !std::ranges::any_of(module, needed)) return;

            static constexpr library_source native[] = {
#include <native.inc>
            };
            std::vector<library_source> files;
            std::vector<std::string_view> sources;
            auto append = [&](library_source file) {
                files.push_back(file);
                sources.push_back(file.text);
            };
            const bool manual_frames = llvm::any_of(module, [](const llvm::Function& fn) {
                return fn.getName().starts_with("std.detail.native.coroutine_");
            });
            for (const auto& file : native) {
                if (!manual_frames && std::string_view(file.path) == "stdlib/detail/coroutine.jvav") continue;
                if (std::string_view(file.path).starts_with("stdlib/detail/async") &&
                    !manual_frames && !module.getFunction("std.detail.native.async_create") && !module.getFunction("std.detail.native.async_sleep")) continue;
                // Only a throwing entry point needs the standard error stream.
                if (std::string_view(file.path) == "stdlib/detail/exception.jvav" &&
                    !module.getFunction("std.detail.native.report_uncaught_exception")) continue;
                if (source_enabled(file.text, platform) ||
                    (standalone_bytes && std::string_view(file.path) == "stdlib/detail/bytes.jvav")) append(file);
            }
            for (const auto& file : standard_library_for(sources, {}, platform)) append(file);
            const auto library = analyze_sources(sources, {}, language);
            for (std::size_t i = 0; i < files.size(); ++i) {
                for (const auto& error : diagnostics_for(library.files[i])) {
                    if (error.severity == diagnostic_severity::error)
                        throw std::runtime_error(std::string(files[i].path) + ": " + std::string(error.description));
                }
            }
            auto part = std::make_unique<llvm::Module>("jvav.native", module.getContext());
            part->setTargetTriple(module.getTargetTriple());
            part->setDataLayout(module.getDataLayout());
            const native_assembly assembly(library, target, features);
            emit_module(*part, library, assembly);

            // Code generation may introduce byte operations after IR linking.
            // Keep a weak definition for each unless the board supplies one.
            const auto byte_operation = [](llvm::StringRef name) {
                return name == "memcpy" || name == "memmove" || name == "memset" || name == "memcmp";
            };
            if (freestanding) {
                for (auto& fn : *part) {
                    if (!byte_operation(fn.getName())) continue;
                    auto callee = module.getOrInsertFunction(fn.getName(), fn.getFunctionType());
                    llvm::appendToCompilerUsed(module, { llvm::cast<llvm::GlobalValue>(callee.getCallee()) });
                }
            }

            // Reuse the program's heap, including an application-supplied
            // std.memory.resource, instead of creating a second allocator.
            for (auto& fn : *part) {
                if (fn.isDeclaration() || fn.hasLocalLinkage()) continue;
                auto* existing = module.getFunction(fn.getName());
                if (!existing) continue;
                if (existing->getFunctionType() != fn.getFunctionType())
                    throw std::runtime_error(language(msg::link_failed));
                if (!existing->isDeclaration()) fn.deleteBody();
            }
            if (llvm::Linker::linkModules(module, std::move(part), llvm::Linker::Flags::LinkOnlyNeeded,
                [&](llvm::Module& linked, const llvm::StringSet<>& names) {
                    for (auto& fn : linked)
                        if (!fn.isDeclaration() && names.contains(fn.getName()))
                            fn.setLinkage(freestanding && byte_operation(fn.getName())
                                ? llvm::GlobalValue::WeakAnyLinkage : llvm::GlobalValue::InternalLinkage);
                })) throw std::runtime_error(language(msg::link_failed));
            if (std::ranges::any_of(module, needed)) throw std::runtime_error(language(msg::link_failed));
        }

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
            if (!name.empty()) {
                const bool arm = name.starts_with("aarch64");
                if (!arm && !name.starts_with("x86_64")) throw std::invalid_argument(language(msg::llvm_target, name));
                const auto platform = name.substr(arm ? 7 : 6);
                if (platform.empty()) triple.setArch(arm ? llvm::Triple::aarch64 : llvm::Triple::x86_64);
                else if (platform == "_darwin") triple = llvm::Triple(arm ? "arm64-apple-macosx" : "x86_64-apple-macosx");
                else if (platform == "_android") return llvm::Triple(arm ? "aarch64-unknown-linux-android28" : "x86_64-unknown-linux-android28");
                else if (platform == "_ios" && arm) return llvm::Triple("arm64-apple-ios15.0");
                else if (platform == "_uefi") return llvm::Triple(arm ? "aarch64-unknown-uefi-coff" : "x86_64-unknown-uefi-coff");
                else if (platform == "_linux") return llvm::Triple(arm ? "aarch64-unknown-linux-gnu" : "x86_64-unknown-linux-gnu");
                else if (platform == "_windows") return llvm::Triple(arm ? "aarch64-pc-windows-msvc" : "x86_64-pc-windows-msvc");
                else throw std::invalid_argument(language(msg::llvm_target, name));
            }
            // The host Darwin version can be newer than the SDK used to link the object.
            if (triple.isMacOSX()) triple.setOSName("macosx11.0");
            return triple;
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

        std::unique_ptr<llvm::TargetMachine> native_target(std::string_view name, std::string_view host_triple, std::span<const std::string_view> features,
            llvm::CodeGenOptLevel level, bool executable, const language_pack& language) {
            static const bool native = initialize_targets();
            if (!native && name.empty()) throw std::runtime_error(language(msg::llvm_unavailable));
            auto triple = host_triple.empty() ? target_triple(name, language) : llvm::Triple(llvm::StringRef(host_triple));
            std::string error;
            const auto* target = llvm::TargetRegistry::lookupTarget("", triple, error);
            if (!target) throw std::runtime_error(error);
            const auto flags = target_features(*target, triple, features, language);

#if LLVM_VERSION_MAJOR >= 21
            const auto& architecture = triple;
#else
            const auto& architecture = triple.str();
#endif
            llvm::TargetOptions options;
            options.FunctionSections = executable;
            options.DataSections = executable;
            auto* machine = target->createTargetMachine(architecture, "generic", flags, options,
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
            llvm_optimization optimization, llvm_debug_report* report, bool executable, const language_pack& language) {
            // WeakVH becomes null when an instruction is erased, even if its
            // uses were replaced. Keep the original line across that rewrite.
            struct source_instruction {
                llvm::WeakVH instruction;
                llvm::DebugLoc location;
            };
            std::vector<source_instruction> originals;
            if (report) {
                for (auto& function : module) {
                    if (!function.getSubprogram()) continue;
                    for (auto& instruction : llvm::instructions(function)) {
                        const auto& site = instruction.getDebugLoc();
                        if (site && site.getLine() && !instruction.isDebugOrPseudoInst())
                            originals.push_back({ &instruction, site });
                    }
                }
            }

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
                if (optimization == llvm_optimization::O3) split_local_record_arrays(module, functions);
                elide_local_references(module, functions, optimization == llvm_optimization::O3);
                auto pipeline = builder.buildPerModuleDefaultPipeline(level);
                pipeline.run(module, modules);
                if (optimization == llvm_optimization::O3) vectorize_record_blocks(module, functions);
            }

            if (executable) {
                // Once the normal Jvav pipeline has simplified the individual
                // functions, close the program over its process entry point.
                prepare_executable(module, language);
                modules.clear();
                functions.clear();
                call_graph.clear();
                loops.clear();
                llvm::ModulePassManager finish;
                finish.addPass(llvm::GlobalDCEPass());
                if (level != llvm::OptimizationLevel::O0)
                    finish.addPass(builder.buildPerModuleDefaultPipeline(level));
                finish.run(module, modules);
            }

            // The language permits lock retention at every optimization level.
            retain_adjacent_locks(module);
            if (optimization == llvm_optimization::O3 && target.getTargetTriple().isAArch64())
                fold_literal_copies(module);
            for (const auto& original : originals) {
                if (!original.instruction) record_optimization(*report, original.location, llvm_debug_change::optimized);
            }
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
    std::string llvm_target_triple(std::string_view target, const language_pack& language) {
        return codegen::target_triple(target, language).str();
    }

    void emit_llvm(const compilation_context& compilation, llvm_output format, std::string_view output, std::string_view target_name, std::span<const std::string_view> cpu_features) {
        emit_llvm(compilation, format, output, target_name, cpu_features, llvm_optimization::unspecified);
    }

    void emit_llvm(const compilation_context& source, llvm_output format, std::string_view output,
        std::string_view target_name, std::span<const std::string_view> cpu_features, llvm_optimization optimization) {
        emit_llvm(source, format, output, target_name, cpu_features, optimization, {});
    }

    void emit_llvm(const compilation_context& source, llvm_output format, std::string_view output, std::string_view target_name, std::span<const std::string_view> cpu_features, llvm_optimization optimization, std::span<const std::string> debug_sources) {
        emit_llvm(source, format, output, target_name, cpu_features, optimization, debug_sources, nullptr);
    }

    static void emit(const compilation_context& source, llvm_output format, std::string_view output,
        std::string_view target_name, std::string_view host_triple, std::span<const std::string_view> cpu_features, llvm_optimization optimization,
        std::span<const std::string> debug_sources, llvm_debug_report* report, llvm_runtime_options runtime) {
        if (report) report->files.clear();
        const auto lowered = detail::lower_closures(source);
        const auto& compilation = lowered ? *lowered : source;
        compilation.require_portable_calls();
        for (const auto& file : compilation.files) {
            for (const auto& diagnostic : diagnostics_for(file)) {
                if (diagnostic.severity == diagnostic_severity::error) {
                    throw std::invalid_argument(file.syntax.language(msg::frontend_errors));
                }
            }
        }

        const auto language = compilation.files.empty() ? language_pack{} : compilation.files.front().syntax.language;
        const auto platform = source_target_for(target_name);
        const bool freestanding = platform == source_target::provider || platform == source_target::uefi;
        if (compilation.has_dynamic_imports && freestanding)
            throw std::invalid_argument(language(msg::dynamic_import_target));
        if (runtime.crash_dump && (freestanding || platform == source_target::ios || platform == source_target::android_arm64 || platform == source_target::android_x86_64))
            throw std::invalid_argument(language(msg::crash_dump_option));
        const auto settings = codegen::settings_for(optimization);
        const bool windows = format == llvm_output::windows_executable;
        const bool executable = windows || format == llvm_output::posix_executable;
        auto target = codegen::native_target(target_name, host_triple, cpu_features, settings.codegen, executable, language);
        const auto& triple = target->getTargetTriple();
        if (executable) {
            const bool supported_arch = triple.getArch() == llvm::Triple::x86_64 || triple.getArch() == llvm::Triple::aarch64;
            const bool supported_os = windows ? triple.isOSWindows() || triple.isUEFI() : triple.isOSLinux() || triple.isMacOSX() || triple.isiOS();
            if (!supported_arch || !supported_os) throw std::invalid_argument(language(msg::llvm_target, triple.str()));
        }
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
        const bool specialize_loops = optimization == llvm_optimization::O3;
        codegen::emit_module(module, compilation, assembly, { specialize_loops, settings.ir != llvm::OptimizationLevel::O0, debug_sources, report, runtime.crash_dump, runtime.script, runtime.tests, runtime.libraries });
        codegen::promote_local_classes(module);
        const bool shared = triple.isAndroid() || triple.isiOS();
        codegen::link_native_library(module, *target, cpu_features, platform, language, executable && !shared && !triple.isMacOSX());
        codegen::finalize_native_assembly(module);

        codegen::verify_module(module, language);
        codegen::prepare_module(module, *target, settings.ir, optimization, report, executable && !shared, language);
        if (runtime.crash_dump) {
            // A fault may interrupt any instruction, including in a leaf function.
            // Include linked runtime code and the generated entry wrapper.
            for (auto& function : module) {
                if (function.isDeclaration() || function.hasFnAttribute(llvm::Attribute::Naked)) continue;
                function.setUWTableKind(llvm::UWTableKind::Async);
                function.addFnAttr("frame-pointer", "all");
            }
        }
        codegen::verify_module(module, language);

        llvm::SmallVector<char, 0> bytes;
        if (format != llvm_output::ir) codegen::emit_object(module, *target, bytes, assembly, language);
        if (executable) {
            codegen::link_executable(*target, bytes, output, compilation.native_libraries, language);
            return;
        }
        auto error = llvm::writeToOutput(llvm::StringRef(output), [&](llvm::raw_ostream& stream) -> llvm::Error {
            if (format == llvm_output::object) stream.write(bytes.data(), bytes.size());
            else module.print(stream, nullptr);
            return llvm::Error::success();
        });
        if (error) throw std::runtime_error(llvm::toString(std::move(error)));
    }

    void emit_llvm(const compilation_context& source, llvm_output format, std::string_view output,
        std::string_view target_name, std::span<const std::string_view> cpu_features, llvm_optimization optimization,
        std::span<const std::string> debug_sources, llvm_debug_report* report) {
        emit_llvm(source, format, output, target_name, cpu_features, optimization, debug_sources, report, {});
    }

    void emit_llvm(const compilation_context& source, llvm_output format, std::string_view output,
        std::string_view target_name, std::span<const std::string_view> cpu_features, llvm_optimization optimization,
        std::span<const std::string> debug_sources, llvm_debug_report* report, llvm_runtime_options runtime) {
        emit(source, format, output, target_name, {}, cpu_features, optimization, debug_sources, report, runtime);
    }

    void emit_host_object(const compilation_context& source, std::string_view output,
        std::string_view host_triple, llvm_optimization optimization, std::span<const std::string> debug_sources) {
        emit_host_object(source, output, host_triple, optimization, debug_sources, {});
    }

    void emit_host_object(const compilation_context& source, std::string_view output,
        std::string_view host_triple, llvm_optimization optimization, std::span<const std::string> debug_sources,
        llvm_runtime_options runtime) {
        emit(source, llvm_output::object, output, {}, host_triple, {}, optimization, debug_sources, nullptr, runtime);
    }
} // namespace mamba
