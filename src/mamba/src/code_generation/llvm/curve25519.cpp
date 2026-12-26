#include "crypto.h"

#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/Module.h>

#include <array>
#include <utility>

namespace mamba::codegen {
    namespace {
        using namespace llvm;
        using Builder = IRBuilder<>;
        using element = std::array<Value*, 5>;
        using variables = std::array<PHINode*, 5>;
        constexpr uint64_t radix = uint64_t{1} << 51;

        // The points here are internal to RFC 7748/8032 operations. Unlike
        // the public field API, intermediate limbs need not be canonical.
        struct field {
            Builder& b;
            Function& fn;

            element number(uint64_t n) {
                auto* zero = b.getInt64(0);
                return {b.getInt64(n), zero, zero, zero, zero};
            }

            element add(element x, element y) {
                for (unsigned i = 0; i < 5; ++i) x[i] = b.CreateAdd(x[i], y[i]);
                return x;
            }

            element sub(element x, element y) {
                for (unsigned i = 0; i < 5; ++i) {
                    auto* bias = b.getInt64(2 * (radix - (i == 0 ? 19 : 1)));
                    x[i] = b.CreateSub(b.CreateAdd(x[i], bias), y[i]);
                }
                return x;
            }

            Value* mul64(Value* x, Value* y) {
                auto* type = b.getIntNTy(128);
                return b.CreateMul(b.CreateZExt(x, type), b.CreateZExt(y, type));
            }

            // All product inputs are below 2^54. A column is at most
            // (1 + 4*19) * 2^108 before carrying, so i128 is sufficient.
            // Fold 2^255 = 19 and carry once more from limb 0. The result
            // has 51-bit limbs, except limb 1 which is below 2^51 + 2^18.
            element carry(element x) {
                auto digit = [&](Value* v) { return b.CreateAnd(b.CreateTrunc(v, b.getInt64Ty()), radix - 1); };
                for (unsigned i = 0; i < 4; ++i) {
                    x[i + 1] = b.CreateAdd(x[i + 1], b.CreateLShr(x[i], 51));
                    x[i] = digit(x[i]);
                }
                auto* extra = b.CreateTrunc(b.CreateLShr(x[4], 51), b.getInt64Ty());
                x[4] = digit(x[4]);
                auto* low = b.CreateAdd(x[0], b.CreateMul(extra, b.getInt64(19)));
                x[0] = b.CreateAnd(low, radix - 1);
                x[1] = b.CreateAdd(x[1], b.CreateLShr(low, 51));
                return x;
            }

            element mul(element x, element y) {
                element wrapped{};
                for (unsigned i = 1; i < 5; ++i) wrapped[i] = b.CreateMul(y[i], b.getInt64(19));
                element cols{};
                for (unsigned i = 0; i < 5; ++i) {
                    cols[i] = mul64(x[0], y[i]);
                    for (unsigned j = 1; j < 5; ++j) {
                        auto* term = mul64(x[j], j <= i ? y[i - j] : wrapped[5 + i - j]);
                        cols[i] = b.CreateAdd(cols[i], term);
                    }
                }
                return carry(cols);
            }

            element square(element x) {
                element twice{}, wrapped{}, cols{};
                for (unsigned i = 0; i < 4; ++i) twice[i] = b.CreateShl(x[i], 1);
                for (unsigned i = 3; i < 5; ++i) wrapped[i] = b.CreateMul(x[i], b.getInt64(19));
                for (unsigned i = 0; i < 5; ++i) {
                    for (unsigned j = i; j < 5; ++j) {
                        const auto k = (i + j) % 5;
                        auto* term = mul64(i == j ? x[i] : twice[i], i + j < 5 ? x[j] : wrapped[j]);
                        cols[k] = cols[k] ? b.CreateAdd(cols[k], term) : term;
                    }
                }
                return carry(cols);
            }

            element scale_a24(element x) {
                for (auto& limb : x) limb = mul64(limb, b.getInt64(121665));
                return carry(x);
            }

