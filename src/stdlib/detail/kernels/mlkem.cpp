#include "crypto.h"

#include <llvm/IR/IntrinsicsAArch64.h>
#include <utility>

namespace jvav::kernels {
    namespace {
        using namespace llvm;
        using Builder = IRBuilder<>;

        // FIPS 203 Algorithms 9–12. Keep the same ordinary residues and
        // bit-reversed roots as mlkem.jvav. Each lane holds one coefficient.
        struct kem_vectors {
            Builder& b;
            FixedVectorType* const words = FixedVectorType::get(b.getInt32Ty(), 4);
            FixedVectorType* const pairs = FixedVectorType::get(b.getInt64Ty(), 2);
            Value* const q = constant(3329);

            Value* constant(unsigned value) const {
                return ConstantVector::getSplat(ElementCount::getFixed(4), b.getInt32(value));
            }

            Value* at(Value* base, Value* index) const {
                return b.CreateGEP(b.getInt32Ty(), base, index);
            }

            Value* load(Value* address) const {
                return b.CreateAlignedLoad(words, address, Align(4));
            }

            void store(Value* value, Value* address) const {
                b.CreateAlignedStore(value, address, Align(4));
            }

            // The estimate is exact or one low for every uint32. The
            // remaining correction has a fixed instruction sequence.
            Value* reduce_once(Value* value) const {
                auto* delta = b.CreateSub(value, q);
                return b.CreateAdd(delta, b.CreateAnd(b.CreateAShr(delta, 31), q));
            }

            Value* reduce(Value* value) const {
                auto* reciprocal = ConstantVector::getSplat(ElementCount::getFixed(2), b.getInt32(1290167));
                auto upper_product = [&](Value* half) {
                    auto* product = b.CreateIntrinsic(Intrinsic::aarch64_neon_umull, {pairs}, {half, reciprocal});
                    return b.CreateBitCast(product, words);
                };
                auto* lo = upper_product(b.CreateShuffleVector(value, {0, 1}));
                auto* hi = upper_product(b.CreateShuffleVector(value, {2, 3}));
                auto* estimate = b.CreateShuffleVector(lo, hi, {1, 3, 5, 7});
                return reduce_once(b.CreateSub(value, b.CreateMul(estimate, q)));
            }

            // Public loop counters alone determine every address and exit.
            void groups(Function& fn, auto emit) const {
                auto* start = b.GetInsertBlock();
                auto* body = BasicBlock::Create(b.getContext(), "group", &fn);
                auto* done = BasicBlock::Create(b.getContext(), "next", &fn);
                b.CreateBr(body);
                b.SetInsertPoint(body);
                auto* i = b.CreatePHI(b.getInt64Ty(), 2);
                i->addIncoming(b.getInt64(0), start);
                emit(i);
                auto* next = b.CreateAdd(i, b.getInt64(4));
                i->addIncoming(next, body);
                auto* test = b.CreateICmpNE(next, b.getInt64(128));
                b.CreateCondBr(test, body, done)->setMetadata("jvav.public", MDNode::get(b.getContext(), {}));
                b.SetInsertPoint(done);
            }

