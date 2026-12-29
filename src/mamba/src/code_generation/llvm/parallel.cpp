#include "parallel.h"
#include <code_generation/llvm.h>

#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Support/ThreadPool.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/SplitModule.h>

#include <llvm/Config/llvm-config.h>
#if LLVM_VERSION_MAJOR >= 23
#include <llvm/ADT/EquivalenceClasses.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Analysis/ModuleSummaryAnalysis.h>
#include <llvm/Analysis/ProfileSummaryInfo.h>
#include <llvm/LTO/LTO.h>
#include <llvm/Transforms/IPO/FunctionAttrs.h>
#include <llvm/Transforms/IPO/FunctionImport.h>
#include <llvm/Transforms/Utils/AssignGUID.h>
#include <llvm/Transforms/Utils/FunctionImportUtils.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <future>
#include <stdexcept>

namespace mamba::codegen {
    namespace {
        bool must_stay_local(const llvm::GlobalValue& value) {
            if (!value.hasLocalLinkage()) return false;
            if (const auto* fn = llvm::dyn_cast<llvm::Function>(&value))
                return fn->hasFnAttribute(llvm::Attribute::Naked) || fn->hasFnAttribute("jvav.constant_time") || fn->hasFnAttribute("jvav.crypto_primitive");
            if (const auto* global = llvm::dyn_cast<llvm::GlobalVariable>(&value))
                return global->getMetadata("jvav.fixed_base") != nullptr;
            return false;
        }

        bool needs_inline_body(const llvm::Function& fn) {
            if (fn.isDeclaration()) return false;
            if (fn.hasFnAttribute(llvm::Attribute::AlwaysInline)) return true;
            for (const auto* user : fn.users()) {
                const auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                if (call && call->getCalledFunction() == &fn && call->hasFnAttr(llvm::Attribute::AlwaysInline)) return true;
            }
            return false;
        }

        // An initializer belongs to its global, but a constant expression in
        // a helper follows the helper into each importing partition.
        bool used_by_inline_body(const llvm::Value& value) {
            for (const auto* user : value.users()) {
                if (const auto* instruction = llvm::dyn_cast<llvm::Instruction>(user)) {
                    if (needs_inline_body(*instruction->getFunction())) return true;
                } else if (const auto* fn = llvm::dyn_cast<llvm::Function>(user)) {
                    if (needs_inline_body(*fn)) return true;
                } else if (llvm::isa<llvm::Constant>(user) && !llvm::isa<llvm::GlobalValue>(user) && used_by_inline_body(*user)) {
                    return true;
                }
            }
            return false;
        }
    }

    unsigned partition_count(const llvm::Module& module, partition_output output) {
        unsigned requested = 0;
        if (const auto* text = std::getenv("MAMBA_LLVM_JOBS"); text && llvm::StringRef(text).getAsInteger(10, requested))
            throw std::invalid_argument("MAMBA_LLVM_JOBS must be a nonnegative integer");
        if (requested == 1 || !module.getModuleInlineAsm().empty() || !module.ifunc_empty()) return 1;
        // SplitModule clones declarations into every partition. Bound both
        // concurrent LLVM contexts and the overhead on small inputs.
        unsigned count = std::min(requested, 8u);
        if (!requested) {
            const unsigned available = llvm::heavyweight_hardware_concurrency().compute_thread_count();
            count = std::min({4u, available, module.getInstructionCount() / 20000});
        }
        if (count < 2) return 1;
        unsigned bodies = 0;
        for (const auto& fn : module) {
            if (fn.isDeclaration()) continue;
            ++bodies;
            if (output != partition_output::object && needs_inline_body(fn)) {
                if (fn.isInterposable() || fn.hasDLLExportStorageClass() || must_stay_local(fn)) return 1;
            }
            // Naked definitions stay with their callers in the temporary IR
            // partitions. Only the final object split would separate their ABI.
            if (output != partition_output::ir && fn.hasFnAttribute(llvm::Attribute::Naked)) return 1;
            for (const auto& block : fn)
                if (block.hasAddressTaken()) return 1;
        }
        if (output != partition_output::object) {
            // Keep the first pipeline intact if importing a helper would
            // separate a private dependency from a caller that needs its body.
            for (const auto& value : module.global_values())
                if (must_stay_local(value) && used_by_inline_body(value)) return 1;
        }
        return std::max(1u, std::min(count, bodies));
    }