            // Keep the mask opaque to the optimizer. The final machine
            // instructions are checked along with the rest of this kernel.
            Value* mask(Value* bit) {
                auto* type = FunctionType::get(b.getInt64Ty(), {b.getInt64Ty()}, false);
                auto* reg = InlineAsm::get(type, "", "=r,0", true);
                return b.CreateCall(type, reg, {b.CreateSExt(bit, b.getInt64Ty())});
            }

            void swap(Value* m, element& x, element& y) {
                for (unsigned i = 0; i < 5; ++i) {
                    auto* delta = b.CreateAnd(m, b.CreateXor(x[i], y[i]));
                    x[i] = b.CreateXor(x[i], delta);
                    y[i] = b.CreateXor(y[i], delta);
                }
            }

            variables begin(element initial, BasicBlock* start) {
                variables vars;
                for (unsigned i = 0; i < 5; ++i) {
                    vars[i] = b.CreatePHI(b.getInt64Ty(), 2);
                    vars[i]->addIncoming(initial[i], start);
                }
                return vars;
            }

            static element read(variables vars) {
                return {vars[0], vars[1], vars[2], vars[3], vars[4]};
            }

            void update(variables vars, element x) {
                for (unsigned i = 0; i < 5; ++i) vars[i]->addIncoming(x[i], b.GetInsertBlock());
            }

            BasicBlock* block(const char* name) { return BasicBlock::Create(fn.getContext(), name, &fn); }

            void repeat(Value* condition, BasicBlock* loop) {
                auto* finish = block("done");
                b.CreateCondBr(condition, loop, finish)->setMetadata("jvav.public", MDNode::get(b.getContext(), {}));
                b.SetInsertPoint(finish);
            }

            element squares(element x, unsigned count) {
                auto* start = b.GetInsertBlock();
                auto* loop = block("squares");
                b.CreateBr(loop);
                b.SetInsertPoint(loop);
                auto* n = b.CreatePHI(b.getInt64Ty(), 2);
                n->addIncoming(b.getInt64(count), start);
                auto vars = begin(x, start);
                auto result = square(read(vars));
                update(vars, result);
                auto* next = b.CreateSub(n, b.getInt64(1));
                n->addIncoming(next, loop);
                repeat(b.CreateICmpNE(next, b.getInt64(0)), loop);
                return result;
            }

            // Shared prefix for x^(p-2) and x^((p-5)/8). Each pN
            // denotes x^(2^N-1), as in field25519.invert_reduced.
            std::pair<element, element> powers(element x) {
                auto x2 = square(x);
                auto x9 = mul(square(square(x2)), x);
                auto x11 = mul(x9, x2);
                auto p5 = mul(square(x11), x9);
                auto p10 = mul(squares(p5, 5), p5);
                auto p20 = mul(squares(p10, 10), p10);
                auto p40 = mul(squares(p20, 20), p20);
                auto p50 = mul(squares(p40, 10), p10);
                auto p100 = mul(squares(p50, 50), p50);
                auto p200 = mul(squares(p100, 100), p100);
                auto p250 = mul(squares(p200, 50), p50);
                return {p250, x11};
            }

            element invert(element x) {
                auto [p250, x11] = powers(x);
                return mul(squares(p250, 5), x11);
            }

            element argument(unsigned index) {
                element x;
                for (unsigned i = 0; i < 5; ++i) x[i] = b.CreateExtractValue(fn.getArg(index), i);
                return x;
            }

            // Products have at most a small carry in limb 1. Adding 19
            // overflows 255 bits exactly when a subtraction of p is due.
            element canonical(element x) {
                auto propagate = [&](Value* extra) {
                    element a = x;
                    a[0] = b.CreateAdd(a[0], extra);
                    for (unsigned i = 0; i < 4; ++i) {
                        a[i + 1] = b.CreateAdd(a[i + 1], b.CreateLShr(a[i], 51));
                        a[i] = b.CreateAnd(a[i], radix - 1);
                    }
                    return a;
                };
                auto trial = propagate(b.getInt64(19));
                auto out = propagate(b.CreateMul(b.CreateLShr(trial[4], 51), b.getInt64(19)));
                out[4] = b.CreateAnd(out[4], radix - 1);
                return out;
            }

