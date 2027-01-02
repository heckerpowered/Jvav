#include "crypto.h"

#include <array>

#include <llvm/IR/IntrinsicsAArch64.h>
#include <llvm/IR/Module.h>

namespace jvav::kernels {
    namespace {
        using namespace llvm;
        using Builder = IRBuilder<>;

        Value* widen(Builder& b, Value* x) { return b.CreateZExt(x, b.getIntNTy(128)); }
        Value* lo(Builder& b, Value* x) { return b.CreateTrunc(x, b.getInt64Ty()); }
        Value* hi(Builder& b, Value* x) { return lo(b, b.CreateLShr(x, 64)); }
        Value* product(Builder& b, Value* x, Value* y) { return b.CreateMul(widen(b, x), widen(b, y)); }

        void repeat(Builder& b, Value* test, BasicBlock* loop, BasicBlock* finish) {
            b.CreateCondBr(test, loop, finish)->setMetadata("jvav.public", MDNode::get(b.getContext(), {}));
        }

        struct accumulator {
            Value* low;
            Value* high;
            Value* top;
        };

        accumulator pack(Builder& b, Value* x) {
            auto digit = [&](unsigned i) { return widen(b, b.CreateExtractValue(x, i)); };
            // The second 26-bit digit can still contain a carry. Add the
            // overlapping digits instead of ORing their representations.
            auto* lower = b.CreateAdd(digit(0), b.CreateShl(digit(1), 26));
            lower = b.CreateAdd(lower, b.CreateShl(digit(2), 52));
            auto* upper = b.CreateAdd(b.CreateLShr(lower, 64), b.CreateShl(digit(3), 14));
            upper = b.CreateAdd(upper, b.CreateShl(digit(4), 40));
            return {lo(b, lower), lo(b, upper), hi(b, upper)};
        }

        std::array<Value*, 5> digits(Builder& b, accumulator h) {
            auto digit = [&](Value* x) { return b.CreateAnd(x, 0x3ffffff); };
            auto* extra = b.CreateLShr(h.top, 2);
            auto* a = b.CreateAdd(digit(h.low), b.CreateAdd(extra, b.CreateShl(extra, 2)));
            auto* second = b.CreateAdd(digit(b.CreateLShr(h.low, 26)), b.CreateLShr(a, 26));
            auto* middle = b.CreateOr(b.CreateLShr(h.low, 52), b.CreateShl(h.high, 12));
            auto* last = b.CreateOr(b.CreateLShr(h.high, 40), b.CreateShl(b.CreateAnd(h.top, 3), 24));
            return {digit(a), second, digit(middle), digit(b.CreateLShr(h.high, 14)), last};
        }

        Value* unpack(Builder& b, Type* type, accumulator h) {
            auto limbs = digits(b, h);
            Value* out = PoisonValue::get(type);
            for (unsigned i = 0; i < 5; ++i) out = b.CreateInsertValue(out, limbs[i], i);
            return out;
        }

        Value* load_scalar(Builder& b, Value* span, unsigned bits) {
            return b.CreateAlignedLoad(b.getIntNTy(bits), b.CreateExtractValue(span, 0), Align(1));
        }

        // A pair of adjacent 64 x 64 products overlaps in one word.
        // Assemble the even and odd columns separately, then add them
        // with a single carry chain each. No variable-size arithmetic.
        Value* scalar_product(Builder& b, Value* a, Value* v, unsigned bits) {
            auto* type = b.getIntNTy(bits);
            Value* result = ConstantInt::get(type, 0);
            auto word = [&](Value* x, unsigned i) { return lo(b, b.CreateLShr(x, 64 * i)); };
            for (unsigned i = 0; i < a->getType()->getIntegerBitWidth() / 64; ++i) {
                auto* x = word(a, i);
                for (unsigned parity = 0; parity < 2; ++parity) {
                    Value* row = ConstantInt::get(type, 0);
                    for (unsigned j = parity; j < v->getType()->getIntegerBitWidth() / 64 && (i + j) * 64 < bits; j += 2) {
                        auto* term = product(b, x, word(v, j));
                        row = b.CreateOr(row, b.CreateShl(b.CreateZExt(term, type), 64 * (i + j)));
                    }
                    result = b.CreateAdd(result, row);
                }
            }
            return result;
        }
    }

