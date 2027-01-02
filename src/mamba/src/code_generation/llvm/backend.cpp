#include <native_abi.h>
#include "class_storage.h"
#include <thread_abi.h>
#include "library_kernels.h"
#include "exception_abi.h"
#include "fault_access.h"
#include <code_generation/llvm.h>
#include <code_analysis/conditional.h>
#include <code_analysis/binding/operations.h>
#include <code_analysis/flow/closures.h>
#include <code_analysis/standard_library.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/LoopUtils.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>
#include <algorithm>
#include <array>
#include <messages.h>

#include <code_generation/llvm/assembly.h>
#include <code_generation/llvm/constant_time.h>
#include <code_generation/llvm/debug_info.h>
#include <code_generation/llvm/emitter.h>
#include <code_generation/llvm/escape.h>
#include <code_generation/llvm/lock_retention.h>
#include <code_generation/llvm/loop_specialization.h>
#include <llvm/Transforms/Scalar/EarlyCSE.h>
#include <llvm/Transforms/Scalar/LICM.h>
#include <llvm/Transforms/Scalar/LoopPassManager.h>
#include <code_generation/llvm/reference_elision.h>
#include "executable.h"
#include "parallel.h"
#include <llvm/Transforms/IPO/Annotation2Metadata.h>
#include <llvm/Transforms/IPO/ForceFunctionAttrs.h>
#include <llvm/Transforms/IPO/ElimAvailExtern.h>
#include <llvm/Transforms/IPO/GlobalDCE.h>
#include <llvm/Transforms/IPO/GlobalOpt.h>
#include <llvm/Transforms/IPO/SCCP.h>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/MapVector.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Analysis/AssumptionCache.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/ScalarEvolution.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Support/KnownBits.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/IR/DiagnosticPrinter.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/PatternMatch.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/PassInstrumentation.h>
#include <llvm/IR/ValueHandle.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Passes/StandardInstrumentations.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Host.h>

#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <chrono>
#include <set>
#include <stdexcept>
#include <utility>

namespace mamba::codegen {
    namespace {
        void configure_arithmetic(llvm::Module& module, const llvm_runtime_options& runtime,
                                  const llvm::Triple& triple, const language_pack& language) {
            // arm64 macOS targets only Apple Silicon. A scheduling model also
            // guides loop unrolling. It does not enable additional ISA features.
            const bool apple_arm = triple.isMacOSX() && triple.getArch() == llvm::Triple::aarch64;
            if (!apple_arm && !runtime.tune_native && !runtime.contract_fp) return;
            llvm::StringRef tune = apple_arm ? "apple-m1" : "";
            if (runtime.tune_native) {
                const llvm::Triple host(llvm::sys::getProcessTriple());
                // LLVM can spell the host OS "darwin" and the target "macosx".
                if (host.getArch() != triple.getArch() ||
                    (host.getOS() != triple.getOS() && !(host.isMacOSX() && triple.isMacOSX())))
                    throw std::invalid_argument(language(msg::native_setting, "-mtune=native"));
                tune = llvm::sys::getHostCPUName();
            }
            for (auto& fn : module) {
                if (fn.isDeclaration() || fn.hasFnAttribute(llvm::Attribute::OptimizeNone)) continue;
                if (!tune.empty()) fn.addFnAttr("tune-cpu", tune);
                if (!runtime.contract_fp) continue;
                // Contraction alone permits a single rounding. Do not relax
                // division, reassociate sums, or assume finite operands.
                for (auto& op : llvm::instructions(fn)) {
                    if (op.getOpcode() == llvm::Instruction::FMul || op.getOpcode() == llvm::Instruction::FAdd ||
                        op.getOpcode() == llvm::Instruction::FSub) op.setHasAllowContract(true);
                }
            }
        }

        // Only the remaining shared allocations need bookkeeping. Do not
        // specialize unknown sizes or layouts with dynamic field cleanup.
        void select_class_pages(llvm::Module& module, bool finalizable) {
            auto* make = module.getFunction(finalizable ? native_abi::new_finalizable_class : native_abi::new_shared_class);
            if (!make || !make->isDeclaration()) return;
            for (auto* user : llvm::make_early_inc_range(make->users())) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                if (!call || call->getCalledFunction() != make || call->arg_size() != 4 ||
                    !llvm::all_of(call->args(), [](auto& arg) { return llvm::isa<llvm::ConstantInt>(arg.get()); })) continue;
                auto value = [&](unsigned index) { return llvm::cast<llvm::ConstantInt>(call->getArgOperand(index))->getZExtValue(); };
                const auto bytes = value(0), children = value(1), prefix = value(2), alignment = value(3);
                if (bytes < 8 || bytes > 136 || children > 8 || alignment > 8) continue;
                // A finalizer can use the same slot as an ordinary object
                // without children. Its callback still owns all field cleanup.
                if (finalizable ? (children || prefix != 40 || alignment != 8) : prefix > 8) continue;
                llvm::IRBuilder<> builder(call);
                builder.SetCurrentDebugLocation(call->getDebugLoc());
                auto* type = llvm::FunctionType::get(call->getType(), llvm::SmallVector<llvm::Type*, 6>(6, builder.getInt64Ty()), false);
                auto pooled = module.getOrInsertFunction(native_abi::new_pooled_class, type);
                // Until proven otherwise clear every owned field and start
                // with no owners beyond the constructor's own reference.
                llvm::SmallVector<llvm::Value*, 6> args(call->args());
                args.push_back(builder.getInt64(children));
                args.push_back(builder.getInt64(0));
                auto* allocation = builder.CreateCall(pooled, args);
                allocation->setMetadata("jvav.class_family", call->getMetadata("jvav.class_family"));
                allocation->setMetadata("jvav.pooled_class", llvm::MDNode::get(module.getContext(), {}));
                call->replaceAllUsesWith(allocation);
                call->eraseFromParent();
            }
        }