            struct point { element x, y, z, t; };
            struct affine { element minus, plus, xy; };

            point mixed_add(point p, affine q, const element* twice_z = nullptr) {
                auto a = mul(sub(p.y, p.x), q.minus);
                auto v = mul(add(p.y, p.x), q.plus);
                auto c = mul(p.t, q.xy);
                auto d = twice_z ? mul(p.z, *twice_z) : add(p.z, p.z);
                auto e = sub(v, a), f = sub(d, c), g = add(d, c), h = add(v, a);
                return {mul(e, f), mul(g, h), mul(f, g), mul(e, h)};
            }

            point twice(point p) {
                auto a = square(p.x), v = square(p.y), zz = square(p.z);
                auto e = sub(sub(square(add(p.x, p.y)), a), v);
                auto g = sub(v, a);
                auto f = sub(sub(g, zz), zz);
                auto h = sub(sub(number(0), a), v);
                return {mul(e, f), mul(g, h), mul(f, g), mul(e, h)};
            }

            // Booth recoding of a 4-bit window and its preceding bit.
            // The digit is in [-8, 8]. Always load all eight candidates,
            // including for digit zero, in the same public order.
            affine select(Value* row, Value* window, element* twice_z = nullptr) {
                auto* negative = mask(b.CreateICmpNE(b.CreateAnd(window, 16), b.getInt64(0)));
                auto* digit = b.CreateSub(b.CreateAdd(b.CreateAnd(b.CreateLShr(window, 1), 7),
                                                     b.CreateAnd(window, 1)),
                                          b.CreateLShr(b.CreateAnd(window, 16), 1));
                auto* magnitude = b.CreateSub(b.CreateXor(digit, negative), negative);
                auto* neutral = b.CreateZExt(b.CreateICmpEQ(magnitude, b.getInt64(0)), b.getInt64Ty());
                affine q{number(0), number(0), number(0)};
                q.plus[0] = q.minus[0] = neutral;
                if (twice_z) {
                    *twice_z = number(0);
                    (*twice_z)[0] = b.CreateShl(neutral, 1);
                }
                for (unsigned j = 0; j < 8; ++j) {
                    auto* use = mask(b.CreateICmpEQ(magnitude, b.getInt64(j + 1)));
                    unsigned offset = j * (twice_z ? 20 : 15);
                    for (auto* coordinate : {&q.minus, &q.plus, &q.xy, twice_z}) {
                        if (!coordinate) continue;
                        for (auto& limb : *coordinate) {
                            auto* addr = b.CreateConstGEP1_64(b.getInt64Ty(), row, offset++);
                            auto* word = b.CreateAlignedLoad(b.getInt64Ty(), addr, Align(8), true);
                            limb = b.CreateOr(limb, b.CreateAnd(word, use));
                        }
                    }
                }
                swap(negative, q.minus, q.plus);
                auto negated = sub(number(0), q.xy);
                swap(negative, q.xy, negated);
                return q;
            }

            // Multiplication by 16 uses only X,Y,Z until the final T.
            point shift_four(point q) {
                auto* init = b.GetInsertBlock();
                auto* loop = block("shift");
                b.CreateBr(loop);
                b.SetInsertPoint(loop);
                auto* n = b.CreatePHI(b.getInt64Ty(), 2);
                n->addIncoming(b.getInt64(4), init);
                auto x = begin(q.x, init), y = begin(q.y, init), z = begin(q.z, init);
                q = twice({read(x), read(y), read(z), {}});
                update(x, q.x);
                update(y, q.y);
                update(z, q.z);
                auto* count = b.CreateSub(n, b.getInt64(1));
                n->addIncoming(count, loop);
                repeat(b.CreateICmpNE(count, b.getInt64(0)), loop);
                return q;
            }

