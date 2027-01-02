#include "crypto.h"

#include <array>
#include <bit>
#include <cstdint>
#include <llvm/IR/IntrinsicsAArch64.h>

namespace jvav::kernels {
    namespace {
        using namespace llvm;
        using Builder = IRBuilder<>;

        // Build the public S-box from the same affine and field operations
        // as sm4.jvav. No runtime operand is used to address this array.
        constexpr auto sm4_box = [] {
            auto affine = [](uint8_t x) -> uint8_t {
                return x ^ std::rotl(x, 1) ^ std::rotl(x, 3) ^ std::rotl(x, 6) ^ std::rotl(x, 7) ^ 0xd3;
            };
            auto multiply = [](uint8_t x, uint8_t y) {
                uint8_t value = 0;
                for (unsigned i = 0; i < 8; ++i) {
                    if (y & 1) value ^= x;
                    x = (x << 1) ^ ((x & 128) ? 0xf5 : 0);
                    y >>= 1;
                }
                return value;
            };
            std::array<uint8_t, 256> s{};
            for (unsigned i = 0; i < 256; ++i) {
                auto x = affine(i);
                uint8_t z = 1;
                for (unsigned k = 0; k < 7; ++k) {
                    x = multiply(x, x);
                    z = multiply(z, x);
                }
                s[i] = affine(z);
            }
            return s;
        }();

        struct sm4_vectors {
            Builder& b;
            FixedVectorType* const words = FixedVectorType::get(b.getInt32Ty(), 4);
            FixedVectorType* const bytes = FixedVectorType::get(b.getInt8Ty(), 16);
            const bool sha3 = b.GetInsertBlock()->getParent()->getFnAttribute("target-features").getValueAsString().contains("+sha3");

            // TBL4 uses four vector registers and returns zero for indices
            // >= 64. Exactly one bank contributes to each output byte.
            Value* substitute(Value* x) const {
                auto* indices = b.CreateBitCast(x, bytes);
                auto bank = [&](unsigned start) {
                    auto data = [&](unsigned k) {
                        return ConstantDataVector::get(b.getContext(), ArrayRef<uint8_t>(sm4_box.data() + start + 16 * k, 16));
                    };
                    auto* local = b.CreateSub(indices, b.CreateVectorSplat(16, b.getInt8(start)));
                    return b.CreateIntrinsic(Intrinsic::aarch64_neon_tbl4, {bytes}, {data(0), data(1), data(2), data(3), local});
                };
                auto* lo = b.CreateOr(bank(0), bank(64));
                auto* hi = b.CreateOr(bank(128), bank(192));
                return b.CreateBitCast(b.CreateOr(lo, hi), words);
            }

            Value* swap(Value* x) const {
                auto* data = b.CreateBitCast(x, bytes);
                return b.CreateBitCast(b.CreateShuffleVector(data, {3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12}), words);
            }

            Value* load(Value* base, unsigned offset, unsigned blocks) const {
                auto* v = b.CreateAlignedLoad(b.getInt32Ty(), b.CreateConstGEP1_64(b.getInt8Ty(), base, offset), Align(1));
                Value* x = b.CreateVectorSplat(4, v);
                for (unsigned j = 1; j < blocks; ++j) {
                    auto* addr = b.CreateConstGEP1_64(b.getInt8Ty(), base, offset + j * 16);
                    x = b.CreateInsertElement(x, b.CreateAlignedLoad(b.getInt32Ty(), addr, Align(1)), j);
                }
                return swap(x);
            }

            void store(Value* base, unsigned offset, Value* value, unsigned blocks) const {
                auto* x = swap(value);
                for (unsigned j = 0; j < blocks; ++j) {
                    auto* addr = b.CreateConstGEP1_64(b.getInt8Ty(), base, offset + j * 16);
                    b.CreateAlignedStore(b.CreateExtractElement(x, j), addr, Align(1));
                }
            }

            Value* combine(Value* x, Value* y, Value* z) const {
                if (!sha3) return b.CreateXor(x, b.CreateXor(y, z));
                auto* result = b.CreateIntrinsic(Intrinsic::aarch64_crypto_eor3u, {bytes}, {b.CreateBitCast(x, bytes), b.CreateBitCast(y, bytes), b.CreateBitCast(z, bytes)});
                return b.CreateBitCast(result, words);
            }