    void emit_ed25519_multiply_add(Builder& b, Function& fn) {
        auto* k = load_scalar(b, fn.getArg(1), 256);
        auto* a = load_scalar(b, fn.getArg(2), 256);
        auto* r = load_scalar(b, fn.getArg(3), 256);
        auto* result = b.CreateAdd(scalar_product(b, k, a, 512), b.CreateZExt(r, b.getIntNTy(512)));
        b.CreateAlignedStore(result, b.CreateExtractValue(fn.getArg(0), 0), Align(1));
        b.CreateRetVoid();
    }

    void emit_ed25519_reduce(Builder& b, Function& fn) {
        // Barrett reduction with b = 2^64, k = 4, for the fixed order L
        // supplied by ed25519.group_order. q never overestimates x/L and
        // misses by at most two. The remainder therefore fits in 320 bits.
        const APInt order(320, "1000000000000000000000000000000014def9dea2f79cd65812631a5cf5d3ed", 16);
        const auto reciprocal = APInt::getOneBitSet(576, 512).udiv(order.zext(576)).trunc(320);
        auto* modulus = b.getInt(order);
        auto* type = b.getIntNTy(320);
        auto* x = load_scalar(b, fn.getArg(1), 512);
        auto* high = b.CreateTrunc(b.CreateLShr(x, 192), type);
        auto* scaled = scalar_product(b, high, b.getInt(reciprocal), 640);
        auto* q = b.CreateTrunc(b.CreateLShr(scaled, 320), type);
        auto* r = b.CreateSub(b.CreateTrunc(x, type), scalar_product(b, q, modulus, 320));
        for (unsigned i = 0; i < 2; ++i) {
            auto* diff = b.CreateSub(r, modulus);
            auto* borrow = b.CreateAShr(diff, 319);
            r = b.CreateAdd(diff, b.CreateAnd(borrow, modulus));
        }
        b.CreateAlignedStore(b.CreateTrunc(r, b.getIntNTy(256)), b.CreateExtractValue(fn.getArg(0), 0), Align(1));
        b.CreateRetVoid();
    }

    namespace {
        // RFC 8439 section 2.5. In radix B = 2^64, 4*B^2 = 5 mod p.
        // Clamping makes r1 divisible by four and both limbs less than
        // 2^60. Fold the high products before adding the columns.
        struct poly1305 {
            Builder& b;
            Function& fn;
            Value* r0;
            Value* r1;
            Value* s1 = b.CreateAdd(r1, b.CreateLShr(r1, 2));

            Value* wide(Value* v) { return b.CreateZExt(v, b.getIntNTy(192)); }

            Value* join(Value* x, Value* y, Value* z) {
                return b.CreateOr(wide(x), b.CreateOr(b.CreateShl(wide(y), 64), b.CreateShl(wide(z), 128)));
            }

            Value* step(Value* h, Value* m) {
                auto* sum = b.CreateAdd(b.CreateAdd(wide(m), h), b.getInt(APInt::getOneBitSet(192, 128)));
                return multiply(sum);
            }

            Value* multiply(Value* sum) {
                auto* x = lo(b, sum);
                auto* y = hi(b, sum);
                auto* z = lo(b, b.CreateLShr(sum, 128));
                // z <= 6 in a single step, <= 10 when merging two
                // residues. With r0, r1 < 2^60 and s1 < 5*2^58, d2
                // stays below 12*2^60 and its fold below 15*2^60.
                auto* d0 = b.CreateAdd(product(b, x, r0), product(b, y, s1));
                auto* d1 = b.CreateAdd(product(b, x, r1), product(b, y, r0));
                d1 = b.CreateAdd(d1, widen(b, b.CreateMul(z, s1)));
                auto* partial = b.CreateAdd(d1, b.CreateLShr(d0, 64));
                auto* d2 = b.CreateAdd(b.CreateMul(z, r0), hi(b, partial));
                auto* upper = b.CreateLShr(d2, 2);
                auto* fold = b.CreateAdd(upper, b.CreateShl(upper, 2));
                return b.CreateAdd(join(lo(b, d0), lo(b, partial), b.CreateAnd(d2, 3)), wide(fold));
            }

