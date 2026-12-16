#include <mamba/code_generation/llvm.h>

#include "emitter.h"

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
        std::unique_ptr<llvm::TargetMachine> native_target() {
            static const bool unavailable = llvm::InitializeNativeTarget() || llvm::InitializeNativeTargetAsmPrinter();
            if (unavailable) throw std::runtime_error("LLVM 未包含本机目标");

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
            if (!machine) throw std::runtime_error("无法创建 LLVM 目标机器");
            return std::unique_ptr<llvm::TargetMachine>(machine);
        }

        llvm::Error write_object(llvm::Module& module, llvm::TargetMachine& target, llvm::raw_ostream& output) {
            llvm::buffer_ostream buffer(output);
            llvm::legacy::PassManager passes;
            if (target.addPassesToEmitFile(passes, buffer, nullptr, llvm::CodeGenFileType::ObjectFile)) {
                return llvm::createStringError(std::errc::not_supported, "本机目标不支持生成目标文件");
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
                    throw std::invalid_argument("存在编译错误，无法生成 LLVM 模块");
                }
            }
        }

        auto target = codegen::native_target();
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
            throw std::runtime_error("LLVM 模块无效\n" + details);
        }

        auto error = llvm::writeToOutput(llvm::StringRef(output), [&](llvm::raw_ostream& stream) -> llvm::Error {
            if (format == llvm_output::object) return codegen::write_object(module, *target, stream);
            module.print(stream, nullptr);
            return llvm::Error::success();
        });
        if (error) throw std::runtime_error(llvm::toString(std::move(error)));
    }
} // namespace mamba
