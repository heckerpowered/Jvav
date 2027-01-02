#include "crypto.h"
#include "profiles.h"
#include <array>
#include <cstdint>
#include "dit.h"
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/raw_ostream.h>
#include <fstream>
#include <map>
#include <stdexcept>
#include <vector>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/IntrinsicsAArch64.h>
#include <llvm/IR/IntrinsicsX86.h>
#include <llvm/IR/Module.h>
#include <llvm/TargetParser/Triple.h>

namespace jvav::kernels {
    namespace {
        using namespace llvm;
        using mamba::codegen::enter_dit;
        using mamba::codegen::leave_dit;
        using namespace llvm::Intrinsic;
        using Builder = IRBuilder<>;

        struct capability {
            const char* apple;
            unsigned hwcap_bit;
            unsigned x86_leaf;
            unsigned x86_bit;
            const char* arm_features;
            const char* x86_features;
        };

        constexpr capability dot_product{"DotProd", 20, 0, 0, "+neon,+dotprod", nullptr};
        constexpr capability crc32{"CRC32", 7, 0, 0, "+crc", nullptr};
        constexpr capability crc_lanes{nullptr, 0, 0, 0, "+neon,+aes,+crc,+sha3", nullptr};
        constexpr capability aes{"AES", 3, 1, 25, "+neon,+aes", "+aes"};
        constexpr capability polynomial{"PMULL", 4, 1, 1, "+neon,+aes", "+pclmul"};
        constexpr capability gcm{nullptr, 0, 0, 0, "+neon,+aes,+sha3", nullptr};
        constexpr capability sha1{"SHA1", 5, 0, 0, "+neon,+sha2", nullptr};
        constexpr capability sha256{"SHA256", 6, 7, 29, "+neon,+sha2", "+sha"};
        constexpr capability sha512{"SHA512", 21, 0, 0, "+neon,+sha3", nullptr};
        constexpr capability sha3{"SHA3", 17, 0, 0, "+neon,+sha3", nullptr};
        constexpr capability dit{"DIT", 24, 0, 0, "+dit", nullptr};
        constexpr capability dit_sha3{nullptr, 0, 0, 0, "+dit,+sha3", nullptr};

        Value* available(Builder& b, Module& m, const Triple& target, const capability& feature) {
            if (&feature == &dit_sha3) {
                auto* timing = available(b, m, target, dit);
                return b.CreateAnd(timing, available(b, m, target, sha3));
            }
            if (&feature == &crc_lanes) {
                auto* multiply = available(b, m, target, polynomial);
                auto* fold = b.CreateAnd(multiply, available(b, m, target, sha3));
                return target.isMacOSX() ? fold : b.CreateAnd(fold, available(b, m, target, crc32));
            }
            if (&feature == &gcm) {
                auto* cipher = available(b, m, target, aes);
                auto* hash = available(b, m, target, polynomial);
                return b.CreateAnd(b.CreateAnd(cipher, hash), available(b, m, target, sha3));
            }
            auto* word = b.getInt32Ty();
            if (target.isX86()) {
                auto* result = StructType::get(word, word, word, word);
                auto* type = FunctionType::get(result, {word, word}, false);
                auto* query = InlineAsm::get(type, "cpuid", "={ax},={bx},={cx},={dx},0,2", true);
                auto leaf = [&](unsigned n, unsigned index) {
                    return b.CreateExtractValue(b.CreateCall(type, query, {b.getInt32(n), b.getInt32(0)}), index);
                };
                auto* flags = leaf(feature.x86_leaf, feature.x86_leaf == 1 ? 2 : 1);
                auto* present = b.CreateICmpNE(b.CreateAnd(flags, 1u << feature.x86_bit), b.getInt32(0));
                if (feature.x86_leaf == 1) return present;
                return b.CreateAnd(present, b.CreateICmpUGE(leaf(0, 0), b.getInt32(feature.x86_leaf)));
            }
            if (target.isOSDarwin()) {
                auto* ptr = b.getPtrTy();
                auto sysctl = m.getOrInsertFunction("sysctlbyname", word, ptr, ptr, ptr, ptr, b.getInt64Ty());
                auto* value = b.CreateAlloca(word);
                auto* size = b.CreateAlloca(b.getInt64Ty());
                b.CreateStore(b.getInt32(0), value);
                b.CreateStore(b.getInt64(4), size);
                auto* name = b.CreateGlobalString(std::string("hw.optional.arm.FEAT_") + feature.apple);
                auto* status = b.CreateCall(sysctl, {name, value, size, ConstantPointerNull::get(ptr), b.getInt64(0)});
                return b.CreateAnd(b.CreateICmpEQ(status, b.getInt32(0)), b.CreateICmpEQ(b.CreateLoad(word, value), b.getInt32(1)));
            }
            if (target.isOSLinux()) {
                auto getauxval = m.getOrInsertFunction("getauxval", b.getInt64Ty(), b.getInt64Ty());
                auto* hwcap = b.CreateCall(getauxval, {b.getInt64(16)}); // AT_HWCAP
                return b.CreateICmpNE(b.CreateAnd(hwcap, 1u << feature.hwcap_bit), b.getInt64(0));
            }
            if (target.isOSWindows() && (&feature == &aes || &feature == &polynomial || &feature == &sha1 || &feature == &sha256)) {
                auto query = m.getOrInsertFunction("IsProcessorFeaturePresent", word, word);
                return b.CreateICmpNE(b.CreateCall(query, {b.getInt32(30)}), b.getInt32(0)); // PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE
            }
            return b.getFalse();
        }

        // Keep the CPU-specific body out of the baseline function even at -O3.
        // Duplicate initial probes are harmless. The cache publishes no other data.
        void dispatch(Function& fn, const Triple& target, const capability* feature, auto emit) {
            auto& m = *fn.getParent();
            auto& ctx = m.getContext();
            auto* slow = &fn.getEntryBlock();
            auto* entry = BasicBlock::Create(ctx, "dispatch", &fn, slow);
            auto* fast = BasicBlock::Create(ctx, "accelerated", &fn, slow);
            const auto* suffix = feature == &dit_sha3 ? ".sha3.dispatch.hw" : ".hw";
            auto* hw = Function::Create(fn.getFunctionType(), GlobalValue::InternalLinkage, fn.getName() + suffix, m);
            hw->addFnAttr(Attribute::NoInline);
            Builder b(entry);
            if (feature) {
                hw->addFnAttr("target-features", target.isX86() ? feature->x86_features : feature->arm_features);
                auto* probe = BasicBlock::Create(ctx, "detect", &fn, fast);
                auto* cache = new GlobalVariable(m, b.getInt8Ty(), false, GlobalValue::InternalLinkage,
                                                 b.getInt8(0), hw->getName() + ".capability");
                auto* state = b.CreateLoad(b.getInt8Ty(), cache);
                state->setAtomic(AtomicOrdering::Monotonic);
                auto* select = b.CreateSwitch(state, probe, 2);
                select->addCase(b.getInt8(1), slow);
                select->addCase(b.getInt8(2), fast);
                b.SetInsertPoint(probe);
                auto* ok = available(b, m, target, *feature);
                b.CreateStore(b.CreateSelect(ok, b.getInt8(2), b.getInt8(1)), cache)->setAtomic(AtomicOrdering::Monotonic);
                b.CreateCondBr(ok, fast, slow);
            } else {
                b.CreateBr(fast);
            }
            b.SetInsertPoint(fast);
            SmallVector<Value*> args;
            for (auto& arg : fn.args()) args.push_back(&arg);
            Value* saved = nullptr;
            if (feature == &dit || feature == &dit_sha3) {
                // The feature query must succeed before touching DIT. The
                // kernel is a direct, non-throwing call on the same thread.
                fn.addFnAttr("target-features", "+dit");
                hw->addFnAttr(Attribute::OptimizeNone);
                // Keep the kernel ABI fixed. Argument promotion can otherwise
                // insert loads between the DIT guard and the checked call.
                if (const auto kind = Attribute::getAttrKindFromName("noipa"); kind != Attribute::None)
                    hw->addFnAttr(kind);
                hw->addFnAttr(Attribute::NoUnwind);
                hw->addFnAttr("jvav.constant_time");
                hw->addFnAttr("jvav.dit");
                for (unsigned i = 0; i < args.size(); ++i) {
                    if (fn.getAttributes().hasParamAttr(i, "jvav.span"))
                        hw->addParamAttr(i, Attribute::get(ctx, "jvav.span"));
                }
                auto* read = FunctionType::get(b.getInt64Ty(), false);
                saved = b.CreateCall(read, InlineAsm::get(read, enter_dit, "=r,~{memory}", true));
            }
            auto* result = b.CreateCall(hw, args);
            if (saved) {
                auto* restore = FunctionType::get(b.getVoidTy(), {b.getInt64Ty()}, false);
                b.CreateCall(restore, InlineAsm::get(restore, leave_dit, "r,~{memory}", true), {saved});
            }
            if (fn.getReturnType()->isVoidTy()) b.CreateRetVoid();
            else b.CreateRet(result);
            b.SetInsertPoint(BasicBlock::Create(ctx, "entry", hw));
            emit(b, *hw, target.isAArch64());
        }

        // Keep the original checked definition intact. Its callers can use
        // this private primitive only for the bundled library. All branches
        // here depend on CPU support or a public span length.
        void dispatch_dit(Function& portable, const Triple& target, auto emit, unsigned min_length = 0, bool with_sha3 = false) {
            auto& ctx = portable.getContext();
            auto* gate = Function::Create(portable.getFunctionType(), GlobalValue::InternalLinkage,
                                          portable.getName() + ".dispatch", portable.getParent());
            gate->addFnAttr(Attribute::NoInline);
            gate->addFnAttr(Attribute::OptimizeNone);
            gate->addFnAttr("jvav.crypto_primitive");
            gate->addFnAttr("jvav.dit.dispatch");
            portable.replaceAllUsesWith(gate);
            Builder b(BasicBlock::Create(ctx, "portable", gate));
            SmallVector<Value*> args;
            for (auto& arg : gate->args()) {
                args.push_back(&arg);
                if (arg.getType() == StructType::get(b.getPtrTy(), b.getInt64Ty()))
                    gate->addParamAttr(arg.getArgNo(), Attribute::get(ctx, "jvav.span"));
            }
            auto* result = b.CreateCall(&portable, args);
            if (portable.getReturnType()->isVoidTy()) b.CreateRetVoid();
            else b.CreateRet(result);
            auto* fallback = b.GetInsertBlock();
            auto kernel = [&](Builder& body, Function& hw, bool) { emit(body, hw); };
            dispatch(*gate, target, &dit, kernel);
            // Each dispatcher prepends its own probe. A CPU without SHA3
            // still gets the DIT-only kernel when it supports DIT.
            if (with_sha3) dispatch(*gate, target, &dit_sha3, kernel);
            if (min_length) {
                auto* probe = &gate->getEntryBlock();
                b.SetInsertPoint(BasicBlock::Create(ctx, "length", gate, probe));
                auto* length = b.CreateExtractValue(gate->getArg(0), 1);
                b.CreateCondBr(b.CreateICmpUGE(length, b.getInt64(min_length)), probe, fallback);
            }
        }

