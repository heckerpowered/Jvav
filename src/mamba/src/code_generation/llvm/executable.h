#pragma once

#include <code_analysis/compilation.h>
#include <project_target.h>
#include "parallel.h"
#include <llvm/IR/Module.h>
#include <llvm/TargetParser/Triple.h>

#include <filesystem>

namespace llvm { class TargetMachine; }

namespace mamba::codegen {
    void prepare_executable(llvm::Module& module, const language_pack& language, bool driver);
    void append_posix_inputs(std::vector<std::string>& command, const std::filesystem::path& directory, const std::string& output_name, llvm::TargetMachine& target, std::span<const module_bytes> objects, std::span<const std::string> libraries, const language_pack& language);
    void append_windows_inputs(std::vector<std::string>& command, const std::filesystem::path& directory, const llvm::Triple& target, std::span<const std::string> libraries, bool driver, std::string_view subsystem);
    void link_executable(llvm::TargetMachine& target, std::span<const module_bytes> objects, std::string_view output, std::span<const std::string> libraries, const language_pack& language, bool driver, const native_options& options);
}
