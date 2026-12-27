#include "crypto.h"

#include <llvm/IR/InlineAsm.h>

#include <algorithm>
#include <array>

namespace mamba::codegen {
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

        // Montgomery multiplication with radix 2^N for the public
        // verification field. The post-shift result is always below 2p.
        Value* montgomery(Builder& b, Value* x, Value* y, unsigned bits) {
            auto* type = b.getIntNTy(bits + 128);
            const APInt p(bits, bits == 256 ?
                "ffffffff00000001000000000000000000000000ffffffffffffffffffffffff" :
                "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffeffffffff0000000000000000ffffffff", 16);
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

    // Same radix 2^544 as nist.field_product_words. Process the first
    // sixteen 32-bit words in pairs and finish with the remaining word.
    // The fixed 8-row loop is the only branch. Alignment of ec_integer is 4.
    void emit_nist_words(llvm::IRBuilder<>& b, llvm::Function& fn, unsigned words) {
        // Each column holds two words, except the final carry column.
        const auto last = words / 2;
        using limbs = std::array<Value*, 9>;
        auto* word = b.getInt32Ty();
        auto* wide = b.getInt64Ty();
        auto* pair = b.getIntNTy(128);
        auto load = [&](unsigned arg, unsigned i) -> Value* {
            auto* address = b.CreateConstGEP1_64(wide, fn.getArg(arg), i);
            if (i == last) return b.CreateZExt(b.CreateAlignedLoad(word, address, Align(4)), wide);
            return b.CreateAlignedLoad(wide, address, Align(4));
        };
        // The high limb of each operand contains at most nine bits. Keep
        // the extra carry there until both multiply-adds have finished.
        auto accumulate = [&](limbs& t, unsigned arg, Value* digit) {
            Value* carry = ConstantInt::get(pair, 0);
            for (unsigned i = 0; i <= last; ++i) {
                auto* term = product(b, load(arg, i), digit);
                auto* v = b.CreateAdd(b.CreateAdd(term, b.CreateZExtOrTrunc(t[i], pair)), carry);
                t[i] = i == last ? v : low(b, v);
                carry = b.CreateLShr(v, 64);
            }
        };
        // All three primes p end in 0xffffffff. Since (p + 1)^2 is a
        // multiple of 2^64, the low word of p + 2 equals -1/p modulo 2^64.
        auto* factor = b.CreateAdd(load(3, 0), b.getInt64(2));
        auto* entry = b.GetInsertBlock();
        auto* loop = BasicBlock::Create(b.getContext(), "row", &fn);
        auto* done = BasicBlock::Create(b.getContext(), "last", &fn);
        b.CreateBr(loop);
        b.SetInsertPoint(loop);
        auto* index = b.CreatePHI(wide, 2);
        index->addIncoming(b.getInt64(0), entry);
        std::array<PHINode*, 9> state;
        limbs t;
        for (unsigned i = 0; i <= last; ++i) {
            state[i] = b.CreatePHI(wide, 2);
            state[i]->addIncoming(b.getInt64(0), entry);
            t[i] = state[i];
        }
        auto* digit = b.CreateAlignedLoad(wide, b.CreateGEP(wide, fn.getArg(2), index), Align(4));
        accumulate(t, 1, digit);
        accumulate(t, 3, b.CreateMul(t[0], factor));
        for (unsigned i = 0; i < last; ++i) t[i] = low(b, t[i + 1]);
        t[last] = low(b, b.CreateLShr(t[last], 64));
        for (unsigned i = 0; i <= last; ++i) state[i]->addIncoming(t[i], loop);
        auto* advance = b.CreateAdd(index, b.getInt64(1));
        index->addIncoming(advance, loop);
        b.CreateCondBr(b.CreateICmpULT(advance, b.getInt64(8)), loop, done)->setMetadata("jvav.public", MDNode::get(b.getContext(), {}));

        b.SetInsertPoint(done);
        auto* top = b.CreateAlignedLoad(word, b.CreateConstGEP1_64(wide, fn.getArg(2), 8), Align(4));
        accumulate(t, 1, b.CreateZExt(top, wide));
        accumulate(t, 3, b.CreateAnd(t[0], 0xffffffffu));
        for (unsigned i = 0; i < last; ++i) {
            auto* v = b.CreateOr(b.CreateLShr(t[i], 32), b.CreateShl(low(b, t[i + 1]), 32));
            b.CreateAlignedStore(v, b.CreateConstGEP1_64(wide, fn.getArg(0), i), Align(4));
        }
        auto* high = b.CreateTrunc(b.CreateLShr(t[last], 32), word);
        b.CreateAlignedStore(high, b.CreateConstGEP1_64(wide, fn.getArg(0), last), Align(4));
        for (unsigned i = words; i < 17; i += 2)
            b.CreateAlignedStore(b.getInt64(0), b.CreateConstGEP1_64(word, fn.getArg(0), i), Align(4));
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
