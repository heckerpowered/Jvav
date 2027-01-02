#include "crypto.h"

#include <llvm/IR/InlineAsm.h>

#include <algorithm>
#include <array>
#include <cassert>

namespace jvav::kernels {
    namespace {
        using namespace llvm;
        using Builder = IRBuilder<>;

        Value* low(Builder& b, Value* value) { return b.CreateTrunc(value, b.getInt64Ty()); }
        Value* word(Builder& b, Value* x, unsigned i) { return low(b, b.CreateLShr(x, i * 64)); }

        Value* product(Builder& b, Value* x, Value* y) {
            auto* wide = b.getIntNTy(128);
            return b.CreateMul(b.CreateZExt(x, wide), b.CreateZExt(y, wide));
        }

        // Add one row of limb products. Even and odd products have
        // disjoint bits within their group, giving two carry chains.
        Value* add_row(Builder& b, Value* t, Value* a, Value* digit) {
            auto* type = t->getType();
            Value* rows[] = {Constant::getNullValue(type), Constant::getNullValue(type)};
            for (unsigned j = 0; j < a->getType()->getIntegerBitWidth() / 64; ++j) {
                auto* term = b.CreateZExt(product(b, word(b, a, j), digit), type);
                rows[j % 2] = b.CreateOr(rows[j % 2], b.CreateShl(term, j * 64));
            }
            return b.CreateAdd(b.CreateAdd(t, rows[0]), rows[1]);
        }

        APInt nist_modulus(unsigned bits, bool order) {
            // These public values are cross-checked by nist_tables.py.
            if (order) {
                if (bits == 256) return APInt(256, "ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551", 16);
                if (bits == 384) return APInt(384, "ffffffffffffffffffffffffffffffffffffffffffffffffc7634d81f4372ddf581a0db248b0a77aecec196accc52973", 16);
                return APInt(576, "1fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffa51868783bf2f966b7fcc0148f709a5d03bb5c9b8899c47aebb6fb71e91386409", 16);
            }
            if (bits == 256) return APInt(256, "ffffffff00000001000000000000000000000000ffffffffffffffffffffffff", 16);
            if (bits == 384) return APInt(384, "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffeffffffff0000000000000000ffffffff", 16);
            return APInt::getLowBitsSet(576, 521);
        }

        // Montgomery multiplication with radix 2^N in a fixed
        // coordinate field. The post-shift result is always below 2p.
        Value* montgomery(Builder& b, Value* x, Value* y, unsigned bits) {
            auto* type = b.getIntNTy(bits + 128);
            const auto p = nist_modulus(bits, false);
            Value* t = ConstantInt::get(type, 0);
            for (unsigned i = 0; i < bits / 64; ++i) {
                t = add_row(b, t, x, word(b, y, i));
                auto* q = low(b, t);
                if (bits == 256) {
                    // (p + 1) / 2^64 = 2^32 + 0xffffffff00000001 * 2^128.
                    // The cancelled low word of t is exactly q.
                    auto* upper = product(b, q, b.getInt64(0xffffffff00000001ULL));
                    auto* offset = b.CreateOr(b.CreateShl(b.CreateZExt(q, type), 32),
                                              b.CreateShl(b.CreateZExt(upper, type), 128));
                    t = b.CreateAdd(b.CreateLShr(t, 64), offset);
                } else {
                    // p = 2^384 - 2^128 - 2^96 + 2^32 - 1.
                    // q = low(t) * (2^32 + 1) mod 2^64. The low
                    // cancellation contributes q >> 32 plus one carry.
                    auto* digit = q;
                    q = b.CreateAdd(q, b.CreateShl(q, 32));
                    auto* carry = b.CreateZExt(b.CreateICmpULT(q, digit), b.getInt64Ty());
                    auto* extra = b.CreateAdd(b.CreateLShr(q, 32), carry);
                    auto* v = b.CreateZExt(q, type);
                    auto* correction = b.CreateSub(b.CreateAdd(b.CreateShl(v, 64), b.CreateShl(v, 32)),
                                                   b.CreateZExt(extra, type));
                    t = b.CreateSub(b.CreateAdd(b.CreateLShr(t, 64), b.CreateShl(v, 320)), correction);
                }
            }
            auto* diff = b.CreateSub(t, b.getInt(p.zext(bits + 128)));
            auto* mask = b.CreateAShr(diff, bits + 127);
            return b.CreateAdd(b.CreateTrunc(diff, x->getType()), b.CreateAnd(b.CreateTrunc(mask, x->getType()), b.getInt(p)));
        }

        // AArch64 carry chains. Outputs include the scratch registers:
        // early-clobber keeps every operand valid up to its last use.
        struct arm_product {
            Builder& b;
            unsigned outputs;
            bool uses_scratch_memory = false;
            SmallVector<Value*> inputs;
            std::string code;

            static std::string reg(unsigned n) { return "$" + std::to_string(n); }

            std::string input(Value* v) {
                inputs.push_back(v);
                return reg(outputs + inputs.size() - 1);
            }

            void op(const char* instruction, const std::string& dst, const std::string& x, const std::string& y) {
                if (!code.empty()) code += "\n\t";
                code += std::string(instruction) + " " + dst + ", " + x + ", " + y;
            }

            Value* finish(unsigned bits) {
                SmallVector<Type*> args;
                SmallVector<Type*> results(outputs, b.getInt64Ty());
                std::string constraints = "=&r";
                for (unsigned i = 1; i < outputs; ++i) constraints += ",=&r";
                for (auto* v : inputs) {
                    args.push_back(v->getType());
                    constraints += ",r";
                }
                constraints += ",~{cc}";
                if (uses_scratch_memory) constraints += ",~{memory}";
                auto* type = FunctionType::get(StructType::get(b.getContext(), results), args, false);
                auto* kernel = InlineAsm::get(type, code, constraints, false);
                auto* values = b.CreateCall(type, kernel, inputs);
                Value* result = b.getInt(APInt(bits, 0));
                for (unsigned i = 0; i < bits / 64; ++i) {
                    auto* limb = b.CreateZExt(b.CreateExtractValue(values, i), b.getIntNTy(bits));
                    result = b.CreateOr(result, b.CreateShl(limb, 64 * i));
                }
                return result;
            }