            Value* blocks(Value* h, Value* data, Value* bytes) {
                auto* init = b.GetInsertBlock();
                auto* loop = BasicBlock::Create(fn.getContext(), "blocks", &fn);
                auto* finish = BasicBlock::Create(fn.getContext(), "end", &fn);
                repeat(b, b.CreateICmpNE(bytes, b.getInt64(0)), loop, finish);
                b.SetInsertPoint(loop);
                auto* offset = b.CreatePHI(b.getInt64Ty(), 2);
                offset->addIncoming(b.getInt64(0), init);
                auto* state = b.CreatePHI(b.getIntNTy(192), 2);
                state->addIncoming(h, init);
                auto* addr = b.CreateGEP(b.getInt8Ty(), data, offset);
                auto* next = step(state, b.CreateAlignedLoad(b.getIntNTy(128), addr, Align(1)));
                auto* pos = b.CreateAdd(offset, b.getInt64(16));
                state->addIncoming(next, loop);
                offset->addIncoming(pos, loop);
                repeat(b, b.CreateICmpULT(pos, bytes), loop, finish);
                b.SetInsertPoint(finish);
                auto* result = b.CreatePHI(b.getIntNTy(192), 2);
                result->addIncoming(h, init);
                result->addIncoming(next, loop);
                return result;
            }

