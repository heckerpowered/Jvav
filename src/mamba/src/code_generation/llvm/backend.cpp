#include "class_storage.h"
#include "crypto.h"
#include "exception_abi.h"
#include "vector_storage.h"
#include <code_generation/llvm.h>
#include <code_analysis/conditional.h>
#include <code_analysis/flow/closures.h>
#include <code_analysis/standard_library.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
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
#include <llvm/Transforms/Scalar/EarlyCSE.h>
#include <llvm/Transforms/Scalar/LICM.h>
#include <llvm/Transforms/Scalar/LoopPassManager.h>
#include <code_generation/llvm/reference_elision.h>
#include "temporary_storage.h"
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
#include <llvm/ADT/StringSwitch.h>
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

#include <cmath>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <chrono>
#include <stdexcept>
#include <utility>

namespace mamba::codegen {
    namespace {
        // Keep the hosted call for exceptional inputs. In particular, a
        // non-finite operand must not reach speculative FP arithmetic here.
        template<class Emit>
        void guarded_math(llvm::CallInst& call, llvm::Value* use_fast, Emit emit) {
            llvm::Instruction *fast, *fallback;
            llvm::SplitBlockAndInsertIfThenElse(use_fast, &call, &fast, &fallback);
            llvm::IRBuilder<> builder(fast);
            builder.SetCurrentDebugLocation(call.getDebugLoc());
            auto* value = emit(builder);
            auto* join = call.getParent();
            call.moveBefore(*fallback->getParent(), fallback->getIterator());
            builder.SetInsertPoint(&join->front());
            auto* result = builder.CreatePHI(call.getType(), 2);
            call.replaceAllUsesWith(result);
            result->addIncoming(value, fast->getParent());
            result->addIncoming(&call, fallback->getParent());
        }

        void lower_nextafter(llvm::CallInst& call) {
            llvm::IRBuilder<> guard(&call);
            auto* x = guard.CreateBitCast(call.getArgOperand(0), guard.getInt64Ty());
            auto* target = guard.CreateBitCast(call.getArgOperand(1), guard.getInt64Ty());
            // The adjacent encoding must stay normal. Leave zeros, the two
            // boundary magnitudes, subnormals and NaNs to the system library.
            constexpr std::uint64_t first = 0x0010000000000001;
            constexpr std::uint64_t last = 0x7fefffffffffffff;
            constexpr std::uint64_t magnitude = 0x7fffffffffffffff;
            auto* distance = guard.CreateSub(guard.CreateAnd(x, magnitude), guard.getInt64(first));
            auto* interior = guard.CreateICmpULT(distance, guard.getInt64(last - first));
            auto* ordered = guard.CreateICmpULE(guard.CreateAnd(target, magnitude), guard.getInt64(last + 1));
            guarded_math(call, guard.CreateAnd(interior, ordered), [&](llvm::IRBuilder<>& b) {
                // A same-sign target with a larger magnitude advances the
                // encoding by one. A change of sign always heads toward zero.
                auto* same_sign = b.CreateICmpSGE(b.CreateXor(x, target), b.getInt64(0));
                auto* advance = b.CreateAnd(same_sign, b.CreateICmpUGT(target, x));
                auto* step = b.CreateSelect(advance, b.getInt64(1), b.getInt64(-1));
                auto* result = b.CreateSelect(b.CreateICmpEQ(x, target), target, b.CreateAdd(x, step));
                return b.CreateBitCast(result, call.getType());
            });
        }