        Value* load(Builder& b, Type* type, Value* base, unsigned offset) {
            return b.CreateAlignedLoad(type, b.CreateConstGEP1_64(b.getInt8Ty(), base, offset), Align(1));
        }

        void store(Builder& b, Value* value, Value* base, unsigned offset) {
            b.CreateAlignedStore(value, b.CreateConstGEP1_64(b.getInt8Ty(), base, offset), Align(1));
        }

        Value* op(Builder& b, Intrinsic::ID id, ArrayRef<Value*> args) {
            return b.CreateIntrinsic(id, ArrayRef<Type*>{}, args);
        }

        // Every store remains volatile, including when the caller's
        // buffer is dead. The caller supplies a nonempty multiple of 16.
        void clear_blocks(Builder& b, Function& fn, bool) {
            auto* base = b.CreateExtractValue(fn.getArg(0), 0);
            auto* end = b.CreateExtractValue(fn.getArg(0), 1);
            // Process any last unpaired block after the pairs. The paired loop
            // keeps the same volatile stores in increasing address order.
            auto* entry = b.GetInsertBlock();
            auto* single = BasicBlock::Create(fn.getContext(), "clear.single", &fn);
            auto* pairs = BasicBlock::Create(fn.getContext(), "clear.pairs", &fn);
            auto* finish = BasicBlock::Create(fn.getContext(), "finish", &fn);
            auto* zero = Constant::getNullValue(FixedVectorType::get(b.getInt8Ty(), 16));
            auto* limit = b.CreateAnd(end, b.getInt64(~std::uint64_t(31)));
            b.CreateCondBr(b.CreateICmpEQ(limit, b.getInt64(0)), single, pairs);

            b.SetInsertPoint(pairs);
            auto* offset = b.CreatePHI(b.getInt64Ty(), 2);
            offset->addIncoming(b.getInt64(0), entry);
            auto* first = b.CreateGEP(b.getInt8Ty(), base, offset);
            b.CreateAlignedStore(zero, first, Align(1), true);
            b.CreateAlignedStore(zero, b.CreateGEP(b.getInt8Ty(), first, b.getInt64(16)), Align(1), true);
            auto* next = b.CreateAdd(offset, b.getInt64(32));
            offset->addIncoming(next, pairs);
            auto* check = BasicBlock::Create(fn.getContext(), "clear.check", &fn, single);
            b.CreateCondBr(b.CreateICmpULT(next, limit), pairs, check);
            b.SetInsertPoint(check);
            b.CreateCondBr(b.CreateICmpEQ(limit, end), finish, single);

            b.SetInsertPoint(single);
            b.CreateAlignedStore(zero, b.CreateGEP(b.getInt8Ty(), base, limit), Align(1), true);
            b.CreateBr(finish);
            b.SetInsertPoint(finish);
            b.CreateRetVoid();
        }

        // FIPS 197 KeyExpansion. Four identical columns make ShiftRows
        // a no-op for SubWord, including AES-256's extra substitution.
        void expand_key(Builder& b, Function& fn, bool arm) {
            auto* dst = b.CreateExtractValue(fn.getArg(0), 0);
            auto* key = b.CreateExtractValue(fn.getArg(1), 0);
            auto* n = b.CreateExtractValue(fn.getArg(1), 1);
            auto* type = FixedVectorType::get(b.getIntNTy(arm ? 8 : 64), arm ? 16 : 2);
            auto sub_word = [&](Value* word) {
                auto* data = b.CreateVectorSplat(4, word);
                auto* out = op(b, arm ? Intrinsic::ID(aarch64_crypto_aese) : Intrinsic::ID(x86_aesni_aesenclast),
                               {b.CreateBitCast(data, type), Constant::getNullValue(type)});
                return b.CreateExtractElement(b.CreateBitCast(out, data->getType()), b.getInt32(0));
            };
            auto* small = BasicBlock::Create(fn.getContext(), "aes128", &fn);
            auto* medium = BasicBlock::Create(fn.getContext(), "aes192", &fn);
            auto* large = BasicBlock::Create(fn.getContext(), "aes256", &fn);
            auto* select = b.CreateSwitch(n, large, 2);
            select->addCase(b.getInt64(16), small);
            select->addCase(b.getInt64(24), medium);
            for (unsigned nk : {4u, 6u, 8u}) {
                b.SetInsertPoint(nk == 4 ? small : nk == 6 ? medium : large);
                if (arm && nk != 6) {
                    // Generate all four words of a round together. The
                    // prefix XOR needs two shifts, independent of SubWord.
                    auto* zero = Constant::getNullValue(type);
                    Value* w[15];
                    for (unsigned i = 0; i < nk / 4; ++i) w[i] = load(b, type, key, i * 16);
                    unsigned rc = 1;
                    for (unsigned i = 0; i < nk + 7; ++i) {
                        if (i >= nk / 4) {
                            auto* block = w[i - nk / 4];
                            auto* adjacent = b.CreateShuffleVector(zero, block,
                                {12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27});
                            auto* pair = b.CreateXor(block, adjacent);
                            auto* prefix = b.CreateXor(pair, b.CreateShuffleVector(zero, pair,
                                {8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23}));
                            const bool rotate = nk == 4 || i % 2 == 0;
                            // Replicate the last word, applying RotWord only where required.
                            int mask[16];
                            for (int j = 0; j < 16; ++j) mask[j] = 12 + (j + rotate) % 4;
                            auto* last = b.CreateShuffleVector(w[i - 1], mask);
                            auto* t = op(b, aarch64_crypto_aese, {last, zero});
                            if (rotate) {
                                auto* constant = b.CreateVectorSplat(4, b.getInt32(rc));
                                prefix = b.CreateXor(prefix, b.CreateBitCast(constant, type));
                                rc = (rc << 1) ^ (rc & 0x80 ? 0x11b : 0);
                            }
                            w[i] = b.CreateXor(t, prefix);
                        }
                        store(b, w[i], dst, i * 16);
                    }
                    b.CreateRetVoid();
                    continue;
                }
                Value* w[60];
                for (unsigned i = 0; i < nk; ++i) w[i] = load(b, b.getInt32Ty(), key, i * 4);
                unsigned rc = 1;
                for (unsigned i = 0; i < 4 * (nk + 7); ++i) {
                    if (i >= nk) {
                        auto* t = w[i - 1];
                        if (i % nk == 0) {
                            auto* rotated = b.CreateOr(b.CreateLShr(t, 8), b.CreateShl(t, 24));
                            t = b.CreateXor(sub_word(rotated), b.getInt32(rc));
                            rc = (rc << 1) ^ (rc & 0x80 ? 0x11b : 0);
                        } else if (nk == 8 && i % nk == 4) t = sub_word(t);
                        w[i] = b.CreateXor(w[i - nk], t);
                    }
                    store(b, w[i], dst, i * 4);
                }
                b.CreateRetVoid();
            }
        }

        void aes_block(Builder& b, Function& fn, bool arm) {
            auto* type = FixedVectorType::get(b.getIntNTy(arm ? 8 : 64), arm ? 16 : 2);
            auto* dst = b.CreateExtractValue(fn.getArg(0), 0);
            auto* keys = b.CreateExtractValue(fn.getArg(1), 0);
            auto* last = b.CreateSub(b.CreateExtractValue(fn.getArg(1), 1), b.getInt64(16));
            auto* src = load(b, type, b.CreateExtractValue(fn.getArg(2), 0), 0);
            auto* enc = BasicBlock::Create(fn.getContext(), "encrypt", &fn);
            auto* dec = BasicBlock::Create(fn.getContext(), "decrypt", &fn);
            b.CreateCondBr(fn.getArg(3), dec, enc);
            for (bool decrypt : {false, true}) {
                auto* init = decrypt ? dec : enc;
                auto* loop = BasicBlock::Create(fn.getContext(), "round", &fn);
                auto* finish = BasicBlock::Create(fn.getContext(), "last", &fn);
                b.SetInsertPoint(init);
                auto key = [&](Value* offset) {
                    return b.CreateAlignedLoad(type, b.CreateGEP(b.getInt8Ty(), keys, offset), Align(1));
                };
                auto* first = key(decrypt ? last : b.getInt64(0));
                auto* initial = arm ? op(b, decrypt ? aarch64_crypto_aesd : aarch64_crypto_aese, {src, first})
                                    : b.CreateXor(src, first);
                b.CreateBr(loop);
                b.SetInsertPoint(loop);
                auto* state = b.CreatePHI(type, 2);
                auto* pos = b.CreatePHI(b.getInt64Ty(), 2);
                pos->addIncoming(b.getInt64(16), init);
                state->addIncoming(initial, init);
                Value* k = key(decrypt ? b.CreateSub(last, pos) : pos);
                // Convert only interior decryption keys to the equivalent inverse schedule.
                if (decrypt) k = op(b, arm ? Intrinsic::ID(aarch64_crypto_aesimc) : Intrinsic::ID(x86_aesni_aesimc), {k});
                Value* next;
                if (arm) {
                    auto* mixed = op(b, decrypt ? aarch64_crypto_aesimc : aarch64_crypto_aesmc, {state});
                    next = op(b, decrypt ? aarch64_crypto_aesd : aarch64_crypto_aese, {mixed, k});
                } else next = op(b, decrypt ? x86_aesni_aesdec : x86_aesni_aesenc, {state, k});
                auto* offset = b.CreateAdd(pos, b.getInt64(16));
                state->addIncoming(next, loop);
                pos->addIncoming(offset, loop);
                b.CreateCondBr(b.CreateICmpULT(offset, last), loop, finish);
                b.SetInsertPoint(finish);
                auto* final_key = key(decrypt ? b.getInt64(0) : last);
                auto* out = arm ? b.CreateXor(next, final_key)
                                : op(b, decrypt ? x86_aesni_aesdeclast : x86_aesni_aesenclast, {next, final_key});
                store(b, out, dst, 0);
                b.CreateRetVoid();
            }
        }

        struct polynomial_pair { Value* low; Value* high; };

        polynomial_pair polynomial_product(Builder& b, bool arm, Value* a, Value* h) {
            auto* wide = b.getIntNTy(128);
            auto mul = [&](Value* x, Value* y) {
                auto splat = [&](Value* v) { return b.CreateVectorSplat(2, v); };
                auto* product = arm ? op(b, aarch64_neon_pmull64, {x, y})
                                    : op(b, x86_pclmulqdq, {splat(x), splat(y), b.getInt8(0)});
                return b.CreateBitCast(product, wide);
            };
            auto* x = b.CreateTrunc(a, b.getInt64Ty());
            auto* y = b.CreateTrunc(b.CreateLShr(a, 64), b.getInt64Ty());
            auto* u = b.CreateTrunc(h, b.getInt64Ty());
            auto* v = b.CreateTrunc(b.CreateLShr(h, 64), b.getInt64Ty());
            auto* low = mul(x, u);
            auto* high = mul(y, v);
            auto* middle = b.CreateXor(mul(b.CreateXor(x, y), b.CreateXor(u, v)), b.CreateXor(low, high));
            return {b.CreateXor(low, b.CreateShl(middle, 64)), b.CreateXor(high, b.CreateLShr(middle, 64))};
        }