            // Sum the strict upper triangle first. Doubling that sum
            // accounts for both off-diagonal terms. The diagonal products
            // have disjoint bit ranges and need just one more carry chain.
            void square(ArrayRef<std::string> a) {
                const unsigned n = a.size();
                const unsigned last = n == 9 ? 16 : 2 * n - 1;
                auto tmp = reg(last + 1);
                op("mul", reg(1), a[0], a[1]);
                for (unsigned j = 1; j < n; ++j) op("umulh", reg(j + 1), a[0], a[j]);
                for (unsigned j = 2; j < n; ++j) {
                    op("mul", tmp, a[0], a[j]);
                    op(j == 2 ? "adds" : "adcs", reg(j), reg(j), tmp);
                }
                op("adc", reg(n), reg(n), "xzr");
                for (unsigned i = 1; i + 1 < n; ++i) {
                    for (unsigned j = i + 1; j < n; ++j) {
                        op("mul", tmp, a[i], a[j]);
                        op(j == i + 1 ? "adds" : "adcs", reg(i + j), reg(i + j), tmp);
                    }
                    op("adc", reg(i + n), "xzr", "xzr");
                    for (unsigned j = i + 1; j < n; ++j) {
                        op("umulh", tmp, a[i], a[j]);
                        const bool first = j == i + 1;
                        const bool final = j == n - 1;
                        op(first ? (final ? "add" : "adds") : (final ? "adc" : "adcs"),
                           reg(i + j + 1), reg(i + j + 1), tmp);
                    }
                }
                for (unsigned i = 1; i <= 2 * n - 2; ++i)
                    op(i == 1 ? "adds" : "adcs", reg(i), reg(i), reg(i));
                // A 521-bit value squared fits in seventeen words.
                if (n != 9) op("adc", reg(last), "xzr", "xzr");
                op("mul", reg(0), a[0], a[0]);
                for (unsigned i = 1; i <= last; ++i) {
                    op(i % 2 ? "umulh" : "mul", tmp, a[i / 2], a[i / 2]);
                    op(i == 1 ? "adds" : i == last ? "adc" : "adcs", reg(i), reg(i), tmp);
                }
            }

            // Schoolbook multiplication for P-256 and P-384. Each row
            // accumulates all low halves, then all high halves. Each
            // carry chain can span several groups of scratch registers.
            void multiply(ArrayRef<std::string> a, ArrayRef<std::string> v) {
                const unsigned n = a.size();
                const unsigned temp = 2 * n;
                const unsigned count = outputs - temp;
                op("mul", reg(0), a[0], v[0]);
                for (unsigned i = 0; i < n; ++i) op("umulh", reg(i + 1), a[i], v[0]);
                for (unsigned i = 0; i < n; ++i) {
                    for (unsigned high = 0; high < 2; ++high) {
                        if (!i && high) continue;
                        const unsigned first = i == 0 ? 1 : 0;
                        for (unsigned start = first; start < n; start += count) {
                            const unsigned end = std::min(n, start + count);
                            for (unsigned j = start; j < end; ++j)
                                op(high ? "umulh" : "mul", reg(temp + j - start), a[j], v[i]);
                            for (unsigned j = start; j < end; ++j) {
                                auto slot = reg(i + j + high);
                                op(j == first ? "adds" : high && j == n - 1 ? "adc" : "adcs",
                                   slot, slot, reg(temp + j - start));
                            }
                        }
                        if (!high) op("adc", reg(i + n), i ? "xzr" : reg(n), "xzr");
                    }
                }
            }

            Value* p384(Value* x, Value* y) {
                std::string a[6], v[6];
                for (unsigned i = 0; i < 6; ++i) a[i] = input(word(b, x, i));
                if (x == y) {
                    square(a);
                } else {
                    for (unsigned i = 0; i < 6; ++i) v[i] = input(word(b, y, i));
                    multiply(a, v);
                }
                // Same radix-2^64 reduction as montgomery(). Rotate the
                // six low words and add the high half only after reduction.
                // q = low(t) * (2^32 + 1) mod 2^64. Compute the three
                // words of q * (2^64 + 2^32) - extra before subtraction.
                auto high = reg(12), mid = reg(13), lo = reg(14);
                for (unsigned i = 0; i < 6; ++i) {
                    auto t = [i](unsigned j) { return reg((i + j) % 6); };
                    op("adds", t(0), t(0), t(0) + ", lsl #32");
                    op("lsr", high, t(0), "#32");
                    op("adc", mid, high, "xzr");
                    op("lsl", lo, t(0), "#32");
                    op("subs", lo, lo, mid);
                    op("sbc", mid, t(0), "xzr");
                    op("adds", mid, mid, high);
                    op("adc", high, "xzr", "xzr");
                    op("subs", t(1), t(1), lo);
                    op("sbcs", t(2), t(2), mid);
                    op("sbcs", t(3), t(3), high);
                    op("sbcs", t(4), t(4), "xzr");
                    op("sbcs", t(5), t(5), "xzr");
                    op("sbc", t(0), t(0), "xzr");
                }
                for (unsigned i = 0; i < 6; ++i)
                    op(i == 0 ? "adds" : "adcs", reg(i), reg(i), reg(i + 6));
                op("adc", high, "xzr", "xzr");
                // Retain the carry until the final subtraction of p.
                op("orr", mid, "xzr", "#0xffffffff");
                op("orr", lo, "xzr", "#0xffffffff00000000");
                op("subs", reg(6), reg(0), mid);
                op("sbcs", reg(7), reg(1), lo);
                op("orr", mid, "xzr", "#0xfffffffffffffffe");
                op("mvn", lo, "xzr", "lsl #0");
                op("sbcs", reg(8), reg(2), mid);
                for (unsigned i = 3; i < 6; ++i) op("sbcs", reg(i + 6), reg(i), lo);
                op("sbcs", "xzr", high, "xzr");
                for (unsigned i = 0; i < 6; ++i) op("csel", reg(i), reg(i + 6), reg(i) + ", hs");
                return finish(384);
            }

