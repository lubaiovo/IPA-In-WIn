// Run with precise faults. See xnu-10002.81.5 bsd/uxkern/ux_exception.c
// and bsd/dev/arm/unix_signal.c for protection failures and saved state.
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>

static unsigned char *page;
static size_t size;
static uintptr_t instruction;
static volatile sig_atomic_t faults;

static void recover(int number, siginfo_t *info, void *context) {
    ucontext_t *u = context;
    if (number != SIGBUS || info->si_addr != page + size - 64 ||
        __darwin_arm_thread_state64_get_pc(u->uc_mcontext->__ss) != instruction ||
        !(u->uc_mcontext->__es.__esr & 64) || mprotect(page, size, PROT_READ | PROT_WRITE)) _exit(10);
    ++faults;
}

int main(void) {
    struct sigaction action = {.sa_sigaction = recover, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGBUS, &action, NULL)) return 1;
    size = getpagesize();
    page = mmap(NULL, 2 * size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (page == MAP_FAILED || mprotect(page + size, size, PROT_NONE)) return 2;
    for (int i = 0; i < 64; ++i) {
        memset(page, 0x5a, size);
        if (mprotect(page, size, PROT_READ)) return 3;
        const uintptr_t tagged = ((uintptr_t)(page + size - 64 + i)) | ((uint64_t)(128 + i) << 56);
        __asm__ volatile("adr x9, 1f\n str x9, [%0]\n 1: dc zva, %1"
                         : : "r"(&instruction), "r"(tagged) : "x9", "memory");
        if (faults != i + 1) return 4;
        for (size_t j = 0; j < size; ++j)
            if (page[j] != (j < size - 64 ? 0x5a : 0)) return 5;
    }
    printf("DC ZVA: %d protection faults recovered\n", faults);
    return munmap(page, 2 * size);
}