            void stage(Function& fn, Value* data, Value* roots, unsigned level, bool inverse) const {
                const unsigned step = 1u << level;
                groups(fn, [&](Value* i) {
                    auto* group = b.CreateLShr(i, level);
                    auto* offset = b.CreateAdd(i, b.CreateShl(group, level));
                    auto* left = at(data, offset);
                    auto* right = at(left, b.getInt64(step == 2 ? 4 : step));
                    Value* x = load(left);
                    Value* y = load(right);
                    auto* index = inverse ? b.CreateSub(b.getInt64(256 / step - (step == 2 ? 2 : 1)), group)
                                          : b.CreateAdd(b.getInt64(128 / step), group);
                    auto* address = at(roots, index);
                    Value* root;
                    if (step == 2) {
                        // Pack two neighbouring butterflies into a four-lane
                        // group. Inverse stages consume roots in reverse.
                        auto* a = b.CreateBitCast(x, pairs);
                        auto* c = b.CreateBitCast(y, pairs);
                        x = b.CreateBitCast(b.CreateShuffleVector(a, c, {0, 2}), words);
                        y = b.CreateBitCast(b.CreateShuffleVector(a, c, {1, 3}), words);
                        auto* z = b.CreateAlignedLoad(FixedVectorType::get(b.getInt32Ty(), 2), address, Align(4));
                        root = inverse ? b.CreateShuffleVector(z, {1, 1, 0, 0}) : b.CreateShuffleVector(z, {0, 0, 1, 1});
                    } else {
                        root = b.CreateVectorSplat(4, b.CreateAlignedLoad(b.getInt32Ty(), address, Align(4)));
                    }
                    Value* sum;
                    Value* difference;
                    if (inverse) {
                        sum = reduce_once(b.CreateAdd(x, y));
                        difference = reduce(b.CreateMul(root, b.CreateSub(b.CreateAdd(y, q), x)));
                        if (step == 128) {
                            sum = reduce(b.CreateMul(sum, constant(3303)));
                            difference = reduce(b.CreateMul(difference, constant(3303)));
                        }
                    } else {
                        auto* term = reduce(b.CreateMul(root, y));
                        sum = reduce_once(b.CreateAdd(x, term));
                        difference = reduce_once(b.CreateSub(b.CreateAdd(x, q), term));
                    }
                    if (step == 2) {
                        auto* a = b.CreateBitCast(sum, pairs);
                        auto* c = b.CreateBitCast(difference, pairs);
                        sum = b.CreateBitCast(b.CreateShuffleVector(a, c, {0, 2}), words);
                        difference = b.CreateBitCast(b.CreateShuffleVector(a, c, {1, 3}), words);
                    }
                    store(sum, left);
                    store(difference, right);
                });
            }
        };
    }

    void emit_mlkem_ntt(Builder& b, Function& fn, bool inverse) {
        fn.addFnAttr("jvav.mlkem");
        fn.addFnAttr("jvav.dit.modular_lanes");
        kem_vectors k{b};
        auto* data = b.CreateExtractValue(fn.getArg(0), 0);
        auto* roots = b.CreateExtractValue(fn.getArg(1), 0);
        for (unsigned i = 0; i < 7; ++i) k.stage(fn, data, roots, inverse ? i + 1 : 7 - i, inverse);
        b.CreateRetVoid();
    }

    void emit_mlkem_accumulate(Builder& b, Function& fn) {
        fn.addFnAttr("jvav.mlkem");
        fn.addFnAttr("jvav.dit.modular_lanes");
        kem_vectors k{b};
        auto* acc = b.CreateExtractValue(fn.getArg(0), 0);
        auto* a = b.CreateExtractValue(fn.getArg(1), 0);
        auto* c = b.CreateExtractValue(fn.getArg(2), 0);
        auto* roots = b.CreateExtractValue(fn.getArg(3), 0);
        k.groups(fn, [&](Value* i) {
            auto* start = b.CreateShl(i, 1);
            auto* next = b.CreateAdd(start, b.getInt64(4));
            auto* root = k.at(roots, b.CreateAdd(b.getInt64(64), b.CreateLShr(i, 1)));
            auto* z = b.CreateAlignedLoad(FixedVectorType::get(b.getInt32Ty(), 2), root, Align(4));
            auto* minus = b.CreateSub(ConstantVector::getSplat(ElementCount::getFixed(2), b.getInt32(3329)), z);
            auto* gamma = b.CreateShuffleVector(z, minus, {0, 2, 1, 3});
            // Four consecutive quadratic factors, with either sign of each
            // public root. Reinterleave before writing the accumulator.
            auto split = [&](Value* data) {
                auto* lo = k.load(k.at(data, start));
                auto* hi = k.load(k.at(data, next));
                return std::pair{b.CreateShuffleVector(lo, hi, {0, 2, 4, 6}), b.CreateShuffleVector(lo, hi, {1, 3, 5, 7})};
            };
            auto [x, y] = split(a);
            auto [u, v] = split(c);
            auto [even, odd] = split(acc);
            auto* high = k.reduce(b.CreateMul(y, v));
            auto* first = k.reduce(b.CreateAdd(even, b.CreateAdd(b.CreateMul(x, u), b.CreateMul(high, gamma))));
            auto* second = k.reduce(b.CreateAdd(odd, b.CreateAdd(b.CreateMul(x, v), b.CreateMul(y, u))));
            k.store(b.CreateShuffleVector(first, second, {0, 4, 1, 5}), k.at(acc, start));
            k.store(b.CreateShuffleVector(first, second, {2, 6, 3, 7}), k.at(acc, next));
        });
        b.CreateRetVoid();
    }
}
