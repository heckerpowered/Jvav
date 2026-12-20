// The C caller supplies its frame in x0. Jvav expects the same pointer in x16.
.text
.p2align 2
.globl _run_checkout
_run_checkout:
    mov x16, x0
.globl _checkout
_checkout:
#ifdef PLAIN
    .incbin "plain.bin"
#else
    .incbin "order.bin"
#endif