    namespace {
        void write_bitcode(llvm::Module& module, module_bytes& bytes) {
            llvm::raw_svector_ostream stream(bytes);
            llvm::WriteBitcodeToFile(module, stream);
        }

        std::unique_ptr<llvm::Module> read_bitcode(const module_bytes& bytes, llvm::LLVMContext& context) {
            llvm::MemoryBufferRef buffer({bytes.data(), bytes.size()}, "jvav.partition");
            auto part = llvm::parseBitcodeFile(buffer, context);
            if (!part) throw std::runtime_error(llvm::toString(part.takeError()));
            return std::move(*part);
        }

        using saved_linkages = llvm::StringMap<llvm::GlobalValue::LinkageTypes>;

        void expose_shared_definitions(llvm::Module& module, saved_linkages* saved, const llvm::DenseSet<const llvm::Function*>* colocated = nullptr) {
            // A dispatcher often calls each large function exactly once. Keeping
            // those functions local would force the whole tree into one partition.
            // Keep single-use data with its user and checked callees with their
            // callers so the verifier can inspect the definitions.
            for (auto& value : module.global_values()) {
                // Link-once definitions can have all their users in different
                // partitions. Keep the owning definition alive until the merge.
                if (value.hasLinkOnceLinkage()) {
                    if (saved) (*saved)[value.getName()] = value.getLinkage();
                    value.setLinkage(value.hasLinkOnceODRLinkage() ? llvm::GlobalValue::WeakODRLinkage : llvm::GlobalValue::WeakAnyLinkage);
                    continue;
                }
                if (!value.hasLocalLinkage() || must_stay_local(value)) continue;
                if (colocated && colocated->contains(llvm::dyn_cast<llvm::Function>(&value))) continue;
                // A single use in an imported helper becomes multiple uses.
                if (llvm::isa<llvm::GlobalVariable>(value) && value.hasOneUse() && ((!saved && !colocated) || !used_by_inline_body(value))) continue;
                if (saved) {
                    if (!value.hasName()) value.setName(".jvav.local");
                    (*saved)[value.getName()] = value.getLinkage();
                } else value.setName(".jvav.partition." + value.getName());
                value.setLinkage(llvm::GlobalValue::ExternalLinkage);
                value.setVisibility(llvm::GlobalValue::HiddenVisibility);
            }
        }

        // Only the owning partition emits a definition. Other partitions can
        // inline the same body without expanding it before the split.
        void import_inline_bodies(llvm::Module& module, llvm::Module& part, llvm::ArrayRef<llvm::Function*> helpers) {
            llvm::ValueToValueMapTy values;
            for (auto& value : module.global_values()) {
                if (auto* dest = part.getNamedValue(value.getName())) values[&value] = dest;
            }
            for (auto* fn : helpers) {
                auto* dest = part.getFunction(fn->getName());
                if (!dest->isDeclaration()) continue;
                for (auto& arg : fn->args()) values[&arg] = dest->getArg(arg.getArgNo());
                llvm::SmallVector<llvm::ReturnInst*, 4> returns;
                // SplitModule already copied the module-level metadata.
                llvm::CloneFunctionInto(dest, fn, values, llvm::CloneFunctionChangeType::ClonedModule, returns);
                dest->setComdat(nullptr);
                dest->setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
            }
        }