            // The verification key is decoded with Z = 1. Form a
            // temporary table of 1P ... 8P using complete additions.
            // The coordinates of the public key are the only inputs.
            Value* multiples(point p) {
                // Twice ed25519.curve_d, as five radix-2^51 limbs.
                constexpr uint64_t d[] = {929955233495203, 466365720129213, 1662059464998953,
                                          2033849074728123, 1442794654840575};
                element d2;
                for (unsigned i = 0; i < 5; ++i) d2[i] = b.getInt64(2 * d[i]);
                affine key{sub(p.y, p.x), add(p.y, p.x), mul(p.t, d2)};
                auto* table = b.CreateAlloca(b.getInt64Ty(), b.getInt64(8 * 20));
                auto* init = b.GetInsertBlock();
                auto* loop = block("multiples");
                b.CreateBr(loop);
                b.SetInsertPoint(loop);
                auto* i = b.CreatePHI(b.getInt64Ty(), 2);
                i->addIncoming(b.getInt64(0), init);
                auto x = begin(p.x, init), y = begin(p.y, init), z = begin(p.z, init), t = begin(p.t, init);
                point q{read(x), read(y), read(z), read(t)};
                auto* row = b.CreateGEP(b.getInt64Ty(), table, b.CreateMul(i, b.getInt64(20)));
                unsigned offset = 0;
                for (auto coordinate : {sub(q.y, q.x), add(q.y, q.x), mul(q.t, d2), add(q.z, q.z)}) {
                    for (auto* word : coordinate)
                        b.CreateAlignedStore(word, b.CreateConstGEP1_64(b.getInt64Ty(), row, offset++), Align(8));
                }
                auto next = mixed_add(q, key);
                update(x, next.x);
                update(y, next.y);
                update(z, next.z);
                update(t, next.t);
                auto* count = b.CreateAdd(i, b.getInt64(1));
                i->addIncoming(count, loop);
                repeat(b.CreateICmpULT(count, b.getInt64(8)), loop);
                return table;
            }

            point scale(Value* scalar, point key) {
                auto* table = multiples(key);
                auto* start = b.GetInsertBlock();
                auto* loop = block("nibbles");
                b.CreateBr(loop);
                b.SetInsertPoint(loop);
                auto* n = b.CreatePHI(b.getInt64Ty(), 2);
                n->addIncoming(b.getInt64(64), start);
                auto x = begin(number(0), start), y = begin(number(1), start), z = begin(number(1), start);
                auto* index = b.CreateSub(n, b.getInt64(1));
                auto* offset = b.CreateLShr(index, 1);
                auto byte = [&](Value* pos) {
                    auto* addr = b.CreateGEP(b.getInt8Ty(), scalar, pos);
                    return b.CreateZExt(b.CreateLoad(b.getInt8Ty(), addr), b.getInt64Ty());
                };
                auto* current = byte(offset);
                // Clamped keys, L and reduced scalars all have bit 255
                // clear. It supplies the zero preceding the first nibble.
                auto* previous = byte(b.CreateAnd(b.CreateSub(offset, b.getInt64(1)), 31));
                auto* low = b.CreateOr(b.CreateShl(current, 1), b.CreateLShr(previous, 7));
                auto* high = b.CreateLShr(current, 3);
                auto* odd = mask(b.CreateICmpNE(b.CreateAnd(index, 1), b.getInt64(0)));
                auto* window = b.CreateXor(low, b.CreateAnd(odd, b.CreateXor(low, high)));
                auto q = shift_four({read(x), read(y), read(z), {}});
                element twice_z;
                auto selected = select(table, window, &twice_z);
                q = mixed_add(q, selected, &twice_z);
                update(x, q.x);
                update(y, q.y);
                update(z, q.z);
                n->addIncoming(index, b.GetInsertBlock());
                repeat(b.CreateICmpNE(index, b.getInt64(0)), loop);
                // is_neutral tests the limbs of X directly.
                return {canonical(q.x), canonical(q.y), canonical(q.z), canonical(q.t)};
            }