            Value* p256(Value* x, Value* y) {
                std::string a[4], v[4];
                for (unsigned i = 0; i < 4; ++i) a[i] = input(word(b, x, i));
                if (x != y) {
                    for (unsigned i = 0; i < 4; ++i) v[i] = input(word(b, y, i));
                }
                auto k = input(b.getInt64(0xffffffff00000001ULL));
                auto middle = input(b.getInt64(0xffffffffULL));
                if (x == y) square(a);
                else multiply(a, v);
                // Reduce just the low half. For q = t mod 2^64,
                // (t + qp)/2^64 = (t >> 64) + (q << 32) + q*k*2^128.
                // Each step maps [0, 2^256) back into the same interval.
                for (unsigned i = 0; i < 4; ++i) {
                    auto t = [i](unsigned j) { return reg((i + j) % 4); };
                    op("lsl", reg(8), t(0), "#32");
                    op("lsr", reg(9), t(0), "#32");
                    op("sub", reg(10), t(0), reg(8));
                    op("umulh", t(0), t(0), k);
                    op("adds", t(1), t(1), reg(8));
                    op("adcs", t(2), t(2), reg(9));
                    op("adcs", t(3), t(3), reg(10));
                    op("adc", t(0), t(0), "xzr");
                }
                for (unsigned i = 0; i < 4; ++i)
                    op(i == 0 ? "adds" : "adcs", reg(i), reg(i), reg(i + 4));
                op("adc", reg(8), "xzr", "xzr");
                // The full Montgomery result is below 2p. Retain its
                // 257th bit until the final subtraction has consumed it.
                op("adds", reg(4), reg(0), "#1");
                op("sbcs", reg(5), reg(1), middle);
                op("sbcs", reg(6), reg(2), "xzr");
                op("sbcs", reg(7), reg(3), k);
                op("sbcs", "xzr", reg(8), "xzr");
                for (unsigned i = 0; i < 4; ++i)
                    op("csel", reg(i), reg(i + 4), reg(i) + ", hs");
                return finish(256);
            }

            Value* square521(Value* x) {
                std::string a[9];
                for (unsigned i = 0; i < 9; ++i) a[i] = input(word(b, x, i));
                square(a);
                op("subs", "xzr", "xzr", "xzr");
                for (unsigned i = 0; i < 8; ++i) {
                    op("extr", reg(17), reg(i + 9), reg(i + 8) + ", #9");
                    op("adcs", reg(i), reg(i), reg(17));
                }
                op("and", reg(8), reg(8), "#511");
                op("lsr", reg(17), reg(16), "#9");
                op("adc", reg(8), reg(8), reg(17));
                return correct521();
            }

            Value* p521(Value* x, Value* y) {
                // Streaming schoolbook product. Once a multiplier limb has
                // been consumed its slot can hold the matching output word.
                uses_scratch_memory = true;
                auto* scratch = b.CreateAlloca(y->getType());
                b.CreateStore(y, scratch);
                std::string a[9];
                for (unsigned j = 0; j < 9; ++j) a[j] = input(word(b, x, j));
                auto buffer = input(scratch);
                auto address = [&](unsigned i) { return "[" + buffer + ", #" + std::to_string(i * 8) + "]"; };
                auto v = reg(10);
                for (unsigned i = 0; i < 9; ++i) {
                    // Rotate the ten-word accumulator by one after each
                    // row. Words 8..16 end up in output registers 0..8.
                    auto t = [i](unsigned j) { return reg((i + j + 2) % 10); };
                    if (i) code += "\n\t";
                    code += "ldr " + v + ", " + address(i);
                    if (!i) {
                        op("mul", t(0), a[0], v);
                        for (unsigned j = 0; j < 9; ++j) op("umulh", t(j + 1), a[j], v);
                        for (unsigned j = 1; j < 9; ++j) {
                            op("mul", reg(11), a[j], v);
                            op(j == 1 ? "adds" : "adcs", t(j), t(j), reg(11));
                        }
                        op("adc", t(9), t(9), "xzr");
                    } else {
                        for (unsigned j = 0; j < 9; ++j) {
                            op("mul", reg(11), a[j], v);
                            op(j == 0 ? "adds" : "adcs", t(j), t(j), reg(11));
                        }
                        op("adc", t(9), "xzr", "xzr");
                        for (unsigned j = 0; j < 9; ++j) {
                            op("umulh", reg(11), a[j], v);
                            op(j == 0 ? "adds" : j == 8 ? "adc" : "adcs", t(j + 1), t(j + 1), reg(11));
                        }
                    }
                    if (i < 8) code += "\n\tstr " + t(0) + ", " + address(i);
                }

                // v = (xy mod 2^521) + floor(xy / 2^521) is below 2p.
                // Start with carry set for v+1. The resulting bit 521
                // decides whether to keep the one or subtract it back.
                op("and", reg(9), reg(0), "#511");
                op("subs", "xzr", "xzr", "xzr");
                for (unsigned i = 0; i < 8; ++i) {
                    code += "\n\tldr " + v + ", " + address(i);
                    op("extr", reg(11), reg(i + 1), reg(i) + ", #9");
                    op("adcs", reg(i), reg(11), v);
                }
                op("lsr", reg(8), reg(8), "#9");
                op("adc", reg(8), reg(8), reg(9));
                return correct521();
            }

            Value* correct521() {
                op("subs", "xzr", reg(8), "#512");
                for (unsigned i = 0; i < 9; ++i)
                    op(i < 8 ? "sbcs" : "sbc", reg(i), reg(i), "xzr");
                op("and", reg(8), reg(8), "#511");
                return finish(576);
            }
        };

        // P-521 uses ordinary residues. With nine 58-bit digits, the
        // highest digit is only 57 bits and 2^522 = 2 mod p. A column
        // contains at most nine terms below 2^117, leaving carry room.
        Value* mersenne(Builder& b, Value* x, Value* y, bool square) {
            auto digit = [&](Value* a, unsigned i) {
                return b.CreateAnd(low(b, b.CreateLShr(a, 58 * i)), (uint64_t{1} << 58) - 1);
            };
            std::array<Value*, 9> cols{};
            for (unsigned i = 0; i < 9; ++i) {
                auto* a = digit(x, i);
                for (unsigned j = square ? i : 0; j < 9; ++j) {
                    unsigned k = (i + j) % 9;
                    unsigned shift = unsigned(i + j >= 9) + unsigned(square && i != j);
                    auto* term = product(b, b.CreateShl(a, shift), digit(y, j));
                    cols[k] = cols[k] ? b.CreateAdd(cols[k], term) : term;
                }
            }
            auto* type = b.getIntNTy(640);
            Value* packed = ConstantInt::get(type, 0);
            for (unsigned i = 0; i < 9; ++i) {
                auto* v = cols[i];
                if (i < 8) {
                    cols[i + 1] = b.CreateAdd(cols[i + 1], b.CreateLShr(v, 58));
                    v = b.CreateAnd(v, (uint64_t{1} << 58) - 1);
                }
                packed = b.CreateOr(packed, b.CreateShl(b.CreateZExt(v, type), 58 * i));
            }
            // Fold the top carry. The result is below 2p. A final
            // carry from adding one tells us whether to subtract p.
            auto* mask = b.getInt(APInt::getLowBitsSet(640, 521));
            auto* folded = b.CreateAdd(b.CreateAnd(packed, mask), b.CreateLShr(packed, 521));
            auto* carry = b.CreateLShr(b.CreateAdd(folded, ConstantInt::get(type, 1)), 521);
            return b.CreateTrunc(b.CreateAnd(b.CreateAdd(folded, carry), mask), x->getType());
        }
    }

