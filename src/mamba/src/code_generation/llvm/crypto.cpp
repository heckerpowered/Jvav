#include "crypto.h"
#include <cstdint>
#include <code_analysis/binding/namespaces.h>
#include <code_analysis/compilation.h>

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/IntrinsicsAArch64.h>
#include <llvm/IR/IntrinsicsX86.h>
#include <llvm/IR/Module.h>
#include <llvm/TargetParser/Triple.h>

namespace mamba::codegen {
    namespace {
        using namespace llvm;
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
        constexpr capability sha256{"SHA256", 6, 7, 29, "+neon,+sha2", "+sha"};
        constexpr capability sha512{"SHA512", 21, 0, 0, "+neon,+sha3", nullptr};
        constexpr capability sha3{"SHA3", 17, 0, 0, "+neon,+sha3", nullptr};
        constexpr capability dit{"DIT", 24, 0, 0, "+dit", nullptr};

        Value* available(Builder& b, Module& m, const Triple& target, const capability& feature) {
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
            if (target.isOSWindows() && (&feature == &aes || &feature == &polynomial || &feature == &sha256)) {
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
            auto* hw = Function::Create(fn.getFunctionType(), GlobalValue::InternalLinkage, fn.getName() + ".hw", m);
            hw->addFnAttr(Attribute::NoInline);
            Builder b(entry);
            if (feature) {
                hw->addFnAttr("target-features", target.isX86() ? feature->x86_features : feature->arm_features);
                auto* probe = BasicBlock::Create(ctx, "detect", &fn, fast);
                auto* cache = new GlobalVariable(m, b.getInt8Ty(), false, GlobalValue::InternalLinkage,
                                                 b.getInt8(0), fn.getName() + ".capability");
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
            if (feature == &dit) {
                // The feature query must succeed before touching DIT. The
                // kernel is a direct, non-throwing call on the same thread.
                fn.addFnAttr("target-features", "+dit");
                hw->addFnAttr(Attribute::OptimizeNone);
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
        void dispatch_dit(Function& portable, const Triple& target, auto emit,
                          unsigned min_length = 0) {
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
            dispatch(*gate, target, &dit, [&](Builder& body, Function& hw, bool) { emit(body, hw); });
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

        // The two Adler sums are A += sum(x) and B += n*A + sum(x[i]*(n-i)).
        // Accumulate fixed weights within each 64-byte block. Each preceding
        // block contributes 64 more times. Four independent dot products keep
        // the recurrence off the load path. The caller caps n at 4096.
        void adler_blocks(Builder& b, Function& fn, bool) {
            fn.addFnAttr("target-features", "+neon,+dotprod");
            auto* bytes = FixedVectorType::get(b.getInt8Ty(), 16);
            auto* sums = FixedVectorType::get(b.getInt32Ty(), 4);
            auto* base = b.CreateExtractValue(fn.getArg(1), 0);
            auto* length = b.CreateExtractValue(fn.getArg(1), 1);
            auto* entry = b.GetInsertBlock();
            auto* loop = BasicBlock::Create(fn.getContext(), "adler", &fn);
            auto* finish = BasicBlock::Create(fn.getContext(), "finish", &fn);
            b.CreateBr(loop);
            b.SetInsertPoint(loop);
            auto* offset = b.CreatePHI(b.getInt64Ty(), 2);
            offset->addIncoming(b.getInt64(0), entry);
            auto sum = [&] {
                auto* v = b.CreatePHI(sums, 2);
                v->addIncoming(Constant::getNullValue(sums), entry);
                return v;
            };
            auto* prior = sum();
            PHINode* a[] = {sum(), sum(), sum(), sum()};
            PHINode* w[] = {sum(), sum(), sum(), sum()};
            auto add = [&](auto& v) { return b.CreateAdd(b.CreateAdd(v[0], v[1]), b.CreateAdd(v[2], v[3])); };
            auto* history = b.CreateAdd(prior, add(a));
            prior->addIncoming(history, loop);
            auto* ones = b.CreateVectorSplat(16, b.getInt8(1));
            Value* totals[4];
            Value* weighted[4];
            for (unsigned i = 0; i < 4; ++i) {
                auto* ptr = b.CreateGEP(b.getInt8Ty(), base, b.CreateAdd(offset, b.getInt64(i * 16)));
                auto* x = b.CreateAlignedLoad(bytes, ptr, Align(1));
                std::uint8_t weights[16];
                for (unsigned j = 0; j < 16; ++j) weights[j] = 64 - 16 * i - j;
                auto* factors = ConstantDataVector::get(fn.getContext(), ArrayRef<std::uint8_t>(weights));
                totals[i] = b.CreateIntrinsic(aarch64_neon_udot, {sums, bytes}, {a[i], x, ones});
                weighted[i] = b.CreateIntrinsic(aarch64_neon_udot, {sums, bytes}, {w[i], x, factors});
                a[i]->addIncoming(totals[i], loop);
                w[i]->addIncoming(weighted[i], loop);
            }
            auto* next = b.CreateAdd(offset, b.getInt64(64));
            offset->addIncoming(next, loop);
            b.CreateCondBr(b.CreateICmpULT(next, length), loop, finish);
            b.SetInsertPoint(finish);
            auto* first = b.CreateAnd(fn.getArg(0), 65535);
            auto* second = b.CreateLShr(fn.getArg(0), 16);
            auto* low = b.CreateAdd(first, b.CreateAddReduce(add(totals)));
            auto* contributions = b.CreateAdd(b.CreateShl(history, 6), add(weighted));
            auto* high = b.CreateAdd(b.CreateAdd(second, b.CreateMul(first, b.CreateTrunc(length, b.getInt32Ty()))), b.CreateAddReduce(contributions));
            auto* prime = b.getInt32(65521);
            b.CreateRet(b.CreateOr(b.CreateShl(b.CreateURem(high, prime), 16), b.CreateURem(low, prime)));
        }

        // IEEE CRC-32 used by gzip and ZIP. The caller passes a non-empty
        // multiple of eight bytes. The accumulator is not complemented here.
        void crc_words(Builder& b, Function& fn, bool) {
            fn.addFnAttr("target-features", "+crc");
            auto* base = b.CreateExtractValue(fn.getArg(1), 0);
            auto* length = b.CreateExtractValue(fn.getArg(1), 1);
            auto* entry = b.GetInsertBlock();
            auto* loop = BasicBlock::Create(fn.getContext(), "crc", &fn);
            auto* finish = BasicBlock::Create(fn.getContext(), "finish", &fn);
            b.CreateBr(loop);
            b.SetInsertPoint(loop);
            auto* offset = b.CreatePHI(b.getInt64Ty(), 2);
            auto* sum = b.CreatePHI(b.getInt32Ty(), 2);
            offset->addIncoming(b.getInt64(0), entry);
            sum->addIncoming(fn.getArg(0), entry);
            auto* word = b.CreateAlignedLoad(b.getInt64Ty(), b.CreateGEP(b.getInt8Ty(), base, offset), Align(1));
            auto* updated = op(b, aarch64_crc32x, {sum, word});
            auto* next = b.CreateAdd(offset, b.getInt64(8));
            sum->addIncoming(updated, loop);
            offset->addIncoming(next, loop);
            b.CreateCondBr(b.CreateICmpULT(next, length), loop, finish);
            b.SetInsertPoint(finish);
            b.CreateRet(updated);
        }

        // Advance the reflected IEEE CRC-32 of a unit by a fixed byte
        // count. The factors bring earlier bytes to the same position
        // before the final two CRC32X reductions.
        constexpr std::uint64_t crc_factor(unsigned bytes) {
            std::uint32_t value = 1;
            for (unsigned i = 0; i < bytes; ++i)
                for (unsigned bit = 0; bit < 8; ++bit)
                    value = (value >> 1) ^ ((value & 1) ? 0xedb88320u : 0u);
            return value;
        }

        // crc_blocks supplies a nonempty multiple of 128 bytes. Fold
        // eight 16-byte lanes independently, then join in input order.
        void crc_blocks(Builder& b, Function& fn, bool) {
            constexpr unsigned lanes = 8;
            auto* pair = FixedVectorType::get(b.getInt64Ty(), 2);
            auto* base = b.CreateExtractValue(fn.getArg(1), 0);
            auto* length = b.CreateExtractValue(fn.getArg(1), 1);
            auto* entry = b.GetInsertBlock();
            auto* check = BasicBlock::Create(fn.getContext(), "crc.check", &fn);
            auto* loop = BasicBlock::Create(fn.getContext(), "crc.lanes", &fn);
            auto* finish = BasicBlock::Create(fn.getContext(), "crc.finish", &fn);
            auto half = [&](Value* value, unsigned index) { return b.CreateExtractElement(value, b.getInt32(index)); };
            auto advance = [&](Value* lane, unsigned bytes, Value* word) {
                // The high half follows the low half by eight bytes.
                // Both products fit in 128 bits before reduction.
                auto* lo = op(b, aarch64_neon_pmull64, {half(lane, 0), b.getInt64(crc_factor(bytes))});
                auto* hi = op(b, aarch64_neon_pmull64, {half(lane, 1), b.getInt64(crc_factor(bytes - 8))});
                auto* value = b.CreateIntrinsic(aarch64_crypto_eor3s, {lo->getType()}, {lo, hi, b.CreateBitCast(word, lo->getType())});
                return b.CreateBitCast(value, pair);
            };
            auto* zero = Constant::getNullValue(pair);
            auto* initial = b.CreateInsertElement(zero, b.CreateZExt(fn.getArg(0), b.getInt64Ty()), b.getInt32(0));
            auto read = [&](Value* pos, unsigned i) {
                auto* at = b.CreateConstGEP1_64(b.getInt8Ty(), pos, i * 16);
                return b.CreateAlignedLoad(pair, at, Align(1));
            };
            Value* data[lanes];
            for (unsigned i = 0; i < lanes; ++i) data[i] = read(base, i);
            data[0] = b.CreateXor(data[0], initial);
            b.CreateBr(check);
            b.SetInsertPoint(check);
            auto* offset = b.CreatePHI(b.getInt64Ty(), 2);
            offset->addIncoming(b.getInt64(lanes * 16), entry);
            PHINode* previous[lanes];
            for (unsigned i = 0; i < lanes; ++i) {
                previous[i] = b.CreatePHI(pair, 2);
                previous[i]->addIncoming(data[i], entry);
            }
            b.CreateCondBr(b.CreateICmpULT(offset, length), loop, finish);
            b.SetInsertPoint(loop);
            auto* pos = b.CreateGEP(b.getInt8Ty(), base, offset);
            for (unsigned i = 0; i < lanes; ++i) {
                previous[i]->addIncoming(advance(previous[i], lanes * 16, read(pos, i)), loop);
            }
            auto* next = b.CreateAdd(offset, b.getInt64(lanes * 16));
            offset->addIncoming(next, loop);
            b.CreateBr(check);

            b.SetInsertPoint(finish);
            Value* combined = previous[lanes - 1];
            for (unsigned i = 0; i + 1 < lanes; ++i) combined = advance(previous[i], (lanes - 1 - i) * 16, combined);
            auto* low = op(b, aarch64_crc32x, {b.getInt32(0), half(combined, 0)});
            b.CreateRet(op(b, aarch64_crc32x, {low, half(combined, 1)}));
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

        void with_aes_rounds(Builder& b, Function& fn, auto generate) {
            auto* size = b.CreateExtractValue(fn.getArg(1), 1);
            auto* short_key = BasicBlock::Create(fn.getContext(), "aes128", &fn);
            auto* long_key = BasicBlock::Create(fn.getContext(), "aes256", &fn);
            b.CreateCondBr(b.CreateICmpEQ(size, b.getInt64(176)), short_key, long_key);
            b.SetInsertPoint(short_key);
            generate(10);
            b.SetInsertPoint(long_key);
            generate(14);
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
        void keccak(Builder& b, Function& fn, bool) {
            constexpr unsigned rotation[] = {0, 1, 62, 28, 27, 36, 44, 6, 55, 20, 3, 10, 43,
                                             25, 39, 41, 45, 15, 21, 8, 18, 2, 61, 56, 14};
            auto* type = FixedVectorType::get(b.getInt64Ty(), 2);
            auto* dst = b.CreateExtractValue(fn.getArg(0), 0);
            auto* constants = b.CreateExtractValue(fn.getArg(1), 0);
            // Five parity registers, the theta delta and the round constant.
            constexpr unsigned delta = 30, iota = 31;
            constexpr unsigned lane_counts[] = {0, 9, 13, 17, 18, 21};
            neon_asm kernel(b, type, 32);
            auto& code = kernel.code;
            Value* inputs[25];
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
            unsigned a[25];
            for (unsigned i = 0; i < 25; ++i) {
                a[i] = i;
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
            Value* next[25];
            for (unsigned i = 0; i < 25; ++i) {
                next[i] = b.CreateExtractValue(result, a[i]);
                state[i]->addIncoming(next[i], permutation);
            }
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

    void specialize_crypto(llvm::Module& module, const compilation_context& compilation, const llvm::Triple& target) {
        if ((!target.isAArch64() && target.getArch() != llvm::Triple::x86_64) ||
            module.getDataLayout().getPointerSizeInBits() != 64) return;
        // Only private operations from the bundled library, after public
        // length and alias checks. Never substitute a user implementation.
        for (const auto& file : compilation.files) {
            const auto index = file.scope.file_index;
            if (compilation.module(index) != "$std") continue;
            const auto& ns = file.scope.name;
            auto install = [&](const char* name, const capability* feature, auto emit) {
                auto* fn = module.getFunction(private_name(qualify(ns, name), index));
                if (!fn || fn->isDeclaration() || !fn->hasLocalLinkage() || fn->hasFnAttribute("jvav.constant_time")) return;
                dispatch(*fn, target, feature, emit);
            };
            auto guarded = [&](const char* name, auto emit, unsigned min_length = 0) {
                if (!target.isAArch64() || !module.getDataLayout().isLittleEndian() ||
                    !(target.isOSDarwin() || target.isOSLinux())) return;
                auto* fn = module.getFunction(private_name(qualify(ns, name), index));
                if (fn && !fn->isDeclaration() && fn->hasLocalLinkage())
                    dispatch_dit(*fn, target, emit, min_length);
            };
            if (ns == "std.io.compression.detail" && target.isAArch64() && module.getDataLayout().isLittleEndian()) {
                // arm64 macOS starts at Apple M1. Linux checks HWCAP_CRC32
                // and HWCAP_ASIMDDP. x86 CRC32 uses a different polynomial.
                if (target.isMacOSX() || target.isOSLinux()) {
                    install("crc_words", target.isMacOSX() ? nullptr : &crc32, crc_words);
                    install("crc_blocks", &crc_lanes, crc_blocks);
                    install("adler_blocks", target.isMacOSX() ? nullptr : &dot_product, adler_blocks);
                }
            } else if (ns == "std.cryptography.primitives") {
                install("clear_blocks", nullptr, clear_blocks);
            } else if (ns == "std.cryptography.primitives.aes") {
                if (module.getDataLayout().isLittleEndian()) install("expand", &aes, expand_key);
                install("transform", &aes, aes_block);
            } else if (ns == "std.cryptography.primitives.aes_gcm") {
                install("multiply", &polynomial, ghash);
                if (module.getDataLayout().isLittleEndian()) {
                    if (target.isAArch64()) {
                        // Install the individual dispatchers first. A CPU
                        // lacking EOR3, AES or PMULL still uses any available
                        // individual accelerator on the fallback path.
                        install("crypt_groups", &aes, arm_groups<gcm_mode::crypt, false>);
                        install("absorb_groups", &polynomial, arm_groups<gcm_mode::absorb, false>);
                        install("crypt_groups", &gcm, arm_groups<gcm_mode::crypt, true>);
                        install("absorb_groups", &gcm, arm_groups<gcm_mode::absorb, true>);
                        install("seal_groups", &gcm, arm_groups<gcm_mode::seal, true>);
                    } else {
                        install("crypt_groups", &aes, x86_crypt_groups);
                        install("absorb_groups", &polynomial, x86_absorb_groups);
                    }
                }
            } else if (ns == "std.cryptography.primitives.sha2") {
                install("compress256", &sha256, sha2_blocks<256, false>);
                install("blocks256", &sha256, sha2_blocks<256, true>);
                if (target.isAArch64()) {
                    install("compress512", &sha512, sha2_blocks<512, false>);
                    install("blocks512", &sha512, sha2_blocks<512, true>);
                }
            } else if (ns == "std.cryptography.primitives.sha3" && target.isAArch64() && module.getDataLayout().isLittleEndian()) {
                install("permute", &sha3, keccak);
            } else if (ns == "std.cryptography.primitives.chacha20") {
                if (target.isX86()) {
                    install("block", nullptr, x86_chacha_block);
                } else if (module.getDataLayout().isLittleEndian()) {
                    install("block", nullptr, emit_chacha_block);
                    install("xor_groups", nullptr, emit_chacha_groups);
                    install("xor_bulk", nullptr, emit_chacha_bulk);
                    install("has_parallel_xor", nullptr, [](Builder& b, Function&, bool) { b.CreateRet(b.getTrue()); });
                }
            } else if (ns == "std.cryptography.primitives.chacha20_poly1305") {
                guarded("seal_groups", emit_chacha_seal);
            } else if (ns == "std.cryptography.primitives.x25519") {
                guarded("ladder", emit_x25519, 32);
                guarded("base_ladder", emit_x25519_base, 32);
            } else if (ns == "std.cryptography.primitives.ed25519") {
                guarded("scale_point", emit_ed25519_scale, 32);
                guarded("root_power", emit_ed25519_root);
                guarded("scale_base", emit_ed25519_base, 32);
                guarded("reduce_scalar", emit_ed25519_reduce);
                guarded("multiply_add", emit_ed25519_multiply_add);
            } else if (ns == "std.cryptography.primitives.field25519") {
                guarded("multiply_reduced", emit_field_product);
                guarded("square_reduced", emit_field_product);
                guarded("invert_reduced", emit_field_inverse);
            } else if (ns == "std.cryptography.primitives.poly1305") {
                guarded("full_blocks", emit_poly1305_blocks);
                guarded("aead_blocks", emit_poly1305_aead);
            } else if (ns == "std.cryptography.primitives.nist" && module.getDataLayout().isLittleEndian()) {
                if (target.isAArch64() && (target.isOSDarwin() || target.isOSLinux())) {
                    const auto prefix = private_name(qualify(ns, "field_product_words"), index) + "$T";
                    // The template's instance number is unrelated to the
                    // curve width. Read the bound public word count.
                    for (auto it = compilation.functions.lower_bound(prefix); it != compilation.functions.end(); ++it) {
                        const auto& [name, id] = *it;
                        if (!name.starts_with(prefix)) break;
                        const auto suffix = StringRef(name).drop_front(prefix.size());
                        if (id.file_index != index || suffix.empty() || suffix.find_first_not_of("0123456789") != StringRef::npos) continue;
                        const auto args = file.function_arguments.find(id.index);
                        if (args == file.function_arguments.end() || args->second.size() != 1) continue;
                        const auto* width = std::get_if<std::int32_t>(&args->second[0].value);
                        if (!width || (*width != 9 && *width != 13 && *width != 17)) continue;
                        auto* fn = module.getFunction(name);
                        if (!fn || fn->isDeclaration() || !fn->hasLocalLinkage() || !fn->hasFnAttribute("jvav.constant_time") ||
                            fn->isVarArg() || !fn->getReturnType()->isVoidTy() || fn->arg_size() != 4 ||
                            !llvm::all_of(fn->args(), [](const Argument& arg) { return arg.getType()->isPointerTy(); })) continue;
                        dispatch_dit(*fn, target, [words = *width](Builder& b, Function& f) { emit_nist_words(b, f, words); });
                    }
                }
                for (const auto* name : {"add", "subtract", "reduce_once"}) {
                    if (auto* fn = module.getFunction(private_name(qualify(ns, name), index))) lower_nist_carry(*fn, name);
                }
                // The three field widths instantiate the same private
                // template. Match only the compiler's numeric instance IDs.
                for (const auto* name : {"verify_product", "verify_square"}) {
                    const auto prefix = private_name(qualify(ns, name), index) + "$T";
                    for (auto& fn : module) {
                        auto id = fn.getName();
                        if (!id.consume_front(prefix) || id.empty() || id.find_first_not_of("0123456789") != llvm::StringRef::npos ||
                            !fn.hasLocalLinkage() || fn.isDeclaration() || fn.hasFnAttribute("jvav.constant_time")) continue;
                        auto* type = fn.getReturnType();
                        const unsigned arity = llvm::StringRef(name) == "verify_square" ? 1 : 2;
                        if (fn.arg_size() != arity || fn.isVarArg() || fn.getArg(0)->getType() != type ||
                            (arity == 2 && fn.getArg(1)->getType() != type)) continue;
                        if (type->isIntegerTy(256) || type->isIntegerTy(384) || type->isIntegerTy(576)) {
                            dispatch(fn, target, nullptr, emit_nist_product);
                            if (type->isIntegerTy(256) && target.isAArch64() && !fn.hasFnAttribute(llvm::Attribute::OptimizeNone))
                                fn.addFnAttr(llvm::Attribute::AlwaysInline);
                        }
                    }
                }
            }
        }
    }
}