            // Advance eight independent Horner chains with r^8. Process
            // alternating groups of four with the same SIMD loop. Reserve
            // the last eight blocks to merge the chains in message order
            // using the scalar step and the original clamped key.
            Value* bulk(Value* h, Value* data, Value* bytes) {
                fn.addFnAttr("jvav.poly1305.batch");
                fn.addFnAttr("jvav.dit.widen_reduce");
                auto* entry = b.GetInsertBlock();
                auto* begin = BasicBlock::Create(fn.getContext(), "powers", &fn);
                auto* loop = BasicBlock::Create(fn.getContext(), "bulk", &fn);
                auto* merge = BasicBlock::Create(fn.getContext(), "merge", &fn);
                auto* tail = BasicBlock::Create(fn.getContext(), "remainder", &fn);
                repeat(b, b.CreateICmpUGE(bytes, b.getInt64(512)), begin, tail);
                b.SetInsertPoint(begin);
                auto* length = b.CreateAnd(bytes, ~uint64_t{127});
                auto* prefix = b.CreateSub(length, b.getInt64(128));
                auto* key = join(r0, r1, b.getInt64(0));
                for (unsigned i = 1; i < 8; ++i) key = multiply(key);

                auto* row = FixedVectorType::get(b.getInt32Ty(), 4);
                auto* pair = FixedVectorType::get(b.getInt32Ty(), 2);
                auto* column = FixedVectorType::get(b.getInt64Ty(), 2);
                auto* mask = b.CreateVectorSplat(4, b.getInt32(0x3ffffff));
                auto* top = b.CreateVectorSplat(4, b.getInt32(1 << 24));
                auto* zero = Constant::getNullValue(row);
                auto split = [&](Value* x) {
                    return digits(b, {lo(b, x), hi(b, x), lo(b, b.CreateLShr(x, 128))});
                };
                auto r = split(key);
                auto initial = split(h);
                Value* k[9];
                Value* first[5];
                for (unsigned i = 0; i < 5; ++i) {
                    auto* v = b.CreateTrunc(r[i], b.getInt32Ty());
                    k[i] = b.CreateVectorSplat(2, v);
                    if (i) k[i + 4] = b.CreateVectorSplat(2, b.CreateAdd(v, b.CreateShl(v, 2)));
                    first[i] = b.CreateInsertElement(zero, b.CreateTrunc(initial[i], b.getInt32Ty()), b.getInt32(0));
                }
                b.CreateBr(loop);
                b.SetInsertPoint(loop);
                auto* offset = b.CreatePHI(b.getInt64Ty(), 2);
                offset->addIncoming(b.getInt64(0), begin);
                PHINode* state[5];
                for (unsigned i = 0; i < 5; ++i) {
                    state[i] = b.CreatePHI(row, 2);
                    state[i]->addIncoming(first[i], begin);
                }

                // Swap the two sets of four accumulators at every
                // iteration. The prefix always contains an even number
                // of 64-byte groups, so the first set finishes in later.
                PHINode* later[5];
                for (unsigned i = 0; i < 5; ++i) {
                    later[i] = b.CreatePHI(row, 2);
                    later[i]->addIncoming(zero, begin);
                    state[i]->addIncoming(later[i], loop);
                }
                auto* addr = b.CreateGEP(b.getInt8Ty(), data, offset);
                auto* words = b.CreateIntrinsic(Intrinsic::aarch64_neon_ld4, {row, b.getPtrTy()}, {addr});
                Value* w[4];
                for (unsigned i = 0; i < 4; ++i) w[i] = b.CreateExtractValue(words, i);
                Value* x[5];
                x[0] = b.CreateAnd(w[0], mask);
                for (unsigned i = 1; i < 4; ++i) {
                    auto* bits = b.CreateOr(b.CreateLShr(w[i - 1], 32 - i * 6), b.CreateShl(w[i], i * 6));
                    x[i] = b.CreateAnd(bits, mask);
                }
                x[4] = b.CreateOr(b.CreateLShr(w[3], 8), top);
                for (unsigned i = 0; i < 5; ++i) x[i] = b.CreateAdd(state[i], x[i]);

                // Each input digit is below 2^27 + 64. Wrapped products
                // use 5*r^8 because 2^130 = 5 mod p. The largest column
                // stays below 2^58. Sum each pair of lanes in 64 bits.
                Value* sums[2][5]{};
                for (unsigned i = 0; i < 5; ++i) {
                    Value* halves[] = {b.CreateShuffleVector(x[i], {0, 1}), b.CreateShuffleVector(x[i], {2, 3})};
                    for (unsigned j = 0; j < 5; ++j) {
                        auto* factor = k[j >= i ? j - i : 9 + j - i];
                        for (unsigned lane = 0; lane < 2; ++lane) {
                            auto* term = b.CreateIntrinsic(Intrinsic::aarch64_neon_umull, {column}, {halves[lane], factor});
                            auto*& sum = sums[lane][j];
                            sum = sum ? b.CreateAdd(sum, term) : term;
                        }
                    }
                }
                // Carry along two short paths: 0 -> 1 -> 2 and 3 -> 4.
                for (auto& s : sums) {
                    for (unsigned i : {0, 3, 1}) s[i + 1] = b.CreateAdd(s[i + 1], b.CreateLShr(s[i], 26));
                }
                auto digits4 = [&](unsigned i, unsigned shift) {
                    auto truncate = [&](Value* v) { return b.CreateTrunc(shift ? b.CreateLShr(v, shift) : v, pair); };
                    return b.CreateShuffleVector(truncate(sums[0][i]), truncate(sums[1][i]), {0, 1, 2, 3});
                };
                Value* next[5];
                for (unsigned i = 0; i < 5; ++i) next[i] = b.CreateAnd(digits4(i, 0), mask);
                auto* carry = digits4(4, 26);
                next[0] = b.CreateAdd(next[0], b.CreateAdd(carry, b.CreateShl(carry, 2)));
                next[3] = b.CreateAdd(next[3], digits4(2, 26));
                // With B = 2^26 the two temporary digits stay below
                // 52*B and 28*B respectively. Both fit in 32 bits,
                // and each remaining carry is less than 64.
                for (unsigned i : {0, 3}) {
                    next[i + 1] = b.CreateAdd(next[i + 1], b.CreateLShr(next[i], 26));
                    next[i] = b.CreateAnd(next[i], mask);
                }
                for (unsigned i = 0; i < 5; ++i) later[i]->addIncoming(next[i], loop);
                auto* pos = b.CreateAdd(offset, b.getInt64(64));
                offset->addIncoming(pos, loop);
                repeat(b, b.CreateICmpULT(pos, prefix), loop, merge);
                b.SetInsertPoint(merge);
                Value* merged = b.getInt(APInt(192, 0));
                for (unsigned lane = 0; lane < 8; ++lane) {
                    for (unsigned i = 0; i < 5; ++i) {
                        auto* digit = b.CreateExtractElement(lane < 4 ? later[i] : next[i], b.getInt32(lane % 4));
                        merged = b.CreateAdd(merged, b.CreateShl(wide(digit), 26 * i));
                    }
                    auto* p = b.CreateGEP(b.getInt8Ty(), data, b.CreateAdd(prefix, b.getInt64(16 * lane)));
                    merged = step(merged, b.CreateAlignedLoad(b.getIntNTy(128), p, Align(1)));
                }
                b.CreateBr(tail);
                b.SetInsertPoint(tail);
                auto* result = b.CreatePHI(b.getIntNTy(192), 2);
                auto* done = b.CreatePHI(b.getInt64Ty(), 2);
                result->addIncoming(h, entry);
                done->addIncoming(b.getInt64(0), entry);
                result->addIncoming(merged, merge);
                done->addIncoming(length, merge);
                return blocks(result, b.CreateGEP(b.getInt8Ty(), data, done), b.CreateSub(bytes, done));
            }