    // Match the checked word loops in the embedded library. Use one
    // carry chain instead of extending every pair of digits to i64.
    // The top 32 bits keep the borrow separate from all 544 data bits.
    // These operations use neither multiplication nor data-dependent
    // branches. Both the IR and the machine checks still apply.
    void lower_nist_carry(llvm::Function& fn, llvm::StringRef operation) {
        if (!fn.hasLocalLinkage() || fn.isDeclaration() || fn.isVarArg() || fn.getSubprogram() ||
            !fn.hasFnAttribute("jvav.constant_time") || !fn.hasFnAttribute(Attribute::OptimizeNone) ||
            !fn.hasFnAttribute(Attribute::NoInline) || fn.arg_size() != (operation == "reduce_once" ? 2 : 3) ||
            !llvm::all_of(fn.args(), [](const Argument& arg) { return arg.getType()->isPointerTy(); })) return;
        auto* result = dyn_cast<StructType>(fn.getReturnType());
        if (!result || result->getNumElements() != 1 ||
            result->getElementType(0) != ArrayType::get(Type::getInt32Ty(fn.getContext()), 17)) return;
        auto linkage = fn.getLinkage();
        fn.deleteBody();
        fn.setLinkage(linkage);
        Builder b(BasicBlock::Create(fn.getContext(), "entry", &fn));
        auto* wide = b.getIntNTy(576);
        auto read = [&](unsigned i) {
            // Keep the reference ABI. Promoting a single i544 load
            // would pass each input as nine separate stack arguments.
            Value* digits = ConstantInt::get(wide, 0);
            for (unsigned j = 0; j < 9; ++j) {
                auto* address = b.CreateConstGEP1_64(b.getInt64Ty(), fn.getArg(i), j);
                auto* part = b.CreateAlignedLoad(j == 8 ? b.getInt32Ty() : b.getInt64Ty(), address, Align(4));
                digits = b.CreateOr(digits, b.CreateShl(b.CreateZExt(part, wide), 64 * j));
            }
            return digits;
        };
        auto* n = read(fn.arg_size() - 1);
        auto* a = read(0);
        Value* v;
        if (operation == "subtract") v = b.CreateSub(a, read(1));
        else v = b.CreateSub(operation == "add" ? b.CreateAdd(a, read(1)) : a, n);
        // The input to reduce_once is below 2*n. Add n exactly when
        // subtraction borrowed, then return the original word layout.
        auto* corrected = b.CreateAdd(v, b.CreateAnd(b.CreateAShr(v, 575), n));
        Value* out = PoisonValue::get(result);
        for (unsigned i = 0; i < 17; ++i)
            out = b.CreateInsertValue(out, b.CreateTrunc(b.CreateLShr(corrected, 32 * i), b.getInt32Ty()), {0, i});
        b.CreateRet(out);
    }

    namespace {
        APInt sm2_modulus(bool order) {
            if (order) return APInt(256, "fffffffeffffffffffffffffffffffff7203df6b21c6052b53bbf40939d54123", 16);
            return APInt(256, "fffffffeffffffffffffffffffffffffffffffff00000000ffffffffffffffff", 16);
        }

        // Field elements use the same radix and little-endian word layout
        // as the portable code. P-521 occupies 544 bits of its 576-bit slot.
        struct curve_field {
            Builder& b;
            const unsigned bits;
            const unsigned radix;
            IntegerType* const type;
            const unsigned storage_bits;
            const bool nist_prime;
            const APInt modulus;
            uint64_t factor = 1;

            curve_field(Builder& b, prime_curve curve, bool order = false)
              : b(b), bits(curve == prime_curve::p521 ? 576 : curve == prime_curve::p384 ? 384 : 256),
                radix(bits == 576 ? 544 : bits), type(b.getIntNTy(bits)),
                storage_bits(curve == prime_curve::sm2 ? 256 : 544),
                nist_prime(!order && curve != prime_curve::sm2),
                modulus(curve == prime_curve::sm2 ? sm2_modulus(order) : nist_modulus(bits, order)) {
                // Double the precision of -1/n from one to 64 bits.
                for (unsigned i = 0; i < 6; ++i) factor *= 2 + factor * modulus.getRawData()[0];
            }

            void store(Value* base, Value* value, unsigned offset = 0) const {
                auto* address = b.CreateConstGEP1_64(b.getInt8Ty(), base, offset);
                b.CreateAlignedStore(b.CreateZExtOrTrunc(value, b.getIntNTy(storage_bits)), address, Align(4));
            }

            Value* load(Value* base, unsigned offset = 0) const {
                auto* address = b.CreateConstGEP1_64(b.getInt8Ty(), base, offset);
                return b.CreateZExtOrTrunc(b.CreateAlignedLoad(b.getIntNTy(radix), address, Align(4)), type);
            }

            using Point = std::array<Value*, 3>;

            Value* adjust(Value* delta) const {
                auto* negative = b.CreateAShr(delta, bits + 63);
                auto* correction = b.CreateAnd(negative, b.getInt(modulus.zext(bits + 64)));
                return b.CreateTrunc(b.CreateAdd(delta, correction), type);
            }

            Value* add(Value* x, Value* y) const {
                auto* wide = b.getIntNTy(bits + 64);
                auto* sum = b.CreateAdd(b.CreateZExt(x, wide), b.CreateZExt(y, wide));
                return adjust(b.CreateSub(sum, b.getInt(modulus.zext(bits + 64))));
            }

            Value* subtract(Value* x, Value* y) const {
                auto* wide = b.getIntNTy(bits + 64);
                return adjust(b.CreateSub(b.CreateZExt(x, wide), b.CreateZExt(y, wide)));
            }

