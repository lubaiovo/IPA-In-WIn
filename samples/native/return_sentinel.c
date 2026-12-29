// An invalid guest return must take the same instruction-fetch fault as BR.
// Change the rounding mode to discard any predictions left by startup.
int main(void) {
    __asm__ volatile(
        "mrs x9, fpcr\n"
        "eor x9, x9, #0x400000\n"
        "msr fpcr, x9\n"
#if defined(SCAN)
        // Leave one real prediction above the sentinel. Use an indirect call
        // so that the target cannot be inlined as a leaf.
        "adr x10, 1f\n"
        "blr x10\n"
        "brk #1\n"
        "1:\n"
#endif
        "mov x9, #-1\n"
#if defined(CONTROL)
        "br x9\n"
#else
        "ret x9\n"
#endif
        ::: "x9", "x10", "x30", "memory");
    __builtin_unreachable();
}
