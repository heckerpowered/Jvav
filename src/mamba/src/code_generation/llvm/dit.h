#pragma once

namespace mamba::codegen {
    // Only the private hardware dispatcher can bracket a checked
    // integer kernel. Keep the barrier and register restore paired.
    inline constexpr char enter_dit[] = "mrs $0, DIT\n\tmsr DIT, #1\n\tdsb nsh\n\tisb";
    inline constexpr char leave_dit[] = "msr DIT, $0";
}