            Value* triple(Value* x) const {
                if (bits != 256 || !nist_prime) return add(x, add(x, x));
                auto* wide = b.getIntNTy(320);
                auto* m = b.getInt(modulus.zext(320));
                auto* v = b.CreateZExt(x, wide);
                auto* delta = b.CreateSub(b.CreateAdd(v, b.CreateShl(v, 1)), m);
                // Correct 3x - 2p for each of the two subtractions that
                // underflowed. Both masks depend on the original 3x.
                auto* twice = b.CreateSub(delta, m);
                auto* restore = b.CreateAdd(twice, b.CreateAnd(b.CreateAShr(twice, 319), m));
                return b.CreateTrunc(b.CreateAdd(restore, b.CreateAnd(b.CreateAShr(delta, 319), m)), type);
            }

            // Use the same complete formulas as the portable code. The
            // final coordinate conversion is shared by all operand forms.
            struct terms {
                Value *xx, *yy, *zz, *xy, *yz, *xz;
            };

            // The fixed-base comb supplies finite affine points with z = 1.
            // Variable-base windows also contain the identity, so use the
            // general complete formula there, including for the zero digit.
            terms products(const Point& p, const Point& q, bool affine = false) const {
                auto* xx = product_mod(p[0], q[0]);
                auto* yy = product_mod(p[1], q[1]);
                auto* zz = affine ? p[2] : product_mod(p[2], q[2]);
                auto cross = [&](unsigned i, unsigned j, Value* ii, Value* jj) {
                    auto* sum = product_mod(add(p[i], p[j]), add(q[i], q[j]));
                    return subtract(sum, add(ii, jj));
                };
                auto* xy = cross(0, 1, xx, yy);
                auto* yz = affine ? add(p[1], product_mod(p[2], q[1])) : cross(1, 2, yy, zz);
                auto* xz = affine ? add(p[0], product_mod(p[2], q[0])) : cross(0, 2, xx, zz);
                return {xx, yy, zz, xy, yz, xz};
            }

            terms doubled(const Point& p) const {
                auto* twice_x = add(p[0], p[0]);
                return {product_mod(p[0], p[0]), product_mod(p[1], p[1]), product_mod(p[2], p[2]),
                        product_mod(twice_x, p[1]), product_mod(add(p[1], p[1]), p[2]), product_mod(twice_x, p[2])};
            }

            Point plus(const Point& p, const Point& q, Value* coefficient) const {
                return point_sum(products(p, q), coefficient);
            }

            Point point_sum(const terms& operands, Value* coefficient) const {
                auto [xx, yy, zz, xy, yz, xz] = operands;
                auto* c = triple(subtract(xz, product_mod(coefficient, zz)));
                auto* sum = add(yy, c);
                auto* diff = subtract(yy, c);
                auto* d = triple(subtract(subtract(product_mod(coefficient, xz), triple(zz)), xx));
                auto* e = triple(subtract(xx, zz));
                return {subtract(product_mod(xy, sum), product_mod(yz, d)),
                        add(product_mod(sum, diff), product_mod(d, e)),
                        add(product_mod(yz, diff), product_mod(xy, e))};
            }

            // Keep masks as integer operations through code generation.
            Value* mask(Value* bit) const {
                auto* word = b.getInt64Ty();
                auto* tie = InlineAsm::get(FunctionType::get(word, {word}, false), "", "=r,0", false);
                auto* value = b.CreateCall(tie, {b.CreateSExt(bit, word)});
                return b.CreateSExt(value, type);
            }

            Value* choose(Value* mask, Value* yes, Value* no) const {
                return b.CreateXor(no, b.CreateAnd(b.CreateXor(yes, no), mask));
            }

            Value* unit() const {
                return b.getInt(APInt::getOneBitSet(bits + 64, radix).urem(modulus.zext(bits + 64)).trunc(bits));
            }

            // Form the full P-256 product before reduction so the two
            // halves are independent and a square needs only ten products.
            Value* p256_product(Value* x, Value* y) const {
                auto* full = b.getIntNTy(512);
                auto* wide = b.getIntNTy(320);
                auto term = [&](unsigned i, unsigned j) {
                    auto* v = product(b, word(b, x, i), word(b, y, j));
                    return b.CreateShl(b.CreateZExt(v, full), 64 * (i + j));
                };
                Value* value = ConstantInt::get(full, 0);
                if (x == y) {
                    // Each group only contains products whose words are disjoint.
                    auto* odd = b.CreateOr(b.CreateOr(term(0, 1), term(0, 3)), term(2, 3));
                    auto* even = b.CreateOr(term(0, 2), term(1, 3));
                    auto* cross = b.CreateAdd(b.CreateAdd(odd, even), term(1, 2));
                    auto* diagonal = b.CreateOr(b.CreateOr(term(0, 0), term(1, 1)), b.CreateOr(term(2, 2), term(3, 3)));
                    value = b.CreateAdd(diagonal, b.CreateShl(cross, 1));
                } else {
                    for (unsigned i = 0; i < 4; ++i) {
                        auto* a = b.CreateOr(term(i, 0), term(i, 2));
                        auto* c = b.CreateOr(term(i, 1), term(i, 3));
                        value = b.CreateAdd(value, b.CreateAdd(a, c));
                    }
                }
                auto* high = b.CreateZExt(b.CreateTrunc(b.CreateLShr(value, 256), type), wide);
                auto* t = b.CreateTrunc(value, type);
                for (unsigned i = 0; i < 4; ++i) {
                    auto* q = low(b, t);
                    // As in arm_product::p256, reduce only the low half.
                    // Each step maps [0, 2^256) back into that interval.
                    auto* upper = product(b, q, b.getInt64(0xffffffff00000001ULL));
                    auto* offset = b.CreateOr(b.CreateShl(b.CreateZExt(q, type), 32), b.CreateShl(b.CreateZExt(upper, type), 128));
                    t = b.CreateAdd(b.CreateLShr(t, 64), offset);
                }
                // The combined result is below 2p. Keep the carry word.
                auto* sum = b.CreateAdd(high, b.CreateZExt(t, wide));
                return adjust(b.CreateSub(sum, b.getInt(modulus.zext(320))));
            }

