#pragma once

namespace llvm { class Pass; }

namespace mamba::codegen {
    llvm::Pass* create_carry_loop_pass();
}
