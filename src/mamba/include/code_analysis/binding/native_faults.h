#pragma once

#include <cstdint>
#include <string_view>

namespace mamba { struct compilation_context; }

namespace mamba::detail {
    void plan_fault_accesses(compilation_context& context);

    // Recoverable synchronous deliveries only. The full record classifiers in
    // std.memory.mapping also describe fatal, asynchronous and corrupt states.
    // A zero column means unsupported. POSIX keys pack signo:si_code (16:16).
    struct native_fault_code {
        std::string_view name;
        std::uint32_t seh, linux_signal, darwin_signal;
        // Private status returned in RAX or X0 by std.detail.system.fault.
        std::uint32_t standalone = 0;
    };
    inline constexpr native_fault_code native_fault_codes[] = {
        {"guard_page_violation", 0x80000001, 0, 0},
        {"datatype_misalignment", 0x80000002, 0, 0, 4},
        {"datatype_misalignment", 0xc00002c5, 0x00070001, 0x000a0001},
        {"breakpoint", 0x80000003, 0x00050001, 0x00050001, 8},
        {"single_step", 0x80000004, 0x00050002, 0x00050002},
        {"access_violation", 0xc0000005, 0, 0, 3},
        {"in_page_error", 0xc0000006, 0, 0},
        {"invalid_handle", 0xc0000008, 0, 0},
        {"invalid_system_service", 0xc000001c, 0, 0},
        {"illegal_instruction", 0xc000001d, 0x00040001, 0x00040001, 5},
        {"invalid_lock_sequence", 0xc000001e, 0, 0},
        {"port_disconnected", 0xc0000037, 0, 0},
        {"array_bounds_exceeded", 0xc000008c, 0x000b0003, 0x00080006},
        {"float_denormal_operand", 0xc000008d, 0, 0},
        {"float_divide_by_zero", 0xc000008e, 0x00080003, 0x00080001},
        {"float_inexact_result", 0xc000008f, 0x00080006, 0x00080004},
        {"float_invalid_operation", 0xc0000090, 0x00080007, 0x00080005},
        {"float_overflow", 0xc0000091, 0x00080004, 0x00080002},
        {"float_stack_check", 0xc0000092, 0, 0},
        {"float_underflow", 0xc0000093, 0x00080005, 0x00080003},
        {"integer_divide_by_zero", 0xc0000094, 0x00080001, 0x00080007, 7},
        {"integer_overflow", 0xc0000095, 0x00080002, 0x00080008},
        {"privileged_instruction", 0xc0000096, 0x00040005, 0x00040003, 6},
        {"possible_deadlock", 0xc0000194, 0, 0},
        {"float_multiple_faults", 0xc00002b4, 0, 0},
        {"float_multiple_traps", 0xc00002b5, 0, 0},
        {"multiple_fault_violation", 0xc00002e8, 0, 0},
        {"illegal_operand", 0, 0x00040002, 0x00040004},
        {"illegal_addressing_mode", 0, 0x00040003, 0x00040005},
        {"illegal_trap", 0, 0x00040004, 0x00040002},
        {"privileged_register", 0, 0x00040006, 0x00040006},
        {"coprocessor_error", 0, 0x00040007, 0x00040007},
        {"unimplemented_instruction_address", 0, 0x00040009, 0},
        {"illegal_break", 0, 0x0004000a, 0},
        {"branch_trap", 0, 0x00050003, 0},
        {"hardware_breakpoint", 0, 0x00050004, 0},
        {"unknown_trap", 0, 0x00050005, 0},
        {"bus_address_error", 0, 0x00070002, 0x000a0002},
        {"bus_object_error", 0, 0x00070003, 0x000a0003},
        {"decimal_overflow", 0, 0x00080009, 0},
        {"decimal_divide_by_zero", 0, 0x0008000a, 0},
        {"packed_decimal_error", 0, 0x0008000b, 0},
        {"invalid_ascii_digit", 0, 0x0008000c, 0},
        {"invalid_decimal_digit", 0, 0x0008000d, 0},
        {"float_unknown", 0, 0x0008000e, 0},
        {"conditional_trap", 0, 0x0008000f, 0},
        {"protection_key_violation", 0, 0x000b0004, 0},
        {"adi_not_enabled", 0, 0x000b0005, 0},
        {"adi_disrupting_error", 0, 0x000b0006, 0},
        {"adi_precise_error", 0, 0x000b0007, 0},
        {"synchronous_tag_check", 0, 0x000b0009, 0},
        {"address_not_mapped", 0, 0x000b0001, 0x000b0001, 1},
        {"protection_violation", 0, 0x000b0002, 0x000b0002, 2},
        {"blocked_system_call", 0, 0x001f0001, 0},
        {"system_call_dispatch", 0, 0x001f0002, 0},
    };
}