            Value* product_mod(Value* x, Value* y) const {
                if (nist_prime) {
                    if (bits == 256) return p256_product(x, y);
                    if (bits != 576) return montgomery(b, x, y, bits);
                    // R = 2^544 = 2^23 mod (2^521-1). Divide by R
                    // with a rotation within the 521 significant bits.
                    auto* t = mersenne(b, x, y, x == y);
                    auto* wrap = b.CreateShl(b.CreateAnd(t, 0x7fffff), 521 - 23);
                    return b.CreateOr(b.CreateLShr(t, 23), wrap);
                }
                auto* wide = b.getIntNTy(bits + 128);
                Value* t = ConstantInt::get(wide, 0);
                auto* n = b.getInt(modulus);
                for (unsigned i = 0; i < bits / 64; ++i) {
                    t = add_row(b, t, x, word(b, y, i));
                    auto* q = b.CreateMul(low(b, t), b.getInt64(factor));
                    const bool half = i == radix / 64;
                    if (half) q = b.CreateAnd(q, 0xffffffffu);
                    t = b.CreateLShr(add_row(b, t, n, q), half ? 32 : 64);
                }
                auto* m = b.CreateZExt(n, wide);
                auto* diff = b.CreateSub(t, m);
                return b.CreateTrunc(b.CreateAdd(diff, b.CreateAnd(b.CreateAShr(diff, bits + 127), m)), type);
            }
        };
    }

    // Verification combines public points. Keep the same complete
    // addition as scale_point and switch DIT once per addition.
    void emit_sm2_add(Builder& b, Function& fn) {
        curve_field field(b, prime_curve::sm2);
        curve_field::Point p{}, q{};
        for (unsigned i = 0; i < 3; ++i) {
            p[i] = field.load(fn.getArg(1), 32 * i);
            q[i] = field.load(fn.getArg(2), 32 * i);
        }
        const auto sum = field.plus(p, q, field.load(fn.getArg(4)));
        for (unsigned i = 0; i < 3; ++i) field.store(fn.getArg(0), sum[i], 32 * i);
        b.CreateRetVoid();
    }