        // SplitModule creates IR in the caller's context. Only bitcode and
        // disjoint output slots cross thread boundaries. Join all workers even
        // if the first ordered result throws, before releasing their inputs.
        std::vector<module_bytes> run_partitions(llvm::Module& module, unsigned count, partition_action run, llvm::Module* merged = nullptr) {
            llvm::SmallVector<llvm::Function*> helpers;
            if (merged) {
                for (auto& fn : module)
                    if (needs_inline_body(fn)) helpers.push_back(&fn);
            }
            std::vector<module_bytes> output(count);
            std::vector<std::shared_future<void>> pending;
            llvm::DefaultThreadPool pool(llvm::hardware_concurrency(count));
            llvm::SplitModule(module, count, [&](std::unique_ptr<llvm::Module> part) {
                if (!helpers.empty()) import_inline_bodies(module, *part, helpers);
                module_bytes input;
                write_bitcode(*part, input);
                pending.push_back(pool.async([&, index = pending.size(), bytes = std::move(input)] {
                    llvm::LLVMContext context;
                    auto local = read_bitcode(bytes, context);
                    run(index, *local, output[index]);
                }));
            }, true, true);
            // Link each result as soon as its predecessors have been consumed.
            // Later workers can still be running in their private contexts.
            for (unsigned i = 0; i < count; ++i) {
                pending[i].get();
                if (merged && llvm::Linker::linkModules(*merged, read_bitcode(output[i], module.getContext())))
                    throw std::runtime_error("cannot merge optimized LLVM partitions");
            }
            return output;
        }
    }

    void optimize_partitions(llvm::Module& module, unsigned count, optimize_action optimize) {
        saved_linkages saved;
        expose_shared_definitions(module, &saved);
        llvm::Module merged(module.getModuleIdentifier(), module.getContext());
        merged.setSourceFileName(module.getSourceFileName());
        merged.setTargetTriple(module.getTargetTriple());
        merged.setDataLayout(module.getDataLayout());
        run_partitions(module, count, [&](unsigned index, llvm::Module& part, module_bytes& bytes) {
            optimize(index, part);
            write_bitcode(part, bytes);
        }, &merged);
        // Temporary hidden definitions are local again for interprocedural
        // analysis and dead-code elimination in the executable pipeline.
        for (const auto& entry : saved) {
            auto* value = merged.getNamedValue(entry.getKey());
            if (!value || value->isDeclaration()) throw std::runtime_error("missing LLVM definition: " + entry.getKey().str());
            if (llvm::GlobalValue::isLocalLinkage(entry.getValue())) value->setVisibility(llvm::GlobalValue::DefaultVisibility);
            value->setLinkage(entry.getValue());
        }
        module = std::move(merged);
    }

#if LLVM_VERSION_MAJOR >= 23
    namespace {
        // A local definition and all its callers stay together in SplitModule.
        // Prefer single-caller edges, then co-locate small connected groups.
        // Cap their combined IR size to avoid concentrating work in one shard.
        llvm::DenseSet<const llvm::Function*> local_callees(llvm::Module& module, unsigned count) {
            llvm::DenseSet<const llvm::Function*> local;
            llvm::DenseMap<const llvm::Function*, unsigned> sizes;
            llvm::EquivalenceClasses<const llvm::Function*> families;
            const unsigned limit = module.getInstructionCount() / (count * 32);
            for (const auto& fn : module) {
                if (!fn.isDeclaration()) sizes[&fn] = fn.getInstructionCount();
            }
            for (bool single : {true, false}) {
                for (const auto& fn : module) {
                    if (!fn.hasLocalLinkage() || fn.use_empty() || needs_inline_body(fn)) continue;
                    llvm::SmallPtrSet<const llvm::Function*, 8> groups;
                    groups.insert(families.getOrInsertLeaderValue(&fn));
                    unsigned weight = sizes.at(*groups.begin());
                    const bool fits = llvm::all_of(fn.users(), [&](const llvm::User* user) {
                        const auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                        if (!call || call->getCalledFunction() != &fn || needs_inline_body(*call->getFunction())) return false;
                        const auto* caller = families.getOrInsertLeaderValue(call->getFunction());
                        if (groups.insert(caller).second) weight += sizes.at(caller);
                        return weight <= limit && (!single || groups.size() <= 2);
                    });
                    if (!fits) continue;
                    for (const auto* group : groups) families.unionSets(&fn, group);
                    sizes[families.getLeaderValue(&fn)] = weight;
                    local.insert(&fn);
                }
            }
            return local;
        }

