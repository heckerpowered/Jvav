#pragma once

#include <llvm/IR/IRBuilder.h>

namespace llvm { class Module; class Triple; }

namespace mamba {
    struct compilation_context;
    namespace codegen {
        // Only the private hardware dispatcher can bracket a checked
        // integer kernel. Keep the barrier and register restore paired.
        inline constexpr char enter_dit[] = "mrs $0, DIT\n\tmsr DIT, #1\n\tdsb nsh\n\tisb";
        inline constexpr char leave_dit[] = "msr DIT, $0";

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
        void emit_nist_words(llvm::IRBuilder<>&, llvm::Function&, unsigned words);
        void emit_nist_product(llvm::IRBuilder<>&, llvm::Function&, bool arm);

        void specialize_crypto(llvm::Module&, const compilation_context&, const llvm::Triple&);
    }
}