    // Enter DIT once per scalar multiplication. All public loop bounds
    // come from the curve template. Use the same table as portable Jvav.
    void emit_curve_scale(Builder& b, Function& fn, prime_curve curve, unsigned rows) {
        using Point = curve_field::Point;
        const bool comb = rows != 0;
        const auto layout = fixed_base_layout(curve);
        const unsigned teeth = layout.teeth;
        const unsigned entries = layout.entries();
        curve_field field(b, curve);
        const unsigned digits = field.radix / 32;
        const unsigned slot = field.storage_bits / 8;
        auto* zero = ConstantInt::get(field.type, 0);
        auto* one = field.unit();
        auto* coefficient = field.load(fn.getArg(3));
        auto* data = fn.getArg(4);
        auto* scalar = field.load(fn.getArg(1));
        const unsigned count = comb ? rows : field.radix / 4;
        auto* shift_type = b.getIntNTy(field.bits + 64);
        Point point{};
        if (comb) {
            curve_field order(b, curve, true);
            scalar = order.add(scalar, order.load(data));
        } else {
            for (unsigned j = 0; j < 3; ++j) point[j] = field.load(data, j * slot);
        }
        auto* initial = b.CreateZExt(scalar, shift_type);
        auto block = [&](const char* label) { return BasicBlock::Create(fn.getContext(), label, &fn); };
        auto branch = [&](Value* condition, BasicBlock* yes, BasicBlock* no) {
            b.CreateCondBr(condition, yes, no)->setMetadata("jvav.public", MDNode::get(b.getContext(), {}));
        };
        auto loop_phi = [&](Value* value, BasicBlock* from) {
            auto* phi = b.CreatePHI(value->getType(), 2);
            phi->addIncoming(value, from);
            return phi;
        };
        auto* entry = b.GetInsertBlock();
        auto* outer = block("row");
        auto* inner = block("group");
        auto* other = block("operand");
        auto* apply = block("add");
        auto* advance = block("advance");
        auto* done = block("done");
        // For a supplied point, cache all 16 multiples, including the
        // identity. The fixed base uses the public affine table instead.
        Value* multiples = nullptr;
        auto address = [&](Value* i, unsigned j) {
            return b.CreateGEP(field.type, multiples, b.CreateAdd(i, b.getInt64(16 * j)));
        };
        if (!comb) {
            multiples = b.CreateAlloca(field.type, b.getInt32(48));
            for (unsigned j = 0; j < 3; ++j) {
                b.CreateStore(j == 1 ? one : zero, address(b.getInt64(0), j));
                b.CreateStore(point[j], address(b.getInt64(1), j));
            }
            auto* prepare = block("multiples");
            b.CreateBr(prepare);
            b.SetInsertPoint(prepare);
            auto* index = loop_phi(b.getInt64(2), entry);
            Point prior{};
            for (unsigned j = 0; j < 3; ++j) prior[j] = loop_phi(point[j], entry);
            Point next = field.plus(prior, point, coefficient);
            for (unsigned j = 0; j < 3; ++j) {
                b.CreateStore(next[j], address(index, j));
                cast<PHINode>(prior[j])->addIncoming(next[j], prepare);
            }
            auto* step = b.CreateAdd(index, b.getInt64(1));
            index->addIncoming(step, prepare);
            branch(b.CreateICmpNE(step, b.getInt64(16)), prepare, outer);
            entry = prepare;
        } else {
            b.CreateBr(outer);
        }
        b.SetInsertPoint(outer);
        auto* remaining = loop_phi(b.getInt64(count), entry);
        auto* shifted = loop_phi(initial, entry);
        Point row_point = {loop_phi(zero, entry), loop_phi(one, entry), loop_phi(zero, entry)};
        Value* row = b.getInt64(0);
        if (comb) {
            for (unsigned j = 0; j < layout.groups * teeth; ++j) {
                auto* bit = b.CreateAnd(low(b, b.CreateLShr(shifted, (j + 1) * rows - 1)), 1);
                row = b.CreateOr(row, b.CreateShl(bit, j + teeth));
            }
        } else {
            row = b.CreateAnd(low(b, b.CreateLShr(shifted, field.radix - 4)), 15);
        }
        auto* step = b.CreateSub(remaining, b.getInt64(1));
        auto* next_bits = b.CreateShl(shifted, comb ? 1 : 4);
        b.CreateBr(inner);
        b.SetInsertPoint(inner);
        auto* group = loop_phi(b.getInt64(0), outer);
        auto* codes = loop_phi(row, outer);
        Point p{};
        for (unsigned j = 0; j < 3; ++j) p[j] = loop_phi(row_point[j], outer);
        // A comb doubles once per row and adds one point per group.
        // Variable-base windows double four times and add once.
        auto* doubling = b.CreateICmpULT(group, b.getInt64(comb ? 1 : 4));
        auto* twice = block("double");
        branch(doubling, twice, other);
        b.SetInsertPoint(twice);
        auto doubled = field.doubled(p);
        b.CreateBr(apply);

        b.SetInsertPoint(other);
        if (comb) {
            // Read every point in order. Only the mask depends on
            // the digit. The first field slot holds the recoding offset.
            auto* negative = b.CreateICmpEQ(b.CreateAnd(codes, entries), b.getInt64(0));
            auto* sign = field.mask(negative);
            auto* digit = b.CreateAnd(b.CreateXor(codes, low(b, sign)), entries - 1);
            auto* start = b.CreateShl(b.CreateSub(group, b.getInt64(1)), teeth - 1);
            auto* scan = block("scan");
            auto* finish = block("signed");
            b.CreateBr(scan);
            b.SetInsertPoint(scan);
            auto* i = loop_phi(b.getInt64(0), other);
            auto* x = loop_phi(zero, other);
            auto* y = loop_phi(zero, other);
            auto* offset = b.CreateMul(b.CreateAdd(start, i), b.getInt64(8 * digits));
            auto* base = b.CreateGEP(b.getInt8Ty(), data, offset);
            const unsigned batch = curve == prime_curve::p256 ? 4 : 1;
            Value* u = x;
            Value* v = y;
            for (unsigned k = 0; k < batch; ++k) {
                auto* active = field.mask(b.CreateICmpEQ(b.CreateAdd(i, b.getInt64(k)), digit));
                u = b.CreateOr(u, b.CreateAnd(field.load(base, slot + 8 * digits * k), active));
                v = b.CreateOr(v, b.CreateAnd(field.load(base, slot + 8 * digits * k + 4 * digits), active));
            }
            auto* next = b.CreateAdd(i, b.getInt64(batch));
            i->addIncoming(next, scan);
            x->addIncoming(u, scan);
            y->addIncoming(v, scan);
            branch(b.CreateICmpNE(next, b.getInt64(entries)), scan, finish);
            b.SetInsertPoint(finish);
            point = {u, field.choose(sign, field.subtract(zero, v), v), one};
        } else {
            auto* scan = block("window");
            auto* finish = block("selected");
            b.CreateBr(scan);
            b.SetInsertPoint(scan);
            auto* i = loop_phi(b.getInt64(0), other);
            Point selected{};
            for (unsigned j = 0; j < 3; ++j) selected[j] = loop_phi(zero, other);
            auto* active = field.mask(b.CreateICmpEQ(i, codes));
            for (unsigned j = 0; j < 3; ++j) {
                auto* coordinate = b.CreateLoad(field.type, address(i, j));
                point[j] = b.CreateOr(selected[j], b.CreateAnd(coordinate, active));
                cast<PHINode>(selected[j])->addIncoming(point[j], scan);
            }
            auto* next = b.CreateAdd(i, b.getInt64(1));
            i->addIncoming(next, scan);
            branch(b.CreateICmpNE(next, b.getInt64(16)), scan, finish);
            b.SetInsertPoint(finish);
        }
        auto* operand = b.GetInsertBlock();
        auto added = field.products(p, point, comb);
        b.CreateBr(apply);
        b.SetInsertPoint(apply);
        auto merge = [&](Value* x, Value* y) {
            auto* phi = loop_phi(x, twice);
            phi->addIncoming(y, operand);
            return phi;
        };
        Point sum = field.point_sum({merge(doubled.xx, added.xx), merge(doubled.yy, added.yy), merge(doubled.zz, added.zz),
                                     merge(doubled.xy, added.xy), merge(doubled.yz, added.yz), merge(doubled.xz, added.xz)}, coefficient);
        for (unsigned j = 0; j < 3; ++j) {
            cast<PHINode>(p[j])->addIncoming(sum[j], apply);
            cast<PHINode>(row_point[j])->addIncoming(sum[j], advance);
        }
        auto* next_group = b.CreateAdd(group, b.getInt64(1));
        group->addIncoming(next_group, apply);
        codes->addIncoming(comb ? b.CreateLShr(codes, teeth) : row, apply);
        remaining->addIncoming(step, advance);
        shifted->addIncoming(next_bits, advance);
        branch(b.CreateICmpNE(next_group, b.getInt64(comb ? layout.groups + 1 : 5)), inner, advance);
        b.SetInsertPoint(advance);
        branch(b.CreateICmpNE(step, b.getInt64(0)), outer, done);
        b.SetInsertPoint(done);
        for (unsigned j = 0; j < 3; ++j) field.store(fn.getArg(0), sum[j], j * slot);
        if (!comb) {
            auto* clear = block("clear");
            auto* exit = block("exit");
            b.CreateBr(clear);
            b.SetInsertPoint(clear);
            auto* index = loop_phi(b.getInt64(0), done);
            b.CreateStore(zero, address(index, 0), true);
            auto* next = b.CreateAdd(index, b.getInt64(1));
            index->addIncoming(next, clear);
            branch(b.CreateICmpNE(next, b.getInt64(48)), clear, exit);
            b.SetInsertPoint(exit);
        }
        b.CreateRetVoid();
    }

