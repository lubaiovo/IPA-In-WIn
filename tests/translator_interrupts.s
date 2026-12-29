// Standalone ARM64 signal probe. xnu-10002.81.5 bsd/kern/syscalls.master,
// osfmk/kern/syscall_sw.c and bsd/dev/arm/unix_signal.c (sendsig, sigreturn).
// x0 = first seed, x1 = end, x2 = whether precise faults are enabled.
.text
.globl _check_interrupts
_check_interrupts:
    stp x19, x20, [sp, #-80]!
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x30, [sp, #48]
    mov x19, x0
    mov x20, x1
    mov x21, x2
    adrp x22, _request@PAGE
    add x22, x22, _request@PAGEOFF
    mov x16, #-27
    svc #0x80
    mov x23, x0
    // struct __sigaction, SA_SIGINFO (bsd/sys/signal.h).
    adr x0, Ltramp
    sub sp, sp, #32
    stp x0, x0, [sp]
    mov x0, #0x4000000000
    str x0, [sp, #16]
    mov x0, #11
    mov x1, sp
    mov x2, #0
    mov x16, #46
    svc #0x80
    b.cs Laction_fail
    mov x0, #30
    mov x1, sp
    mov x2, #0
    mov x16, #46
    svc #0x80
    add sp, sp, #32
    b.cs Lfailed

    // bsd/pthread/pthread_shims.c -> libpthread kern_support.c:
    // register our own threadstart, pass a static stack with CUSTOM_STACK.
    adr x0, Lworker
    mov x1, #0
    mov x2, #1024
    mov x3, #0
    mov x4, #0
    mov x5, #0
    mov x6, #0
    mov x16, #366
    svc #0x80
    b.cs Lfailed
    mov x0, x20
    mov x1, x23
    adrp x2, _worker_stack@PAGE
    add x2, x2, _worker_stack@PAGEOFF
    add x2, x2, #16, lsl #12
    adrp x3, _thread@PAGE
    add x3, x3, _thread@PAGEOFF
    mov x4, #0x1000000
    mov x16, #360
    svc #0x80
    b.cs Lfailed

Lnext:
    add x24, x19, #1
    eor x9, x24, x24, lsl #37
    dup v31.2d, x9
    mov x17, #0
    and x25, x19, #3
    lsl x25, x25, #22
    msr fpcr, x25
    msr fpsr, xzr
    cmp x9, x9
    stlr x24, [x22]
Lspin:
    add x12, x12, #1
    cbz x17, Lspin
    b.ne Lbad
    cmp x17, x24
    b.ne Lbad
    bl Lcheck
    cbz x21, Ladvance

    // A post-indexed load must commit neither destination nor writeback on
    // abort. The handler redirects the base and retries the same PC.
    str x24, [sp, #64]
    mov x10, #0
    mov x11, #-1
    mov x17, #0
    cmp xzr, x9
    b.eq Lbad
    add x13, x9, #5
Lload:
    ldr x11, [x10], #8
    adc x14, x13, xzr
    b.cs Lbad
    cmp x13, x14
    b.ne Lbad
    cmp x17, x24
    b.ne Lbad
    cmp x11, x24
    b.ne Lbad
    add x12, sp, #72
    cmp x10, x12
    b.ne Lbad
    bl Lcheck
Ladvance:
    mov x19, x24
    cmp x19, x20
    b.lo Lnext
    add x12, x22, #8
Lwait:
    ldar x0, [x12]
    cbz x0, Lwait
    sub x0, x0, #1
    b Ldone
Lcheck:
    eor x12, x24, x24, lsl #37
    cmp x9, x12
    b.ne Lbad
    umov x12, v31.d[1]
    cmp x12, x9
    b.ne Lbad
    mrs x12, fpcr
    cmp x12, x25
    b.ne Lbad
    // A restored FPCR must control live arithmetic too. Only round toward
    // +infinity takes 1 + 2^-54 to the next representable double.
    fmov d0, #1.0
    mov x12, #0x3c90000000000000
    fmov d1, x12
    fadd d1, d0, d1
    fmov x12, d0
    fmov x13, d1
    cmp x25, #0x400, lsl #12
    cinc x12, x12, eq
    cmp x12, x13
    b.ne Lbad
    // The handler's invalid operation must not leak through sigreturn.
    mrs x12, fpsr
    tbnz x12, #0, Lbad
    ret
Lbad:
    mov x0, x24
    b Ldone
Laction_fail:
    add sp, sp, #32
Lfailed:
    mov x0, #-1
Ldone:
    msr fpcr, xzr
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x30, [sp, #48]
    ldp x19, x20, [sp], #80
    ret

Ltramp:
    // ucontext64.uc_mcontext64 -> exception state, thread state, NEON.
    ldr x6, [x4, #48]
    ldr x7, [x6, #272] // __ss.__pc follows 31 GPRs and SP
    cmp w2, #30
    b.eq Lsignal
    adr x8, Lload
    cmp x7, x8
    b.ne Lframe_error
    ldr x8, [x6]
    cbnz x8, Lframe_error
    ldp x7, x8, [x6, #96]
    cbnz x7, Lframe_error
    cmn x8, #1
    b.ne Lframe_error
    ldr x8, [x6, #264]
    add x8, x8, #64
    str x8, [x6, #96]
    b Lresume
Lsignal:
    adr x8, Lspin
    sub x7, x7, x8
    cmp x7, #4
    b.hi Lframe_error
Lresume:
    str x24, [x6, #152]
    mov x9, #0
    movi v31.16b, #0
    msr fpcr, xzr
    fdiv d0, d31, d31
    mov x8, #0xb0000000
    msr nzcv, x8
    mov x0, x4
    mov x2, x5
    mov x16, #184
    svc #0x80
Lframe_error:
    brk #1

Lworker:
    // x2 = last request number, x3 = main thread port. A new request
    // cannot be published until the previous sigreturn has completed.
    mov x19, x1
    mov x20, x2
    mov x21, x3
    adrp x22, _request@PAGE
    add x22, x22, _request@PAGEOFF
    mov x23, #0
Lpoll:
    ldar x24, [x22]
    cmp x24, x23
    b.eq Lpoll
    mov x23, x24
    mov x0, x21
    mov x1, #30
    mov x16, #328
    svc #0x80
    b.cs Lframe_error
    cmp x23, x20
    b.lo Lpoll
    add x22, x22, #8
    mov x0, #1
    stlr x0, [x22]
    mov x0, #0
    mov x1, #0
    mov x2, x19
    mov x3, #0
    mov x16, #361
    svc #0x80
    brk #2

.zerofill __DATA,__bss,_request,16,4
.zerofill __DATA,__bss,_worker_stack,65536,4
.zerofill __DATA,__bss,_thread,1024,4