        Value* reduce_polynomial(Builder& b, polynomial_pair product) {
            auto [low, high] = product;
            // x^128 = x^7 + x^2 + x + 1. The second fold has at most 7 input bits.
            auto fold = [&](Value* w) {
                return b.CreateXor(b.CreateXor(w, b.CreateShl(w, 1)), b.CreateXor(b.CreateShl(w, 2), b.CreateShl(w, 7)));
            };
            auto* carry = b.CreateXor(b.CreateLShr(high, 127), b.CreateXor(b.CreateLShr(high, 126), b.CreateLShr(high, 121)));
            return b.CreateXor(low, b.CreateXor(fold(high), fold(carry)));
        }

        // The high bit of the first network byte represents x^0.
        Value* coefficients(Builder& b, Value* block) {
            auto* wide = b.getIntNTy(128);
            auto* hi = b.CreateZExt(b.CreateExtractValue(block, 0), wide);
            auto* lo = b.CreateZExt(b.CreateExtractValue(block, 1), wide);
            return b.CreateUnaryIntrinsic(bitreverse, b.CreateOr(b.CreateShl(hi, 64), lo));
        }

        void return_hash(Builder& b, Function& fn, Value* reduced) {
            auto* hash = b.CreateUnaryIntrinsic(bitreverse, reduced);
            auto* first = b.CreateTrunc(b.CreateLShr(hash, 64), b.getInt64Ty());
            auto* second = b.CreateTrunc(hash, b.getInt64Ty());
            auto* out = b.CreateInsertValue(PoisonValue::get(fn.getReturnType()), first, 0);
            b.CreateRet(b.CreateInsertValue(out, second, 1));
        }

        // Generate H^1 to H^8 in the same representation as the
        // grouped kernels. Each wire byte needs just one bit reversal.
        struct arm_ghash {
            Builder& b;
            FixedVectorType* lanes = FixedVectorType::get(b.getInt64Ty(), 2);

            Value* pmull(Value* a, Value* h, unsigned i) {
                auto* x = b.CreateExtractElement(a, b.getInt32(i));
                auto* y = b.CreateExtractElement(h, b.getInt32(i));
                return b.CreateBitCast(op(b, aarch64_neon_pmull64, {x, y}), lanes);
            }

            Value* cross(Value* v) { return b.CreateXor(v, b.CreateShuffleVector(v, {1, 0})); }

            // Identical LLVM operands denote a square, whose mixed
            // terms cancel. This decision is made during code generation.
            Value* multiply(Value* x, Value* y) {
                auto* lo = pmull(x, y, 0);
                auto* hi = pmull(x, y, 1);
                auto* mid = b.CreateShuffleVector(lo, hi, {1, 2});
                if (x != y) {
                    auto* mixed = b.CreateXor(b.CreateXor(lo, hi), pmull(cross(x), cross(y), 0));
                    mid = b.CreateXor(mid, mixed);
                }
                // Fold the uppermost word, then the remaining high word.
                auto* p = b.CreateVectorSplat(2, b.getInt64(0x87));
                mid = b.CreateXor(mid, pmull(hi, p, 1));
                return b.CreateXor(b.CreateShuffleVector(lo, mid, {0, 2}), pmull(mid, p, 1));
            }

            void prepare(Value* h, Value* (&powers)[8]) {
                powers[0] = b.CreateBitCast(coefficients(b, h), lanes);
                for (unsigned n = 2; n <= 8; ++n)
                    powers[n - 1] = multiply(powers[n / 2 - 1], powers[(n + 1) / 2 - 1]);
            }
        };

        void ghash(Builder& b, Function& fn, bool arm) {
            auto* x = coefficients(b, fn.getArg(0));
            auto* h = coefficients(b, fn.getArg(1));
            if (arm && fn.getParent()->getDataLayout().isLittleEndian()) {
                arm_ghash g{b};
                auto* out = g.multiply(b.CreateBitCast(x, g.lanes), b.CreateBitCast(h, g.lanes));
                return_hash(b, fn, b.CreateBitCast(out, b.getIntNTy(128)));
            } else {
                return_hash(b, fn, reduce_polynomial(b, polynomial_product(b, arm, x, h)));
            }
        }

        // LLVM assigns the registers. Every working register is an
        // early-clobber output, including scratch space. Tie the state
        // inputs to their outputs and keep read-only operands distinct.
        struct neon_asm {
            Builder& b;
            FixedVectorType* type;
            unsigned outputs;
            SmallVector<Value*> args;
            std::string constraints = "=&w";
            std::string code;

            neon_asm(Builder& b, FixedVectorType* type, unsigned outputs) : b(b), type(type), outputs(outputs) {
                for (unsigned i = 1; i < outputs; ++i) constraints += ",=&w";
            }

            static std::string reg(unsigned i) { return "$" + std::to_string(i); }
            static std::string bytes(unsigned i) { return reg(i) + ".16b"; }
            static std::string pair(unsigned i) { return reg(i) + ".2d"; }
            static std::string quad(unsigned i) { return "${" + std::to_string(i) + ":q}"; }

            void tie(unsigned output, Value* value) {
                args.push_back(b.CreateBitCast(value, type));
                constraints += "," + std::to_string(output);
            }

            unsigned next_input() const { return outputs + args.size(); }

            unsigned input(Value* value) {
                if (value->getType()->isPointerTy()) {
                    args.push_back(value);
                    constraints += ",r";
                } else {
                    args.push_back(b.CreateBitCast(value, type));
                    constraints += ",w";
                }
                return outputs + args.size() - 1;
            }

            void emit(const std::string& line) { code += line + "\n\t"; }

            Value* call(bool writes) {
                SmallVector<Type*> inputs;
                for (auto* v : args) inputs.push_back(v->getType());
                SmallVector<Type*> results(outputs, type);
                auto* sig = FunctionType::get(StructType::get(b.getContext(), results), inputs, false);
                auto* body = InlineAsm::get(sig, code, constraints + ",~{memory}", writes);
                return b.CreateCall(sig, body, args);
            }
        };

        // GCM uses 96-bit nonces. The last word of J0 is 1, so the
        // initial payload counter is 2. Increment words in host order.
        Value* first_counter(Builder& b, Function& fn) {
            auto* nonce = b.CreateExtractValue(fn.getArg(2), 0);
            auto* prefix = b.CreateZExt(load(b, b.getIntNTy(96), nonce, 0), b.getIntNTy(128));
            auto* row = FixedVectorType::get(b.getInt32Ty(), 4);
            auto* words = b.CreateUnaryIntrinsic(bswap, b.CreateBitCast(prefix, row));
            return b.CreateInsertElement(words, b.getInt32(2), b.getInt32(3));
        }

        Value* counter_step(Builder& b, unsigned n) {
            return ConstantVector::get({b.getInt32(0), b.getInt32(0), b.getInt32(0), b.getInt32(n)});
        }

        void with_aes_rounds(Builder& b, Function& fn, auto generate, bool allow192 = false) {
            auto* size = b.CreateExtractValue(fn.getArg(1), 1);
            auto* short_key = BasicBlock::Create(fn.getContext(), "aes128", &fn);
            auto* long_key = BasicBlock::Create(fn.getContext(), "aes256", &fn);
            if (allow192) {
                auto* medium_key = BasicBlock::Create(fn.getContext(), "aes192", &fn);
                auto* other = BasicBlock::Create(fn.getContext(), "other", &fn);
                b.CreateCondBr(b.CreateICmpEQ(size, b.getInt64(208)), medium_key, other);
                b.SetInsertPoint(medium_key);
                generate(12);
                b.SetInsertPoint(other);
            }
            b.CreateCondBr(b.CreateICmpEQ(size, b.getInt64(176)), short_key, long_key);
            b.SetInsertPoint(short_key);
            generate(10);
            b.SetInsertPoint(long_key);
            generate(14);
        }

        // IEEE 1619 stores the polynomial in little-endian order. The low lane
        // receives the reduction term, the high lane receives the carry bit.
        Value* advance_tweak(Builder& b, Value* tweak) {
            auto* limbs = b.CreateBitCast(tweak, FixedVectorType::get(b.getInt64Ty(), 2));
            auto* signs = b.CreateAShr(limbs, 63);
            auto* factors = ConstantVector::get({b.getInt64(0x87), b.getInt64(1)});
            auto* carry = b.CreateAnd(b.CreateShuffleVector(signs, {1, 0}), factors);
            return b.CreateBitCast(b.CreateXor(b.CreateShl(limbs, 1), carry), tweak->getType());
        }

        // Issue the same round on independent blocks before the next round.
        void transform_blocks(Builder& b, bool arm, bool decrypt, MutableArrayRef<Value*> state, ArrayRef<Value*> key) {
            const unsigned rounds = key.size() - 1;
            for (unsigned r = 0; r < rounds; ++r) {
                for (auto*& v : state) {
                    if (arm) {
                        v = op(b, decrypt ? aarch64_crypto_aesd : aarch64_crypto_aese, {v, key[r]});
                        if (r + 1 != rounds) v = op(b, decrypt ? aarch64_crypto_aesimc : aarch64_crypto_aesmc, {v});
                    } else if (!r) v = b.CreateXor(v, key[0]);
                    else v = op(b, decrypt ? x86_aesni_aesdec : x86_aesni_aesenc, {v, key[r]});
                }
            }
            for (auto*& v : state) {
                v = arm ? b.CreateXor(v, key[rounds])
                        : op(b, decrypt ? x86_aesni_aesdeclast : x86_aesni_aesenclast, {v, key[rounds]});
            }
        }