            // Each lane follows the SM4 recurrence for one block. Combine
            // the round key and the two older words before state[3] arrives.
            void round(std::array<Value*, 4>& state, Value* key, bool expansion) const {
                auto* other = combine(state[1], state[2], key);
                auto* x = substitute(b.CreateXor(other, state[3]));
                auto rotate = [&](unsigned n) {
                    return b.CreateIntrinsic(Intrinsic::aarch64_neon_vsri, {words}, {b.CreateShl(x, n), x, b.getInt32(32 - n)});
                };
                auto* result = expansion ? b.CreateXor(state[0], combine(x, rotate(13), rotate(23)))
                                         : b.CreateXor(combine(state[0], x, rotate(24)), combine(rotate(2), rotate(10), rotate(18)));
                state = {state[1], state[2], state[3], result};
            }
        };

        void sm4_rounds(Builder& b, Function& fn, const sm4_vectors& v, Value* keys, std::array<Value*, 4>& state, bool decrypt) {
            auto* entry = b.GetInsertBlock();
            auto* loop = BasicBlock::Create(b.getContext(), "rounds", &fn);
            auto* done = BasicBlock::Create(b.getContext(), "finish", &fn);
            b.CreateBr(loop);
            b.SetInsertPoint(loop);
            auto* index = b.CreatePHI(b.getInt64Ty(), 2);
            index->addIncoming(b.getInt64(0), entry);
            std::array<PHINode*, 4> prior{};
            for (unsigned i = 0; i < 4; ++i) {
                prior[i] = b.CreatePHI(v.words, 2);
                prior[i]->addIncoming(state[i], entry);
                state[i] = prior[i];
            }
            auto* offset = decrypt ? b.CreateSub(b.getInt64(112), index) : index;
            auto* group = b.CreateGEP(b.getInt8Ty(), keys, offset);
            for (unsigned i = 0; i < 4; ++i) v.round(state, v.load(group, 4 * (decrypt ? 3 - i : i), 1), false);
            for (unsigned i = 0; i < 4; ++i) prior[i]->addIncoming(state[i], loop);
            auto* next = b.CreateAdd(index, b.getInt64(16));
            index->addIncoming(next, loop);
            auto* test = b.CreateICmpNE(next, b.getInt64(128));
            b.CreateCondBr(test, loop, done)->setMetadata("jvav.public", MDNode::get(b.getContext(), {}));
            b.SetInsertPoint(done);
        }
    }

    void emit_sm4_expand(Builder& b, Function& fn) {
        fn.addFnAttr("jvav.sm4");
        fn.addFnAttr("jvav.dit.byte_lookup");
        sm4_vectors v(b);
        auto* dst = b.CreateExtractValue(fn.getArg(0), 0);
        auto* key = b.CreateExtractValue(fn.getArg(1), 0);
        constexpr uint32_t fk[] = {0xa3b1bac6, 0x56aa3350, 0x677d9197, 0xb27022dc};
        std::array<Value*, 4> state{};
        for (unsigned i = 0; i < 4; ++i) state[i] = b.CreateXor(v.load(key, i * 4, 1), b.CreateVectorSplat(4, b.getInt32(fk[i])));
        for (unsigned i = 0; i < 32; ++i) {
            uint32_t ck = 0;
            for (unsigned j = 0; j < 4; ++j) ck = (ck << 8) | ((i * 28 + j * 7) & 255);
            v.round(state, b.CreateVectorSplat(4, b.getInt32(ck)), true);
            v.store(dst, i * 4, state[3], 1);
        }
        b.CreateRetVoid();
    }

    void emit_sm4_blocks(Builder& b, Function& fn, unsigned blocks, bool decrypt) {
        fn.addFnAttr("jvav.sm4");
        fn.addFnAttr("jvav.dit.byte_lookup");
        sm4_vectors v(b);
        auto* dst = b.CreateExtractValue(fn.getArg(0), 0);
        auto* keys = b.CreateExtractValue(fn.getArg(1), 0);
        auto* src = b.CreateExtractValue(fn.getArg(2), 0);
        std::array<Value*, 4> state{};
        for (unsigned i = 0; i < 4; ++i) state[i] = v.load(src, i * 4, blocks);
        sm4_rounds(b, fn, v, keys, state, decrypt);
        for (unsigned i = 0; i < 4; ++i) v.store(dst, i * 4, state[3 - i], blocks);
        b.CreateRetVoid();
    }