        struct thin_partition {
            std::string path;
            module_bytes bytes;
            llvm::LLVMContext context;
            std::unique_ptr<llvm::Module> ir;

            llvm::MemoryBufferRef buffer() const {
                return {{bytes.data(), bytes.size()}, path};
            }

            void prepare(unsigned number, optimize_action prelink) {
                context.enableDebugTypeODRUniquing();
                ir = read_bitcode(bytes, context);
                ir->setModuleIdentifier(path);
                ir->setSourceFileName(path);
                prelink(number, *ir);
                // Linkage and names may have changed in the pre-link passes.
                llvm::AssignGUIDPass::runOnModule(*ir);
                for (auto& value : ir->global_values()) value.reassignGUID();
                llvm::ProfileSummaryInfo profile(*ir);
                auto summary = llvm::buildModuleSummaryIndex(*ir, nullptr, &profile);
                for (const auto& value : ir->global_values()) {
                    if (!must_stay_local(value)) continue;
                    if (auto* entry = summary.getGlobalValueSummary(value)) entry->setNotEligibleToImport();
                }
                // The owner keeps its IR. Only importers need the snapshot.
                bytes.clear();
                llvm::raw_svector_ostream stream(bytes);
                llvm::WriteBitcodeToFile(*ir, stream, false, &summary, true);
            }
        };

        // Each definition comes from the same closed executable and has a
        // single owner. The summary is immutable once workers start importing.
        struct thin_link {
            std::vector<thin_partition> parts;
            llvm::ModuleSummaryIndex index{false};
            llvm::DenseMap<llvm::StringRef, llvm::GVSummaryMapTy> definitions;
            llvm::FunctionImporter::ImportListsTy imports;
            llvm::DenseSet<llvm::GlobalValue::GUID> preserved;

            explicit thin_link(unsigned count) : parts(count) {}

            void plan() {
                for (const auto& part : parts) {
                    if (auto error = llvm::readModuleSummaryIndex(part.buffer(), index))
                        throw std::runtime_error(llvm::toString(std::move(error)));
                    for (const auto& value : part.ir->global_values()) {
                        if (value.hasLocalLinkage()) continue;
                        if (value.isDeclaration() ? !value.use_empty() : !value.hasHiddenVisibility())
                            preserved.insert(value.getGUID());
                    }
                }
                auto prevailing = [](llvm::GlobalValue::GUID, const llvm::GlobalValueSummary*) { return true; };
                llvm::computeDeadSymbolsWithConstProp(index, preserved, [](llvm::GlobalValue::GUID) { return llvm::PrevailingType::Yes; }, true);
                index.collectDefinedGVSummariesPerModule(definitions);
                for (const auto& part : parts) definitions.try_emplace(part.path);
                llvm::DenseMap<llvm::StringRef, llvm::FunctionImporter::ExportSetTy> exports;
                llvm::ComputeCrossModuleImport(index, definitions, prevailing, imports, exports);
                auto exported = [&](llvm::StringRef path, llvm::ValueInfo value) {
                    return preserved.contains(value.getGUID()) || exports[path].contains(value);
                };
                llvm::thinLTOInternalizeAndPromoteInIndex(index, exported, prevailing);
                llvm::thinLTOPropagateFunctionAttrs(index, prevailing);
            }