        // The caller validates the schedule and passes only whole blocks. The
        // partial XTS pair is handled by the same Jvav code on every target.
        template<bool Xts>
        void aes_blocks(Builder& b, Function& fn, bool arm) {
            auto* type = FixedVectorType::get(b.getIntNTy(arm ? 8 : 64), arm ? 16 : 2);
            auto* dst = b.CreateExtractValue(fn.getArg(0), 0);
            auto* schedule = b.CreateExtractValue(fn.getArg(1), 0);
            auto* seed = b.CreateExtractValue(fn.getArg(2), 0);
            auto* src = b.CreateExtractValue(fn.getArg(3), 0);
            auto* size = b.CreateExtractValue(fn.getArg(3), 1);
            auto* enc = BasicBlock::Create(fn.getContext(), "encrypt", &fn);
            auto* dec = BasicBlock::Create(fn.getContext(), "decrypt", &fn);
            b.CreateCondBr(fn.getArg(4), dec, enc);
            for (bool decrypt : {false, true}) {
                b.SetInsertPoint(decrypt ? dec : enc);
                with_aes_rounds(b, fn, [&](unsigned rounds) {
                    Value* key[15];
                    for (unsigned i = 0; i <= rounds; ++i) {
                        auto* k = load(b, type, schedule, (decrypt ? rounds - i : i) * 16);
                        if (decrypt && i && i != rounds)
                            k = op(b, arm ? Intrinsic::ID(aarch64_crypto_aesimc) : Intrinsic::ID(x86_aesni_aesimc), {k});
                        key[i] = k;
                    }
                    Value* offset = b.getInt64(0);
                    Value* chain = load(b, type, seed, 0);
                    auto process = [&](unsigned count) {
                        auto* init = b.GetInsertBlock();
                        auto* test = BasicBlock::Create(fn.getContext(), "remaining", &fn);
                        auto* body = BasicBlock::Create(fn.getContext(), "blocks", &fn);
                        auto* done = BasicBlock::Create(fn.getContext(), "done", &fn);
                        b.CreateBr(test);
                        b.SetInsertPoint(test);
                        auto* pos = b.CreatePHI(b.getInt64Ty(), 2);
                        auto* mask = b.CreatePHI(type, 2);
                        pos->addIncoming(offset, init);
                        mask->addIncoming(chain, init);
                        auto* stride = b.getInt64(count * 16);
                        b.CreateCondBr(b.CreateICmpUGE(b.CreateSub(size, pos), stride), body, done);
                        b.SetInsertPoint(body);
                        auto* in = b.CreateGEP(b.getInt8Ty(), src, pos);
                        auto* out = b.CreateGEP(b.getInt8Ty(), dst, pos);
                        Value* state[8];
                        Value* masks[8];
                        Value* next = mask;
                        for (unsigned i = 0; i < count; ++i) {
                            auto* block = load(b, type, in, i * 16);
                            masks[i] = next;
                            state[i] = Xts || !decrypt ? b.CreateXor(block, next) : block;
                            next = Xts ? advance_tweak(b, next) : block;
                        }
                        transform_blocks(b, arm, decrypt, {state, count}, {key, rounds + 1});
                        for (unsigned i = 0; i < count; ++i) {
                            auto* v = state[i];
                            if (Xts || decrypt) v = b.CreateXor(v, masks[i]);
                            else next = v;
                            store(b, v, out, 16 * i);
                        }
                        pos->addIncoming(b.CreateAdd(pos, stride), body);
                        mask->addIncoming(next, body);
                        b.CreateBr(test);
                        b.SetInsertPoint(done);
                        offset = pos;
                        chain = mask;
                    };
                    // CBC encryption feeds the previous result into each block.
                    if (Xts || decrypt) process(Xts && arm ? 8 : 4);
                    process(1);
                    if (Xts) store(b, chain, seed, 0);
                    b.CreateRetVoid();
                }, !Xts);
            }
        }

        enum class ccm_mode { seal, open, crypt };

        // AES-128-CCM authenticates plaintext. Interleave a single CBC-MAC
        // chain with independent counters. Opening keeps only the next mask
        // in the caller's private scratch. The four-counter pass writes
        // plaintext only after the Jvav caller has checked the complete tag.
        template<ccm_mode Mode>
        void ccm_blocks(Builder& b, Function& fn, bool arm) {
            constexpr bool authenticate = Mode != ccm_mode::crypt;
            constexpr bool opening = Mode == ccm_mode::open;
            constexpr unsigned blocks = authenticate ? 1 : 4;
            auto* type = FixedVectorType::get(b.getIntNTy(arm ? 8 : 64), arm ? 16 : 2);
            auto* keys = b.CreateExtractValue(fn.getArg(1), 0);
            auto* zero = b.CreateExtractValue(fn.getArg(2), 0);
            auto* src = b.CreateExtractValue(fn.getArg(3), 0);
            auto* length = b.CreateExtractValue(fn.getArg(3), 1);
            auto* dst = b.CreateExtractValue(fn.getArg(authenticate ? 4 : 0), 0);
            Value* key[11];
            for (unsigned i = 0; i <= 10; ++i) key[i] = load(b, type, keys, 16 * i);

            // The counter is the low 24 bits of the last big-endian word.
            // The public length bound (2^24 - 1 bytes) leaves room for n+1.
            auto* words = FixedVectorType::get(b.getInt32Ty(), 4);
            auto* start = b.CreateUnaryIntrinsic(bswap, load(b, words, zero, 0));
            auto* initial = b.CreateAdd(start, counter_step(b, opening ? 2 : 1));
            Value* mac = nullptr;
            Value* first = nullptr;
            Value* mask = nullptr;
            if constexpr (authenticate) {
                mac = b.CreateExtractValue(fn.getArg(0), 0);
                first = load(b, type, mac, 0);
                if constexpr (opening) mask = load(b, type, dst, 0);
            }
            auto* entry = b.GetInsertBlock();
            auto* loop = BasicBlock::Create(fn.getContext(), "blocks", &fn);
            auto* finish = BasicBlock::Create(fn.getContext(), "finish", &fn);
            b.CreateBr(loop);
            b.SetInsertPoint(loop);
            auto carry = [&](Value* value) {
                auto* state = b.CreatePHI(value->getType(), 2);
                state->addIncoming(value, entry);
                return state;
            };
            auto* pos = carry(b.getInt64(0));
            auto* counter = carry(initial);
            auto* previous = authenticate ? carry(first) : nullptr;
            auto* stream = opening ? carry(mask) : nullptr;
            auto* in = b.CreateGEP(b.getInt8Ty(), src, pos);
            Value* input[blocks];
            Value* state[blocks + unsigned(authenticate)];
            for (unsigned i = 0; i < blocks; ++i) {
                auto* value = b.CreateAdd(counter, counter_step(b, i));
                state[i] = b.CreateBitCast(b.CreateUnaryIntrinsic(bswap, value), type);
                input[i] = load(b, type, in, 16 * i);
            }
            if constexpr (authenticate) {
                auto* plain = opening ? b.CreateXor(input[0], stream) : input[0];
                state[blocks] = b.CreateXor(previous, plain);
            }
            transform_blocks(b, arm, false, state, key);
            if constexpr (authenticate) previous->addIncoming(state[blocks], loop);
            if constexpr (opening) {
                stream->addIncoming(state[0], loop);
            } else {
                auto* out = b.CreateGEP(b.getInt8Ty(), dst, pos);
                for (unsigned i = 0; i < blocks; ++i)
                    store(b, b.CreateXor(input[i], state[i]), out, 16 * i);
            }
            auto* next = b.CreateAdd(pos, b.getInt64(16 * blocks));
            counter->addIncoming(b.CreateAdd(counter, counter_step(b, blocks)), loop);
            pos->addIncoming(next, loop);
            b.CreateCondBr(b.CreateICmpULT(next, length), loop, finish);
            b.SetInsertPoint(finish);
            if constexpr (authenticate) store(b, state[blocks], mac, 0);
            if constexpr (opening) store(b, state[0], dst, 0);
            b.CreateRetVoid();
        }

        enum class gcm_mode { absorb, crypt, seal };

        // A seal shares eight registers between AES-CTR output and the
        // GHASH input. Opening runs the two stages in separate calls,
        // with tag verification between them. The loop never sees a tail.
        struct arm_gcm : neon_asm {
            static constexpr unsigned hash = 0, counter = 1, block = 2, scratch = block + 8;
            bool eor3;

            arm_gcm(Builder& b, bool authenticate, bool eor3)
                : neon_asm(b, FixedVectorType::get(b.getInt8Ty(), 16), scratch + (authenticate ? 6 : 3)), eor3(eor3) {}

            void transfer(const char* op, unsigned dst, unsigned address, unsigned offset) {
                emit(std::string(op) + " " + quad(dst) + ", " + quad(dst + 1) + ", [" + reg(address) +
                     ", #" + std::to_string(offset) + "]");
            }

            void binary(const char* op, unsigned out, unsigned x, unsigned y) {
                emit(std::string(op) + " " + bytes(out) + ", " + bytes(x) + ", " + bytes(y));
            }

            void combine(unsigned out, unsigned x, unsigned y, unsigned z) {
                if (eor3) {
                    emit("eor3 " + bytes(out) + ", " + bytes(x) + ", " + bytes(y) + ", " + bytes(z));
                } else {
                    // The destination can alias x or z. Consume both first.
                    binary("eor", out, x, z);
                    binary("eor", out, out, y);
                }
            }

            void counters(unsigned rounds, unsigned keys, unsigned step, unsigned one, unsigned two) {
                // The low byte starts at 2 mod 8. The first six counters
                // cannot carry. Derive the last two from the next group,
                // whose low byte is at least 2, even across a byte carry.
                emit("rev32 " + bytes(block) + ", " + bytes(counter));
                emit("add " + reg(counter) + ".4s, " + reg(counter) + ".4s, " + reg(step) + ".4s");
                binary("add", block + 1, block, one);
                emit("rev32 " + bytes(scratch) + ", " + bytes(counter));
                binary("add", block + 2, block, two);
                binary("add", block + 3, block + 1, two);
                binary("sub", block + 6, scratch, two);
                binary("sub", block + 7, scratch, one);
                binary("add", block + 4, block + 2, two);
                binary("add", block + 5, block + 3, two);
                for (unsigned r = 0; r < rounds; ++r) {
                    if (r % 2 == 0) transfer("ldp", scratch, keys, r * 16);
                    for (unsigned i = block; i < block + 8; ++i) {
                        emit("aese " + bytes(i) + ", " + bytes(scratch + r % 2));
                        if (r + 1 < rounds) emit("aesmc " + bytes(i) + ", " + bytes(i));
                    }
                }
                emit("ldr " + quad(scratch + 2) + ", [" + reg(keys) + ", #" + std::to_string(rounds * 16) + "]");
            }

            void payload(unsigned src, unsigned dst, bool crypt, bool authenticate) {
                for (unsigned i = 0; i < 8; i += 2) {
                    transfer("ldp", crypt ? scratch : block + i, src, i * 16);
                    if (crypt) {
                        for (unsigned j = 0; j < 2; ++j)
                            combine(block + i + j, block + i + j, scratch + j, scratch + 2);
                        transfer("stp", block + i, dst, i * 16);
                    }
                    if (authenticate) {
                        for (unsigned j = block + i; j < block + i + 2; ++j) emit("rbit " + bytes(j) + ", " + bytes(j));
                    }
                }
            }

            void multiply(bool high, unsigned dst, unsigned x, unsigned y) {
                const std::string suffix = high ? ".2d" : ".1d";
                emit((high ? "pmull2 " : "pmull ") + reg(dst) + ".1q, " + reg(x) + suffix + ", " + reg(y) + suffix);
            }

            void half(unsigned dst, unsigned x, unsigned y) {
                emit("ext " + bytes(dst) + ", " + bytes(x) + ", " + bytes(y) + ", #8");
            }

