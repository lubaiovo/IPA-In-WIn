// One fall-through sequence with more than 1 MiB of x64 fault thunks.
// Run with --no-init --call straight. The last load must return 32768.
.text
.p2align 2
.globl _main
.globl _straight
_main:
_straight:
    sub sp, sp, #16
    str xzr, [sp]
    mov x1, #1
    .rept 32768
    .long 0xf82103ff // ldadd x1, xzr, [sp]
    .endr
    ldr x0, [sp], #16
    ret