            void result(point q) {
                Value* output = PoisonValue::get(fn.getReturnType());
                unsigned index = 0;
                for (auto coordinate : {q.x, q.y, q.z, q.t}) {
                    for (unsigned i = 0; i < 5; ++i) output = b.CreateInsertValue(output, coordinate[i], {index, i});
                    ++index;
                }
                b.CreateRet(output);
            }

            point base(Value* scalar, bool clamp) {
                // Odd nibbles use the same table as even ones after a
                // four-bit shift of their accumulated point.
                static constexpr uint64_t coordinates[] = {
#include "curve25519_table.inc"
                };
                static_assert(std::size(coordinates) == 32 * 8 * 3 * 5);
                auto& module = *fn.getParent();
                auto* table = module.getNamedGlobal("jvav.edwards25519.base");
                if (!table) {
                    auto* data = ConstantDataArray::get(b.getContext(), ArrayRef<uint64_t>(coordinates));
                    table = new GlobalVariable(module, data->getType(), true, GlobalValue::InternalLinkage,
                                               data, "jvav.edwards25519.base");
                    table->setAlignment(Align(16));
                    table->setMetadata("jvav.fixed_base", MDNode::get(b.getContext(), {}));
                }
                point q{number(0), number(1), number(1), number(0)};
                for (bool odd : {true, false}) {
                    auto* start = b.GetInsertBlock();
                    auto* loop = block("window");
                    b.CreateBr(loop);
                    b.SetInsertPoint(loop);
                    auto* i = b.CreatePHI(b.getInt64Ty(), 2);
                    i->addIncoming(b.getInt64(0), start);
                    auto* previous = b.CreatePHI(b.getInt64Ty(), 2);
                    previous->addIncoming(b.getInt64(0), start);
                    auto x = begin(q.x, start), y = begin(q.y, start), z = begin(q.z, start), t = begin(q.t, start);
                    auto* ptr = b.CreateGEP(b.getInt8Ty(), scalar, i);
                    auto* v = b.CreateZExt(b.CreateLoad(b.getInt8Ty(), ptr), b.getInt64Ty());
                    if (clamp) {
                        auto* first = mask(b.CreateICmpEQ(i, b.getInt64(0)));
                        auto* last = mask(b.CreateICmpEQ(i, b.getInt64(31)));
                        v = b.CreateAnd(v, b.CreateNot(b.CreateAnd(first, 7)));
                        v = b.CreateOr(b.CreateAnd(v, b.CreateNot(b.CreateAnd(last, 128))), b.CreateAnd(last, 64));
                    }
                    auto* window = odd ? b.CreateLShr(v, 3) : b.CreateOr(b.CreateShl(v, 1), previous);
                    auto* row = b.CreateGEP(b.getInt64Ty(), table, b.CreateMul(i, b.getInt64(8 * 3 * 5)));
                    auto selected = select(row, window);
                    q = mixed_add({read(x), read(y), read(z), read(t)}, selected);
                    update(x, q.x);
                    update(y, q.y);
                    update(z, q.z);
                    update(t, q.t);
                    previous->addIncoming(b.CreateLShr(v, 7), loop);
                    auto* next = b.CreateAdd(i, b.getInt64(1));
                    i->addIncoming(next, loop);
                    repeat(b.CreateICmpULT(next, b.getInt64(32)), loop);
                    if (odd) q = shift_four(q);
                }
                return q;
            }

            void result(element x) {
                Value* output = PoisonValue::get(fn.getReturnType());
                for (unsigned i = 0; i < 5; ++i) output = b.CreateInsertValue(output, x[i], i);
                b.CreateRet(output);
            }
        };
    }

    void emit_field_product(Builder& b, Function& fn) {
        field f{b, fn};
        auto a = f.argument(0);
        auto product = fn.arg_size() == 1 ? f.square(a) : f.mul(a, f.argument(1));
        f.result(f.canonical(product));
    }

    void emit_field_inverse(Builder& b, Function& fn) {
        field f{b, fn};
        f.result(f.canonical(f.invert(f.argument(0))));
    }