    void emit_curve_inverse(Builder& b, Function& fn, prime_curve curve, bool order) {
        curve_field field(b, curve, order);
        auto* base = field.load(fn.getArg(1));
        if (curve == prime_curve::p256 && !order) {
            // Mirror inverse_coordinate_portable for the sparse public
            // exponent p - 2. vK = base^(2^K - 1) in Montgomery form.
            auto append = [&](Value* start, unsigned count, Value* suffix) {
                auto* before = b.GetInsertBlock();
                auto* loop = BasicBlock::Create(fn.getContext(), "square", &fn);
                auto* end = BasicBlock::Create(fn.getContext(), "append", &fn);
                b.CreateBr(loop);
                b.SetInsertPoint(loop);
                auto* remaining = b.CreatePHI(b.getInt64Ty(), 2);
                auto* current = b.CreatePHI(field.type, 2);
                remaining->addIncoming(b.getInt64(count), before);
                current->addIncoming(start, before);
                auto* next = field.product_mod(current, current);
                auto* step = b.CreateSub(remaining, b.getInt64(1));
                remaining->addIncoming(step, loop);
                current->addIncoming(next, loop);
                b.CreateCondBr(b.CreateICmpNE(step, b.getInt64(0)), loop, end)->setMetadata("jvav.public", MDNode::get(b.getContext(), {}));
                b.SetInsertPoint(end);
                return field.product_mod(next, suffix);
            };
            auto* v2 = append(base, 1, base);
            auto* v3 = append(v2, 1, base);
            auto* v6 = append(v3, 3, v3);
            auto* v12 = append(v6, 6, v6);
            auto* v24 = append(v12, 12, v12);
            auto* v30 = append(v24, 6, v6);
            auto* v32 = append(v30, 2, v2);
            auto* a = append(v32, 32, base);
            auto* c = append(a, 128, v32);
            auto* d = append(c, 32, v32);
            auto* e = append(d, 30, v30);
            field.store(fn.getArg(0), append(e, 2, base));
            b.CreateRetVoid();
            return;
        }
        auto* table = b.CreateAlloca(field.type, b.getInt32(16));
        auto index = [&](Value* i) { return b.CreateGEP(field.type, table, i); };
        b.CreateStore(field.unit(), index(b.getInt64(0)));
        b.CreateStore(base, index(b.getInt64(1)));
        auto* entry = b.GetInsertBlock();
        auto* precompute = BasicBlock::Create(fn.getContext(), "powers", &fn);
        auto* loop = BasicBlock::Create(fn.getContext(), "window", &fn);
        auto* clear = BasicBlock::Create(fn.getContext(), "clear", &fn);
        auto* done = BasicBlock::Create(fn.getContext(), "done", &fn);
        auto branch = [&](Value* condition, BasicBlock* again, BasicBlock* next) {
            b.CreateCondBr(condition, again, next)->setMetadata("jvav.public", MDNode::get(b.getContext(), {}));
        };
        b.CreateBr(precompute);
        b.SetInsertPoint(precompute);
        auto* i = b.CreatePHI(b.getInt64Ty(), 2);
        auto* power = b.CreatePHI(field.type, 2);
        i->addIncoming(b.getInt64(2), entry);
        power->addIncoming(base, entry);
        auto* next = field.product_mod(power, base);
        b.CreateStore(next, index(i));
        auto* step = b.CreateAdd(i, b.getInt64(1));
        i->addIncoming(step, precompute);
        power->addIncoming(next, precompute);
        branch(b.CreateICmpULT(step, b.getInt64(16)), precompute, loop);

        // Only the known prime minus two selects a table entry. The IR
        // checker independently traces the index to this literal exponent.
        b.SetInsertPoint(loop);
        const unsigned top = field.bits == 576 ? 524 : field.bits;
        auto* remaining = b.CreatePHI(b.getInt64Ty(), 2);
        auto* exponent = b.CreatePHI(field.type, 2);
        auto* current = b.CreatePHI(field.type, 2);
        // The high digit of these public exponents is either 1 or 15.
        // These powers already exist when the table is complete.
        const auto literal = field.modulus - 2;
        const auto first = literal.extractBitsAsZExtValue(4, top - 4);
        assert(first == 1 || first == 15);
        remaining->addIncoming(b.getInt64(top / 4 - 1), precompute);
        exponent->addIncoming(b.getInt(literal.shl(4)), precompute);
        current->addIncoming(first == 1 ? base : next, precompute);
        auto* digit = b.CreateAnd(low(b, b.CreateLShr(exponent, top - 4)), 15);
        Value* v = current;
        for (unsigned j = 0; j < 4; ++j) v = field.product_mod(v, v);
        auto* multiply = BasicBlock::Create(fn.getContext(), "multiply", &fn);
        auto* advance = BasicBlock::Create(fn.getContext(), "advance", &fn);
        // A zero digit of the public exponent contributes the identity.
        branch(b.CreateICmpNE(digit, b.getInt64(0)), multiply, advance);
        b.SetInsertPoint(multiply);
        auto* term = field.product_mod(v, b.CreateLoad(field.type, index(digit)));
        b.CreateBr(advance);
        b.SetInsertPoint(advance);
        auto* result = b.CreatePHI(field.type, 2);
        result->addIncoming(v, loop);
        result->addIncoming(term, multiply);
        auto* count = b.CreateSub(remaining, b.getInt64(1));
        remaining->addIncoming(count, advance);
        exponent->addIncoming(b.CreateShl(exponent, 4), advance);
        current->addIncoming(result, advance);
        branch(b.CreateICmpNE(count, b.getInt64(0)), loop, clear);

        b.SetInsertPoint(clear);
        auto* slot = b.CreatePHI(b.getInt64Ty(), 2);
        slot->addIncoming(b.getInt64(0), advance);
        b.CreateStore(Constant::getNullValue(field.type), index(slot), true);
        auto* after = b.CreateAdd(slot, b.getInt64(1));
        slot->addIncoming(after, clear);
        branch(b.CreateICmpULT(after, b.getInt64(16)), clear, done);
        b.SetInsertPoint(done);
        field.store(fn.getArg(0), result);
        b.CreateRetVoid();
    }

    void emit_curve_words(Builder& b, Function& fn, prime_curve curve, bool order) {
        curve_field field(b, curve, order);
        auto* result = field.product_mod(field.load(fn.getArg(1)), field.load(fn.getArg(2)));
        field.store(fn.getArg(0), result);
        b.CreateRetVoid();
    }

    void emit_nist_product(llvm::IRBuilder<>& b, llvm::Function& fn, bool arm) {
        const bool square = fn.arg_size() == 1;
        const auto bits = fn.getReturnType()->getIntegerBitWidth();
        auto* x = fn.getArg(0);
        auto* y = square ? x : fn.getArg(1);
        if (bits == 256 && arm) {
            fn.removeFnAttr(Attribute::NoInline);
            fn.addFnAttr(Attribute::AlwaysInline);
            b.CreateRet(arm_product{b, 12}.p256(x, y));
            return;
        }
        if (bits == 384 && arm) {
            b.CreateRet(arm_product{b, 15}.p384(x, y));
            return;
        }
        if (bits == 576 && arm) {
            b.CreateRet(square ? arm_product{b, 18}.square521(x) : arm_product{b, 12}.p521(x, y));
            return;
        }
        if (bits == 576) fn.addFnAttr(Attribute::OptimizeNone);
        b.CreateRet(bits == 576 ? mersenne(b, x, y, square) : montgomery(b, x, y, bits));
    }
}