            llvm::Expected<std::unique_ptr<llvm::Module>> load(llvm::StringRef name, llvm::LLVMContext& context) const {
                for (const auto& part : parts) {
                    if (name == part.path) return llvm::getLazyBitcodeModule(part.buffer(), context, true, true);
                }
                return llvm::createStringError("Unknown ThinLTO partition: %s", name.str().c_str());
            }

            void compile(unsigned number, object_action emit, module_bytes& output) const {
                const auto& part = parts[number];
                auto& module = *part.ir;
                auto& context = module.getContext();
                const auto& globals = definitions.at(part.path);
                llvm::renameModuleForThinLTO(module, index, false);
                llvm::thinLTOFinalizeInModule(module, globals, true);
                llvm::thinLTOInternalizeModule(module, globals);
                llvm::FunctionImporter importer(index, [&](llvm::StringRef name) { return load(name, context); }, false);
                if (auto error = importer.importFunctions(module, imports.lookup(part.path)).takeError())
                    throw std::runtime_error(llvm::toString(std::move(error)));
                emit(number, module, output, &index);
            }
        };
    }
#endif

    std::vector<module_bytes> emit_native_partitions(llvm::Module& module, unsigned count, llvm_observer* progress, optimize_action prelink, object_action emit) {
#if LLVM_VERSION_MAJOR >= 23
        const auto local = local_callees(module, count);
        expose_shared_definitions(module, nullptr, &local);
        llvm::SmallVector<llvm::Function*> helpers;
        for (auto& fn : module)
            if (needs_inline_body(fn)) helpers.push_back(&fn);

        thin_link link(count);
        std::vector<module_bytes> output(count);
        std::vector<std::shared_future<void>> pending;
        llvm::DefaultThreadPool pool(llvm::hardware_concurrency(count));
        if (progress) progress->native_partitions(count);
        llvm::SplitModule(module, count, [&](std::unique_ptr<llvm::Module> part) {
            const unsigned i = pending.size();
            auto& owner = link.parts[i];
            owner.path = "jvav.part." + std::to_string(i + 1);
            if (!helpers.empty()) import_inline_bodies(module, *part, helpers);
            write_bitcode(*part, owner.bytes);
            pending.push_back(pool.async([&, i] {
                link.parts[i].prepare(i, prelink);
                if (progress) progress->partition_optimized(i + 1);
            }));
        }, true, true);
        for (auto& result : pending) result.get();
        pending.clear();
        if (progress) progress->thin_partitions(count);
        link.plan();
        for (unsigned i = 0; i < count; ++i) {
            pending.push_back(pool.async([&, i] {
                if (progress) progress->partition_work(i + 1, "Importing functions");
                link.compile(i, emit, output[i]);
            }));
        }
        for (auto& result : pending) result.get();
        return output;
#else
        throw std::invalid_argument("MAMBA_LLVM_THINLTO requires LLVM 23 or later");
#endif
    }

    bool thin_lto_enabled(llvm_optimization optimization) {
        const char* value = std::getenv("MAMBA_LLVM_THINLTO");
        if (!value) {
#if LLVM_VERSION_MAJOR >= 23
            return optimization == llvm_optimization::O2;
#else
            return false;
#endif
        }
        if (llvm::StringRef(value) == "0") return false;
        if (llvm::StringRef(value) != "1") throw std::invalid_argument("MAMBA_LLVM_THINLTO must be 0 or 1");
#if LLVM_VERSION_MAJOR >= 23
        return true;
#else
        throw std::invalid_argument("MAMBA_LLVM_THINLTO requires LLVM 23 or later");
#endif
    }

    std::vector<module_bytes> emit_partitions(llvm::Module& module, unsigned count, object_action emit) {
        expose_shared_definitions(module, nullptr);
        return run_partitions(module, count, [&](unsigned index, llvm::Module& part, module_bytes& bytes) {
            emit(index, part, bytes, nullptr);
        });
    }
}