            // RFC 8439 section 2.8 pads each span independently. Assemble
            // a final partial block without reading outside the span.
            Value* padded(Value* h, Value* data, Value* bytes, bool parallel = false) {
                auto* n = b.CreateAnd(bytes, ~uint64_t{15});
                auto* state = parallel ? bulk(h, data, n) : blocks(h, data, n);
                auto* init = b.GetInsertBlock();
                auto* tail = BasicBlock::Create(fn.getContext(), "tail", &fn);
                auto* update = BasicBlock::Create(fn.getContext(), "update", &fn);
                auto* finish = BasicBlock::Create(fn.getContext(), "padded", &fn);
                repeat(b, b.CreateICmpNE(n, bytes), tail, finish);
                b.SetInsertPoint(tail);
                auto* i = b.CreatePHI(b.getInt64Ty(), 2);
                i->addIncoming(bytes, init);
                auto* m = b.CreatePHI(b.getIntNTy(128), 2);
                m->addIncoming(b.getInt(APInt(128, 0)), init);
                auto* pos = b.CreateSub(i, b.getInt64(1));
                auto* v = b.CreateLoad(b.getInt8Ty(), b.CreateGEP(b.getInt8Ty(), data, pos));
                auto* block = b.CreateOr(b.CreateShl(m, 8), widen(b, v));
                i->addIncoming(pos, tail);
                m->addIncoming(block, tail);
                repeat(b, b.CreateICmpNE(pos, n), tail, update);
                b.SetInsertPoint(update);
                auto* next = step(state, block);
                b.CreateBr(finish);
                b.SetInsertPoint(finish);
                auto* result = b.CreatePHI(b.getIntNTy(192), 2);
                result->addIncoming(state, init);
                result->addIncoming(next, update);
                return result;
            }

            void finish_aead(Value* tag, Value* key, Value* h, Value* aad, Value* length) {
                h = step(h, b.CreateOr(widen(b, aad), b.CreateShl(widen(b, length), 64)));
                // Adding five carries through bit 130 exactly for h >= p.
                auto* extra = b.CreateLShr(b.CreateAdd(h, b.getInt(APInt(192, 5))), 130);
                auto* delta = b.CreateAdd(extra, b.CreateShl(extra, 2));
                auto* canonical = b.CreateTrunc(b.CreateAdd(h, delta), b.getIntNTy(128));
                auto* pad = b.CreateAlignedLoad(b.getIntNTy(128), b.CreateConstGEP1_64(b.getInt8Ty(), key, 16), Align(1));
                b.CreateAlignedStore(b.CreateAdd(canonical, pad), tag, Align(1));
            }
        };
    }

    void emit_poly1305_blocks(Builder& b, Function& fn) {
        auto initial = pack(b, fn.getArg(0));
        auto r = pack(b, fn.getArg(1));
        poly1305 mac{b, fn, r.low, r.high};
        auto* h = mac.join(initial.low, initial.high, initial.top);
        auto* data = b.CreateExtractValue(fn.getArg(2), 0);
        auto* bytes = b.CreateExtractValue(fn.getArg(2), 1);
        auto* result = mac.bulk(h, data, bytes);
        b.CreateRet(unpack(b, fn.getReturnType(), {lo(b, result), hi(b, result), lo(b, b.CreateLShr(result, 128))}));
    }

    namespace {
        Value* load(Builder& b, Type* type, Value* base, unsigned offset) {
            return b.CreateAlignedLoad(type, b.CreateConstGEP1_64(b.getInt8Ty(), base, offset), Align(1));
        }

        void store(Builder& b, Value* value, Value* base, unsigned offset) {
            b.CreateAlignedStore(value, b.CreateConstGEP1_64(b.getInt8Ty(), base, offset), Align(1));
        }

        poly1305 clamped(Builder& b, Function& fn, Value* key) {
            auto* r0 = b.CreateAnd(load(b, b.getInt64Ty(), key, 0), 0x0ffffffc0fffffffULL);
            auto* r1 = b.CreateAnd(load(b, b.getInt64Ty(), key, 8), 0x0ffffffc0ffffffcULL);
            return {b, fn, r0, r1};
        }

        constexpr unsigned sigma[] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};