    // Lane 0 carries the CBC-MAC. Lane 1 encrypts the counter for this
    // block when sealing and the next block when opening. In the latter
    // case the caller supplies E(counter 1) in a private 16-byte span.
    void emit_sm4_ccm(Builder& b, Function& fn, bool opening) {
        fn.addFnAttr("jvav.sm4");
        fn.addFnAttr("jvav.dit.byte_lookup");
        sm4_vectors v(b);
        auto* mac = b.CreateExtractValue(fn.getArg(0), 0);
        auto* keys = b.CreateExtractValue(fn.getArg(1), 0);
        auto* input = b.CreateExtractValue(fn.getArg(2), 0);
        auto* length = b.CreateExtractValue(fn.getArg(2), 1);
        auto* zero = b.CreateExtractValue(fn.getArg(3), 0);
        auto* result = b.CreateExtractValue(fn.getArg(4), 0);
        auto* entry = b.GetInsertBlock();
        auto* loop = BasicBlock::Create(b.getContext(), "blocks", &fn);
        auto* store = BasicBlock::Create(b.getContext(), "store", &fn);
        auto* finish = BasicBlock::Create(b.getContext(), "finish", &fn);
        auto lane = [&](Value* x, unsigned i) { return b.CreateExtractElement(x, b.getInt32(i)); };
        auto mask = [&](Value* x) { return b.CreateShuffleVector(x, {1, 1, 1, 1}); };
        auto branch = [&](Value* test, BasicBlock* yes, BasicBlock* no) {
            b.CreateCondBr(test, yes, no)->setMetadata("jvav.public", MDNode::get(b.getContext(), {}));
        };
        std::array<Value*, 4> initial{}, counter{};
        for (unsigned i = 0; i < 4; ++i) {
            initial[i] = v.load(mac, 4 * i, 1);
            if (opening) initial[i] = b.CreateInsertElement(initial[i], lane(v.load(result, 4 * i, 1), 0), 1);
            counter[i] = lane(v.load(zero, 4 * i, 1), 0);
        }
        auto* size = b.CreateAnd(length, b.getInt64(~uint64_t(15)));
        branch(b.CreateICmpNE(size, b.getInt64(0)), loop, finish);
        b.SetInsertPoint(loop);
        auto* offset = b.CreatePHI(b.getInt64Ty(), 2);
        offset->addIncoming(b.getInt64(0), entry);
        std::array<PHINode*, 4> previous{};
        for (unsigned i = 0; i < 4; ++i) {
            previous[i] = b.CreatePHI(v.words, 2);
            previous[i]->addIncoming(initial[i], entry);
        }
        // The checked CCM payload is at most 2^24-1 bytes. The block
        // number fits the low three bytes of the counter, including n+1.
        auto* number = b.CreateAdd(b.CreateTrunc(b.CreateLShr(offset, 4), b.getInt32Ty()), b.getInt32(opening ? 2 : 1));
        auto* src = b.CreateGEP(b.getInt8Ty(), input, offset);
        std::array<Value*, 4> state{}, data{};
        for (unsigned i = 0; i < 4; ++i) {
            data[i] = v.load(src, i * 4, 1);
            auto* x = opening ? v.combine(previous[i], data[i], mask(previous[i])) : b.CreateXor(previous[i], data[i]);
            auto* word = i == 3 ? b.CreateOr(counter[i], number) : counter[i];
            state[i] = b.CreateInsertElement(x, word, 1);
        }
        sm4_rounds(b, fn, v, keys, state, false);
        auto* advance = b.GetInsertBlock();
        for (unsigned i = 0; i < 4; ++i) previous[i]->addIncoming(state[3 - i], advance);
        if (!opening) {
            auto* dst = b.CreateGEP(b.getInt8Ty(), result, offset);
            for (unsigned i = 0; i < 4; ++i) v.store(dst, i * 4, b.CreateXor(data[i], mask(state[3 - i])), 1);
        }
        auto* next = b.CreateAdd(offset, b.getInt64(16));
        offset->addIncoming(next, advance);
        branch(b.CreateICmpNE(next, size), loop, store);
        b.SetInsertPoint(store);
        for (unsigned i = 0; i < 4; ++i) {
            v.store(mac, i * 4, state[3 - i], 1);
            if (opening) v.store(result, i * 4, mask(state[3 - i]), 1);
        }
        b.CreateBr(finish);
        b.SetInsertPoint(finish);
        b.CreateRetVoid();
    }
}