            void authenticate(unsigned power, unsigned cross, unsigned modulus, unsigned first_cross) {
                constexpr unsigned low = scratch, high = scratch + 1, middle = scratch + 2;
                constexpr unsigned u = scratch + 3, v = scratch + 4, w = scratch + 5;
                binary("eor", block, block, hash);
                // Work backwards, leaving the only pair that depends on
                // the preceding hash until last. The first pair's input
                // registers then become scratch for the remaining pairs.
                for (int i = 6; i >= 0; i -= 2) {
                    const unsigned x = block + i, y = x + 1;
                    const unsigned lo = i == 6 ? low : block + 6;
                    const unsigned hi = i == 6 ? high : block + 7;
                    const unsigned mid = i == 6 ? middle : hash;
                    const bool separate = i == 0 && first_cross != 0;
                    if (separate) {
                        half(w, y, y);
                        binary("eor", hash, w, y);
                    } else {
                        emit("zip1 " + pair(hash) + ", " + pair(x) + ", " + pair(y));
                        emit("zip2 " + pair(w) + ", " + pair(x) + ", " + pair(y));
                        binary("eor", hash, hash, w);
                    }
                    multiply(false, lo, x, power + i);
                    multiply(true, hi, x, power + i);
                    multiply(false, u, y, power + i + 1);
                    multiply(true, v, y, power + i + 1);
                    multiply(true, w, hash, cross + i / 2);
                    if (separate) {
                        // Only x in the last pair depends on the previous
                        // hash. Multiply both halves by the same cross term
                        // so the other products can issue independently.
                        multiply(false, mid, x, first_cross);
                        multiply(true, x, x, first_cross);
                        binary("eor", w, w, x);
                    } else {
                        multiply(false, mid, hash, cross + i / 2);
                    }
                    if (i == 6) {
                        binary("eor", low, low, u);
                        binary("eor", high, high, v);
                        binary("eor", middle, middle, w);
                    } else {
                        combine(low, low, lo, u);
                        combine(high, high, hi, v);
                        combine(middle, middle, mid, w);
                    }
                }
                // The product has four words L0, L1 ^ M0, H0 ^ M1, H1.
                // Fold H1 * 0x87 into the two middle words, then multiply
                // the remaining high word by 0x87 and fold into the low pair.
                multiply(true, u, high, modulus);
                half(v, low, high);
                combine(middle, low, high, middle);
                combine(middle, middle, u, v);
                multiply(true, u, middle, modulus);
                emit("zip1 " + pair(v) + ", " + pair(low) + ", " + pair(middle));
                binary("eor", hash, u, v);
            }
        };

        // Eight powers H^8 ... H let us reduce one product per group.
        // Pack two cross terms per register so the combined path fits
        // the 32-register SIMD file without spilling products to memory.
        void arm_gcm_loop(Builder& b, Function& fn, bool eor3, unsigned rounds, Value* initial,
                          Value* start, ArrayRef<Value*> powers) {
            const bool crypt = initial != nullptr;
            const bool authenticate = start != nullptr;
            auto* data = fn.getArg(crypt ? 3 : 2);
            auto* src = b.CreateExtractValue(data, 0);
            auto* length = b.CreateExtractValue(data, 1);
            auto* init = b.GetInsertBlock();
            auto* loop = BasicBlock::Create(fn.getContext(), "groups", &fn);
            auto* finish = BasicBlock::Create(fn.getContext(), "finish", &fn);
            b.CreateBr(loop);
            b.SetInsertPoint(loop);
            auto* pos = b.CreatePHI(b.getInt64Ty(), 2);
            pos->addIncoming(b.getInt64(0), init);
            auto* hash = authenticate ? b.CreatePHI(start->getType(), 2) : nullptr;
            auto* counter = crypt ? b.CreatePHI(initial->getType(), 2) : nullptr;
            arm_gcm kernel(b, authenticate, eor3);
            if (hash) {
                hash->addIncoming(start, init);
                kernel.tie(arm_gcm::hash, hash);
            }
            if (counter) {
                counter->addIncoming(initial, init);
                kernel.tie(arm_gcm::counter, counter);
            }

            unsigned power = 0, cross = 0, dst = 0;
            if (authenticate) {
                power = kernel.next_input();
                for (auto* p : llvm::reverse(powers)) kernel.input(p);
                cross = kernel.next_input();
                for (unsigned i = 0; i < 8; i += 2) {
                    auto* lo = b.CreateShuffleVector(powers[7 - i], powers[6 - i], {0, 2});
                    auto* hi = b.CreateShuffleVector(powers[7 - i], powers[6 - i], {1, 3});
                    kernel.input(b.CreateXor(lo, hi));
                }
            }
            if (crypt) {
                auto step = kernel.input(counter_step(b, 8));
                auto one = kernel.input(counter_step(b, 1u << 24));
                auto two = kernel.input(counter_step(b, 2u << 24));
                auto keys = kernel.input(b.CreateExtractValue(fn.getArg(1), 0));
                kernel.counters(rounds, keys, step, one, two);
                auto* base = b.CreateExtractValue(fn.getArg(0), 0);
                dst = kernel.input(b.CreateGEP(b.getInt8Ty(), base, pos));
            }
            auto input = kernel.input(b.CreateGEP(b.getInt8Ty(), src, pos));
            kernel.payload(input, dst, crypt, authenticate);
            if (authenticate) {
                auto modulus = kernel.input(b.CreateVectorSplat(2, b.getInt64(0x87)));
                // The standalone GHASH has a spare register for both
                // copies of the H^8 cross term. Sealing needs it for CTR.
                unsigned first_cross = 0;
                if (!crypt) first_cross = kernel.input(arm_ghash{b}.cross(powers[7]));
                kernel.authenticate(power, cross, modulus, first_cross);
            }

            auto* result = kernel.call(crypt);
            auto* next = b.CreateAdd(pos, b.getInt64(128));
            auto advance = [&](PHINode* state, unsigned slot) {
                auto* updated = b.CreateBitCast(b.CreateExtractValue(result, slot), state->getType());
                state->addIncoming(updated, loop);
                return updated;
            };
            auto* acc = hash ? advance(hash, arm_gcm::hash) : nullptr;
            if (counter) advance(counter, arm_gcm::counter);
            pos->addIncoming(next, loop);
            b.CreateCondBr(b.CreateICmpULT(next, length), loop, finish);
            b.SetInsertPoint(finish);
            if (acc) return_hash(b, fn, b.CreateBitCast(acc, b.getIntNTy(128)));
            else b.CreateRetVoid();
        }

        template<gcm_mode Mode, bool Eor3>
        void arm_groups(Builder& b, Function& fn, bool) {
            Value* start = nullptr;
            Value* powers[8]{};
            if constexpr (Mode != gcm_mode::crypt) {
                arm_ghash ghash{b};
                const unsigned index = Mode == gcm_mode::seal ? 4 : 0;
                start = b.CreateBitCast(coefficients(b, fn.getArg(index)), ghash.lanes);
                ghash.prepare(fn.getArg(index + 1), powers);
            }
            if constexpr (Mode == gcm_mode::absorb) {
                arm_gcm_loop(b, fn, Eor3, 0, nullptr, start, powers);
            } else {
                auto* counter = first_counter(b, fn);
                with_aes_rounds(b, fn, [&](unsigned rounds) {
                    arm_gcm_loop(b, fn, Eor3, rounds, counter, start, powers);
                });
            }
        }

        // AES-NI keeps four independent counters in flight.
        void x86_crypt_groups(Builder& b, Function& fn, bool) {
            auto* type = FixedVectorType::get(b.getInt64Ty(), 2);
            auto* dst = b.CreateExtractValue(fn.getArg(0), 0);
            auto* keys = b.CreateExtractValue(fn.getArg(1), 0);
            auto* src = b.CreateExtractValue(fn.getArg(3), 0);
            auto* bytes = b.CreateExtractValue(fn.getArg(3), 1);
            auto* initial = first_counter(b, fn);
            with_aes_rounds(b, fn, [&](unsigned rounds) {
                auto* init = b.GetInsertBlock();
                auto* loop = BasicBlock::Create(fn.getContext(), "counters", &fn);
                auto* finish = BasicBlock::Create(fn.getContext(), "finish", &fn);
                Value* key[15];
                for (unsigned i = 0; i <= rounds; ++i) key[i] = load(b, type, keys, i * 16);
                b.CreateBr(loop);
                b.SetInsertPoint(loop);
                auto* pos = b.CreatePHI(b.getInt64Ty(), 2);
                auto* first = b.CreatePHI(initial->getType(), 2);
                pos->addIncoming(b.getInt64(0), init);
                first->addIncoming(initial, init);
                Value* state[4];
                for (unsigned i = 0; i < 4; ++i) {
                    auto* ctr = b.CreateAdd(first, counter_step(b, i));
                    auto* wire = b.CreateBitCast(b.CreateUnaryIntrinsic(bswap, ctr), type);
                    state[i] = b.CreateXor(wire, key[0]);
                }
                for (unsigned r = 1; r < rounds; ++r)
                    for (auto*& block : state) block = op(b, x86_aesni_aesenc, {block, key[r]});
                auto* in = b.CreateGEP(b.getInt8Ty(), src, pos);
                auto* out = b.CreateGEP(b.getInt8Ty(), dst, pos);
                for (unsigned i = 0; i < 4; ++i) {
                    auto* stream = op(b, x86_aesni_aesenclast, {state[i], key[rounds]});
                    store(b, b.CreateXor(load(b, type, in, i * 16), stream), out, i * 16);
                }
                auto* next = b.CreateAdd(pos, b.getInt64(64));
                pos->addIncoming(next, loop);
                first->addIncoming(b.CreateAdd(first, counter_step(b, 4)), loop);
                b.CreateCondBr(b.CreateICmpULT(next, bytes), loop, finish);
                b.SetInsertPoint(finish);
                b.CreateRetVoid();
            });
        }

        // Expand four GHASH updates and reduce their XOR once. The caller
        // supplies a nonempty multiple of 64 bytes, excluding any partial tail.
        void x86_absorb_groups(Builder& b, Function& fn, bool arm) {
            auto* init = b.GetInsertBlock();
            auto* data = b.CreateExtractValue(fn.getArg(2), 0);
            auto* end = b.CreateExtractValue(fn.getArg(2), 1);
            auto* start = coefficients(b, fn.getArg(0));
            Value* powers[4];
            powers[0] = coefficients(b, fn.getArg(1));
            for (unsigned i = 1; i < 4; ++i)
                powers[i] = reduce_polynomial(b, polynomial_product(b, arm, powers[i - 1], powers[0]));
            auto* loop = BasicBlock::Create(fn.getContext(), "blocks", &fn);
            auto* finish = BasicBlock::Create(fn.getContext(), "finish", &fn);
            b.CreateBr(loop);
            b.SetInsertPoint(loop);
            auto* pos = b.CreatePHI(b.getInt64Ty(), 2);
            auto* state = b.CreatePHI(start->getType(), 2);
            pos->addIncoming(b.getInt64(0), init);
            state->addIncoming(start, init);
            auto* base = b.CreateGEP(b.getInt8Ty(), data, pos);
            auto* zero = Constant::getNullValue(start->getType());
            polynomial_pair sum{zero, zero};
            for (unsigned i = 0; i < 4; ++i) {
                auto* block = load(b, start->getType(), base, 16 * i);
                Value* x = b.CreateUnaryIntrinsic(bitreverse, b.CreateUnaryIntrinsic(bswap, block));
                if (!i) x = b.CreateXor(x, state);
                auto term = polynomial_product(b, arm, x, powers[3 - i]);
                sum = {b.CreateXor(sum.low, term.low), b.CreateXor(sum.high, term.high)};
            }
            auto* hash = reduce_polynomial(b, sum);
            auto* next = b.CreateAdd(pos, b.getInt64(64));
            state->addIncoming(hash, loop);
            pos->addIncoming(next, loop);
            b.CreateCondBr(b.CreateICmpULT(next, end), loop, finish);
            b.SetInsertPoint(finish);
            return_hash(b, fn, hash);
        }

