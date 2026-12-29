// First pass through distinct Mach-O entry points. A burst is uninterrupted
// guest work. A smaller interval also exposes stalls inside a burst.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

// Keep the full standalone workload. A short comparison can assemble just
// its entry points instead of expanding all 720896 functions in clang.
#ifndef COLD_BURSTS
#define COLD_BURSTS 88
#endif
#define STRINGIFY_(x) #x
#define STRINGIFY(x) STRINGIFY_(x)
__asm__(".text\n.p2align 14\n.globl _cold_entries\n_cold_entries:\n"
        ".rept " STRINGIFY(COLD_BURSTS) "*8192\nadd x0,x0,#3\neor x0,x0,x1\nadd x0,x0,x1\nret\n.endr\n");
extern const unsigned char cold_entries[];
typedef uint64_t (*entry)(uint64_t, uint64_t);

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

int main(int argc, char **argv) {
    enum { interval = 256, burst = 8192 };
    const unsigned bursts = argc > 1 ? atoi(argv[1]) : COLD_BURSTS;
    const unsigned lead_ms = argc > 2 ? atoi(argv[2]) : 0;
    const unsigned gap_ms = argc > 3 ? atoi(argv[3]) : 0;
    if (!bursts || bursts > COLD_BURSTS || lead_ms > 30000 || gap_ms > 1000) return 2;
    const uint64_t start = now();
    if (lead_ms) usleep(lead_ms * 1000);
    uint64_t total = 0, longest = 0, peak = 0, sum = 0, expected = 0;
    unsigned at = 0;
    for (unsigned b = 0; b < bursts; ++b) {
        if (b && gap_ms) usleep(gap_ms * 1000);
        const uint64_t begin = now();
        uint64_t prev = begin;
        for (unsigned i = b * burst; i < (b + 1) * burst; ++i) {
            sum += ((entry)(cold_entries + i * 16))(i, i * 7);
            expected += ((i + 3) ^ (i * 7)) + i * 7;
            if ((i + 1) % interval == 0) {
                const uint64_t end = now();
                if (end - prev > peak) {
                    peak = end - prev;
                    at = i + 1;
                }
                prev = end;
            }
        }
        total += prev - begin;
        if (prev - begin > longest) longest = prev - begin;
    }
    if (sum != expected) return 1;
    printf("cold entries=%u lead_ms=%u gap_ms=%u active_ms=%.3f max8192_ms=%.3f max256_ms=%.3f at=%u wall_ms=%.3f sum=%llu\n",
           bursts * burst, lead_ms, gap_ms, total / 1e6, longest / 1e6, peak / 1e6, at,
           (now() - start) / 1e6, (unsigned long long)sum);
    return 0;
}
