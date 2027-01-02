#pragma once

#include <llvm/IR/IRBuilder.h>

namespace jvav::kernels {
    void emit_field_product(llvm::IRBuilder<>&, llvm::Function&);
    void emit_field_inverse(llvm::IRBuilder<>&, llvm::Function&);
    void emit_x25519(llvm::IRBuilder<>&, llvm::Function&);
    void emit_x25519_base(llvm::IRBuilder<>&, llvm::Function&);
    void emit_ed25519_reduce(llvm::IRBuilder<>&, llvm::Function&);
    void emit_ed25519_multiply_add(llvm::IRBuilder<>&, llvm::Function&);
    void emit_ed25519_scale(llvm::IRBuilder<>&, llvm::Function&);
    void emit_ed25519_root(llvm::IRBuilder<>&, llvm::Function&);
    void emit_ed25519_base(llvm::IRBuilder<>&, llvm::Function&);

    void emit_chacha_block(llvm::IRBuilder<>&, llvm::Function&, bool);
    void emit_chacha_groups(llvm::IRBuilder<>&, llvm::Function&, bool);
    void emit_chacha_bulk(llvm::IRBuilder<>&, llvm::Function&, bool);
    void emit_chacha_seal(llvm::IRBuilder<>&, llvm::Function&);
    void emit_poly1305_aead(llvm::IRBuilder<>&, llvm::Function&);
    void emit_poly1305_blocks(llvm::IRBuilder<>&, llvm::Function&);
    void lower_nist_carry(llvm::Function&, llvm::StringRef operation);
    void emit_mlkem_ntt(llvm::IRBuilder<>&, llvm::Function&, bool inverse);
    void emit_mlkem_accumulate(llvm::IRBuilder<>&, llvm::Function&);
    void emit_sm4_expand(llvm::IRBuilder<>&, llvm::Function&);
    void emit_sm4_blocks(llvm::IRBuilder<>&, llvm::Function&, unsigned blocks, bool decrypt);
    void emit_sm4_ccm(llvm::IRBuilder<>&, llvm::Function&, bool opening);
    void emit_sm2_add(llvm::IRBuilder<>&, llvm::Function&);
    enum class prime_curve { p256, p384, p521, sm2 };

    // The dispatcher's table-size check and the generated loads must agree.
    struct comb_layout {
        unsigned rows, groups, teeth;
        constexpr unsigned entries() const { return 1u << (teeth - 1); }
        constexpr unsigned words(unsigned digits) const { return groups * entries() * 2 * digits; }
    };

    constexpr comb_layout fixed_base_layout(prime_curve curve) {
        if (curve == prime_curve::p256) return {5, 9, 6};
        if (curve == prime_curve::p384) return {20, 4, 5};
        if (curve == prime_curve::p521) return {27, 4, 5};
        return {13, 4, 5}; // SM2
    }

    void emit_curve_scale(llvm::IRBuilder<>&, llvm::Function&, prime_curve curve, unsigned rows);
    void emit_curve_inverse(llvm::IRBuilder<>&, llvm::Function&, prime_curve curve, bool order);
    void emit_curve_words(llvm::IRBuilder<>&, llvm::Function&, prime_curve curve, bool order);
    void emit_nist_product(llvm::IRBuilder<>&, llvm::Function&, bool arm);
}
