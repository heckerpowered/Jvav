#include <native_abi.h>
#include <kernel_profiles.h>
#include "library_kernels.h"
#include <code_analysis/binding/operations.h>
#include <code_generation/llvm/assembly.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Linker/Linker.h>
#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace mamba::codegen {
    namespace {
        struct kernel {
            std::string_view operation;
            std::string_view platform;
            std::span<const std::uint32_t> bitcode;
            std::span<const std::int32_t> arguments;
        };

#include <kernels.inc>

        bool matches(const kernel& item, const compilation_unit_result& file, symbol_id id) {
            const auto args = file.function_arguments.find(id.index);
            if (args == file.function_arguments.end()) return item.arguments.empty();
            if (args->second.size() != item.arguments.size()) return false;
            for (unsigned i = 0; i < item.arguments.size(); ++i) {
                const auto* value = std::get_if<std::int32_t>(&args->second[i].value);
                if (!value || *value != item.arguments[i]) return false;
            }
            return true;
        }

        std::unique_ptr<llvm::Module> read_module(llvm::LLVMContext& context, llvm::StringRef name, std::span<const std::uint32_t> words) {
            std::vector<std::uint32_t> swapped;
            if constexpr (std::endian::native == std::endian::big) {
                for (auto word : words) swapped.push_back(std::byteswap(word));
                words = swapped;
            }
            llvm::StringRef data(reinterpret_cast<const char*>(words.data()), words.size_bytes());
            auto parsed = llvm::parseBitcodeFile(llvm::MemoryBufferRef(data, name), context);
            if (!parsed) throw std::runtime_error(llvm::toString(parsed.takeError()));
            return std::move(*parsed);
        }

        bool supported(const llvm::Function& entry, const llvm::TargetMachine& target) {
            if (!entry.hasFnAttribute("jvav.targets")) return true;
            auto choices = entry.getFnAttribute("jvav.targets").getValueAsString();
            const auto arch = llvm::Triple::getArchTypeName(target.getTargetTriple().getArch());
            while (!choices.empty()) {
                const auto [choice, rest] = choices.split(' ');
                const auto [name, features] = choice.split(':');
                if (name == arch && (features.empty() || mc_table(target.getMCSubtargetInfo()).checkFeatures(features))) return true;
                choices = rest;
            }
            return false;
        }

        bool matches(const llvm::Function& entry, const llvm::CallInst& call) {
            auto* signature = entry.getFunctionType();
            auto* original = call.getFunctionType();
            if (signature->isVarArg() || original->isVarArg() || signature->getReturnType() != original->getReturnType() ||
                signature->getNumParams() == 0 || signature->getParamType(0) != call.getCalledOperand()->getType() ||
                signature->params().drop_front() != original->params() || call.getCallingConv() != llvm::CallingConv::C) return false;
            for (unsigned i = 0; i < call.arg_size(); ++i)
                if (entry.getAttributes().hasParamAttr(i + 1, "jvav.constant") && !llvm::isa<llvm::Constant>(call.getArgOperand(i))) return false;
            const auto& caller = *call.getFunction();
            return !entry.hasFnAttribute("jvav.guarded") ||
                   (!caller.hasOptSize() && !caller.hasFnAttribute("jvav.constant_time") && !caller.hasFnAttribute("jvav.crypto_primitive"));
        }

        void install(llvm::Module& module, llvm::Function& fn, const kernel& item) {
            auto part = read_module(module.getContext(), item.operation, item.bitcode);
            auto* entry = part->getFunction("entry");
            if (!entry || entry->isDeclaration() || entry->getFunctionType() != fn.getFunctionType() ||
                entry->getCallingConv() != fn.getCallingConv()) return;
            auto* portable = part->getFunction("portable");
            const bool checked = fn.hasFnAttribute("jvav.constant_time");
            if (portable) {
                if (!portable->isDeclaration() || portable->getFunctionType() != fn.getFunctionType() ||
                    !entry->hasFnAttribute("jvav.dit.dispatch")) return;
            } else {
                if (checked != entry->hasFnAttribute("jvav.constant_time")) return;
                if (checked && (fn.getSubprogram() || !fn.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                    !fn.hasFnAttribute(llvm::Attribute::NoInline))) return;
            }
            // Only the library's internal definitions may use this private ABI.
            // Reserve distinct linker names so an existing definition cannot
            // replace either side of a dispatch.
            const auto name = fn.getName().str();
            const auto wrapper = name + (portable ? ".dispatch" : ".variant");
            const auto original = name + ".portable";
            if (module.getNamedValue(wrapper) || module.getNamedValue(original)) return;
            for (auto& body : *part) {
                auto label = body.getName();
                if (body.isDeclaration() && label.starts_with(native_abi::prefix) && module.getNamedValue(label)) return;
                if (label.consume_front("kernel.")) body.setName(name + "." + label.str());
            }
            for (auto& global : part->globals()) {
                auto label = global.getName();
                if (label.consume_front("kernel.")) global.setName(name + "." + label.str());
            }
            entry->setName(wrapper);
            const bool gated = portable != nullptr;
            if (gated) portable->setName(original);
            part->setTargetTriple(module.getTargetTriple());
            part->setDataLayout(module.getDataLayout());
            if (llvm::Linker::linkModules(module, std::move(part))) throw std::runtime_error("cannot link kernel " + name);
            auto* linked = module.getFunction(wrapper);
            if (!linked) throw std::runtime_error("missing kernel entry " + name);
            linked->setLinkage(llvm::GlobalValue::InternalLinkage);
            if (gated) {
                // Keep the checked body intact. The guarded call must stay
                // inside the entry that saves and restores the timing mode.
                auto* fallback = module.getFunction(original);
                if (!fallback) throw std::runtime_error("missing kernel fallback " + name);
                fn.replaceAllUsesWith(linked);
                fallback->replaceAllUsesWith(&fn);
                fallback->eraseFromParent();
                return;
            }
            // Keep the original symbol, ABI attributes and debug scope. The
            // unreachable marker denotes the edge to the portable entry.
            if (linked->hasFnAttribute(llvm::Attribute::AlwaysInline) && !fn.hasFnAttribute(llvm::Attribute::OptimizeNone))
                fn.addFnAttr(llvm::Attribute::AlwaysInline);
            for (auto& arg : linked->args()) arg.replaceAllUsesWith(fn.getArg(arg.getArgNo()));
            auto* tail = &linked->back();
            if (!checked && tail->size() == 1 && llvm::isa<llvm::UnreachableInst>(tail->getTerminator())) {
                tail->replaceAllUsesWith(&fn.getEntryBlock());
                tail->eraseFromParent();
            } else if (checked) {
                for (auto& block : fn) block.dropAllReferences();
                fn.erase(fn.begin(), fn.end());
            } else throw std::runtime_error("invalid kernel fallback " + name);
            fn.splice(fn.begin(), linked);
            linked->eraseFromParent();
        }
    }

    // Collect sites before linking so that neither unmarked calls to the
    // same host symbol nor fallback calls introduced here are substituted.
    void expand_library_instructions(llvm::Module& module, const llvm::TargetMachine& target) {
        llvm::StringMap<llvm::SmallVector<llvm::CallInst*, 4>> sites;
        for (auto& function : module) {
            if (!function.isDeclaration() || function.isIntrinsic()) continue;
            for (auto* user : function.users()) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                if (!call || call->getCalledFunction() != &function || call->getFunction()->hasFnAttribute(llvm::Attribute::OptimizeNone)) continue;
                const auto* tag = call->getMetadata("jvav.native_instruction");
                if (!tag || call->isMustTailCall() || call->hasOperandBundles()) continue;
                sites[llvm::cast<llvm::MDString>(tag->getOperand(0))->getString()].push_back(call);
            }
        }
        if (sites.empty()) return;
        auto part = read_module(module.getContext(), "instructions", instruction_bitcode);
        llvm::StringMap<std::string> names;
        for (auto& fn : *part) {
            if (fn.isDeclaration() || fn.hasLocalLinkage()) continue;
            const auto name = fn.getName().str();
            if (!sites.contains(name) || !supported(fn, target)) {
                fn.setLinkage(llvm::GlobalValue::InternalLinkage);
                continue;
            }
            auto symbol = ".jvav.instruction." + name;
            while (module.getNamedValue(symbol)) symbol += ".";
            fn.setName(symbol);
            names[name] = fn.getName().str();
        }
        if (names.empty()) return;
        part->setTargetTriple(module.getTargetTriple());
        part->setDataLayout(module.getDataLayout());
        if (llvm::Linker::linkModules(module, std::move(part))) throw std::runtime_error("cannot link standard library instructions");
        for (const auto& item : names) {
            auto* entry = module.getFunction(item.getValue());
            if (!entry) throw std::runtime_error("missing library instruction " + item.getValue());
            entry->setLinkage(llvm::GlobalValue::InternalLinkage);
            for (auto* call : sites.find(item.getKey())->getValue()) {
                if (!matches(*entry, *call)) continue;
                llvm::SmallVector<llvm::Value*, 4> args{call->getCalledOperand()};
                args.append(call->arg_begin(), call->arg_end());
                auto* replacement = llvm::IRBuilder<>(call).CreateCall(entry, args);
                replacement->setDebugLoc(call->getDebugLoc());
                call->replaceAllUsesWith(replacement);
                call->eraseFromParent();
                llvm::InlineFunctionInfo info;
                (void)llvm::InlineFunction(*replacement, info);
            }
            if (entry->use_empty()) entry->eraseFromParent();
        }
    }

    void link_library_kernels(llvm::Module& module, const compilation_context& compilation, const llvm::Triple& target) {
        const auto platform = jvav::kernels::profile_for(target);
        if (platform.empty() || !module.getDataLayout().isLittleEndian() || module.getDataLayout().getPointerSizeInBits() != 64) return;
        for (const auto& [symbol, id] : compilation.functions) {
            const auto& file = compilation.files[id.file_index];
            if (file.operations.empty() || compilation.module(id.file_index) != "$std") continue;
            const auto contract = detail::operation(compilation, id, "native_kernel");
            if (contract.empty() || !compilation.function_syntax(id).contracts.file_private) continue;
            auto* fn = module.getFunction(symbol);
            if (!fn || fn->isDeclaration() || !fn->hasLocalLinkage()) continue;
            for (const auto& item : std::ranges::equal_range(catalog, contract, {}, &kernel::operation)) {
                if (item.platform != platform || !matches(item, file, id)) continue;
                install(module, *fn, item);
                break;
            }
        }
    }
}