        void lower_binary_remainder(llvm::CallInst& call, bool nearest) {
            auto* divisor = llvm::dyn_cast<llvm::ConstantFP>(call.getArgOperand(1));
            if (!divisor || !divisor->getValueAPF().isNormal()) return;
            auto value = divisor->getValueAPF();
            value.clearSign();
            const int exponent = value.getExactLog2();
            // A binary64 divisor 2^k has an exact reciprocal in this range.
            // For |x| in [2^(k-1), 2^(k+52)), both scaling operations are
            // exact, and the difference is either zero or a normal number.
            if (exponent < -969 || exponent > 970) return;
            llvm::IRBuilder<> guard(&call);
            auto* x = call.getArgOperand(0);
            auto* bits = guard.CreateBitCast(x, guard.getInt64Ty());
            auto* power = guard.CreateLShr(bits, 52);
            auto* distance = guard.CreateSub(guard.CreateAnd(power, 0x7ff), guard.getInt64(exponent + 1022));
            guarded_math(call, guard.CreateICmpULT(distance, guard.getInt64(53)), [&](llvm::IRBuilder<>& b) {
                auto* ratio = b.CreateFMul(x, llvm::ConstantFP::get(x->getType(), std::ldexp(1.0, -exponent)));
                auto* count = b.CreateUnaryIntrinsic(nearest ? llvm::Intrinsic::roundeven : llvm::Intrinsic::trunc, ratio);
                auto* multiple = b.CreateFMul(count, llvm::ConstantFP::get(x->getType(), value));
                auto* remainder = b.CreateFSub(x, multiple);
                llvm::Value* signed_value = b.CreateBinaryIntrinsic(llvm::Intrinsic::copysign, remainder, x);
                if (!nearest) return signed_value;
                // Rounding to nearest can change the sign of a nonzero remainder.
                auto* exact = b.CreateFCmpOEQ(remainder, llvm::ConstantFP::get(x->getType(), 0.0));
                return b.CreateSelect(exact, signed_value, remainder);
            });
        }