        // The same four quarter rounds act on single words and on
        // vectors containing the same word of four consecutive blocks.
        void double_round(Builder& b, MutableArrayRef<Value*> x, unsigned vector_columns) {
            const unsigned columns = x.size() / 4;
            auto* row = FixedVectorType::get(b.getInt32Ty(), 4);
            auto* bytes = FixedVectorType::get(b.getInt8Ty(), 16);
            auto rotate = [&](Value* v, unsigned n) -> Value* {
                if (v->getType()->isIntegerTy()) return b.CreateOr(b.CreateShl(v, n), b.CreateLShr(v, 32 - n));
                if (n == 16) {
                    auto* halves = b.CreateBitCast(v, FixedVectorType::get(b.getInt16Ty(), 8));
                    return b.CreateBitCast(b.CreateShuffleVector(halves, {1, 0, 3, 2, 5, 4, 7, 6}), row);
                }
                if (n == 8) {
                    auto* octets = b.CreateBitCast(v, bytes);
                    return b.CreateBitCast(b.CreateShuffleVector(octets, {3, 0, 1, 2, 7, 4, 5, 6, 11, 8, 9, 10, 15, 12, 13, 14}), row);
                }
                return b.CreateIntrinsic(Intrinsic::aarch64_neon_vsri, {row}, {b.CreateShl(v, n), v, b.getInt32(32 - n)});
            };
            for (unsigned diagonal = 0; diagonal < 2; ++diagonal) {
                // Schedule the scalar columns first. Each consecutive
                // group of 16 entries represents one 4x4 word matrix.
                for (unsigned idx = 0; idx < columns; ++idx) {
                    const unsigned i = (idx + vector_columns) % columns;
                    auto lane = [&](unsigned j) -> Value*& {
                        return x[16 * (i / 4) + 4 * j + (i + j * diagonal) % 4];
                    };
                    auto& a = lane(0);
                    auto& u = lane(1);
                    auto& v = lane(2);
                    auto& w = lane(3);
                    a = b.CreateAdd(a, u);
                    w = rotate(b.CreateXor(w, a), 16);
                    v = b.CreateAdd(v, w);
                    u = rotate(b.CreateXor(u, v), 12);
                    a = b.CreateAdd(a, u);
                    w = rotate(b.CreateXor(w, a), 8);
                    v = b.CreateAdd(v, w);
                    u = rotate(b.CreateXor(u, v), 7);
                }
            }
        }