        // Track the owned prefix while a new allocation is private. Only
        // constant field stores are allowed to use derived addresses. A
        // call that can unwind or expose the object ends the proof.
        void fold_private_initialization(llvm::CallInst& allocation, llvm::Function* retain, unsigned children, unsigned prefix) {
            const auto& layout = allocation.getModule()->getDataLayout();
            const auto stride = layout.getPointerSize();
            llvm::SmallDenseMap<llvm::Value*, std::uint64_t, 8> offsets;
            unsigned missing = (1u << children) - 1;
            unsigned budget = 128;
            for (auto* op = allocation.getNextNode(); op && budget && !op->isTerminator(); op = op->getNextNode(), --budget) {
                if (auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(op); field && field->getPointerOperand() == &allocation) {
                    llvm::APInt offset(64, 0);
                    if (!field->accumulateConstantOffset(layout, offset)) break;
                    offsets[field] = offset.getZExtValue();
                    continue;
                }
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(op)) {
                    if (call->hasOperandBundles()) break;
                    if (call->getCalledFunction() == allocation.getCalledFunction()) continue;
                    if (!retain || !retain->hasLocalLinkage() || call->getCalledFunction() != retain || call->arg_size() != 1) break;
                    auto* value = call->getArgOperand(0);
                    if (offsets.contains(value)) break;
                    if (value != &allocation) continue;
                    // No observation of the fresh count precedes this copy.
                    // Preserve the copy itself by starting with two owners.
                    allocation.setArgOperand(5, llvm::ConstantInt::get(allocation.getArgOperand(5)->getType(), 1));
                    call->eraseFromParent();
                    break;
                }
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(op)) {
                    auto* value = store->getValueOperand();
                    if (!store->isSimple() || value == &allocation || offsets.contains(value) || store->getPointerOperand() == &allocation) break;
                    auto it = offsets.find(store->getPointerOperand());
                    if (it == offsets.end()) continue;
                    const auto offset = it->second - prefix;
                    if (offset >= children * stride) continue;
                    if (offset % stride || !value->getType()->isPointerTy()) break;
                    missing &= ~(1u << (offset / stride));
                    continue;
                }
                if (op->mayHaveSideEffects() || llvm::any_of(op->operands(), [&](auto& use) {
                    return use.get() == &allocation || offsets.contains(use.get());
                })) break;
            }
            if (children && !missing) allocation.setArgOperand(4, llvm::ConstantInt::get(allocation.getArgOperand(4)->getType(), 0));
        }

        void specialize_class_initializers(llvm::Module& module, llvm::StringRef name) {
            auto* pooled = module.getFunction(name);
            if (!pooled || !pooled->hasLocalLinkage()) return;
            auto* retain = module.getFunction(native_abi::retain);
            llvm::SmallVector<llvm::CallInst*> allocations;
            for (auto* user : pooled->users()) {
                auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                if (!call || !call->getMetadata("jvav.pooled_class") || call->getFunction()->hasFnAttribute(llvm::Attribute::OptimizeNone)) continue;
                allocations.push_back(call);
                const auto children = llvm::cast<llvm::ConstantInt>(call->getArgOperand(1))->getZExtValue();
                const auto prefix = llvm::cast<llvm::ConstantInt>(call->getArgOperand(2))->getZExtValue();
                if (prefix <= 8) fold_private_initialization(*call, retain, children, prefix);
            }
            // Recover alignment only after the proof so the ptrtoint cannot
            // be confused with an escape of the handle into user code.
            for (auto* call : allocations) {
                const bool side = llvm::cast<llvm::ConstantInt>(call->getArgOperand(2))->isOne();
                llvm::IRBuilder<> builder(call->getNextNode());
                auto* address = builder.CreatePtrToInt(call, builder.getInt64Ty());
                auto* bits = builder.CreateAnd(address, builder.getInt64(7));
                builder.CreateAssumption(builder.CreateICmpEQ(bits, builder.getInt64(side ? 7 : 0)));
            }
        }

        // Attach the layout fact only after ownership promotion. Headerless
        // references must never inherit assumptions about a managed address.
        void specialize_counted_loads(llvm::Module& module) {
            auto* retain = module.getFunction(native_abi::retain);
            auto* release = module.getFunction(native_abi::release);
            llvm::SmallPtrSet<llvm::LoadInst*, 32> seen;
            for (auto* counter : {retain, release}) {
                if (!counter || !counter->hasLocalLinkage()) continue;
                for (auto* user : counter->users()) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                    if (!call || call->getCalledFunction() != counter || call->getFunction()->hasFnAttribute(llvm::Attribute::OptimizeNone)) continue;
                    auto* load = llvm::dyn_cast<llvm::LoadInst>(call->getArgOperand(0));
                    if (!load) continue;
                    const auto* fact = load->getMetadata("jvav.count_layout");
                    if (!fact) continue;
                    const bool side = llvm::mdconst::extract<llvm::ConstantInt>(fact->getOperand(0))->isOne();
                    if (side) {
                        // A cleared slot is null. Put the tag fact on the
                        // non-null edge, where LLVM can remove inline RC.
                        llvm::IRBuilder<> guard(call);
                        auto* end = llvm::SplitBlockAndInsertIfThen(guard.CreateIsNotNull(load), call, false);
                        call->moveBefore(*end->getParent(), end->getIterator());
                        guard.SetInsertPoint(call);
                        auto* bits = guard.CreatePtrToInt(load, guard.getInt64Ty());
                        guard.CreateAssumption(guard.CreateTrunc(bits, guard.getInt1Ty()));
                        continue;
                    }
                    if (!seen.insert(load).second) continue;
                    llvm::IRBuilder<> builder(load->getNextNode());
                    auto* address = builder.CreatePtrToInt(load, builder.getInt64Ty());
                    auto* tag = builder.CreateAnd(address, builder.getInt64(1));
                    builder.CreateAssumption(builder.CreateIsNull(tag));
                }
            }
        }

        // A foreign caller can share a value without a visible worker launch.
        bool concurrent_entries(const compilation_context& compilation, const llvm::Module& module) {
            for (const auto& unit : compilation.files)
                for (const auto& [offset, attribute] : unit.operations)
                    if (attribute.kind == "native_policy" && attribute.argument == "concurrent_entry") return true;
            for (const auto& fn : module) {
                if (fn.getMetadata("jvav.export")) return true;
                if (!fn.isDeclaration() || fn.use_empty() || fn.isIntrinsic()) continue;
                const auto name = fn.getName();
                if (jvav::host::worker_for(name)) return true;
                if (name.starts_with(native_abi::prefix)) continue;
                for (const auto* user : fn.users()) {
                    const auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                    if (!call || call->getCalledFunction() != &fn) continue;
                    for (const auto& arg : call->args())
                        if (const auto* callback = llvm::dyn_cast<llvm::Function>(arg->stripPointerCasts()); callback && !callback->isDeclaration()) return true;
                }
            }
            return false;
        }

        // Only guard the trusted allocator. All entry points share its page
        // lists. A replacement owns its synchronization and reentrancy policy.
        void serialize_heap(llvm::Module& module) {
            for (auto& fn : module) {
                if (fn.isDeclaration() || !fn.hasFnAttribute("jvav.heap")) continue;
                llvm::IRBuilder<> builder(&*fn.getEntryBlock().getFirstInsertionPt());
                builder.CreateCall(module.getOrInsertFunction(native_abi::lock_heap, builder.getVoidTy()));
                auto unlock = module.getOrInsertFunction(native_abi::unlock_heap, builder.getVoidTy());
                for (auto& block : fn) {
                    if (!llvm::isa<llvm::ReturnInst>(block.getTerminator())) continue;
                    builder.SetInsertPoint(block.getTerminator());
                    builder.CreateCall(unlock);
                }
            }
        }

        // Build the implementation in a separate name scope. Only definitions
        // required by this program cross the module boundary, including calls
        // from generated retain/release operations and opaque I/O owners.
        void link_native_library(llvm::Module& module, const llvm::TargetMachine& target,
                                 std::span<const std::string_view> features, source_target platform,
                                 const language_pack& language, bool standalone_bytes, bool concurrent, const compilation_context& program) {
            const bool replacement_heap = !detail::uses_default_heap(program);
            static constexpr std::pair<std::string_view, std::string_view> exports[] = {
#include <native_exports.inc>
            };
            const bool freestanding = platform == source_target::provider || platform == source_target::uefi || standalone_bytes;
            bool needs_runtime = freestanding;
            std::set<std::string_view> groups{"core"};
            if (concurrent) groups.insert("concurrent");
            if (freestanding) groups.insert("weak");
            for (const auto& [symbol, group] : exports) {
                if (group == "weak") continue;
                const auto* fn = module.getFunction(llvm::StringRef(symbol));
                if (!fn || !fn->isDeclaration() || fn->use_empty()) continue;
                needs_runtime = true;
                groups.insert(group);
            }
            if (!needs_runtime) return;

            struct runtime_source {
                library_source source;
                std::string_view group;
                std::string_view variant;
            };
            static constexpr runtime_source native[] = {
#include <native.inc>
            };
            std::vector<library_source> files;
            std::vector<std::string_view> sources;
            auto append = [&](library_source file) {
                files.push_back(file);
                sources.push_back(file.text);
            };
            // Native helpers have their own definitions, independent of the
            // application. Keep the selected source alive through IR emission.
            auto flags = library_conditions(platform, program.allocation_error.has_value());
            if (standalone_bytes) flags.emplace("standalone_bytes", true);
            std::vector<std::string> selected_sources;
            selected_sources.reserve(std::size(native));
            std::vector<std::string> variants;
            for (const auto& unit : native) {
                if (!unit.variant.empty()) {
                    auto* declaration = module.getFunction(llvm::StringRef(unit.variant));
                    if (!declaration || !declaration->isDeclaration()) continue;
                    variants.emplace_back(unit.variant);
                } else if (!groups.contains(unit.group)) continue;
                auto file = unit.source;
                const std::string_view path(file.path);
                auto selected = select_branches(file.text, flags, language);
                for (const auto& issue : selected.issues) {
                    if (!issue.warning) throw std::runtime_error(std::string(path) + ": " + issue.message);
                }
                if (selected.masked) {
                    if (selected.masked->find_first_not_of(" \t\r\n") == std::string::npos) continue;
                    file.text = selected_sources.emplace_back(std::move(*selected.masked));
                }
                append(file);
            }
            const auto native_count = files.size();
            for (const auto& file : standard_library_for(sources, {}, platform, program.allocation_error.has_value())) append(file);
            auto library = analyze_sources(sources, {}, language);
            // Only this prefix comes from native.inc. Its target-selected text
            // stays alive until after the private runtime module is linked.
            for (std::size_t i = 0; i < native_count; ++i)
                detail::read_embedded_operations(library.files[i], sources[i]);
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
            for (const auto& entry : variants) {
                auto* implementation = part->getFunction(entry);
                if (!implementation || implementation->isDeclaration() || implementation->getFunctionType() != module.getFunction(entry)->getFunctionType())
                    throw std::runtime_error("incompatible native variant " + entry);
                implementation->addFnAttr(llvm::Attribute::AlwaysInline);
            }
            // Generic instance numbers are local to a compilation. The
            // application and native library can both have a $T0 with
            // different types, even for the same template.
            for (const auto& [name, id] : library.functions) {
                const auto& declaration = library.function_syntax(id);
                if (declaration.external()) continue;
                const auto policy = id.file_index < native_count ? detail::operation(library, id, "native_policy") : std::string_view{};
                const auto handle = id.file_index < native_count ? detail::operation(library, id, "handle_policy") : std::string_view{};
                if (!declaration.template_origin && policy.empty() && handle.empty()) continue;
                for (const auto instance : library.runtime_instances(id)) {
                    auto* fn = part->getFunction(library.runtime_name(id, instance));
                    if (!fn || fn->isDeclaration()) continue;
                    if (declaration.template_origin) fn->setLinkage(llvm::GlobalValue::InternalLinkage);
                    if (!handle.empty()) fn->addFnAttr("jvav.handle", handle);
                    if (policy == "inline") fn->addFnAttr(llvm::Attribute::AlwaysInline);
                    if (policy == "outline" || policy == "cold") fn->addFnAttr(llvm::Attribute::NoInline);
                    if (policy == "cold") fn->addFnAttr(llvm::Attribute::Cold);
                }
            }
            // A replacement without a fallible entry point cannot release
            // storage obtained from the bundled heap. Treat it as exhausted.
            if (replacement_heap) {
                const auto hook = detail::fallible_heap_allocator(library);
                if (!hook) throw std::runtime_error(language(msg::link_failed));
                const auto& name = library[*hook].name;
                const auto* supplied = module.getFunction(name);
                if (!supplied || supplied->isDeclaration()) {
                    auto* attempt = part->getFunction(name);
                    if (!attempt) throw std::runtime_error(language(msg::link_failed));
                    attempt->deleteBody();
                    llvm::IRBuilder<> out(llvm::BasicBlock::Create(part->getContext(), "unavailable", attempt));
                    out.CreateRet(llvm::ConstantPointerNull::get(out.getPtrTy()));
                }
            }
            if (concurrent && !replacement_heap) serialize_heap(*part);
            // Code generation may introduce byte operations after IR linking.
            // Keep a weak definition for each unless the board supplies one.
            const auto weak_export = [](llvm::StringRef name) {
                return std::ranges::any_of(exports, [&](const auto& entry) {
                    return entry.second == "weak" && name == llvm::StringRef(entry.first);
                });
            };
            if (freestanding) {
                for (auto& fn : *part) {
                    if (!weak_export(fn.getName())) continue;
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
                if (existing->getFunctionType() != fn.getFunctionType()) {
                    // Support code is compiled with terminating allocation. Its
                    // ordinary library dependencies can have a different exception
                    // ABI in the product. Preserve the private version for those
                    // calls, but never shadow a heap or platform replacement.
                    const auto name = fn.getName();
                    const auto entry = program.functions.find(name.str());
                    if (program.allocation_error && !existing->isDeclaration() && entry != program.functions.end() &&
                        program.module(entry->second.file_index) == "$std" && !std::get<function_symbol>(program[entry->second].value).is_noexcept() &&
                        existing->arg_size() == fn.arg_size() + 1 && existing->getArg(fn.arg_size())->getType()->isPointerTy()) {
                        fn.setLinkage(llvm::GlobalValue::InternalLinkage);
                        continue;
                    }
                    throw std::runtime_error(std::string(language(msg::link_failed)) + " (" + name.str() + ")");
                }
                if (!existing->isDeclaration()) fn.deleteBody();
            }
            if (llvm::Linker::linkModules(module, std::move(part), llvm::Linker::Flags::LinkOnlyNeeded,
                [&](llvm::Module& linked, const llvm::StringSet<>& names) {
                    for (auto& fn : linked)
                        if (!fn.isDeclaration() && names.contains(fn.getName()))
                            fn.setLinkage(freestanding && weak_export(fn.getName())
                                ? llvm::GlobalValue::WeakAnyLinkage : llvm::GlobalValue::InternalLinkage);
                })) throw std::runtime_error(language(msg::link_failed));
            for (const auto& entry : exports) {
                if (entry.second == "weak") continue;
                const auto* fn = module.getFunction(llvm::StringRef(entry.first));
                if (fn && fn->isDeclaration() && !fn->use_empty())
                    throw std::runtime_error(std::string(language(msg::link_failed)) + " (" + fn->getName().str() + ")");
            }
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
                else if (platform == "_freestanding") return llvm::Triple(arm ? "aarch64-unknown-none-elf" : "x86_64-unknown-none-elf");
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
            llvm::CodeGenOptLevel level, bool executable, const native_options& native_settings, const language_pack& language) {
            static const bool native = initialize_targets();
            if (!native && name.empty()) throw std::runtime_error(language(msg::llvm_unavailable));
            auto triple = host_triple.empty() ? target_triple(name, language) : llvm::Triple(llvm::StringRef(host_triple));
            std::string error;
            const auto* target = llvm::TargetRegistry::lookupTarget("", triple, error);
            if (!target) throw std::runtime_error(error);
            auto flags = target_features(*target, triple, features, language);
            if (!native_settings.simd) {
                if (!flags.empty()) flags += ',';
                flags += triple.isAArch64() ? "-fp-armv8,-neon" : "-x87,-mmx,-sse";
            }
            // Keep AArch64 atomic sequences in the object even on platforms
            // where LLVM would select compiler-rt's out-of-line LSE helpers.
            if (triple.getArch() == llvm::Triple::aarch64) {
                flags += flags.empty() ? "-outline-atomics" : ",-outline-atomics";
                if (triple.isMacOSX()) flags += ",+lse";
            }

#if LLVM_VERSION_MAJOR >= 21
            const auto& architecture = triple;
#else
            const auto& architecture = triple.str();
#endif
            llvm::TargetOptions options;
            options.FunctionSections = executable;
            options.DataSections = executable;
            std::optional<llvm::CodeModel::Model> model;
            if (native_settings.code_model == "small") model = llvm::CodeModel::Small;
            else if (native_settings.code_model == "large") model = llvm::CodeModel::Large;
            else if (native_settings.code_model == "kernel") model = llvm::CodeModel::Kernel;
            const auto relocation = triple.isOSUnknown() || model == llvm::CodeModel::Kernel ? llvm::Reloc::Static : llvm::Reloc::PIC_;
            auto* machine = target->createTargetMachine(architecture, "generic", flags, options, relocation, model, level);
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

        // Run after loop idiom recognition. These sizes benefit from inlined
        // vector operations on Apple arm64. Keep the system routine for larger
        // transfers, partial strides and addresses lacking vector alignment.
        unsigned memory_stride(llvm::MemIntrinsic& operation) {
            if (operation.isVolatile() || operation.hasOperandBundles() || operation.getDestAddressSpace()) return 0;
            auto* fn = operation.getFunction();
            if (fn->getSubprogram() || fn->hasOptSize() || fn->hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                fn->hasFnAttribute("jvav.crypto_primitive") || fn->hasFnAttribute("jvav.constant_time")) return 0;
            auto* length = llvm::dyn_cast<llvm::ConstantInt>(operation.getLength());
            if (!length || !length->getType()->isIntegerTy(64)) return 0;
            const auto bytes = length->getZExtValue();
            if (bytes < 16 * 1024) return 0;
            if (auto* fill = llvm::dyn_cast<llvm::MemSetInst>(&operation)) {
                if (!fill->getMetadata("jvav.byte_fill") || llvm::isa<llvm::Constant>(fill->getValue())) return 0;
                return bytes <= 8 * 1024 * 1024 && bytes % 32 == 0 ? 32 : 0;
            }
            auto* transfer = llvm::cast<llvm::MemTransferInst>(&operation);
            if (transfer->getSourceAddressSpace()) return 0;
            if (!transfer->getMetadata("jvav.disjoint_copy") && !transfer->getMetadata("jvav.byte_move")) return 0;
            constexpr unsigned stride = 128;
            if (bytes < 32 * 1024 || bytes > 64 * 1024 || bytes % stride) return 0;
            // With a common base, a large constant displacement can turn
            // every paired store into two single stores. The system copy
            // routine advances independent source and destination pointers.
            if (llvm::getUnderlyingObject(transfer->getRawDest()) == llvm::getUnderlyingObject(transfer->getRawSource())) return 0;
            return stride;
        }

        void expand_aligned_memory(llvm::Module& module) {
            using expansion = std::pair<llvm::MemIntrinsic*, unsigned>;
            llvm::SmallVector<expansion> work;
            llvm::MapVector<llvm::Function*, llvm::SmallVector<expansion, 2>> copies;
            for (auto& intrinsic : module) {
                const auto id = intrinsic.getIntrinsicID();
                if (id != llvm::Intrinsic::memset && id != llvm::Intrinsic::memcpy && id != llvm::Intrinsic::memmove) continue;
                for (auto* user : intrinsic.users()) {
                    auto* op = llvm::dyn_cast<llvm::MemIntrinsic>(user);
                    if (!op || op->getCalledFunction() != &intrinsic) continue;
                    const auto stride = memory_stride(*op);
                    if (!stride) continue;
                    if (id == llvm::Intrinsic::memset) work.emplace_back(op, stride);
                    else copies[op->getFunction()].emplace_back(op, stride);
                }
            }

            // An unrolled copy or one advancing through a stream can touch
            // much more data than its block size suggests. Only specialize
            // a single repeated transfer between loop-invariant addresses.
            for (auto& [fn, candidates] : copies) {
                llvm::DominatorTree dom(*fn);
                llvm::LoopInfo loops(dom);
                llvm::DenseMap<const llvm::Loop*, unsigned> counts;
                for (const auto& candidate : candidates)
                    ++counts[loops.getLoopFor(candidate.first->getParent())];
                for (auto [op, stride] : candidates) {
                    auto* loop = loops.getLoopFor(op->getParent());
                    if (loop && counts[loop] == 1 && loop->hasLoopInvariantOperands(op)) work.emplace_back(op, stride);
                }
            }

            for (auto [operation, stride] : work) {
                auto* entry = operation->getParent();
                auto* end = entry->splitBasicBlock(operation, "memory.end");
                entry->getTerminator()->eraseFromParent();
                auto* fallback = llvm::BasicBlock::Create(module.getContext(), "memory.fallback", operation->getFunction(), end);
                auto* loop = llvm::BasicBlock::Create(module.getContext(), "memory.aligned", operation->getFunction(), end);
                auto* exit = llvm::IRBuilder<>(fallback).CreateBr(end);
                operation->moveBefore(*fallback, exit->getIterator());

                llvm::IRBuilder<> ir(entry);
                auto* dst = operation->getRawDest();
                auto* to = ir.CreatePtrToInt(dst, ir.getInt64Ty());
                llvm::Value* addresses = to;
                llvm::Value* safe = ir.getTrue();
                llvm::Value* source = nullptr;
                llvm::Value* fill = nullptr;
                if (auto* transfer = llvm::dyn_cast<llvm::MemTransferInst>(operation)) {
                    source = transfer->getRawSource();
                    auto* from = ir.CreatePtrToInt(source, ir.getInt64Ty());
                    addresses = ir.CreateOr(to, from);
                    if (llvm::isa<llvm::MemMoveInst>(transfer)) {
                        // Unsigned subtraction permits dst < src and disjoint
                        // regions. Only a forward overwrite needs memmove.
                        auto* distance = ir.CreateSub(to, from);
                        safe = ir.CreateICmpUGE(distance, operation->getLength());
                    }
                } else {
                    fill = ir.CreateVectorSplat(16, llvm::cast<llvm::MemSetInst>(operation)->getValue());
                }
                auto* aligned = ir.CreateIsNull(ir.CreateAnd(addresses, ir.getInt64(15)));
                ir.CreateCondBr(ir.CreateAnd(safe, aligned), loop, fallback);

                ir.SetInsertPoint(loop);
                auto* index = ir.CreatePHI(ir.getInt64Ty(), 2);
                index->addIncoming(ir.getInt64(0), entry);
                auto* base = ir.CreateGEP(ir.getInt8Ty(), dst, index);
                llvm::SmallVector<llvm::Value*, 8> blocks;
                if (source) {
                    auto* src = ir.CreateGEP(ir.getInt8Ty(), source, index);
                    auto* block = llvm::FixedVectorType::get(ir.getInt8Ty(), 16);
                    for (unsigned i = 0; i < stride; i += 16)
                        blocks.push_back(ir.CreateAlignedLoad(block, ir.CreateConstGEP1_64(ir.getInt8Ty(), src, i), llvm::Align(16)));
                }
                for (unsigned i = 0; i < stride; i += 16)
                    ir.CreateAlignedStore(source ? blocks[i / 16] : fill, ir.CreateConstGEP1_64(ir.getInt8Ty(), base, i), llvm::Align(16));
                auto* next = ir.CreateAdd(index, ir.getInt64(stride));
                index->addIncoming(next, loop);
                ir.CreateCondBr(ir.CreateICmpEQ(next, operation->getLength()), end, loop);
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

        void apply_register_policy(llvm::Module& module, const llvm::TargetMachine& target, const native_options& options) {
            if (options.red_zone && options.simd) return;
            for (auto& fn : module) {
                if (fn.isDeclaration()) continue;
                if (!options.red_zone) fn.addFnAttr(llvm::Attribute::NoRedZone);
                if (!options.simd) {
                    fn.addFnAttr(llvm::Attribute::NoImplicitFloat);
                    fn.addFnAttr("target-features", target.getTargetFeatureString());
                }
            }
        }

        bool requires_fp_registers(llvm::Type* type) {
            if (type->isFloatingPointTy() || type->isVectorTy()) return true;
            if (type->isStructTy() || type->isArrayTy())
                return llvm::any_of(type->subtypes(), requires_fp_registers);
            return false;
        }

        bool uses_fp_registers(const llvm::Function& fn) {
            const auto invalid = [](const llvm::Instruction& op) {
                return requires_fp_registers(op.getType()) ||
                    llvm::any_of(op.operands(), [](const llvm::Use& input) { return requires_fp_registers(input->getType()); });
            };
            return llvm::any_of(fn.getFunctionType()->subtypes(), requires_fp_registers) || llvm::any_of(llvm::instructions(fn), invalid);
        }

        // An import brings in a complete namespace, e.g. the integer clock
        // also brings duration.seconds_f64. Only the embedded library may
        // drop unused operations that have no ABI on a scalar-only target.
        void localize_fp_library_functions(llvm::Module& module, const compilation_context& compilation) {
            llvm::SmallPtrSet<llvm::Function*, 32> library;
            llvm::SmallVector<llvm::Function*> work;
            for (const auto& [name, id] : compilation.functions) {
                if (compilation.module(id.file_index) != "$std" || compilation.function_syntax(id).external()) continue;
                for (const auto instance : compilation.runtime_instances(id)) {
                    auto* fn = module.getFunction(compilation.runtime_name(id, instance));
                    if (!fn || fn->isDeclaration() || !library.insert(fn).second) continue;
                    if (uses_fp_registers(*fn)) work.push_back(fn);
                }
            }
            while (!work.empty()) {
                auto* fn = work.pop_back_val();
                if (!library.erase(fn)) continue;
                fn->setLinkage(llvm::GlobalValue::InternalLinkage);
                for (auto* user : fn->users())
                    if (auto* op = llvm::dyn_cast<llvm::Instruction>(user)) work.push_back(op->getFunction());
            }
        }

        // Reject unsupported ABIs before instruction selection. A backend
        // error here can otherwise abort the entire compiler process.
        void check_register_policy(const llvm::Module& module, const language_pack& language) {
            for (const auto& fn : module) {
                if (!fn.isDeclaration() && uses_fp_registers(fn))
                    throw std::invalid_argument(language(msg::native_simd_abi, fn.getName().str()));
            }
        }

        // Inlining can join present and empty optional values before the
        // caller tests the tag. Expose constant tags on the incoming edges
        // so LLVM can bypass the join without speculating payload reads.
        struct simplify_optional_tests : llvm::PassInfoMixin<simplify_optional_tests> {
            static bool split(llvm::BasicBlock& block) {
                using namespace llvm::PatternMatch;
                if (!llvm::isa<llvm::PHINode>(block.front())) return false;
                llvm::Value* condition;
                llvm::BasicBlock* yes;
                llvm::BasicBlock* no;
                if (!match(block.getTerminator(), m_Br(m_Value(condition), yes, no))) return false;
                auto* tag = llvm::dyn_cast<llvm::ExtractValueInst>(condition);
                if (!tag || tag->getNumIndices() != 1 || tag->getIndices()[0] != 0) return false;
                auto* join = llvm::dyn_cast<llvm::PHINode>(tag->getAggregateOperand());
                if (!join || join->getParent() != &block) return false;
                auto* type = llvm::dyn_cast<llvm::StructType>(join->getType());
                if (!type || type->getNumElements() != 2) return false;

                llvm::SmallVector<llvm::ConstantInt*, 4> flags;
                for (auto& value : join->incoming_values()) {
                    auto* flag = llvm::dyn_cast_or_null<llvm::ConstantInt>(llvm::FindInsertedValue(value.get(), { 0 }));
                    if (!flag) return false;
                    flags.push_back(flag);
                }
                llvm::IRBuilder<> builder(join);
                auto* present = builder.CreatePHI(tag->getType(), join->getNumIncomingValues(), "present");
                for (unsigned i = 0; i < flags.size(); ++i) present->addIncoming(flags[i], join->getIncomingBlock(i));
                tag->replaceAllUsesWith(present);
                tag->eraseFromParent();
                return true;
            }

            llvm::PreservedAnalyses run(llvm::Function& fn, llvm::FunctionAnalysisManager&) {
                if (fn.getSubprogram() || fn.hasFnAttribute("jvav.constant_time") || fn.hasFnAttribute("jvav.crypto_primitive"))
                    return llvm::PreservedAnalyses::all();
                bool changed = false;
                for (auto& block : fn) changed |= split(block);
                if (!changed) return llvm::PreservedAnalyses::all();
                llvm::PreservedAnalyses kept;
                kept.preserveSet<llvm::CFGAnalyses>();
                return kept;
            }
        };

        // After inlining an inverse conversion, the equality assumption
        // and its caller can have separate copies of the same arithmetic.
        // Merge those copies before reassociation separates their terms.
        struct simplify_assumed_equalities : llvm::PassInfoMixin<simplify_assumed_equalities> {
            llvm::PreservedAnalyses run(llvm::Function& fn, llvm::FunctionAnalysisManager& analyses) {
                auto* cache = analyses.getCachedResult<llvm::AssumptionAnalysis>(fn);
                if (!cache) return llvm::PreservedAnalyses::all();
                for (llvm::Value* entry : cache->assumptions()) {
                    auto* assume = llvm::dyn_cast_or_null<llvm::AssumeInst>(entry);
                    if (!assume) continue;
                    auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(assume->getArgOperand(0));
                    if (!cmp || cmp->getPredicate() != llvm::ICmpInst::ICMP_EQ || !cmp->getOperand(0)->getType()->isIntegerTy()) continue;
                    if (!llvm::isa<llvm::Instruction>(cmp->getOperand(0)) || !llvm::isa<llvm::Instruction>(cmp->getOperand(1))) continue;
                    return llvm::EarlyCSEPass().run(fn, analyses);
                }
                return llvm::PreservedAnalyses::all();
            }
        };

        // NEON lowers x ^ ((x ^ y) & mask) to a bitwise select. For
        // eight inputs, processing two vectors together lets the backend
        // pair the loads and overlap independent levels of the select tree.
        struct interleave_bit_selects : llvm::PassInfoMixin<interleave_bit_selects> {
            static bool candidate(llvm::Loop& loop) {
                using namespace llvm::PatternMatch;
                if (loop.getNumBlocks() != 1 || llvm::hasVectorizeTransformation(&loop) != llvm::TM_Unspecified) return false;
                if (llvm::findOptionMDForLoop(&loop, "llvm.loop.interleave.count") || llvm::findOptionMDForLoop(&loop, "llvm.loop.vectorize.width") ||
                    llvm::findOptionMDForLoop(&loop, "llvm.loop.vectorize.scalable.enable")) return false;

                unsigned loads = 0, stores = 0, selects = 0;
                for (auto& op : *loop.getHeader()) {
                    if (auto* load = llvm::dyn_cast<llvm::LoadInst>(&op)) {
                        if (!load->isSimple() || !load->getType()->isIntegerTy(64)) return false;
                        ++loads;
                    } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&op)) {
                        if (!store->isSimple() || !store->getValueOperand()->getType()->isIntegerTy(64)) return false;
                        ++stores;
                    } else if (op.mayReadOrWriteMemory() || op.mayHaveSideEffects()) return false;

                    llvm::Value *mask, *x, *y;
                    if (!op.getType()->isIntegerTy(64) || !op.hasOneUse() || !match(&op, m_c_And(m_Xor(m_Value(x), m_Value(y)), m_Value(mask)))) continue;
                    if (loop.isLoopInvariant(mask) && match(*op.user_begin(), m_c_Xor(m_Specific(&op), m_CombineOr(m_Specific(x), m_Specific(y))))) ++selects;
                }
                // One additional load is allowed for a destination accumulator.
                return stores == 1 && (loads == 8 || loads == 9) && selects == 7;
            }

            llvm::PreservedAnalyses run(llvm::Function& fn, llvm::FunctionAnalysisManager& analyses) {
                if (fn.getSubprogram() || fn.hasOptSize() || fn.hasFnAttribute("jvav.crypto_primitive") || fn.hasFnAttribute("jvav.constant_time")) return llvm::PreservedAnalyses::all();
                bool changed = false;
                for (auto* loop : analyses.getResult<llvm::LoopAnalysis>(fn).getLoopsInPreorder()) {
                    if (!candidate(*loop)) continue;
                    llvm::addStringMetadataToLoop(loop, "llvm.loop.interleave.count", 2);
                    changed = true;
                }
                return changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all();
            }
        };

        // Recover narrow data lanes and simple recurrences after LLVM has
        // widened address arithmetic and inserted poison barriers.
        struct simplify_integer_loops : llvm::PassInfoMixin<simplify_integer_loops> {
            static bool narrow_offsets(llvm::Loop& loop, llvm::BasicBlock& entry, llvm::BasicBlock& latch) {
                using namespace llvm::PatternMatch;
                auto* index = loop.getCanonicalInductionVariable();
                if (!index) return false;
                bool changed = false;
                llvm::IRBuilder<> init(entry.getTerminator());
                for (auto& op : llvm::make_early_inc_range(latch)) {
                    auto* trunc = llvm::dyn_cast<llvm::TruncInst>(&op);
                    if (!trunc || !trunc->getType()->isIntegerTy() || !op.getDataLayout().isLegalInteger(trunc->getType()->getIntegerBitWidth())) continue;
                    llvm::Instruction* add;
                    llvm::Value* offset;
                    auto sum = m_CombineAnd(m_Instruction(add), m_OneUse(m_c_Add(m_Specific(index), m_Value(offset))));
                    if (!match(trunc->getOperand(0), sum) || !loop.isLoopInvariant(offset)) continue;

                    // Addition commutes with truncation modulo 2^width. Keep
                    // the wide index for addressing, and drop any nowrap flags.
                    llvm::IRBuilder<> builder(trunc);
                    auto* type = trunc->getType();
                    auto* base = init.CreateTrunc(offset, type);
                    trunc->replaceAllUsesWith(builder.CreateAdd(builder.CreateTrunc(index, type), base));
                    trunc->eraseFromParent();
                    add->eraseFromParent();
                    changed = true;
                }
                return changed;
            }

            static bool expose_sum(llvm::PHINode& acc, llvm::BasicBlock& entry, llvm::BasicBlock& latch) {
                using namespace llvm::PatternMatch;
                if (!acc.getType()->isIntegerTy() || acc.getNumIncomingValues() != 2 || !acc.hasOneUse()) return false;
                auto* frozen = llvm::dyn_cast<llvm::FreezeInst>(acc.getIncomingValueForBlock(&latch));
                if (!frozen || frozen->getParent() != &latch) return false;
                auto* add = llvm::dyn_cast<llvm::BinaryOperator>(frozen->getOperand(0));
                llvm::Value* term;
                if (!add || add->getParent() != &latch || !match(add, m_OneUse(m_c_Add(m_Specific(&acc), m_Value(term))))) return false;
                if (add->hasNoSignedWrap() || add->hasNoUnsignedWrap()) return false;

                // With a frozen seed and term, wrapping addition cannot
                // produce poison. Keep freeze off the reduction backedge.
                llvm::IRBuilder<> init(entry.getTerminator()), builder(add);
                acc.setIncomingValueForBlock(&entry, init.CreateFreeze(acc.getIncomingValueForBlock(&entry)));
                add->setOperand(add->getOperand(0) == term ? 0 : 1, builder.CreateFreeze(term));
                frozen->replaceAllUsesWith(add);
                frozen->eraseFromParent();
                return true;
            }

            llvm::PreservedAnalyses run(llvm::Function& fn, llvm::FunctionAnalysisManager& analyses) {
                if (fn.getSubprogram() || fn.hasOptSize() || fn.hasFnAttribute("jvav.crypto_primitive") || fn.hasFnAttribute("jvav.constant_time")) return llvm::PreservedAnalyses::all();
                bool changed = false;
                for (auto* loop : analyses.getResult<llvm::LoopAnalysis>(fn).getLoopsInPreorder()) {
                    auto* entry = loop->getLoopPreheader();
                    auto* latch = loop->getLoopLatch();
                    if (!entry || !latch) continue;
                    changed |= narrow_offsets(*loop, *entry, *latch);
                    for (auto& acc : loop->getHeader()->phis()) changed |= expose_sum(acc, *entry, *latch);
                }
                return changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all();
            }
        };

        // When every prefix fits in 32 bits, sum in the input lanes and
        // widen just once on exit. Otherwise LLVM widens every vector of
        // counts or flags before adding it to the 64-bit accumulator.
        struct optimize_integer_sums : llvm::PassInfoMixin<optimize_integer_sums> {
            explicit optimize_integer_sums(bool use_neon) : neon(use_neon) {}
            bool neon;

            struct reduction {
                llvm::BasicBlock* entry;
                llvm::PHINode* accumulator;
                llvm::BinaryOperator* update;
                llvm::PHINode* result;
                llvm::Value* term;
            };

            static bool terms_fit(llvm::Value* term, const llvm::DataLayout& layout, uint64_t limit) {
                auto fits = [&](llvm::Value* value) {
                    return llvm::computeKnownBits(value, layout).getMaxValue().getZExtValue() <= limit;
                };
                if (fits(term)) return true;

                // A join can exceed the depth of the known-bits query even
                // when each predecessor independently proves the bound.
                auto* extend = llvm::dyn_cast<llvm::ZExtInst>(term);
                auto* choice = extend ? llvm::dyn_cast<llvm::PHINode>(extend->getOperand(0)) : nullptr;
                return choice && choice->getNumIncomingValues() == 2 && llvm::all_of(choice->incoming_values(), fits);
            }

            static void narrow(const reduction& sum) {
                auto* latch = sum.update->getParent();
                llvm::IRBuilder<> builder(sum.accumulator);
                auto* word = builder.getInt32Ty();
                auto* acc = builder.CreatePHI(word, 2);
                acc->addIncoming(builder.getInt32(0), sum.entry);
                builder.SetInsertPoint(sum.update);
                llvm::Value* term;
                if (auto* extend = llvm::dyn_cast<llvm::ZExtInst>(sum.term)) {
                    term = builder.CreateZExtOrTrunc(extend->getOperand(0), word);
                } else if (auto* choice = llvm::dyn_cast<llvm::SelectInst>(sum.term)) {
                    term = builder.CreateSelect(choice->getCondition(), builder.CreateTrunc(choice->getTrueValue(), word), builder.CreateTrunc(choice->getFalseValue(), word));
                } else {
                    term = builder.CreateTrunc(sum.term, word);
                }
                auto* next = builder.CreateAdd(acc, term, "", true);
                acc->addIncoming(next, latch);
                builder.SetInsertPoint(sum.result);
                auto* out = builder.CreatePHI(word, 1);
                out->addIncoming(next, latch);
                builder.SetInsertPoint(&*sum.result->getParent()->getFirstInsertionPt());
                sum.result->replaceAllUsesWith(builder.CreateZExt(out, builder.getInt64Ty()));
                sum.result->eraseFromParent();
                sum.accumulator->setIncomingValueForBlock(latch, builder.getInt64(0));
                sum.update->eraseFromParent();
                sum.accumulator->eraseFromParent();
            }

            // NEON can accumulate both halves of four i32 inputs with
            // SADDW and SADDW2 (or their unsigned forms). Leave memory
            // loops and explicit vectorization hints to LLVM.
            static bool prefer_full_width(llvm::Loop& loop, llvm::Value* term) {
                using namespace llvm::PatternMatch;
                llvm::Value* input;
                if (!match(term, m_ZExtOrSExt(m_Value(input))) || !input->getType()->isIntegerTy(32)) return false;
                if (loop.getNumBlocks() > 2 || llvm::hasVectorizeTransformation(&loop) != llvm::TM_Unspecified) return false;
                if (llvm::findOptionMDForLoop(&loop, "llvm.loop.vectorize.width") || llvm::findOptionMDForLoop(&loop, "llvm.loop.vectorize.scalable.enable")) return false;
                for (auto* block : loop.blocks()) {
                    for (auto& operation : *block) {
                        if (operation.mayReadOrWriteMemory() || operation.mayHaveSideEffects()) return false;
                    }
                }
                llvm::addStringMetadataToLoop(&loop, "llvm.loop.vectorize.width", 4);
                return true;
            }

            llvm::PreservedAnalyses run(llvm::Function& fn, llvm::FunctionAnalysisManager& analyses) {
                using namespace llvm::PatternMatch;
                if (fn.getSubprogram() || fn.hasFnAttribute("jvav.crypto_primitive")) return llvm::PreservedAnalyses::all();
                llvm::SmallVector<reduction, 4> sums;
                bool changed = false;
                const bool widen = neon && !fn.hasOptSize() && !fn.hasFnAttribute("jvav.constant_time");
                for (auto* loop : analyses.getResult<llvm::LoopAnalysis>(fn).getLoopsInPreorder()) {
                    auto* latch = loop->getLoopLatch();
                    auto* entry = loop->getLoopPreheader();
                    auto* exit = loop->getUniqueExitBlock();
                    if (!entry || !latch || !exit || exit->getFirstInsertionPt() == exit->end() || exit->isEHPad()) continue;
                    auto* exiting = exit->getSinglePredecessor();
                    if (exiting != latch && (!widen || exiting != loop->getHeader())) continue;
                    // A loop that checks the iterator before advancing exports
                    // the old accumulator. Only narrow a completed update.
                    const bool rotated = exiting == latch;
                    for (auto& acc : loop->getHeader()->phis()) {
                        if (!acc.getType()->isIntegerTy(64) || acc.getNumIncomingValues() != 2) continue;
                        auto* next = llvm::dyn_cast<llvm::BinaryOperator>(acc.getIncomingValueForBlock(latch));
                        if (!next || next->getParent() != latch) continue;
                        llvm::Value* term;
                        if (!match(next, m_c_Add(m_Specific(&acc), m_Value(term))) || loop->isLoopInvariant(term)) continue;
                        llvm::Instruction* last = &acc;
                        llvm::Instruction* feedback = next;
                        if (rotated) std::swap(last, feedback);
                        if (!last->hasNUses(2) || !feedback->hasOneUse()) continue;
                        auto* other = *last->user_begin() == feedback ? *std::next(last->user_begin()) : *last->user_begin();
                        auto* result = llvm::dyn_cast<llvm::PHINode>(other);
                        if (!result || result->getParent() != exit || result->getNumIncomingValues() != 1) continue;
                        const auto trips = analyses.getResult<llvm::ScalarEvolutionAnalysis>(fn).getSmallConstantTripCount(loop);
                        // Leave short loops to full unrolling.
                        if (rotated && trips >= 32 && match(acc.getIncomingValueForBlock(entry), m_Zero()) && terms_fit(term, fn.getDataLayout(), UINT32_MAX / trips)) {
                            sums.push_back({entry, &acc, next, result, term});
                            continue;
                        }

                        if (widen && trips >= 64) changed |= prefer_full_width(*loop, term);
                    }
                }
                // Finish all ScalarEvolution queries before changing any recurrence.
                for (const auto& sum : sums) narrow(sum);
                return sums.empty() && !changed ? llvm::PreservedAnalyses::all() : llvm::PreservedAnalyses::none();
            }
        };

        // (x * stride + offset) % divisor is independent of x when the
        // stride is a multiple of the divisor. Both operations must be
        // nonwrapping since the integer range need not divide evenly.
        struct simplify_stride_remainder : llvm::PassInfoMixin<simplify_stride_remainder> {
            llvm::PreservedAnalyses run(llvm::Function& fn, llvm::FunctionAnalysisManager&) {
                using namespace llvm::PatternMatch;
                if (fn.getSubprogram() || fn.hasFnAttribute("jvav.constant_time") || fn.hasFnAttribute("jvav.crypto_primitive"))
                    return llvm::PreservedAnalyses::all();
                bool changed = false;
                for (auto& op : llvm::instructions(fn)) {
                    if (op.getOpcode() != llvm::Instruction::URem || !op.getType()->isIntegerTy() || op.use_empty()) continue;
                    llvm::ConstantInt *stride, *offset, *divisor;
                    if (!match(&op, m_URem(m_NUWAdd(m_NUWMul(m_Value(), m_ConstantInt(stride)), m_ConstantInt(offset)), m_ConstantInt(divisor)))) continue;
                    if (divisor->isZero() || !stride->getValue().urem(divisor->getValue()).isZero()) continue;
                    op.replaceAllUsesWith(llvm::ConstantInt::get(fn.getContext(), offset->getValue().urem(divisor->getValue())));
                    changed = true;
                }
                return changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all();
            }
        };

        // A nonzero signed remainder has the sign of the dividend.
        // Use that sign directly before vectorization separates the two
        // tests. For division by a power of two the dividend's sign and
        // low bits already give a cheap test for rounding down.
        struct simplify_remainder_sign : llvm::PassInfoMixin<simplify_remainder_sign> {
            llvm::PreservedAnalyses run(llvm::Function& fn, llvm::FunctionAnalysisManager&) {
                using namespace llvm::PatternMatch;
                using Cmp = llvm::ICmpInst;
                if (fn.getSubprogram() || fn.hasFnAttribute("jvav.crypto_primitive")) return llvm::PreservedAnalyses::all();
                bool changed = false;
                for (auto& op : llvm::instructions(fn)) {
                    if (op.getOpcode() != llvm::Instruction::And || !op.getType()->isIntegerTy(1) || op.use_empty()) continue;
                    llvm::Value *rem, *sign, *dividend;
                    llvm::ConstantInt* divisor;
                    if (!match(&op, m_c_And(m_SpecificICmp(Cmp::ICMP_NE, m_Value(rem), m_Zero()), m_Value(sign)))) continue;
                    if (!match(rem, m_SRem(m_Value(dividend), m_ConstantInt(divisor))) || !divisor->getValue().isStrictlyPositive()) continue;
                    // SRem can canonicalize a negative divisor to its absolute
                    // value. Only fold a quotient/remainder pair that can share
                    // the same division when the remainder is expanded.
                    auto* instruction = llvm::dyn_cast<llvm::BinaryOperator>(rem);
                    auto* quotient = instruction ? instruction->getPrevNode() : nullptr;
                    if (!quotient || !match(quotient, m_SDiv(m_Specific(dividend), m_Specific(divisor)))) continue;
                    const bool negative = match(sign, m_SpecificICmp(Cmp::ICMP_SLT, m_Specific(dividend), m_Zero()));
                    if (negative && divisor->getValue().isPowerOf2()) continue;
                    if (!negative && !match(sign, m_SpecificICmp(Cmp::ICMP_SGT, m_Specific(dividend), m_AllOnes()))) continue;
                    llvm::IRBuilder<> builder(&op);
                    op.replaceAllUsesWith(builder.CreateICmp(negative ? Cmp::ICMP_SLT : Cmp::ICMP_SGT, rem, llvm::Constant::getNullValue(rem->getType())));
                    changed = true;
                }
                return changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all();
            }
        };

        // On Apple Silicon a failed LSE compare-exchange can occupy the
        // cache line longer than a load. This applies to repeated attempts
        // to publish a changing value into the same sentinel-valued slot.
        // Leave fixed lock transitions and changing expectations alone.
        struct probe_compare_exchange : llvm::PassInfoMixin<probe_compare_exchange> {
            static void probe(llvm::AtomicCmpXchgInst& cas) {
                auto* before = cas.getParent();
                llvm::IRBuilder<> b(&cas);
                auto* expected = cas.getCompareOperand();
                auto load = [&](llvm::AtomicOrdering order) {
                    auto* result = b.CreateAlignedLoad(expected->getType(), cas.getPointerOperand(), cas.getAlign());
                    result->setAtomic(order, cas.getSyncScopeID());
                    return result;
                };

                // A relaxed hint avoids a second acquire on a successful
                // exchange. A failure must report a value actually observed
                // with the requested failure ordering. Recheck the comparison
                // after that load, since another writer may have restored it.
                llvm::Value* observed = load(llvm::AtomicOrdering::Monotonic);
                if (cas.getFailureOrdering() != llvm::AtomicOrdering::Monotonic) {
                    auto* mismatch = llvm::SplitBlockAndInsertIfThen(b.CreateICmpNE(observed, expected), &cas, false);
                    b.SetInsertPoint(mismatch);
                    auto* confirmed = load(cas.getFailureOrdering());
                    b.SetInsertPoint(&cas);
                    auto* current = b.CreatePHI(expected->getType(), 2);
                    current->addIncoming(confirmed, mismatch->getParent());
                    current->addIncoming(expected, before);
                    observed = current;
                    before = cas.getParent();
                }
                auto* failed = b.CreateInsertValue(llvm::Constant::getNullValue(cas.getType()), observed, 0);
                auto* attempt = llvm::SplitBlockAndInsertIfThen(b.CreateICmpEQ(observed, expected), &cas, false);
                b.SetInsertPoint(&cas);
                auto* result = b.CreatePHI(cas.getType(), 2);
                cas.moveBefore(*attempt->getParent(), attempt->getIterator());
                cas.replaceAllUsesWith(result);
                result->addIncoming(failed, before);
                result->addIncoming(&cas, attempt->getParent());
            }

            llvm::PreservedAnalyses run(llvm::Function& fn, llvm::FunctionAnalysisManager& analyses) {
                llvm::SmallVector<llvm::AtomicCmpXchgInst*> sites;
                for (auto& op : llvm::instructions(fn)) {
                    auto* cas = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&op);
                    if (!cas || cas->isVolatile() || cas->isWeak() || !llvm::isa<llvm::ConstantInt>(cas->getCompareOperand())) continue;
                    auto* loop = analyses.getResult<llvm::LoopAnalysis>(fn).getLoopFor(cas->getParent());
                    if (loop && loop->isLoopInvariant(cas->getPointerOperand()) && !loop->isLoopInvariant(cas->getNewValOperand()))
                        sites.push_back(cas);
                }
                for (auto* cas : sites) probe(*cas);
                return sites.empty() ? llvm::PreservedAnalyses::all() : llvm::PreservedAnalyses::none();
            }
        };

        struct optimization_pipeline {
            llvm::PassInstrumentationCallbacks callbacks;
            llvm::OptNoneInstrumentation opt_none{false};
            // Proxies in the outer managers refer to the inner managers.
            llvm::LoopAnalysisManager loops;
            llvm::FunctionAnalysisManager functions;
            llvm::CGSCCAnalysisManager call_graph;
            llvm::ModuleAnalysisManager modules;
            llvm::PassBuilder builder;

            static llvm::PipelineTuningOptions tuning(bool simd) {
                llvm::PipelineTuningOptions options;
                if (!simd) {
                    options.LoopVectorization = false;
                    options.SLPVectorization = false;
                }
                return options;
            }

            optimization_pipeline(llvm::TargetMachine& target, llvm_optimization optimization, bool simd, llvm_observer* progress, unsigned partition = 0)
                : builder(&target, tuning(simd), std::nullopt, &callbacks) {
                // The new pass manager relies on this callback to honor optnone
                // on constant_time functions, even in optimized modules.
                opt_none.registerCallbacks(callbacks);
                if (progress && progress->track_passes()) {
                    using clock = std::chrono::steady_clock;
                    callbacks.registerBeforeNonSkippedPassCallback([progress, partition, next = clock::time_point{}](llvm::StringRef name, const llvm::Any& unit) mutable {
                        // Sample locally so parallel passes do not contend on the
                        // terminal lock for every instruction-level transformation.
                        if (partition) {
                            const auto now = clock::now();
                            if (now < next) return;
                            next = now + std::chrono::milliseconds(40);
                        }
                        const auto* function = llvm::any_cast<const llvm::Function*>(&unit);
                        const auto symbol = function ? std::string_view((*function)->getName()) : std::string_view{};
                        if (partition) progress->partition_work(partition, std::string_view(name), symbol);
                        else progress->optimization_pass(std::string_view(name), symbol);
                    });
                }

                if (optimization == llvm_optimization::O3) {
                    const auto& triple = target.getTargetTriple();
                    const bool apple_lse = triple.getArch() == llvm::Triple::aarch64 && triple.isMacOSX() && mc_table(target.getMCSubtargetInfo()).checkFeatures("+lse");
                    builder.registerPeepholeEPCallback([](llvm::FunctionPassManager& passes, llvm::OptimizationLevel) {
                        passes.addPass(simplify_assumed_equalities{});
                        passes.addPass(simplify_stride_remainder{});
                        passes.addPass(simplify_optional_tests{});
                    });
                    builder.registerVectorizerStartEPCallback([apple_lse, simd, neon = triple.isAArch64()](llvm::FunctionPassManager& passes, llvm::OptimizationLevel) {
                        passes.addPass(simplify_bound_updates{});
                        passes.addPass(simplify_remainder_sign{});
                        // Inlining and guard folding can expose invariant loads of
                        // array storage after the main loop optimization pipeline.
                        // Hoist them before the vectorizer estimates the loop cost.
                        if (simd) passes.addPass(llvm::createFunctionToLoopPassAdaptor(llvm::LICMPass(llvm::LICMOptions()), true));
                        if (simd) passes.addPass(simplify_integer_loops{});
                        if (simd) passes.addPass(optimize_integer_sums{neon});
                        if (apple_lse) passes.addPass(probe_compare_exchange{});
                    });
                }
                if (simd && target.getTargetTriple().isAArch64() && (optimization == llvm_optimization::O2 || optimization == llvm_optimization::O3)) {
                    builder.registerVectorizerStartEPCallback([](llvm::FunctionPassManager& passes, llvm::OptimizationLevel) {
                        passes.addPass(interleave_bit_selects{});
                    });
                }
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
            }

            void clear() {
                modules.clear();
                functions.clear();
                call_graph.clear();
                loops.clear();
            }
        };

        // A wide integer times one zero-extended word needs only one row
        // of products. Adjacent 128-bit terms overlap by 64 bits, so pack
        // alternate terms separately and propagate carries just once.
        void expand_word_products(llvm::Module& module) {
            const auto single_word = [](llvm::Value* value) {
                const auto* ext = llvm::dyn_cast<llvm::ZExtInst>(value);
                return ext && ext->getSrcTy()->getIntegerBitWidth() <= 64;
            };
            for (auto& fn : module) {
                if (fn.isDeclaration() || fn.hasFnAttribute(llvm::Attribute::OptimizeNone) || fn.hasFnAttribute("jvav.constant_time")) continue;
                for (auto& op : llvm::make_early_inc_range(llvm::instructions(fn))) {
                    if (op.getOpcode() != llvm::Instruction::Mul || !op.getType()->isIntegerTy()) continue;
                    const auto bits = op.getType()->getIntegerBitWidth();
                    // Bound the IR expansion to 128 products. Leave partial
                    // words and small multiplies to normal legalization.
                    if (bits < 256 || bits > 8192 || bits % 64 != 0) continue;
                    auto* wide = op.getOperand(0);
                    auto* word = op.getOperand(1);
                    if (single_word(wide)) std::swap(wide, word);
                    if (!single_word(word) || single_word(wide) || llvm::isa<llvm::Constant>(wide)) continue;
                    llvm::IRBuilder<> b(&op);
                    auto* factor = b.CreateTrunc(word, b.getInt128Ty());
                    llvm::Value* rows[2] = {llvm::ConstantInt::get(op.getType(), 0), llvm::ConstantInt::get(op.getType(), 0)};
                    for (unsigned i = 0; i < bits / 64; ++i) {
                        auto* limb = b.CreateTrunc(b.CreateLShr(wide, 64 * i), b.getInt64Ty());
                        auto* product = b.CreateMul(b.CreateZExt(limb, b.getInt128Ty()), factor);
                        auto* term = b.CreateShl(b.CreateZExt(product, op.getType()), 64 * i);
                        rows[i % 2] = b.CreateOr(rows[i % 2], term);
                    }
                    op.replaceAllUsesWith(b.CreateAdd(rows[0], rows[1]));
                    op.eraseFromParent();
                }
            }
        }

        llvm::SmallVector<llvm::Value*, 32> product_limbs(llvm::IRBuilder<>& b, llvm::Value* input) {
            const unsigned count = input->getType()->getIntegerBitWidth() / 64;
            llvm::SmallVector<llvm::Value*, 32> limbs;
            limbs.reserve(count);
            input = b.CreateFreeze(input);
            for (unsigned i = 0; i < count; ++i) {
                auto* word = b.CreateTrunc(b.CreateLShr(input, 64 * i), b.getInt64Ty());
                limbs.push_back(b.CreateZExt(word, b.getInt128Ty()));
            }
            return limbs;
        }

        // Accumulate one output limb at a time. Even with 128 input limbs,
        // a column and its incoming carry fit in three words. This avoids
        // keeping a wide partial product live for every row of the square.
        llvm::Value* build_square(llvm::IRBuilder<>& b, llvm::Value* input, llvm::IntegerType* type) {
            const unsigned count = input->getType()->getIntegerBitWidth() / 64;
            const unsigned columns = std::min(type->getBitWidth() / 64, 2 * count);
            auto* accumulator = b.getIntNTy(192);
            auto limbs = product_limbs(b, input);
            llvm::Value* carry = llvm::ConstantInt::get(accumulator, 0);
            llvm::Value* result = llvm::ConstantInt::get(type, 0);
            for (unsigned k = 0; k < columns; ++k) {
                // Each off-diagonal pair contributes twice to column i + j.
                llvm::Value* cross = llvm::ConstantInt::get(accumulator, 0);
                const unsigned first = k < count ? 0 : k + 1 - count;
                for (unsigned i = first; 2 * i < k; ++i) {
                    auto* term = b.CreateMul(limbs[i], limbs[k - i]);
                    cross = b.CreateAdd(cross, b.CreateZExt(term, accumulator));
                }
                auto* sum = b.CreateAdd(carry, b.CreateShl(cross, 1));
                if (k % 2 == 0) {
                    auto* x = limbs[k / 2];
                    sum = b.CreateAdd(sum, b.CreateZExt(b.CreateMul(x, x), accumulator));
                }
                auto* word = b.CreateTrunc(sum, b.getInt64Ty());
                result = b.CreateOr(result, b.CreateShl(b.CreateZExt(word, type), 64 * k));
                carry = b.CreateLShr(sum, 64);
            }
            return result;
        }

        // A packed row can have a deeper OR tree than KnownBits traverses.
        // Bound the walk to the number of limbs in the largest expansion.
        bool has_zero_low_word(llvm::Value* row, const llvm::DataLayout& layout) {
            llvm::SmallVector<llvm::Value*, 8> pending{row};
            unsigned terms = 1;
            while (!pending.empty()) {
                auto* value = pending.pop_back_val();
                if (auto* op = llvm::dyn_cast<llvm::BinaryOperator>(value); op && op->getOpcode() == llvm::Instruction::Or) {
                    if (++terms > 128) return false;
                    pending.push_back(op->getOperand(0));
                    pending.push_back(op->getOperand(1));
                } else if (llvm::computeKnownBits(value, layout).countMinTrailingZeros() < 64) {
                    return false;
                }
            }
            return true;
        }

        // After a one-word shift, a loop may still carry the zero high
        // word through its phi. Keep only the live limbs across iterations.
        // The addition itself still needs the original width for the carry.
        void trim_shifted_recurrence(llvm::Value* value, llvm::ZExtInst& update) {
            auto* phi = llvm::dyn_cast<llvm::PHINode>(value);
            if (!phi || phi->getNumIncomingValues() != 2) return;
            const unsigned back = phi->getIncomingValue(0) == &update ? 0 : 1;
            if (phi->getIncomingValue(back) != &update || phi->getIncomingBlock(back) != phi->getParent()) return;
            auto* initial = phi->getIncomingValue(1 - back);
            if (llvm::computeKnownBits(initial, phi->getModule()->getDataLayout()).countMinLeadingZeros() < 64) return;
            auto* entry = phi->getIncomingBlock(1 - back);
            if (entry->getSingleSuccessor() != phi->getParent()) return;
            auto* high = update.getSrcTy();
            llvm::IRBuilder<> b(entry->getTerminator());
            auto* seed = b.CreateTrunc(initial, high);
            b.SetInsertPoint(phi);
            auto* words = b.CreatePHI(high, 2);
            words->addIncoming(seed, entry);
            words->addIncoming(update.getOperand(0), phi->getIncomingBlock(back));
            b.SetInsertPoint(phi->getParent(), phi->getParent()->getFirstInsertionPt());
            phi->replaceAllUsesWith(b.CreateZExt(words, phi->getType()));
            phi->eraseFromParent();
        }

        // A row with a zero low word cannot affect the carry out of that
        // word. Add the other two rows first, then add the aligned row at
        // the narrower width so that overflow still wraps before the shift.
        bool narrow_shifted_sum(llvm::Instruction& shift, llvm::Value* left, llvm::Value* right, llvm::Value* last) {
            const auto& layout = shift.getModule()->getDataLayout();
            if (!has_zero_low_word(left, layout)) {
                if (!has_zero_low_word(right, layout)) return false;
                std::swap(left, right);
            }
            llvm::IRBuilder<> b(&shift);
            auto* high = b.getIntNTy(shift.getType()->getIntegerBitWidth() - 64);
            auto* sum = b.CreateAdd(right, last);
            auto* carry = b.CreateTrunc(b.CreateLShr(sum, 64), high);
            auto* row = b.CreateTrunc(b.CreateLShr(left, 64), high);
            auto* update = b.CreateZExt(b.CreateAdd(carry, row), shift.getType());
            shift.replaceAllUsesWith(update);
            if (auto* ext = llvm::dyn_cast<llvm::ZExtInst>(update)) trim_shifted_recurrence(right, *ext);
            shift.eraseFromParent();
            return true;
        }

        // Multiple wide rows compete for the same registers. Finish a block
        // of each row before moving on, carrying only the sum's upper word.
        // On AArch64 the extra carry work pays off for five or more inputs
        // at 2048 bits and above. Leave shorter chains to normal legalization.
        void split_wide_sum(llvm::Instruction& shift) {
            auto* type = llvm::dyn_cast<llvm::IntegerType>(shift.getType());
            if (!type) return;
            const unsigned bits = type->getBitWidth();
            if (bits < 1024 || bits > 8192 || bits % 64 != 0) return;
            const auto* amount = llvm::dyn_cast<llvm::ConstantInt>(shift.getOperand(1));
            if (!amount || !amount->equalsInt(64)) return;

            llvm::SmallVector<llvm::Instruction*, 4> adds;
            llvm::SmallVector<llvm::Value*, 5> inputs;
            auto* value = shift.getOperand(0);
            while (auto* add = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
                if (add->getOpcode() != llvm::Instruction::Add || add->getParent() != shift.getParent() || !add->hasOneUse()) break;
                adds.push_back(add);
                inputs.push_back(add->getOperand(1));
                value = add->getOperand(0);
            }
            if (adds.size() == 2 && narrow_shifted_sum(shift, value, inputs[1], inputs[0])) {
                for (auto* add : adds) add->eraseFromParent();
                return;
            }
            if (bits < 2048 || adds.size() < 4) return;
            inputs.push_back(value);
            std::reverse(inputs.begin(), inputs.end());

            llvm::IRBuilder<> b(&shift);
            constexpr unsigned block_bits = 12 * 64;
            llvm::Value* result = llvm::ConstantInt::get(type, 0);
            llvm::Value* carry = b.getInt64(0);
            for (unsigned offset = 0; offset < bits; offset += block_bits) {
                const unsigned width = std::min(block_bits, bits - offset);
                const bool last = offset + width == bits;
                auto* block = b.getIntNTy(width);
                // One extra word holds the carry from all rows. The final
                // block wraps at the original width before the logical shift.
                auto* acc = last ? block : b.getIntNTy(width + 64);
                auto* sum = b.CreateZExt(carry, acc);
                for (auto* input : inputs) {
                    auto* part = b.CreateTrunc(b.CreateLShr(input, offset), block);
                    sum = b.CreateAdd(sum, b.CreateZExt(part, acc));
                }
                if (!last) carry = b.CreateTrunc(b.CreateLShr(sum, width), b.getInt64Ty());
                auto* part = b.CreateZExt(b.CreateTrunc(sum, block), type);
                result = b.CreateOr(result, b.CreateShl(part, offset));
            }
            shift.setOperand(0, result);
            for (auto* add : adds) add->eraseFromParent();
        }

        // Group adjacent output columns so a carry chain can cover several
        // products without keeping a full intermediate row in registers.
        llvm::Value* build_multiply_add(llvm::IRBuilder<>& b, llvm::Value* left, llvm::Value* right, llvm::Value* addend) {
            auto* type = llvm::cast<llvm::IntegerType>(addend->getType());
            const unsigned columns = type->getBitWidth() / 64;
            auto x = product_limbs(b, left);
            auto y = product_limbs(b, right);
            addend = b.CreateFreeze(addend);
            llvm::Value* carry = b.getInt64(0);
            llvm::Value* result = llvm::ConstantInt::get(type, 0);
            constexpr unsigned block_words = 8;
            for (unsigned k = 0; k < columns; k += block_words) {
                const unsigned width = std::min(block_words, columns - k);
                auto* block = b.getIntNTy(width * 64);
                // Products starting at the last word can extend one word
                // past the block. Another word covers the sum of up to 128
                // such products per column. Drop bits outside the result.
                auto* acc = b.getIntNTy(std::min(width + 2, columns - k) * 64);
                auto* part = b.CreateTrunc(b.CreateLShr(addend, 64 * k), block);
                auto* sum = b.CreateZExt(part, acc);
                for (unsigned parity = 0; parity < 2; ++parity) {
                    llvm::Value* group = llvm::ConstantInt::get(acc, 0);
                    const unsigned first = k + parity < y.size() ? 0 : k + parity + 1 - y.size();
                    for (unsigned i = first; i < x.size() && i < k + width; ++i) {
                        // Terms two columns apart occupy disjoint 128-bit slots.
                        llvm::Value* row = llvm::ConstantInt::get(acc, 0);
                        for (unsigned r = parity; r < width; r += 2) {
                            if (k + r < i || k + r - i >= y.size()) continue;
                            auto* term = b.CreateMul(x[i], y[k + r - i]);
                            row = b.CreateOr(row, b.CreateShl(b.CreateZExtOrTrunc(term, acc), 64 * r));
                        }
                        group = b.CreateAdd(group, row);
                    }
                    sum = b.CreateAdd(sum, group);
                }
                sum = b.CreateAdd(sum, b.CreateZExtOrTrunc(carry, acc));
                auto* words = b.CreateZExt(b.CreateTrunc(sum, block), type);
                result = b.CreateOr(result, b.CreateShl(words, 64 * k));
                if (k + width < columns) carry = b.CreateLShr(sum, width * 64);
            }
            return result;
        }

        bool split_full_product(unsigned width, unsigned bits) {
            return width >= 3072 && width % 128 == 0 && bits == width * 2;
        }

        // One Karatsuba step for large full products. At smaller widths the
        // extra carry chains and live temporaries cost more than the saved
        // multiplies. Both halves and their sums have fixed, public widths.
        llvm::Value* build_full_product(llvm::IRBuilder<>& b, llvm::Value* left, llvm::Value* right, llvm::IntegerType* type) {
            const unsigned width = type->getBitWidth() / 2;
            auto* half = b.getIntNTy(width / 2);
            auto* full = b.getIntNTy(width);
            // A sum of halves needs one extra bit, and its product two.
            // Round both temporaries up to a whole limb.
            auto* extra = b.getIntNTy(width / 2 + 64);
            auto* mid = b.getIntNTy(width + 64);
            auto split = [&](llvm::Value* input) {
                input = b.CreateFreeze(input);
                auto* lo = b.CreateTrunc(input, half);
                auto* hi = b.CreateTrunc(b.CreateLShr(input, width / 2), half);
                auto* sum = b.CreateAdd(b.CreateZExt(lo, extra), b.CreateZExt(hi, extra));
                return std::array{lo, hi, sum};
            };
            auto product = [&](llvm::Value* x, llvm::Value* y, llvm::IntegerType* out) {
                if (x == y) return build_square(b, x, out);
                return build_multiply_add(b, x, y, llvm::ConstantInt::get(out, 0));
            };
            auto x = split(left);
            auto y = left == right ? x : split(right);
            auto* lo = product(x[0], y[0], full);
            auto* hi = product(x[1], y[1], full);
            auto* both = product(x[2], y[2], mid);
            auto* cross = b.CreateSub(both, b.CreateAdd(b.CreateZExt(lo, mid), b.CreateZExt(hi, mid)));
            auto* outer = b.CreateOr(b.CreateZExt(lo, type), b.CreateShl(b.CreateZExt(hi, type), width));
            return b.CreateAdd(outer, b.CreateShl(b.CreateZExt(cross, type), width / 2));
        }

        void combine_wide_multiply_add(llvm::Instruction& add) {
            using namespace llvm::PatternMatch;
            auto* type = llvm::dyn_cast<llvm::IntegerType>(add.getType());
            if (!type || type->getBitWidth() < 1024 || type->getBitWidth() > 8192 || type->getBitWidth() % 64 != 0) return;
            llvm::Instruction* product;
            llvm::Value* left;
            llvm::Value* right;
            llvm::Value* addend;
            llvm::IRBuilder<> b(&add);
            auto multiply = m_CombineAnd(m_Instruction(product), m_OneUse(m_Mul(m_Value(left), m_Value(right))));
            if (match(&add, m_c_Add(multiply, m_Value(addend)))) {
                if (product->getParent() != add.getParent()) return;
                if (auto* ext = llvm::dyn_cast<llvm::ZExtInst>(left)) left = ext->getOperand(0);
                if (auto* ext = llvm::dyn_cast<llvm::ZExtInst>(right)) right = ext->getOperand(0);
                if (left == right || llvm::isa<llvm::Constant>(left) || llvm::isa<llvm::Constant>(right)) return;
                const unsigned m = left->getType()->getIntegerBitWidth();
                const unsigned n = right->getType()->getIntegerBitWidth();
                // Bound the expansion to 4096 limb products.
                if (m < 512 || n < 512 || m % 64 != 0 || n % 64 != 0 || (m / 64) * (n / 64) > 4096) return;
                if (m == n && split_full_product(m, type->getBitWidth()))
                    add.replaceAllUsesWith(b.CreateAdd(build_full_product(b, left, right, type), addend));
                else
                    add.replaceAllUsesWith(build_multiply_add(b, left, right, addend));
                add.eraseFromParent();
                product->eraseFromParent();
                return;
            }

            // Word products were already split into two packed rows. When
            // the result is unpacked, start the first chain with the addend
            // so the two rows need not both be live. Leave shifted sums alone.
            if (type->getBitWidth() < 2048 || add.hasOneUse()) return;
            llvm::Instruction* rows;
            auto sum = m_CombineAnd(m_Instruction(rows), m_OneUse(m_Add(m_Value(left), m_Value(right))));
            if (!match(&add, m_Add(sum, m_Value(addend)))) return;
            if (rows->getParent() != add.getParent() || !match(left, m_Or(m_Value(), m_Value())) || !match(right, m_Or(m_Value(), m_Value()))) return;
            if (!has_zero_low_word(right, add.getModule()->getDataLayout())) return;
            add.replaceAllUsesWith(b.CreateAdd(b.CreateAdd(left, addend), right));
            add.eraseFromParent();
            rows->eraseFromParent();
        }

        // Run after common subexpression elimination can expose x * x and
        // reassociation has collected adjacent additions into chains.
        void optimize_wide_arithmetic(llvm::Module& module, bool aarch64) {
            fuse_wide_square_runs(module);
            for (auto& fn : module) {
                if (fn.isDeclaration() || fn.hasFnAttribute(llvm::Attribute::OptimizeNone) || fn.hasFnAttribute("jvav.constant_time")) continue;
                for (auto& op : llvm::make_early_inc_range(llvm::instructions(fn))) {
                    if (aarch64 && op.getOpcode() == llvm::Instruction::Add && !fn.hasFnAttribute("jvav.crypto_primitive")) {
                        combine_wide_multiply_add(op);
                        continue;
                    }
                    if (aarch64 && op.getOpcode() == llvm::Instruction::LShr) {
                        split_wide_sum(op);
                        continue;
                    }
                    if (op.getOpcode() != llvm::Instruction::Mul || op.getOperand(0) != op.getOperand(1)) continue;
                    auto* type = llvm::dyn_cast<llvm::IntegerType>(op.getType());
                    if (!type) continue;
                    // Leave small products to LLVM and bound quadratic IR growth.
                    const unsigned bits = type->getBitWidth();
                    if (bits < 1024 || bits > 8192 || bits % 64 != 0) continue;
                    auto* input = op.getOperand(0);
                    if (auto* ext = llvm::dyn_cast<llvm::ZExtInst>(input)) input = ext->getOperand(0);
                    const unsigned width = input->getType()->getIntegerBitWidth();
                    if (width < 512 || width % 64 != 0 || llvm::isa<llvm::Constant>(input)) continue;
                    llvm::IRBuilder<> b(&op);
                    if (aarch64 && split_full_product(width, bits) && !fn.hasFnAttribute("jvav.crypto_primitive"))
                        op.replaceAllUsesWith(build_full_product(b, input, input, type));
                    else
                        op.replaceAllUsesWith(build_square(b, input, type));
                    op.eraseFromParent();
                }
            }
        }

        void finish_optimizations(llvm::Module& module, llvm::TargetMachine& target, llvm_optimization optimization, bool simd) {
            // The language permits lock retention at every optimization level.
            retain_adjacent_locks(module);
            if ((optimization == llvm_optimization::O2 || optimization == llvm_optimization::O3) &&
                (target.getTargetTriple().isAArch64() || target.getTargetTriple().getArch() == llvm::Triple::x86_64))
                optimize_wide_arithmetic(module, target.getTargetTriple().isAArch64());
            if (simd && optimization == llvm_optimization::O3 && target.getTargetTriple().isAArch64())
                fold_literal_copies(module);
            if (simd && optimization == llvm_optimization::O3 && target.getTargetTriple().isMacOSX() && target.getTargetTriple().getArch() == llvm::Triple::aarch64)
                expand_aligned_memory(module);
        }

        llvm::ModulePassManager prelink_pipeline(optimization_pipeline& passes, llvm::OptimizationLevel level) {
            // The O3 Jvav loop rewrites consume the full module pipeline.
            if (level == llvm::OptimizationLevel::O3) return passes.builder.buildPerModuleDefaultPipeline(level);
            return passes.builder.buildLTOPreLinkDefaultPipeline(level);
        }

        void optimize_module_loops(llvm::Module& module, llvm::FunctionAnalysisManager& functions, const llvm::TargetMachine& target, bool simd) {
            if (simd) {
                vectorize_record_blocks(module, functions);
            }
            if (!target.getTargetTriple().isOSUnknown()) optimize_checked_fills(module, functions);
        }

        struct partition_plan {
            unsigned count = 1;
            bool thin_lto = false;
        };

        partition_plan prepare_module(llvm::Module& module, llvm::TargetMachine& target, llvm::OptimizationLevel level,
            llvm_optimization optimization, llvm_debug_report* report, bool executable, bool driver, bool simd, const language_pack& language, llvm_observer* progress, bool parallel, llvm::function_ref<std::unique_ptr<llvm::TargetMachine>()> make_target) {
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

            const bool try_thin_lto = parallel && thin_lto_enabled(optimization);
            bool entry_prepared = false;
            optimization_pipeline passes(target, optimization, simd, progress);
            if (!simd) {
                llvm::ModulePassManager prune;
                prune.addPass(llvm::GlobalDCEPass());
                prune.run(module, passes.modules);
            }
            auto& functions = passes.functions;
            if (target.getTargetTriple().isAArch64() || target.getTargetTriple().getArch() == llvm::Triple::x86_64)
                expand_word_products(module);
            if (level == llvm::OptimizationLevel::O0) {
                canonicalize_lock_operations(module, functions);
            } else {
                if (optimization == llvm_optimization::O3) {
                    split_local_record_arrays(module, functions);
                }
                elide_local_references(module, functions, optimization == llvm_optimization::O3);
                specialize_class_initializers(module, native_abi::new_pooled_class);
                specialize_class_initializers(module, native_abi::new_placed_class);
                specialize_counted_loads(module);
                functions.clear();
                if (progress) progress->generating(llvm_stage::module_passes);
                const unsigned count = executable && parallel ? partition_count(module, partition_output::ir) : 1;
                // Close the program while the entry, runtime and Jvav ABI
                // decisions are still visible. From here on a native partition
                // keeps its own IR through both optimization and emission.
                if (count > 1 && try_thin_lto) {
                    prepare_executable(module, language, driver);
                    entry_prepared = true;
                    passes.clear();
                    llvm::ModulePassManager early;
                    early.addPass(llvm::GlobalDCEPass());
                    early.addPass(llvm::IPSCCPPass());
                    early.addPass(llvm::GlobalOptPass());
                    early.addPass(llvm::GlobalDCEPass());
                    early.run(module, passes.modules);
                    // The fault leaf uses module assembly, which must stay with
                    // its handler. Discard unused library wrappers before emitting it.
                    lower_fault_transfers(module, language, !driver);
                    // Unused platform stubs can contain naked functions. Only
                    // surviving definitions constrain the final object split.
                    const auto workers = partition_count(module, partition_output::native);
                    if (workers > 1) return {.count = workers, .thin_lto = true};
                }
                if (count > 1 && !entry_prepared) {
                    passes.clear();
                    if (progress) progress->optimizing_partitions(count);
                    optimize_partitions(module, count, [&](unsigned index, llvm::Module& part) {
                        const unsigned number = index + 1;
                        if (progress) progress->partition_work(number, "Optimizing IR");
                        auto machine = make_target();
                        optimization_pipeline worker(*machine, optimization, simd, progress, number);
                        prelink_pipeline(worker, level).run(part, worker.modules);
                        if (progress) progress->partition_optimized(number);
                    });
                    verify_module(module, language);
                } else passes.builder.buildPerModuleDefaultPipeline(level).run(module, passes.modules);
                if (optimization == llvm_optimization::O3) optimize_module_loops(module, functions, target, simd);
            }

            if (executable) {
                // Once the normal Jvav pipeline has simplified the individual
                // functions, close the program over its process entry point.
                if (progress) progress->generating(llvm_stage::executable_passes);
                if (!entry_prepared) prepare_executable(module, language, driver);
                passes.clear();
                llvm::ModulePassManager finish;
                finish.addPass(llvm::GlobalDCEPass());
                finish.run(module, passes.modules);
                lower_fault_transfers(module, language, !driver);
                if (level != llvm::OptimizationLevel::O0) {
                    const unsigned count = parallel && !entry_prepared ? partition_count(module, partition_output::object) : 1;
                    if (count > 1) {
                        llvm::ModulePassManager early;
                        early.addPass(llvm::Annotation2MetadataPass());
                        early.addPass(llvm::ForceFunctionAttrsPass());
                        early.addPass(passes.builder.buildModuleSimplificationPipeline(level, llvm::ThinOrFullLTOPhase::None));
                        early.run(module, passes.modules);
                        return {.count = count};
                    }
                    passes.builder.buildPerModuleDefaultPipeline(level).run(module, passes.modules);
                }
            }

            finish_optimizations(module, target, optimization, simd);
            for (const auto& original : originals) {
                if (!original.instruction) record_optimization(*report, original.location, llvm_debug_change::optimized);
            }
            return {};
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

    enum class lowering_mode { normal, serial, unpromoted };

    static void emit(const compilation_context& source, llvm_output format, std::string_view output,
        std::string_view target_name, std::string_view host_triple, std::span<const std::string_view> cpu_features, llvm_optimization optimization,
        std::span<const std::string> debug_sources, llvm_debug_report* report, llvm_runtime_options runtime,
        lowering_mode mode = lowering_mode::normal) {
        if (report) report->files.clear();
        if (runtime.progress) runtime.progress->generating(llvm_stage::lowering);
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
        const bool driver = format == llvm_output::windows_driver;
        if (driver && !is_windows_target(platform)) throw std::invalid_argument(language(msg::driver_options));
        const bool freestanding = driver || platform == source_target::provider || platform == source_target::uefi;
        if (compilation.has_dynamic_imports && freestanding)
            throw std::invalid_argument(language(msg::dynamic_import_target));
        if (runtime.crash_dump && (freestanding || platform == source_target::ios || platform == source_target::android_arm64 || platform == source_target::android_x86_64))
            throw std::invalid_argument(language(msg::crash_dump_option));
        const auto settings = codegen::settings_for(optimization);
        const bool windows = driver || format == llvm_output::windows_executable;
        const bool executable = windows || format == llvm_output::posix_executable;
        auto make_target = [&] { return codegen::native_target(target_name, host_triple, cpu_features, settings.codegen, executable, runtime.native, language); };
        auto target = make_target();
        const auto& triple = target->getTargetTriple();
        if (!runtime.native.subsystem.empty() && (format != llvm_output::windows_executable || !triple.isOSWindows() || !valid_windows_subsystem(runtime.native.subsystem)))
            throw std::invalid_argument(language(msg::windows_subsystem));
        if (runtime.native.custom_layout() && (!triple.isOSUnknown() || !triple.isOSBinFormatELF()))
            throw std::invalid_argument(language(msg::native_setting, "layout"));
        if (executable) {
            const bool supported_arch = triple.getArch() == llvm::Triple::x86_64 || triple.getArch() == llvm::Triple::aarch64;
            const bool supported_os = windows ? triple.isOSWindows() || triple.isUEFI() : triple.isOSLinux() || triple.isMacOSX() || triple.isiOS() || triple.isOSUnknown();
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
        if (driver) module.addModuleFlag(llvm::Module::Error, "jvav.driver", 1);
        const bool specialize_loops = optimization == llvm_optimization::O3;
        if (runtime.progress) runtime.progress->generating(llvm_stage::emitting);
        codegen::emit_module(module, compilation, assembly, {
            .specialize_loops = specialize_loops,
            .optimized = settings.ir != llvm::OptimizationLevel::O0,
            .debug_sources = debug_sources,
            .report = report,
            .crash_dump = runtime.crash_dump,
            .script = runtime.script,
            .tests = runtime.tests,
            .runtime_libraries = runtime.libraries,
            .preserve_sections = runtime.native.custom_layout(),
            .hosted = !freestanding,
            .progress = runtime.progress,
            .shell_globals = runtime.shell_globals
        });
        if (!freestanding && runtime.native.simd) codegen::link_library_kernels(module, compilation, triple);
        const bool group_arrays = optimization == llvm_optimization::unspecified || optimization == llvm_optimization::O2 || optimization == llvm_optimization::O3;
        // Page pools and deferred ownership logs allocate outside a throwing
        // expression. Keep ordinary ownership operations in recoverable builds.
        if (!compilation.allocation_error) {
            codegen::promote_local_classes(module, group_arrays, group_arrays && codegen::supports_class_pages(compilation, module));
            if (group_arrays) codegen::infer_container_borrows(module);
        }
        if (!compilation.allocation_error && codegen::supports_class_pages(compilation, module)) {
            codegen::select_class_pages(module, false);
            codegen::select_class_pages(module, true);
            // Only the native default provider owns the class page cache.
            // serialize_heap inserts its lock before this call, when needed.
            if (module.getFunction(native_abi::new_pooled_class)) {
                for (auto& fn : module) {
                    if (fn.isDeclaration() || !fn.hasFnAttribute("jvav.heap") || fn.getFnAttribute("jvav.heap").getValueAsString() != "trim") continue;
                    llvm::IRBuilder<> builder(&*fn.getEntryBlock().getFirstInsertionPt());
                    builder.CreateCall(module.getOrInsertFunction(native_abi::trim_class_pages, builder.getVoidTy()));
                    break;
                }
            }
        }
        const bool shared = triple.isAndroid() || triple.isiOS();
        const bool concurrent = !driver && !shared && (triple.isMacOSX() || triple.isOSLinux() || triple.isOSWindows()) && codegen::concurrent_entries(compilation, module);
        if (concurrent && group_arrays && !compilation.allocation_error && codegen::supports_class_pages(compilation, module))
            codegen::infer_class_placement(module);
        if (concurrent && detail::uses_default_heap(compilation)) codegen::serialize_heap(module);
        if (runtime.progress) runtime.progress->generating(llvm_stage::runtime);
        codegen::link_native_library(module, *target, cpu_features, driver ? source_target::provider : platform, language, executable && !shared && !triple.isMacOSX(), concurrent, compilation);
        // Inline only after linking the runtime and inserting any required
        // heap guards. Earlier expansion would give the native helpers their
        // own page lists rather than the ones used by the program.
        // Replacing an allocation by a local slot must not hide an allocation
        // failure or skip any calls to a user-supplied heap or page provider.
        if (specialize_loops && !freestanding && !compilation.allocation_error && detail::uses_native_heap(compilation)) {
            if (auto* array = module.getFunction(native_abi::new_zeroed_array); array && array->hasLocalLinkage())
                array->addFnAttr("jvav.elidable_storage");
        }
        if (specialize_loops && !concurrent && detail::uses_native_heap(compilation)) {
            for (auto& fn : module) {
                if (fn.isDeclaration() || !fn.hasFnAttribute("jvav.heap") || fn.hasFnAttribute(llvm::Attribute::NoInline)) continue;
                const auto action = fn.getFnAttribute("jvav.heap").getValueAsString();
                if (action != "allocate" && action != "deallocate") continue;
                for (auto* user : fn.users()) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                    if (call && call->getCalledFunction() == &fn && !call->isNoInline() &&
                        llvm::isa<llvm::ConstantInt>(call->getArgOperand(call->arg_size() - 1))) call->addFnAttr(llvm::Attribute::AlwaysInline);
                }
            }
        }
        if (settings.ir != llvm::OptimizationLevel::O0) codegen::expand_library_instructions(module, *target);
        codegen::configure_arithmetic(module, runtime, triple, language);
        codegen::lower_exception_abi(module);
        if (!executable || shared || runtime.native.custom_layout()) codegen::lower_fault_transfers(module, language, !freestanding);
        codegen::finalize_native_assembly(module);
        if (!runtime.native.simd) codegen::localize_fp_library_functions(module, compilation);
        if (!runtime.native.code_model.empty()) module.setCodeModel(target->getCodeModel());
        codegen::apply_register_policy(module, *target, runtime.native);

        codegen::verify_module(module, language);
        if (runtime.progress) runtime.progress->generating(llvm_stage::optimizing);
        const bool parallel = mode == lowering_mode::normal && !freestanding && !shared && !report && debug_sources.empty() &&
                              (optimization == llvm_optimization::O2 || optimization == llvm_optimization::O3);
        const bool prepare_executable = executable && !shared && !runtime.native.custom_layout();
        const auto [count, use_thin_lto] = codegen::prepare_module(module, *target, settings.ir, optimization, report, prepare_executable, driver, runtime.native.simd, language, runtime.progress, parallel, make_target);
        auto finalize = [&](llvm::Module& part, llvm::TargetMachine& machine) {
            // The final pipeline can synthesize new functions, including the entry wrapper.
            codegen::apply_register_policy(part, machine, runtime.native);
            if (!runtime.native.simd) codegen::check_register_policy(part, language);
            if (runtime.crash_dump) {
                // A fault may interrupt any instruction, including in a leaf function.
                // Include linked runtime code and the generated entry wrapper.
                for (auto& function : part) {
                    if (function.isDeclaration() || function.hasFnAttribute(llvm::Attribute::Naked)) continue;
                    function.setUWTableKind(llvm::UWTableKind::Async);
                    function.addFnAttr("frame-pointer", "all");
                }
            }
            codegen::verify_module(part, language);
        };

        std::vector<codegen::module_bytes> objects;
        const bool unroll = optimization == llvm_optimization::O2 || optimization == llvm_optimization::O3;
        bool changed = false;
        try {
            if (count > 1) {
                auto prelink = [&](unsigned index, llvm::Module& part) {
                    if (runtime.progress) runtime.progress->partition_work(index + 1, "Optimizing IR");
                    auto machine = make_target();
                    codegen::optimization_pipeline passes(*machine, optimization, runtime.native.simd, runtime.progress, index + 1);
                    auto pipeline = codegen::prelink_pipeline(passes, settings.ir);
                    // Inline helper copies must not appear as competing owners in the summary.
                    pipeline.addPass(llvm::EliminateAvailableExternallyPass());
                    pipeline.run(part, passes.modules);
                    if (optimization == llvm_optimization::O3) codegen::optimize_module_loops(part, passes.functions, *machine, runtime.native.simd);
                    codegen::verify_module(part, language);
                };
                auto emit_partition = [&](unsigned index, llvm::Module& part, codegen::module_bytes& bytes, const llvm::ModuleSummaryIndex* summary) {
                    const auto number = index + 1;
                    if (runtime.progress) runtime.progress->partition_work(number, "Optimizing IR");
                    auto machine = make_target();
                    {
                        codegen::optimization_pipeline passes(*machine, optimization, runtime.native.simd, runtime.progress, number);
                        auto pipeline = summary ? passes.builder.buildThinLTODefaultPipeline(settings.ir, summary)
                                                : passes.builder.buildModuleOptimizationPipeline(settings.ir, llvm::ThinOrFullLTOPhase::None);
                        pipeline.run(part, passes.modules);
                    }
                    if (runtime.progress) runtime.progress->partition_work(number, "Finalizing IR");
                    codegen::finish_optimizations(part, *machine, optimization, runtime.native.simd);
                    finalize(part, *machine);
                    if (codegen::optimize_constant_time(part, unroll)) codegen::verify_module(part, language);
                    if (runtime.progress) runtime.progress->partition_work(number, "Emitting native code");
                    codegen::emit_object(part, *machine, bytes, assembly, language);
                    if (runtime.progress) runtime.progress->partition_emitted(number);
                };
                if (use_thin_lto) {
                    objects = codegen::emit_native_partitions(module, count, runtime.progress, prelink, emit_partition);
                } else {
                    if (runtime.progress) runtime.progress->partitions(count);
                    objects = codegen::emit_partitions(module, count, emit_partition);
                }
            } else {
                finalize(module, *target);
                changed = mode != lowering_mode::unpromoted && settings.ir != llvm::OptimizationLevel::O0 && codegen::optimize_constant_time(module, unroll);
                if (changed) codegen::verify_module(module, language);
                if (format != llvm_output::ir) {
                    if (runtime.progress) runtime.progress->generating(llvm_stage::object);
                    objects.emplace_back();
                    codegen::emit_object(module, *target, objects.front(), assembly, language);
                }
            }
        } catch (const codegen::constant_time_rejection&) {
            // A checked call can require both definitions in the same module.
            // Retry the complete serial lowering with the same verification.
            if (count == 1 && !changed) throw;
            return emit(source, format, output, target_name, host_triple, cpu_features, optimization,
                        debug_sources, report, runtime, count > 1 ? lowering_mode::serial : lowering_mode::unpromoted);
        }
        if (executable) {
            if (runtime.progress) runtime.progress->generating(llvm_stage::linking);
            codegen::link_executable(*target, objects, output, compilation.native_libraries, language, driver, runtime.native);
            return;
        }
        if (runtime.progress) runtime.progress->generating(output == "-" ? llvm_stage::streaming : llvm_stage::writing);
        auto error = llvm::writeToOutput(llvm::StringRef(output), [&](llvm::raw_ostream& stream) -> llvm::Error {
            if (format == llvm_output::object) stream.write(objects.front().data(), objects.front().size());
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