        // Each Arm SHA-1 operation advances ABCD by four rounds. The new E
        // is the original A rotated right by two, computed in parallel.
        void sha1_block(Builder& b, Function& fn, bool) {
            constexpr uint32_t constants[] = {0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xca62c1d6};
            constexpr Intrinsic::ID rounds[] = {aarch64_crypto_sha1c, aarch64_crypto_sha1p,
                                                aarch64_crypto_sha1m, aarch64_crypto_sha1p};
            auto* words = FixedVectorType::get(b.getInt32Ty(), 4);
            auto* dst = b.CreateExtractValue(fn.getArg(0), 0);
            auto* data = b.CreateExtractValue(fn.getArg(1), 0);
            auto* initial = load(b, words, dst, 0);
            auto* last = load(b, b.getInt32Ty(), dst, 16);
            auto* abcd = initial;
            auto* e = last;
            Value* w[20];
            for (unsigned i = 0; i < 20; ++i) {
                if (i < 4) {
                    w[i] = b.CreateUnaryIntrinsic(bswap, load(b, words, data, i * 16));
                } else {
                    auto* t = op(b, aarch64_crypto_sha1su0, {w[i - 4], w[i - 3], w[i - 2]});
                    w[i] = op(b, aarch64_crypto_sha1su1, {t, w[i - 1]});
                }
                auto* next = op(b, aarch64_crypto_sha1h, {b.CreateExtractElement(abcd, b.getInt32(0))});
                auto* wk = b.CreateAdd(w[i], b.CreateVectorSplat(4, b.getInt32(constants[i / 5])));
                abcd = op(b, rounds[i / 5], {abcd, e, wk});
                e = next;
            }
            store(b, b.CreateAdd(initial, abcd), dst, 0);
            store(b, b.CreateAdd(last, e), dst, 16);
            b.CreateRetVoid();
        }

        void rounds256(Builder& b, bool arm, Value* k, Value** state, Value** input) {
            auto* abcd = state[0];
            auto* efgh = state[1];
            auto* type = abcd->getType();
            // SHA-NI expects ABEF and CDGH, most significant word first.
            auto* a = arm ? abcd : b.CreateShuffleVector(abcd, efgh, {5, 4, 1, 0});
            auto* e = arm ? efgh : b.CreateShuffleVector(abcd, efgh, {7, 6, 3, 2});
            Value* w[16];
            for (unsigned i = 0; i < 16; ++i) {
                if (i < 4) w[i] = input[i];
                else if (arm) {
                    auto* t = op(b, aarch64_crypto_sha256su0, {w[i - 4], w[i - 3]});
                    w[i] = op(b, aarch64_crypto_sha256su1, {t, w[i - 2], w[i - 1]});
                } else {
                    auto* t = op(b, x86_sha256msg1, {w[i - 4], w[i - 3]});
                    auto* seventh = b.CreateShuffleVector(w[i - 2], w[i - 1], {1, 2, 3, 4});
                    w[i] = op(b, x86_sha256msg2, {b.CreateAdd(t, seventh), w[i - 1]});
                }
                auto* constants = b.CreateShuffleVector(load(b, type, k, 32 * i), load(b, type, k, 32 * i + 16), {1, 3, 5, 7});
                auto* wk = b.CreateAdd(w[i], constants);
                if (arm) {
                    // Preserve ABCD for SHA256H2 without inserting a
                    // register copy in the dependency chain of SHA256H.
                    auto* out = StructType::get(type, type, type);
                    auto* sig = FunctionType::get(out, {type, type, type}, false);
                    auto* round = InlineAsm::get(sig,
                        "mov $2.16b, $0.16b\n\t"
                        "sha256h ${0:q}, ${1:q}, $5.4s\n\t"
                        "sha256h2 ${1:q}, ${2:q}, $5.4s",
                        "=&w,=&w,=&w,0,1,w", false);
                    auto* pair = b.CreateCall(sig, round, {a, e, wk});
                    a = b.CreateExtractValue(pair, 0);
                    e = b.CreateExtractValue(pair, 1);
                } else {
                    e = op(b, x86_sha256rnds2, {e, a, wk});
                    a = op(b, x86_sha256rnds2, {a, e, b.CreateShuffleVector(wk, {2, 3, 0, 1})});
                }
            }
            state[0] = b.CreateAdd(abcd, arm ? a : b.CreateShuffleVector(a, e, {3, 2, 7, 6}));
            state[1] = b.CreateAdd(efgh, arm ? e : b.CreateShuffleVector(a, e, {1, 0, 5, 4}));
        }

        void rounds512(Builder& b, Value* k, Value** state, Value** input) {
            auto* type = state[0]->getType();
            Value* initial[] = {state[0], state[1], state[2], state[3]};
            auto [ab, cd, ef, gh] = initial;
            auto pair = [&](Value* x, Value* y) { return b.CreateShuffleVector(x, y, {1, 2}); };
            Value* w[40];
            for (unsigned i = 0; i < 40; ++i) {
                if (i < 8) w[i] = input[i];
                else {
                    auto* t = op(b, aarch64_crypto_sha512su0, {w[i - 8], w[i - 7]});
                    w[i] = op(b, aarch64_crypto_sha512su1, {t, w[i - 1], pair(w[i - 4], w[i - 3])});
                }
                // SHA512H consumes the first round in its high lane.
                auto* wk = b.CreateAdd(w[i], load(b, type, k, 16 * i));
                auto* sum = b.CreateAdd(gh, b.CreateShuffleVector(wk, {1, 0}));
                auto* t = op(b, aarch64_crypto_sha512h, {sum, pair(ef, gh), pair(cd, ef)});
                auto* next = op(b, aarch64_crypto_sha512h2, {t, cd, ab});
                gh = ef;
                ef = b.CreateAdd(cd, t);
                cd = ab;
                ab = next;
            }
            Value* rows[] = {ab, cd, ef, gh};
            for (unsigned i = 0; i < 4; ++i) state[i] = b.CreateAdd(rows[i], initial[i]);
        }

        // Buffered blocks already contain host-order words. A run of raw
        // bytes shares the same rounds and keeps the chaining state in
        // registers until the final block, including for incremental SHA-2.
        template<unsigned Bits, bool Bytes>
        void sha2_blocks(Builder& b, Function& fn, bool arm) {
            constexpr unsigned rows = Bits / 128;
            auto* type = FixedVectorType::get(b.getIntNTy(Bits / 8), 1024 / Bits);
            auto* dst = b.CreateExtractValue(fn.getArg(0), 0);
            auto* src = b.CreateExtractValue(fn.getArg(1), 0);
            auto* k = b.CreateExtractValue(fn.getArg(2), 0);
            Value* state[rows];
            for (unsigned i = 0; i < rows; ++i) state[i] = load(b, type, dst, 16 * i);
            PHINode* current[rows];
            PHINode* offset = nullptr;
            if constexpr (Bytes) {
                auto* entry = b.GetInsertBlock();
                auto* loop = BasicBlock::Create(fn.getContext(), "block", &fn);
                b.CreateBr(loop);
                b.SetInsertPoint(loop);
                offset = b.CreatePHI(b.getInt64Ty(), 2);
                offset->addIncoming(b.getInt64(0), entry);
                for (unsigned i = 0; i < rows; ++i) {
                    current[i] = b.CreatePHI(type, 2);
                    current[i]->addIncoming(state[i], entry);
                    state[i] = current[i];
                }
                src = b.CreateGEP(b.getInt8Ty(), src, offset);
                if constexpr (Bits == 512) {
                    // Forty round vectors cannot all live across a back edge.
                    // Load them in round order instead of spilling the table.
                    auto* sig = FunctionType::get(k->getType(), {k->getType()}, false);
                    k = b.CreateCall(sig, InlineAsm::get(sig, "", "=r,0", true), {k});
                }
            }
            Value* input[rows * 2];
            for (unsigned i = 0; i < rows * 2; ++i) {
                input[i] = load(b, type, src, 16 * i);
                if constexpr (Bytes) input[i] = b.CreateUnaryIntrinsic(bswap, input[i]);
            }
            if constexpr (Bits == 256) rounds256(b, arm, k, state, input);
            else rounds512(b, k, state, input);
            if constexpr (Bytes) {
                auto* loop = b.GetInsertBlock();
                for (unsigned i = 0; i < rows; ++i) current[i]->addIncoming(state[i], loop);
                auto* next = b.CreateAdd(offset, b.getInt64(rows * 32));
                offset->addIncoming(next, loop);
                auto* finish = BasicBlock::Create(fn.getContext(), "finish", &fn);
                b.CreateCondBr(b.CreateICmpULT(next, b.CreateExtractValue(fn.getArg(1), 1)), loop, finish);
                b.SetInsertPoint(finish);
                auto* last = b.CreateExtractValue(fn.getArg(3), 0);
                // Reload once at the end, freeing schedule registers during the loop.
                for (unsigned i = 0; i < rows * 2; ++i) {
                    auto* word = b.CreateAlignedLoad(type, b.CreateConstGEP1_64(b.getInt8Ty(), src, 16 * i), Align(1), true);
                    store(b, b.CreateUnaryIntrinsic(bswap, word), last, 16 * i);
                }
            }
            for (unsigned i = 0; i < rows; ++i) store(b, state[i], dst, 16 * i);
            b.CreateRetVoid();
        }