        // Each vector holds the same word of four consecutive blocks. The
        // diagonal round can use different registers without rotating lanes.
        // Long XOR runs interleave two independent scalar blocks with eight
        // vectorized blocks. In the fused seal, Poly1305 uses those integer
        // units instead. Both layouts use the same twenty ChaCha20 rounds.
        template<unsigned scalars>
        void chacha_groups(Builder& b, Function& fn, poly1305* mac = nullptr, Value* h = nullptr) {
            constexpr unsigned vectors = 8;
            constexpr unsigned blocks = vectors + scalars;
            constexpr unsigned parts = vectors * 4 + scalars * 16;
            auto* row = FixedVectorType::get(b.getInt32Ty(), 4);
            auto* dst = b.CreateExtractValue(fn.getArg(0), 0);
            auto* dest = mac ? b.CreateConstGEP1_64(b.getInt8Ty(), dst, 512) : dst;
            auto* key = b.CreateExtractValue(fn.getArg(1), 0);
            auto* nonce = b.CreateExtractValue(fn.getArg(2), 0);
            auto* src = b.CreateExtractValue(fn.getArg(4), 0);
            auto* size = b.CreateExtractValue(fn.getArg(4), 1);
            Value* initial[parts];
            for (unsigned i = 0; i < 4; ++i) initial[i] = b.CreateVectorSplat(4, b.getInt32(sigma[i]));
            for (unsigned i = 0; i < 8; ++i) initial[i + 4] = b.CreateVectorSplat(4, load(b, b.getInt32Ty(), key, i * 4));
            for (unsigned i = 0; i < 3; ++i) initial[i + 13] = b.CreateVectorSplat(4, load(b, b.getInt32Ty(), nonce, i * 4));
            for (unsigned i = 0; i < 16; ++i) {
                if (i != 12) initial[16 + i] = initial[i];
            }
            auto* counters = b.CreateAdd(b.CreateVectorSplat(4, mac ? static_cast<Value*>(b.getInt32(9)) : fn.getArg(3)),
                ConstantVector::get({b.getInt32(0), b.getInt32(1), b.getInt32(2), b.getInt32(3)}));
            auto* start = b.GetInsertBlock();
            auto* group = BasicBlock::Create(fn.getContext(), "group", &fn);
            auto* loop = BasicBlock::Create(fn.getContext(), "rounds", &fn);
            auto* write = BasicBlock::Create(fn.getContext(), "write", &fn);
            auto* finish = BasicBlock::Create(fn.getContext(), "finish", &fn);
            b.CreateBr(group);
            b.SetInsertPoint(group);
            auto* pos = b.CreatePHI(b.getInt64Ty(), 2);
            pos->addIncoming(b.getInt64(0), start);
            auto* counter = b.CreatePHI(row, 2);
            counter->addIncoming(counters, start);
            PHINode* prior = nullptr;
            if (mac) {
                prior = b.CreatePHI(b.getIntNTy(192), 2);
                prior->addIncoming(h, start);
            }
            initial[12] = counter;
            initial[28] = b.CreateAdd(counter, b.CreateVectorSplat(4, b.getInt32(4)));
            for (unsigned i = 0; i < scalars; ++i) {
                auto* p = initial + 4 * vectors + 16 * i;
                for (unsigned j = 0; j < 16; ++j) p[j] = b.CreateExtractElement(initial[j], b.getInt32(0));
                p[12] = b.CreateAdd(p[12], b.getInt32(vectors + i));
            }
            b.CreateBr(loop);
            b.SetInsertPoint(loop);
            auto* round = b.CreatePHI(b.getInt32Ty(), 2);
            round->addIncoming(b.getInt32(0), group);
            PHINode* words[parts];
            Value* x[parts];
            for (unsigned i = 0; i < parts; ++i) {
                x[i] = words[i] = b.CreatePHI(initial[i]->getType(), 2);
                words[i]->addIncoming(initial[i], group);
            }
            PHINode* pending = nullptr;
            if (mac) {
                pending = b.CreatePHI(b.getIntNTy(192), 2);
                pending->addIncoming(prior, group);
            }
            double_round(b, x, vectors);

            // Ten double rounds cover 30 of the preceding group's
            // 32 authentication blocks. Finish the last two at writeback.
            auto absorb = [&](Value* state, Value* offset, unsigned count) {
                auto* p = b.CreateGEP(b.getInt8Ty(), dst, b.CreateAdd(pos, offset));
                for (unsigned i = 0; i < count; ++i)
                    state = mac->step(state, load(b, b.getIntNTy(128), p, i * 16));
                return state;
            };
            if (mac) {
                auto* offset = b.CreateMul(b.CreateZExt(round, b.getInt64Ty()), b.getInt64(48));
                h = absorb(pending, offset, 3);
                pending->addIncoming(h, loop);
            }
            for (unsigned i = 0; i < parts; ++i) words[i]->addIncoming(x[i], loop);
            auto* next = b.CreateAdd(round, b.getInt32(1));
            round->addIncoming(next, loop);
            repeat(b, b.CreateICmpULT(next, b.getInt32(10)), loop, write);
            b.SetInsertPoint(write);
            auto* in = b.CreateGEP(b.getInt8Ty(), src, pos);
            auto* out = b.CreateGEP(b.getInt8Ty(), dest, pos);
            if (mac) {
                h = absorb(h, b.getInt64(480), 2);
                prior->addIncoming(h, write);
            }
            // Transpose the words back into 64-byte blocks.
            for (unsigned i = 0; i < vectors * 4; i += 4) {
                for (unsigned j = i; j < i + 4; ++j) x[j] = b.CreateAdd(x[j], initial[j]);
                auto* ab = b.CreateShuffleVector(x[i], x[i + 1], {0, 4, 1, 5});
                auto* cd = b.CreateShuffleVector(x[i + 2], x[i + 3], {0, 4, 1, 5});
                auto* ef = b.CreateShuffleVector(x[i], x[i + 1], {2, 6, 3, 7});
                auto* gh = b.CreateShuffleVector(x[i + 2], x[i + 3], {2, 6, 3, 7});
                Value* result[] = {b.CreateShuffleVector(ab, cd, {0, 1, 4, 5}), b.CreateShuffleVector(ab, cd, {2, 3, 6, 7}),
                                   b.CreateShuffleVector(ef, gh, {0, 1, 4, 5}), b.CreateShuffleVector(ef, gh, {2, 3, 6, 7})};
                for (unsigned j = 0; j < 4; ++j) {
                    const unsigned offset = 256 * (i / 16) + 4 * (i % 16) + j * 64;
                    store(b, b.CreateXor(result[j], load(b, row, in, offset)), out, offset);
                }
            }
            for (unsigned i = vectors * 4; i < parts; ++i) {
                const unsigned offset = vectors * 64 + 4 * (i - vectors * 4);
                auto* v = b.CreateAdd(x[i], initial[i]);
                store(b, b.CreateXor(v, load(b, b.getInt32Ty(), in, offset)), out, offset);
            }
            auto* end = b.CreateAdd(pos, b.getInt64(blocks * 64));
            pos->addIncoming(end, write);
            counter->addIncoming(b.CreateAdd(counter, b.CreateVectorSplat(4, b.getInt32(blocks))), write);
            repeat(b, b.CreateICmpULT(end, size), group, finish);
            b.SetInsertPoint(finish);
            if (!mac) {
                b.CreateRetVoid();
                return;
            }
            auto* length = b.CreateSub(b.CreateExtractValue(fn.getArg(0), 1), b.getInt64(16));
            auto* tail = b.CreateGEP(b.getInt8Ty(), dst, size);
            h = mac->padded(h, tail, b.CreateSub(length, size));
            auto* tag = b.CreateGEP(b.getInt8Ty(), dst, length);
            mac->finish_aead(tag, b.CreateExtractValue(fn.getArg(5), 0), h, b.CreateExtractValue(fn.getArg(3), 1), length);
            b.CreateRet(b.getTrue());
        }
    }

    void emit_poly1305_aead(Builder& b, Function& fn) {
        auto* key = b.CreateExtractValue(fn.getArg(1), 0);
        auto* aad = b.CreateExtractValue(fn.getArg(2), 1);
        auto* length = b.CreateExtractValue(fn.getArg(3), 1);
        auto mac = clamped(b, fn, key);
        auto* h = mac.padded(b.getInt(APInt(192, 0)), b.CreateExtractValue(fn.getArg(2), 0), aad);
        h = mac.padded(h, b.CreateExtractValue(fn.getArg(3), 0), length, true);
        mac.finish_aead(b.CreateExtractValue(fn.getArg(0), 0), key, h, aad, length);
        b.CreateRetVoid();
    }

    // Keep four independent scalar columns in flight when there is
    // just one block. The diagonal step then needs no lane shuffles.
    void emit_chacha_block(Builder& b, Function& fn, bool) {
        auto* dst = b.CreateExtractValue(fn.getArg(0), 0);
        auto* key = b.CreateExtractValue(fn.getArg(1), 0);
        auto* nonce = b.CreateExtractValue(fn.getArg(2), 0);
        Value* initial[16];
        for (unsigned i = 0; i < 4; ++i) initial[i] = b.getInt32(sigma[i]);
        for (unsigned i = 0; i < 8; ++i) initial[i + 4] = load(b, b.getInt32Ty(), key, i * 4);
        initial[12] = fn.getArg(3);
        for (unsigned i = 0; i < 3; ++i) initial[i + 13] = load(b, b.getInt32Ty(), nonce, i * 4);
        auto* start = b.GetInsertBlock();
        auto* loop = BasicBlock::Create(fn.getContext(), "rounds", &fn);
        auto* finish = BasicBlock::Create(fn.getContext(), "write", &fn);
        b.CreateBr(loop);
        b.SetInsertPoint(loop);
        auto* round = b.CreatePHI(b.getInt32Ty(), 2);
        round->addIncoming(b.getInt32(0), start);
        PHINode* words[16];
        Value* x[16];
        for (unsigned i = 0; i < 16; ++i) {
            x[i] = words[i] = b.CreatePHI(b.getInt32Ty(), 2);
            words[i]->addIncoming(initial[i], start);
        }
        double_round(b, x, 0);
        for (unsigned i = 0; i < 16; ++i) words[i]->addIncoming(x[i], loop);
        auto* next = b.CreateAdd(round, b.getInt32(1));
        round->addIncoming(next, loop);
        repeat(b, b.CreateICmpULT(next, b.getInt32(10)), loop, finish);
        b.SetInsertPoint(finish);
        for (unsigned i = 0; i < 16; ++i) store(b, b.CreateAdd(x[i], initial[i]), dst, i * 4);
        b.CreateRetVoid();
    }

    void emit_chacha_groups(Builder& b, Function& fn, bool) {
        chacha_groups<0>(b, fn);
    }

    void emit_chacha_bulk(Builder& b, Function& fn, bool) {
        chacha_groups<2>(b, fn);
    }

    void emit_chacha_seal(Builder& b, Function& fn) {
        fn.addFnAttr("jvav.chacha_poly");
        fn.addFnAttr("jvav.dit.rotate_zip");
        auto* key = b.CreateExtractValue(fn.getArg(5), 0);
        auto mac = clamped(b, fn, key);
        auto* h = mac.padded(b.getInt(APInt(192, 0)), b.CreateExtractValue(fn.getArg(3), 0),
                             b.CreateExtractValue(fn.getArg(3), 1));
        chacha_groups<0>(b, fn, &mac, h);
    }
}