        // Match direct calls after linking. An application definition, an
        // indirect call or an unrelated extern with the same name must survive.
        void lower_hosted_math(llvm::Module& module, bool native_rounding) {
            for (auto& function : llvm::make_early_inc_range(module)) {
                if (!function.isDeclaration() || !function.getReturnType()->isDoubleTy()) continue;
                auto intrinsic = llvm::StringSwitch<llvm::Intrinsic::ID>(function.getName())
                    .Case("ceil", llvm::Intrinsic::ceil)
                    .Case("floor", llvm::Intrinsic::floor)
                    .Case("trunc", llvm::Intrinsic::trunc)
                    .Case("round", llvm::Intrinsic::round)
                    .Case("copysign", llvm::Intrinsic::copysign)
                    .Case("fma", llvm::Intrinsic::fma)
                    .Default(llvm::Intrinsic::not_intrinsic);
                const auto name = function.getName();
                const bool adjacent = name == "nextafter";
                const bool remainder = native_rounding && (name == "fmod" || name == "remainder");
                if (intrinsic == llvm::Intrinsic::not_intrinsic && !adjacent && !remainder) continue;
                for (auto* user : llvm::make_early_inc_range(function.users())) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                    if (!call || call->getCalledFunction() != &function || !call->getMetadata("jvav.hosted_math") ||
                        call->getFunction()->hasFnAttribute(llvm::Attribute::OptimizeNone)) continue;
                    if (adjacent || remainder) {
                        const auto& caller = *call->getFunction();
                        if (caller.hasOptSize() || caller.hasFnAttribute("jvav.constant_time") || caller.hasFnAttribute("jvav.crypto_primitive")) continue;
                        if (call->isMustTailCall() || call->hasOperandBundles() || call->arg_size() != 2 ||
                            !call->getArgOperand(0)->getType()->isDoubleTy() || !call->getArgOperand(1)->getType()->isDoubleTy()) continue;
                        if (adjacent) lower_nextafter(*call);
                        else lower_binary_remainder(*call, name == "remainder");
                        continue;
                    }
                    llvm::IRBuilder<> builder(call);
                    llvm::SmallVector<llvm::Value*, 3> args(call->args());
                    auto* result = builder.CreateIntrinsic(intrinsic, {call->getType()}, args);
                    call->replaceAllUsesWith(result);
                    call->eraseFromParent();
                }
            }
        }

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
            auto* make = module.getFunction(finalizable ? "std.detail.native.new_finalizable_class" : "std.detail.native.new_shared_class");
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
                auto pooled = module.getOrInsertFunction("std.detail.native.new_pooled_class", type);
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
            auto* retain = module.getFunction("std.detail.native.retain");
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
        // borrows must never inherit assumptions about a managed address.
        void specialize_counted_loads(llvm::Module& module) {
            auto* retain = module.getFunction("std.detail.native.retain");
            auto* release = module.getFunction("std.detail.native.release");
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

        // Foreign hosts can also enter a module without a visible launch.
        // Importing the shared-view library declares that boundary explicitly.
        bool concurrent_entries(const compilation_context& compilation, const llvm::Module& module) {
            for (const auto& unit : compilation.files)
                if (unit.scope.name == "std.concurrency.shared" || std::ranges::find(unit.scope.imports, "std.concurrency.shared") != unit.scope.imports.end()) return true;
            for (const auto& fn : module) {
                if (fn.getMetadata("jvav.export")) return true;
                if (!fn.isDeclaration() || fn.use_empty() || fn.isIntrinsic()) continue;
                const auto name = fn.getName();
                if (name == "pthread_create" || name == "pthread_create_suspended_np" || name == "CreateThread" ||
                    name == "_beginthreadex" || name == "thrd_create") return true;
                if (name.starts_with("std.detail.native.")) continue;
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
            for (auto name : {"std.memory.resource.heap$allocate", "std.memory.resource.try_allocate_bytes", "std.memory.resource.heap$deallocate", "std.memory.resource.heap$trim"}) {
                auto* fn = module.getFunction(name);
                if (!fn || fn->isDeclaration()) continue;
                llvm::IRBuilder<> builder(&*fn->getEntryBlock().getFirstInsertionPt());
                builder.CreateCall(module.getOrInsertFunction("std.detail.native.lock_heap", builder.getVoidTy()));
                auto unlock = module.getOrInsertFunction("std.detail.native.unlock_heap", builder.getVoidTy());
                for (auto& block : *fn) {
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
            const auto async_entry = [](llvm::StringRef name) {
                return name == "jvav_async_step" || name == "jvav_async_clock" || name == "jvav_async_wait" ||
                       name == "jvav_async_enter" || name == "jvav_async_open" || name == "jvav_async_close" ||
                       name == "jvav_async_join_one" || name == "jvav_async_portable" ||
                       name == "jvav_async_watch" || name == "jvav_async_unwatch" || name == "jvav_async_post" ||
                       name == "jvav_async_retain_reactor" || name == "jvav_async_release_reactor";
            };
            const auto needs_runtime = [&](const llvm::Function& fn) {
                const auto name = fn.getName();
                if (!fn.isDeclaration() || fn.use_empty()) return false;
                return name.starts_with("std.detail.native.") || async_entry(name) || name == "jvav_thread_execute" ||
                       name == "jvav_io_storage" || name == "jvav_try_io_storage" ||
                       name == "jvav_string_storage" || name == "jvav_string_bucket_hash" || name == "jvav_try_string_storage" ||
                       name == "jvav_crypto_storage" || name == "jvav_init_crypto_storage" ||
                       name == "jvav_cpp_region" || name == "jvav_objc_region" ||
                       name == "jvav_open_file_mapping" || name == "jvav_create_file" ||
                       name == "jvav_adopt_output" || name == "jvav_map_descriptor" ||
                       name == "jvav_close_output_file" || name == "jvav_write_file";
            };
            const bool freestanding = platform == source_target::provider || platform == source_target::uefi || standalone_bytes;
            if (!freestanding && !std::ranges::any_of(module, needs_runtime)) return;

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
            const bool async_frames = llvm::any_of(module, [&](const llvm::Function& fn) {
                return fn.getName().starts_with("std.detail.native.async_") || async_entry(fn.getName());
            });
            // Native helpers have their own definitions, independent of the
            // application. Keep the selected source alive through IR emission.
            std::vector<std::string> selected_sources;
            selected_sources.reserve(std::size(native));
            for (auto file : native) {
                const std::string_view path(file.path);
                if (path == "stdlib/detail/integer.jvav" && !module.getFunction("std.detail.native.integer_text")) continue;
                if (!concurrent && path == "stdlib/detail/object_concurrent.jvav") continue;
                if (!manual_frames && (path == "stdlib/detail/coroutine.jvav" || path == "stdlib/detail/thread.jvav")) continue;
                if (path.starts_with("stdlib/detail/async") && !manual_frames && !async_frames) continue;
                // Only a throwing entry point needs the standard error stream.
                if (path == "stdlib/detail/exception.jvav" && !module.getFunction("std.detail.native.report_uncaught_exception")) continue;

                if (!source_enabled(file.text, platform) && !(standalone_bytes && path == "stdlib/detail/bytes.jvav")) continue;
                auto selected = select_branches(file.text, {}, language);
                for (const auto& issue : selected.issues) {
                    if (!issue.warning) throw std::runtime_error(std::string(path) + ": " + issue.message);
                }
                if (selected.masked) file.text = selected_sources.emplace_back(std::move(*selected.masked));
                append(file);
            }
            for (const auto& file : standard_library_for(sources, {}, platform, program.allocation_error.has_value())) append(file);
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
            // Generic instance numbers are local to a compilation. The
            // application and native library can both have a $T0 with
            // different types, even for the same template.
            for (const auto& [name, id] : library.functions) {
                const auto& declaration = library.function_syntax(id);
                if (!declaration.template_origin || declaration.external()) continue;
                for (const auto instance : library.runtime_instances(id)) {
                    auto* fn = part->getFunction(library.runtime_name(id, instance));
                    if (fn && !fn->isDeclaration()) fn->setLinkage(llvm::GlobalValue::InternalLinkage);
                }
            }
            // Only the bundled implementation has this effect on a borrowed string.
            if (auto* hash = part->getFunction("jvav_string_bucket_hash"); hash && !hash->isDeclaration()) {
                hash->addFnAttr("jvav.string_key_cache");
                hash->addFnAttr(llvm::Attribute::AlwaysInline);
            }
            // A replacement without a fallible entry point cannot release
            // storage obtained from the bundled heap. Treat it as exhausted.
            if (replacement_heap) {
                constexpr auto hook = "std.memory.resource.try_allocate_bytes";
                const auto* supplied = module.getFunction(hook);
                if (!supplied || supplied->isDeclaration()) {
                    auto* attempt = part->getFunction(hook);
                    attempt->deleteBody();
                    llvm::IRBuilder<> out(llvm::BasicBlock::Create(part->getContext(), "unavailable", attempt));
                    out.CreateRet(llvm::ConstantPointerNull::get(out.getPtrTy()));
                }
            }
            if (concurrent && !replacement_heap) serialize_heap(*part);
            // Apply only to private runtime definitions before linking. Leave
            // application replacements and general heap calls untouched.
            for (auto& fn : *part) {
                auto name = fn.getName();
                if (fn.isDeclaration() || !name.consume_front("std.detail.native.")) continue;
                name = name.split('$').first;
                if (name == "integer_text" || name == "record_exchange" || name == "record_indexed" || name == "record_uncached" || name == "find_change" ||
                    name == "new_pooled_class" || name == "new_placed_class" || name == "take_class_slot" || name == "class_position" || name == "side_counter" || name == "drop_reference" ||
                    name == "change_shared" || name == "change_count" || name == "retain" || name == "release" || name == "destroy_object") fn.addFnAttr(llvm::Attribute::AlwaysInline);
                if (name == "append_borrow" || name == "destroy_pooled_class" || name == "destroy_other_object" || name == "open_class_page") fn.addFnAttr(llvm::Attribute::NoInline);
                if (name == "retain_overflow" || name == "drop_overflow") {
                    fn.addFnAttr(llvm::Attribute::NoInline);
                    fn.addFnAttr(llvm::Attribute::Cold);
                }
            }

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
                            fn.setLinkage(freestanding && byte_operation(fn.getName())
                                ? llvm::GlobalValue::WeakAnyLinkage : llvm::GlobalValue::InternalLinkage);
                })) throw std::runtime_error(language(msg::link_failed));
            if (const auto unresolved = llvm::find_if(module, needs_runtime); unresolved != module.end())
                throw std::runtime_error(std::string(language(msg::link_failed)) + " (" + unresolved->getName().str() + ")");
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
            return bytes >= 32 * 1024 && bytes <= 64 * 1024 && bytes % stride == 0 ? stride : 0;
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

        // Reject unsupported ABIs before instruction selection. A backend
        // error here can otherwise abort the entire compiler process.
        void check_register_policy(const llvm::Module& module, const language_pack& language) {
            for (const auto& fn : module) {
                if (fn.isDeclaration()) continue;
                const auto invalid = [](const llvm::Instruction& op) {
                    return requires_fp_registers(op.getType()) ||
                        llvm::any_of(op.operands(), [](const llvm::Use& input) { return requires_fp_registers(input->getType()); });
                };
                if (llvm::any_of(fn.getFunctionType()->subtypes(), requires_fp_registers) || llvm::any_of(llvm::instructions(fn), invalid))
                    throw std::invalid_argument(language(msg::native_simd_abi, fn.getName().str()));
            }
        }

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

        // When every prefix fits in 32 bits, sum in the input lanes and
        // widen just once on exit. Otherwise LLVM widens every vector of
        // counts or flags before adding it to the 64-bit accumulator.
        struct narrow_bounded_sums : llvm::PassInfoMixin<narrow_bounded_sums> {
            struct reduction {
                llvm::BasicBlock* entry;
                llvm::PHINode* accumulator;
                llvm::BinaryOperator* update;
                llvm::PHINode* result;
                llvm::Value* term;
            };

            static void narrow(const reduction& sum) {
                auto* block = sum.accumulator->getParent();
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
                acc->addIncoming(next, block);
                builder.SetInsertPoint(sum.result);
                auto* out = builder.CreatePHI(word, 1);
                out->addIncoming(next, block);
                builder.SetInsertPoint(&*sum.result->getParent()->getFirstInsertionPt());
                sum.result->replaceAllUsesWith(builder.CreateZExt(out, builder.getInt64Ty()));
                sum.result->eraseFromParent();
                sum.accumulator->setIncomingValueForBlock(block, builder.getInt64(0));
                sum.update->eraseFromParent();
                sum.accumulator->eraseFromParent();
            }

            llvm::PreservedAnalyses run(llvm::Function& fn, llvm::FunctionAnalysisManager& analyses) {
                using namespace llvm::PatternMatch;
                if (fn.getSubprogram() || fn.hasFnAttribute("jvav.crypto_primitive")) return llvm::PreservedAnalyses::all();
                llvm::SmallVector<reduction, 4> sums;
                for (auto* loop : analyses.getResult<llvm::LoopAnalysis>(fn).getLoopsInPreorder()) {
                    if (loop->getNumBlocks() != 1) continue;
                    auto* block = loop->getHeader();
                    auto* entry = loop->getLoopPreheader();
                    auto* exit = loop->getUniqueExitBlock();
                    if (!entry || !exit || exit->getSinglePredecessor() != block || exit->getFirstInsertionPt() == exit->end() || exit->isEHPad()) continue;
                    for (auto& acc : block->phis()) {
                        if (!acc.getType()->isIntegerTy(64) || !acc.hasOneUse() || acc.getNumIncomingValues() != 2 || !match(acc.getIncomingValueForBlock(entry), m_Zero())) continue;
                        auto* next = llvm::dyn_cast<llvm::BinaryOperator>(acc.getIncomingValueForBlock(block));
                        if (!next || next->getParent() != block || !next->hasNUses(2)) continue;
                        llvm::Value* term;
                        if (!match(next, m_c_Add(m_Specific(&acc), m_Value(term))) || loop->isLoopInvariant(term)) continue;
                        auto* other = *next->user_begin() == &acc ? *std::next(next->user_begin()) : *next->user_begin();
                        auto* result = llvm::dyn_cast<llvm::PHINode>(other);
                        if (!result || result->getParent() != exit || result->getNumIncomingValues() != 1) continue;
                        const auto maximum = llvm::computeKnownBits(term, fn.getDataLayout()).getMaxValue().getZExtValue();
                        if (maximum > UINT32_MAX) continue;
                        const auto trips = analyses.getResult<llvm::ScalarEvolutionAnalysis>(fn).getSmallConstantTripCount(loop);
                        // Leave short loops to full unrolling.
                        if (trips >= 32 && maximum <= UINT32_MAX / trips) sums.push_back({entry, &acc, next, result, term});
                    }
                }
                // Finish all ScalarEvolution queries before changing any recurrence.
                for (const auto& sum : sums) narrow(sum);
                return sums.empty() ? llvm::PreservedAnalyses::all() : llvm::PreservedAnalyses::none();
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
                    });
                    builder.registerVectorizerStartEPCallback([apple_lse, simd](llvm::FunctionPassManager& passes, llvm::OptimizationLevel) {
                        passes.addPass(simplify_bound_updates{});
                        passes.addPass(simplify_remainder_sign{});
                        // Inlining and guard folding can expose invariant loads of
                        // array storage after the main loop optimization pipeline.
                        // Hoist them before the vectorizer estimates the loop cost.
                        if (simd) passes.addPass(llvm::createFunctionToLoopPassAdaptor(llvm::LICMPass(llvm::LICMOptions()), true));
                        if (simd) passes.addPass(narrow_bounded_sums{});
                        if (apple_lse) passes.addPass(probe_compare_exchange{});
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

        void finish_optimizations(llvm::Module& module, llvm::TargetMachine& target, llvm_optimization optimization, bool simd) {
            // The language permits lock retention at every optimization level.
            retain_adjacent_locks(module);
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
                vectorize_integer_searches(module, functions);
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
            auto& functions = passes.functions;
            if (level == llvm::OptimizationLevel::O0) {
                canonicalize_lock_operations(module, functions);
            } else {
                if (optimization == llvm_optimization::O3) {
                    split_local_record_arrays(module, functions);
                    mark_vector_storage(module, functions);
                }
                elide_local_references(module, functions, optimization == llvm_optimization::O3);
                if (optimization == llvm_optimization::O2 || optimization == llvm_optimization::O3)
                    optimize_temporary_storage(module, functions, target.getTargetTriple().isX86() && mc_table(target.getMCSubtargetInfo()).checkFeatures("+bmi2"));
                specialize_class_initializers(module, "std.detail.native.new_pooled_class");
                specialize_class_initializers(module, "std.detail.native.new_placed_class");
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
        if (driver && platform != source_target::windows) throw std::invalid_argument(language(msg::driver_options));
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
            .progress = runtime.progress
        });
        if (!freestanding && runtime.native.simd) codegen::specialize_crypto(module, compilation, triple);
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
            if (auto* trim = module.getFunction("std.memory.resource.heap$trim"); trim && !trim->isDeclaration() && module.getFunction("std.detail.native.new_pooled_class")) {
                llvm::IRBuilder<> builder(&*trim->getEntryBlock().getFirstInsertionPt());
                builder.CreateCall(module.getOrInsertFunction("std.detail.native.trim_class_pages", builder.getVoidTy()));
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
            if (auto* array = module.getFunction("std.detail.native.new_zeroed_array"); array && array->hasLocalLinkage())
                array->addFnAttr("jvav.elidable_storage");
        }
        if (specialize_loops && !concurrent && detail::uses_native_heap(compilation)) {
            for (auto name : {"std.memory.resource.heap$allocate", "std.memory.resource.heap$deallocate"}) {
                auto* fn = module.getFunction(name);
                if (!fn || fn->isDeclaration() || fn->hasFnAttribute(llvm::Attribute::NoInline)) continue;
                for (auto* user : fn->users()) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(user);
                    if (call && call->getCalledFunction() == fn && !call->isNoInline() &&
                        llvm::isa<llvm::ConstantInt>(call->getArgOperand(call->arg_size() - 1))) call->addFnAttr(llvm::Attribute::AlwaysInline);
                }
            }
        }
        if (settings.ir != llvm::OptimizationLevel::O0) {
            const bool native_rounding = triple.isAArch64() || (triple.isX86() && codegen::mc_table(target->getMCSubtargetInfo()).checkFeatures("+sse4.1"));
            codegen::lower_hosted_math(module, native_rounding);
        }
        codegen::configure_arithmetic(module, runtime, triple, language);
        codegen::lower_exception_abi(module);
        codegen::finalize_native_assembly(module);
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