        // Keccak-f[1600] uses 25 SIMD registers, one per lane. Keep the
        // permutation as a register map so rho/pi need no register copies.
        std::array<Value*, 25> keccak_rounds(Builder& b, Value* constants, const std::array<Value*, 25>& inputs, bool paired) {
            constexpr unsigned rotation[] = {0, 1, 62, 28, 27, 36, 44, 6, 55, 20, 3, 10, 43,
                                             25, 39, 41, 45, 15, 21, 8, 18, 2, 61, 56, 14};
            auto* type = FixedVectorType::get(b.getInt64Ty(), 2);
            constexpr unsigned delta = 30, iota = 31;
            neon_asm kernel(b, type, 32);
            auto& code = kernel.code;
            unsigned a[25];
            for (unsigned i = 0; i < 25; ++i) a[i] = i;
            for (unsigned i = 0; i < 25; ++i) kernel.tie(i, inputs[i]);
            auto table = kernel.input(constants);
            auto bytes = neon_asm::bytes;
            auto pair = neon_asm::pair;
            unsigned c[5] = {25, 26, 27, 28, 29};
            for (unsigned r = 0; r < 24; ++r) {
                for (unsigned x = 0; x < 5; ++x)
                    code += "eor3 " + bytes(c[x]) + ", " + bytes(a[x]) + ", " + bytes(a[x + 5]) + ", " + bytes(a[x + 10]) + "\n\t";
                for (unsigned x = 0; x < 5; ++x)
                    code += "eor3 " + bytes(c[x]) + ", " + bytes(c[x]) + ", " + bytes(a[x + 15]) + ", " + bytes(a[x + 20]) + "\n\t";
                unsigned temp[25];
                for (unsigned x = 0; x < 5; ++x) {
                    code += "rax1 " + pair(delta) + ", " + pair(c[(x + 4) % 5]) + ", " + pair(c[(x + 1) % 5]) + "\n\t";
                    for (unsigned y = 0; y < 5; ++y) {
                        const auto i = x + 5 * y;
                        code += "xar " + pair(a[i]) + ", " + pair(a[i]) + ", " + pair(delta) + ", #" +
                                std::to_string((64 - rotation[i]) % 64) + "\n\t";
                        temp[y + 5 * ((2 * x + 3 * y) % 5)] = a[i];
                    }
                }
                kernel.emit("ldr ${" + std::to_string(iota) + ":d}, [" + neon_asm::reg(table) + ", #" +
                            std::to_string(8 * r) + "]");
                if (paired) kernel.emit("dup " + pair(iota) + ", " + neon_asm::reg(iota) + ".d[0]");
                // The last two outputs still need the first two inputs.
                // Rotate those registers through two spare parity slots.
                unsigned spare[] = {c[0], c[1]};
                for (unsigned row = 0; row < 25; row += 5) {
                    for (unsigned x = 0; x < 5; ++x) {
                        unsigned i = row + x;
                        a[i] = x < 2 ? spare[x] : temp[i];
                        code += "bcax " + bytes(a[i]) + ", " + bytes(temp[i]) + ", " +
                                bytes(temp[row + (x + 2) % 5]) + ", " + bytes(temp[row + (x + 1) % 5]) + "\n\t";
                    }
                    spare[0] = temp[row];
                    spare[1] = temp[row + 1];
                }
                code += "eor " + bytes(a[0]) + ", " + bytes(a[0]) + ", " + bytes(iota) + "\n\t";
                c[0] = spare[0];
                c[1] = spare[1];
            }
            auto* result = kernel.call(false);
            std::array<Value*, 25> next{};
            for (unsigned i = 0; i < 25; ++i) next[i] = b.CreateExtractValue(result, a[i]);
            return next;
        }

        // Each vector holds the same lane of two independent sponges.
        // A SHA3 instruction acts independently on the low and high halves.
        void keccak_pair(Builder& b, Function& fn, bool) {
            auto* data = b.CreateExtractValue(fn.getArg(0), 0);
            auto* constants = b.CreateExtractValue(fn.getArg(1), 0);
            auto* type = FixedVectorType::get(b.getInt64Ty(), 2);
            std::array<Value*, 25> inputs{};
            for (unsigned i = 0; i < 25; ++i) {
                auto* first = load(b, b.getInt64Ty(), data, 8 * i);
                auto* second = load(b, b.getInt64Ty(), data, 8 * (i + 25));
                auto* v = b.CreateInsertElement(PoisonValue::get(type), first, b.getInt32(0));
                inputs[i] = b.CreateInsertElement(v, second, b.getInt32(1));
            }
            auto next = keccak_rounds(b, constants, inputs, true);
            for (unsigned i = 0; i < 25; ++i) {
                store(b, b.CreateExtractElement(next[i], b.getInt32(0)), data, 8 * i);
                store(b, b.CreateExtractElement(next[i], b.getInt32(1)), data, 8 * (i + 25));
            }
            b.CreateRetVoid();
        }

        void keccak(Builder& b, Function& fn, bool) {
            auto* type = FixedVectorType::get(b.getInt64Ty(), 2);
            auto* dst = b.CreateExtractValue(fn.getArg(0), 0);
            auto* constants = b.CreateExtractValue(fn.getArg(1), 0);
            constexpr unsigned lane_counts[] = {0, 9, 13, 17, 18, 21};
            std::array<Value*, 25> inputs{};
            auto* data = b.CreateExtractValue(fn.getArg(2), 0);
            auto* end = b.CreateExtractValue(fn.getArg(2), 1);
            auto* rate = fn.getArg(3);
            auto* entry = b.GetInsertBlock();
            auto* loop = BasicBlock::Create(fn.getContext(), "blocks", &fn);
            auto* permutation = BasicBlock::Create(fn.getContext(), "permute", &fn);
            auto* finish = BasicBlock::Create(fn.getContext(), "finish", &fn);
            auto lane = [&](Value* base, unsigned i) {
                return b.CreateInsertElement(Constant::getNullValue(type),
                                             load(b, b.getInt64Ty(), base, 8 * i), b.getInt32(0));
            };
            Value* initial[25];
            for (unsigned i = 0; i < 25; ++i) initial[i] = lane(dst, i);
            b.CreateBr(loop);
            b.SetInsertPoint(loop);
            auto* pos = b.CreatePHI(b.getInt64Ty(), 2);
            pos->addIncoming(b.getInt64(0), entry);
            PHINode* state[25];
            for (unsigned i = 0; i < 25; ++i) {
                state[i] = b.CreatePHI(type, 2);
                state[i]->addIncoming(initial[i], entry);
                inputs[i] = state[i];
            }
            auto* block = b.CreateGEP(b.getInt8Ty(), data, pos);
            // Absorb only complete lanes and never read beyond the rate.
            SmallVector<BasicBlock*> exits;
            SmallVector<Value*> lanes;
            unsigned first = 0;
            for (unsigned last : ArrayRef(lane_counts).drop_front()) {
                auto* group = BasicBlock::Create(fn.getContext(), "absorb", &fn, permutation);
                exits.push_back(b.GetInsertBlock());
                b.CreateCondBr(b.CreateICmpEQ(rate, b.getInt64(first * 8)), permutation, group);
                b.SetInsertPoint(group);
                for (unsigned i = first; i < last; ++i)
                    lanes.push_back(b.CreateXor(state[i], lane(block, i)));
                first = last;
            }
            exits.push_back(b.GetInsertBlock());
            b.CreateBr(permutation);
            b.SetInsertPoint(permutation);
            for (unsigned i = 0; i < lanes.size(); ++i) {
                auto* word = b.CreatePHI(type, exits.size());
                for (unsigned j = 0; j < exits.size(); ++j) {
                    word->addIncoming(i < lane_counts[j] ? lanes[i] : state[i], exits[j]);
                }
                inputs[i] = word;
            }
            auto next = keccak_rounds(b, constants, inputs, false);
            for (unsigned i = 0; i < 25; ++i) state[i]->addIncoming(next[i], permutation);
            auto* offset = b.CreateAdd(pos, rate);
            pos->addIncoming(offset, permutation);
            b.CreateCondBr(b.CreateICmpULT(offset, end), loop, finish);
            b.SetInsertPoint(finish);
            for (unsigned i = 0; i < 25; ++i)
                store(b, b.CreateExtractElement(next[i], b.getInt32(0)), dst, 8 * i);
            b.CreateRetVoid();
        }

        void x86_chacha_block(Builder& b, Function& fn, bool) {
            auto* row = FixedVectorType::get(b.getInt32Ty(), 4);
            auto* dst = b.CreateExtractValue(fn.getArg(0), 0);
            auto* key = b.CreateExtractValue(fn.getArg(1), 0);
            auto* nonce = b.CreateExtractValue(fn.getArg(2), 0);
            // Never read beyond the 12-byte nonce.
            Value* last = b.CreateInsertElement(PoisonValue::get(row), fn.getArg(3), b.getInt32(0));
            for (unsigned i = 0; i < 3; ++i)
                last = b.CreateInsertElement(last, load(b, b.getInt32Ty(), nonce, 4 * i), b.getInt32(i + 1));
            Value* initial[] = {ConstantVector::get({b.getInt32(0x61707865), b.getInt32(0x3320646e),
                                                     b.getInt32(0x79622d32), b.getInt32(0x6b206574)}),
                                load(b, row, key, 0), load(b, row, key, 16), last};
            auto [a, x, y, z] = initial;
            auto rotate = [&](Value* word, unsigned n) {
                return b.CreateOr(b.CreateShl(word, n), b.CreateLShr(word, 32 - n));
            };
            auto quarter = [&] {
                a = b.CreateAdd(a, x);
                z = rotate(b.CreateXor(z, a), 16);
                y = b.CreateAdd(y, z);
                x = rotate(b.CreateXor(x, y), 12);
                a = b.CreateAdd(a, x);
                z = rotate(b.CreateXor(z, a), 8);
                y = b.CreateAdd(y, z);
                x = rotate(b.CreateXor(x, y), 7);
            };
            for (int i = 0; i < 10; ++i) {
                quarter();
                x = b.CreateShuffleVector(x, {1, 2, 3, 0});
                y = b.CreateShuffleVector(y, {2, 3, 0, 1});
                z = b.CreateShuffleVector(z, {3, 0, 1, 2});
                quarter();
                x = b.CreateShuffleVector(x, {3, 0, 1, 2});
                y = b.CreateShuffleVector(y, {2, 3, 0, 1});
                z = b.CreateShuffleVector(z, {1, 2, 3, 0});
            }
            Value* rows[] = {a, x, y, z};
            for (unsigned i = 0; i < 4; ++i) store(b, b.CreateAdd(rows[i], initial[i]), dst, i * 16);
            b.CreateRetVoid();
        }
    }

    // Compile one independently linkable module per operation. The placeholder
    // block marks the branch into the original, target-independent body.
    class catalog {
        LLVMContext context;
        std::ofstream index;
        std::map<std::string, unsigned> blobs;
        std::string directory;
        Triple target;
        std::string_view platform;

        void add(StringRef name, Type* result, ArrayRef<Type*> inputs, auto emit, ArrayRef<unsigned> parameters = {}) {
            Module module("stdlib", context);
            auto* fn = Function::Create(FunctionType::get(result, inputs, false), GlobalValue::InternalLinkage, "kernel", module);
            Builder(BasicBlock::Create(context, "fallback", fn)).CreateUnreachable();
            emit(*fn);
            auto* gate = module.getFunction("kernel.dispatch");
            if (gate) {
                fn->deleteBody();
                fn->setLinkage(GlobalValue::ExternalLinkage);
                fn->setName("portable");
                gate->setName("entry");
            } else fn->setName("entry");
            (gate ? gate : fn)->setLinkage(GlobalValue::ExternalLinkage);
            if (verifyModule(module, &errs())) throw std::runtime_error("invalid kernel " + name.str());
            SmallVector<char> data;
            raw_svector_ostream stream(data);
            WriteBitcodeToFile(module, stream);
            auto [item, inserted] = blobs.try_emplace(std::string(data.begin(), data.end()), blobs.size());
            if (inserted) {
                std::ofstream file(directory + "/" + std::to_string(item->second) + ".bc", std::ios::binary);
                file.exceptions(std::ios::badbit | std::ios::failbit);
                file.write(data.data(), data.size());
            }
            index << platform << ' ' << name.str() << ' ' << item->second;
            for (auto p : parameters) index << ' ' << p;
            index << '\n';
        }

