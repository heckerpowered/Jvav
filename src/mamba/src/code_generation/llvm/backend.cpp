#include <code_generation/llvm.h>
#include <messages.h>

#include <code_generation/llvm/emitter.h>

#include <llvm/Config/llvm-config.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Host.h>

#include <memory>
#include <stdexcept>

namespace mamba::codegen {
    namespace {
        std::unique_ptr<llvm::TargetMachine> native_target(const language_pack& language) {
            static const bool unavailable = llvm::InitializeNativeTarget() || llvm::InitializeNativeTargetAsmPrinter();
            if (unavailable) throw std::runtime_error(language(msg::llvm_unavailable));

            llvm::Triple triple(llvm::sys::getDefaultTargetTriple());
            std::string error;
            const auto* target = llvm::TargetRegistry::lookupTarget("", triple, error);
            if (!target) throw std::runtime_error(error);

#if LLVM_VERSION_MAJOR >= 21
            const auto& architecture = triple;
#else
            const auto& architecture = triple.str();
#endif
            auto* machine = target->createTargetMachine(architecture, "generic", "", llvm::TargetOptions{}, llvm::Reloc::PIC_);
            if (!machine) throw std::runtime_error(language(msg::target_machine));
            return std::unique_ptr<llvm::TargetMachine>(machine);
        }

        llvm::Error write_object(llvm::Module& module, llvm::TargetMachine& target, llvm::raw_ostream& output, const language_pack& language) {
            llvm::buffer_ostream buffer(output);
            llvm::legacy::PassManager passes;
            if (target.addPassesToEmitFile(passes, buffer, nullptr, llvm::CodeGenFileType::ObjectFile)) {
                return llvm::make_error<llvm::StringError>(language(msg::object_unsupported), std::make_error_code(std::errc::not_supported));
            }
            passes.run(module);
            return llvm::Error::success();
        }
    } // namespace
} // namespace mamba::codegen

namespace mamba {
    void emit_llvm(const compilation_context& compilation, llvm_output format, std::string_view output) {
        for (const auto& file : compilation.files) {
            for (const auto& diagnostic : diagnostics_for(file)) {
                if (diagnostic.severity == diagnostic_severity::error) {
                    throw std::invalid_argument(file.syntax.language(msg::frontend_errors));
                }
            }
        }

        const auto language = compilation.files.empty() ? language_pack{} : compilation.files.front().syntax.language;
        auto target = codegen::native_target(language);
        llvm::LLVMContext context;
        llvm::Module module("jvav", context);
#if LLVM_VERSION_MAJOR >= 21
        module.setTargetTriple(target->getTargetTriple());
#else
        module.setTargetTriple(target->getTargetTriple().str());
#endif
        module.setDataLayout(target->createDataLayout());
        codegen::emit_module(module, compilation);

        std::string details;
        llvm::raw_string_ostream diagnostics(details);
        if (llvm::verifyModule(module, &diagnostics)) {
            throw std::runtime_error(std::string(language(msg::invalid_module)) + '\n' + details);
        }

        auto error = llvm::writeToOutput(llvm::StringRef(output), [&](llvm::raw_ostream& stream) -> llvm::Error {
            if (format == llvm_output::object) return codegen::write_object(module, *target, stream, language);
            module.print(stream, nullptr);
            return llvm::Error::success();
        });
        if (error) throw std::runtime_error(llvm::toString(std::move(error)));
    }
} // namespace mamba
