// Entry at EL1 on the QEMU virt machine with 128 MiB of RAM.
.text
.global _start
_start:
    mov x0, #0x44000000
    mov sp, x0
    adr x0, vectors
    msr vbar_el1, x0
    movz x0, #0x333, lsl #16
    msr cpacr_el1, x0
    isb
    bl verify
exit:
    // SYS_EXIT_EXTENDED with the test status in the second word.
    sub x1, sp, #16
    mov x2, #0x26
    movk x2, #2, lsl #16
    stp x2, x0, [x1]
    mov x0, #0x20
    hlt #0xf000
    b .
trap:
    mrs x0, esr_el1
    lsr x0, x0, #26
    add x0, x0, #100
    b exit

// Changing streaming mode clears vector registers, including the saved bank.
.global checked_product
checked_product:
    stp x29, x30, [sp, #-80]!
    stp d8, d9, [sp, #16]
    stp d10, d11, [sp, #32]
    stp d12, d13, [sp, #48]
    stp d14, d15, [sp, #64]
    .irp n, 8, 9, 10, 11, 12, 13, 14, 15
        mov x4, #\n
        fmov d\n, x4
    .endr
    bl product_row
    .irp n, 8, 9, 10, 11, 12, 13, 14, 15
        fmov x4, d\n
        mov x0, #\n
        cmp x4, x0
        b.ne exit
    .endr
    ldp d8, d9, [sp, #16]
    ldp d10, d11, [sp, #32]
    ldp d12, d13, [sp, #48]
    ldp d14, d15, [sp, #64]
    ldp x29, x30, [sp], #80
    ret

.balign 2048
vectors:
    .rept 16
        b trap
        .balign 128
    .endr