    void emit_ed25519_base(Builder& b, Function& fn) {
        field f{b, fn};
        f.result(f.base(b.CreateExtractValue(fn.getArg(0), 0), false));
    }

    void emit_ed25519_root(Builder& b, Function& fn) {
        field f{b, fn};
        auto x = f.argument(0);
        auto p250 = f.powers(x).first;
        f.result(f.canonical(f.mul(f.square(f.square(p250)), x)));
    }

    void emit_ed25519_scale(Builder& b, Function& fn) {
        field f{b, fn};
        auto* scalar = b.CreateExtractValue(fn.getArg(0), 0);
        auto coordinate = [&](unsigned index) {
            element x;
            for (unsigned i = 0; i < 5; ++i) x[i] = b.CreateExtractValue(fn.getArg(1), {index, i});
            return x;
        };
        f.result(f.scale(scalar, {coordinate(0), coordinate(1), coordinate(2), coordinate(3)}));
    }

    void emit_x25519_base(Builder& b, Function& fn) {
        field f{b, fn};
        // RFC 7748 section 4.1 maps the Edwards base point to u = 9.
        auto p = f.base(b.CreateExtractValue(fn.getArg(0), 0), true);
        f.result(f.mul(f.add(p.z, p.y), f.invert(f.sub(p.z, p.y))));
    }

    void emit_x25519(Builder& b, Function& fn) {
        field f{b, fn};
        auto* scalar = b.CreateExtractValue(fn.getArg(0), 0);
        auto u = f.argument(1);
        auto* start = b.GetInsertBlock();
        auto* loop = f.block("ladder");
        b.CreateBr(loop);
        b.SetInsertPoint(loop);
        auto* t = b.CreatePHI(b.getInt64Ty(), 2);
        t->addIncoming(b.getInt64(254), start);
        auto* previous = b.CreatePHI(b.getInt1Ty(), 2);
        previous->addIncoming(b.getFalse(), start);
        auto X2 = f.begin(f.number(1), start);
        auto Z2 = f.begin(f.number(0), start);
        auto X3 = f.begin(u, start);
        auto Z3 = f.begin(f.number(1), start);
        auto x2 = f.read(X2), z2 = f.read(Z2), x3 = f.read(X3), z3 = f.read(Z3);
        auto* addr = b.CreateGEP(b.getInt8Ty(), scalar, b.CreateLShr(t, 3));
        auto* byte = b.CreateZExt(b.CreateLoad(b.getInt8Ty(), addr), b.getInt64Ty());
        auto* input = b.CreateTrunc(b.CreateLShr(byte, b.CreateAnd(t, 7)), b.getInt1Ty());
        auto* bit = b.CreateOr(b.CreateICmpEQ(t, b.getInt64(254)),
                               b.CreateAnd(input, b.CreateICmpUGE(t, b.getInt64(3))));
        auto* exchange = f.mask(b.CreateXor(previous, bit));
        f.swap(exchange, x2, x3);
        f.swap(exchange, z2, z3);
        previous->addIncoming(bit, loop);

        auto a = f.add(x2, z2);
        auto diff = f.sub(x2, z2);
        auto da = f.mul(f.sub(x3, z3), a);
        auto cb = f.mul(f.add(x3, z3), diff);
        x3 = f.square(f.add(da, cb));
        z3 = f.mul(u, f.square(f.sub(da, cb)));
        auto aa = f.square(a);
        auto bb = f.square(diff);
        auto e = f.sub(aa, bb);
        x2 = f.mul(aa, bb);
        z2 = f.mul(e, f.add(aa, f.scale_a24(e)));
        f.update(X2, x2);
        f.update(Z2, z2);
        f.update(X3, x3);
        f.update(Z3, z3);
        t->addIncoming(b.CreateSub(t, b.getInt64(1)), loop);
        f.repeat(b.CreateICmpNE(t, b.getInt64(0)), loop);
        // The last clamped bit is zero, so the final swap is the identity.
        // The caller's to_bytes performs canonical reduction.
        f.result(f.mul(x2, f.invert(z2)));
    }
}