        void generate() {
            auto* unit = Type::getVoidTy(context);
            auto* flag = Type::getInt1Ty(context);
            auto* word = Type::getInt32Ty(context);
            auto* wide = Type::getInt64Ty(context);
            auto* pointer = PointerType::getUnqual(context);
            auto* span = StructType::get(pointer, wide);
            auto* pair = StructType::get(wide, wide);
            auto* field = StructType::get(wide, wide, wide, wide, wide);
            auto* point = StructType::get(field, field, field, field);
            const bool arm = target.isAArch64();
            const bool guarded = arm && (target.isOSDarwin() || target.isOSLinux());

            auto install = [&](StringRef name, Type* result, ArrayRef<Type*> args, const capability* feature, auto emit) {
                add(name, result, args, [&](Function& fn) { dispatch(fn, target, feature, emit); });
            };
            if (arm && (target.isMacOSX() || target.isOSLinux())) {
                // The macOS baseline guarantees CRC and DotProd. Each entry
                // calls the separately compiled Jvav instruction body.
                auto native = [&](StringRef requirements, StringRef entry, const capability* feature) {
                    install((requirements + "." + entry).str(), word, {word, span}, feature, [&](Builder& b, Function& fn, bool) {
                        auto callee = fn.getParent()->getOrInsertFunction(("std.detail.native." + entry).str(), fn.getFunctionType());
                        b.CreateRet(b.CreateCall(callee, {fn.getArg(0), fn.getArg(1)}));
                    });
                };
                native("arm_crc", "crc_words_fast", target.isMacOSX() ? nullptr : &crc32);
                native("arm_pmull_crc_sha3", "crc_blocks_fast", &crc_lanes);
                native("arm_dotprod", "adler_blocks_fast", target.isMacOSX() ? nullptr : &dot_product);
            }
            install("public_length.clear_blocks", unit, {span}, nullptr, clear_blocks);
            install("aes.expand", unit, {span, span}, &aes, expand_key);
            install("aes.transform", unit, {span, span, span, flag}, &aes, aes_block);
            install("aes_xts.crypt_blocks", unit, {span, span, span, span, flag}, &aes, aes_blocks<true>);
            install("aes_cbc.crypt_blocks", unit, {span, span, span, span, flag}, &aes, aes_blocks<false>);
            install("aes_ccm.open_blocks", unit, {span, span, span, span, span}, &aes, ccm_blocks<ccm_mode::open>);
            install("aes_ccm.seal_blocks", unit, {span, span, span, span, span}, &aes, ccm_blocks<ccm_mode::seal>);
            install("aes_ccm.crypt_groups", unit, {span, span, span, span}, &aes, ccm_blocks<ccm_mode::crypt>);
            install("aes_gcm.multiply", pair, {pair, pair}, &polynomial, ghash);
            add("aes_gcm.crypt_groups", unit, {span, span, span, span}, [&](Function& fn) {
                if (arm) {
                    dispatch(fn, target, &aes, arm_groups<gcm_mode::crypt, false>);
                    dispatch(fn, target, &gcm, arm_groups<gcm_mode::crypt, true>);
                } else dispatch(fn, target, &aes, x86_crypt_groups);
            });
            add("aes_gcm.absorb_groups", pair, {pair, pair, span}, [&](Function& fn) {
                if (arm) {
                    dispatch(fn, target, &polynomial, arm_groups<gcm_mode::absorb, false>);
                    dispatch(fn, target, &gcm, arm_groups<gcm_mode::absorb, true>);
                } else dispatch(fn, target, &polynomial, x86_absorb_groups);
            });
            install("sha2.compress256", unit, {span, span, span}, &sha256, sha2_blocks<256, false>);
            install("sha2.blocks256", unit, {span, span, span, span}, &sha256, sha2_blocks<256, true>);
            if (arm) {
                install("aes_gcm.seal_groups", pair, {span, span, span, span, pair, pair}, &gcm, arm_groups<gcm_mode::seal, true>);
                install("legacy.compress_sha1", unit, {span, span}, &sha1, sha1_block);
                install("sha2.compress512", unit, {span, span, span}, &sha512, sha2_blocks<512, false>);
                install("sha2.blocks512", unit, {span, span, span, span}, &sha512, sha2_blocks<512, true>);
                install("sha3.permute", unit, {span, span, span, wide}, &sha3, keccak);
                install("sha3.permute_pair", unit, {span, span}, &sha3, keccak_pair);
                install("chacha20.block", unit, {span, span, span, word}, nullptr, emit_chacha_block);
                install("chacha20.xor_groups", unit, {span, span, span, word, span}, nullptr, emit_chacha_groups);
                install("chacha20.xor_bulk", unit, {span, span, span, word, span}, nullptr, emit_chacha_bulk);
                install("chacha20.has_parallel_xor", flag, {}, nullptr, [](Builder& b, Function&, bool) { b.CreateRet(b.getTrue()); });
            } else install("chacha20.block", unit, {span, span, span, word}, nullptr, x86_chacha_block);

            auto* integer = StructType::get(ArrayType::get(word, 17));
            for (StringRef op : {"add", "subtract", "reduce_once"}) {
                add(("nist." + op).str(), integer, SmallVector<Type*>(op == "reduce_once" ? 2 : 3, pointer), [&](Function& fn) {
                    fn.addFnAttr("jvav.constant_time");
                    fn.addFnAttr(Attribute::OptimizeNone);
                    fn.addFnAttr(Attribute::NoInline);
                    lower_nist_carry(fn, op);
                });
            }
            for (unsigned bits : {256, 384, 576}) {
                auto* value = Type::getIntNTy(context, bits);
                auto product = [&](Function& fn) {
                    dispatch(fn, target, nullptr, emit_nist_product);
                    if (bits == 256 && arm) fn.addFnAttr(Attribute::AlwaysInline);
                };
                add("nist.verify_product", value, {value, value}, product, {bits});
                add("nist.verify_square", value, {value}, product, {bits});
            }
            if (!guarded) return;
            auto protect = [&](StringRef name, Type* result, ArrayRef<Type*> args, auto emit, unsigned min_length = 0, bool sha3_path = false) {
                add(name, result, args, [&](Function& fn) { dispatch_dit(fn, target, emit, min_length, sha3_path); });
            };
            protect("chacha20_poly1305.seal_groups", flag, {span, span, span, span, span, span}, emit_chacha_seal);
            protect("x25519.ladder", field, {span, field}, emit_x25519, 32);
            protect("x25519.base_ladder", field, {span}, emit_x25519_base, 32);
            protect("ed25519.scale_point", point, {span, point}, emit_ed25519_scale, 32);
            protect("ed25519.root_power", field, {field}, emit_ed25519_root);
            protect("ed25519.scale_base", point, {span}, emit_ed25519_base, 32);
            protect("ed25519.reduce_scalar", unit, {span, span, span}, emit_ed25519_reduce);
            protect("ed25519.multiply_add", unit, {span, span, span, span}, emit_ed25519_multiply_add);
            protect("field25519.multiply_reduced", field, {field, field}, emit_field_product);
            protect("field25519.square_reduced", field, {field}, emit_field_product);
            protect("field25519.invert_reduced", field, {field}, emit_field_inverse);
            protect("poly1305.full_blocks", field, {field, field, span}, emit_poly1305_blocks);
            protect("poly1305.aead_blocks", unit, {span, span, span, span}, emit_poly1305_aead);
            protect("mlkem.ntt", unit, {span, span}, [](Builder& b, Function& f) { emit_mlkem_ntt(b, f, false); });
            protect("mlkem.inverse_ntt", unit, {span, span}, [](Builder& b, Function& f) { emit_mlkem_ntt(b, f, true); });
            protect("mlkem.accumulate", unit, {span, span, span, span}, emit_mlkem_accumulate);
            protect("sm4.expand", unit, {span, span}, emit_sm4_expand, 0, true);
            protect("sm4.encrypt_words", unit, {span, span, span}, [](Builder& b, Function& f) { emit_sm4_blocks(b, f, 1, false); }, 0, true);
            protect("sm4.decrypt_words", unit, {span, span, span}, [](Builder& b, Function& f) { emit_sm4_blocks(b, f, 1, true); }, 0, true);
            protect("sm4.encrypt_four", unit, {span, span, span}, [](Builder& b, Function& f) { emit_sm4_blocks(b, f, 4, false); }, 0, true);
            protect("sm4.ccm_open_blocks", unit, {span, span, span, span, span}, [](Builder& b, Function& f) { emit_sm4_ccm(b, f, true); }, 0, true);
            protect("sm4.ccm_seal_blocks", unit, {span, span, span, span, span}, [](Builder& b, Function& f) { emit_sm4_ccm(b, f, false); }, 0, true);

            for (auto curve : {prime_curve::p256, prime_curve::p384, prime_curve::p521, prime_curve::sm2}) {
                const auto layout = fixed_base_layout(curve);
                unsigned digits = curve == prime_curve::p521 ? 17 : curve == prime_curve::p384 ? 12 : 8;
                auto bind = [&](StringRef op, unsigned count, auto emit, bool comb = false) {
                    SmallVector<unsigned> values;
                    if (curve != prime_curve::sm2) {
                        values.push_back(digits);
                        if (comb) values.append({layout.rows, layout.words(digits)});
                    }
                    auto name = ((curve == prime_curve::sm2 ? "sm2." : "nist.") + op).str();
                    add(name, unit, SmallVector<Type*>(count, pointer), [&](Function& fn) {
                        dispatch_dit(fn, target, [&](Builder& b, Function& f) { emit(b, f, curve, comb ? layout.rows : 0); });
                    }, values);
                };
                for (bool order : {false, true}) {
                    bind(order ? "order_product_words" : "field_product_words", 4, [order](Builder& b, Function& f, prime_curve curve, unsigned) { emit_curve_words(b, f, curve, order); });
                    bind(order ? "inverse_order_words" : "inverse_coordinate_words", 3, [order](Builder& b, Function& f, prime_curve curve, unsigned) { emit_curve_inverse(b, f, curve, order); });
                }
                if (curve == prime_curve::sm2) bind("add_points", 5, [](Builder& b, Function& f, prime_curve, unsigned) { emit_sm2_add(b, f); });
                bind("scale_point", 5, emit_curve_scale);
                bind("comb_scale_words", 6, emit_curve_scale, true);
            }
        }

    public:
        explicit catalog(std::string path) : index(path + "/index"), directory(std::move(path)) {
            index.exceptions(std::ios::badbit | std::ios::failbit);
        }

        void build() {
            for (const auto& profile : profiles) {
                target = Triple(profile.representative);
                platform = profile.name;
                if (profile_for(target) != platform) throw std::logic_error("inconsistent kernel profile");
                generate();
            }
        }
    };
}

namespace jvav::kernels {
    void build_catalog(const char* directory) {
        catalog(directory).build();
    }
}
