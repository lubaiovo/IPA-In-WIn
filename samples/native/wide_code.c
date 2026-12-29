// What translated code loses when the code that runs is wide. The same million calls of one kind of small function
// (two loads, a compare, a call of a shared helper, two stores) are spent on 64, on 1024 and on 16384 different
// functions, each warm: translated, linked and run before. A page of an App is built by wide code, a benchmark loop
// is not. The same source builds for Windows (cl /O2), so the two widths can be compared with native code.
// With -DWIDE_OWN_HELPER every function has a helper of its own: each return then has one destination, and the
// difference between the two builds is what the returns of a function with many callers cost.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#define NOINLINE __declspec(noinline)
static double seconds(void) { LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f); return (double)t.QuadPart / (double)f.QuadPart; }
#else
#include <time.h>
#define NOINLINE __attribute__((noinline))
static double seconds(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }
#endif

struct node {
    struct node *next;
    uint64_t value, last;
    uint32_t kind, count;
};
enum { kNodes = 1024 };
static struct node nodes[kNodes];

#define MIX_BODY(n, x) { n->count++; return ((x ^ n->value) * 0x9E3779B97F4A7C15ull) >> 3; }
#ifdef WIDE_OWN_HELPER
#define MIX(k) NOINLINE static uint64_t mix##k(struct node *n, uint64_t x) MIX_BODY(n, x)
#define CALL_MIX(k) mix##k
#else
NOINLINE static uint64_t mix(struct node *n, uint64_t x) MIX_BODY(n, x)
#define MIX(k)
#define CALL_MIX(k) mix
#endif

// 0x##k makes every function differ, so that neither compiler nor linker folds two of them.
#define F(k) \
    MIX(k) \
    NOINLINE static uint64_t f##k(struct node *s, uint64_t x) { \
        struct node *t = s->next; \
        if (t->kind == (0x##k & 7)) x += t->value * (0x##k | 1); else x ^= t->value + 0x##k; \
        if (x & 16) t->last = x; \
        x = CALL_MIX(k)(t, x); \
        s->last = x ^ 0x##k; \
        return x + (x >> 7) + 0x##k; \
    }
#define C(k) x = f##k(s + (0x##k & (kNodes / 2 - 1)), x);
// A macro is not expanded inside its own expansion: one EACH for each level of nesting.
#define EACH1(M, p) M(p##0) M(p##1) M(p##2) M(p##3) M(p##4) M(p##5) M(p##6) M(p##7) M(p##8) M(p##9) M(p##a) M(p##b) M(p##c) M(p##d) M(p##e) M(p##f)
#define EACH2(M, p) M(p##0) M(p##1) M(p##2) M(p##3) M(p##4) M(p##5) M(p##6) M(p##7) M(p##8) M(p##9) M(p##a) M(p##b) M(p##c) M(p##d) M(p##e) M(p##f)
#define EACH3(M, p) M(p##0) M(p##1) M(p##2) M(p##3) M(p##4) M(p##5) M(p##6) M(p##7) M(p##8) M(p##9) M(p##a) M(p##b) M(p##c) M(p##d) M(p##e) M(p##f)
// A group: sixteen functions and the one that calls them in turn, directly.
#define G(p) EACH1(F, p) NOINLINE static uint64_t g##p(struct node *s, uint64_t x) { EACH1(C, p) return x; }
#define G16(p) EACH2(G, p)
#define G256(p) EACH3(G16, p)
G256(0) G256(1) G256(2) G256(3)

#define T(p) g##p,
#define T16(p) EACH1(T, p)
#define T256(p) EACH2(T16, p)
enum { kGroups = 1024, kFunctions = kGroups * 16 };
static uint64_t (*const groups[kGroups])(struct node *, uint64_t) = {T256(0) T256(1) T256(2) T256(3)};

static uint64_t run(unsigned width, unsigned passes) {
    uint64_t x = 1;
    for (unsigned pass = 0; pass < passes; ++pass)
        for (unsigned i = 0; i < width; ++i) x = groups[i](nodes + (i & (kNodes / 2 - 1)), x);
    return x;
}

int main(void) {
    uint32_t seed = 2463534242u;
    for (unsigned i = 0; i < kNodes; ++i) {
        seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
        nodes[i].next = nodes + seed % kNodes;
        nodes[i].value = seed * 0x100000001b3ull;
        nodes[i].kind = seed >> 29;
    }
    static const struct { const char *name; unsigned groups; } cases[] = {{"functions64", 4}, {"functions1024", 64}, {"functions16384", kGroups}};
    uint64_t sum = 0;
    for (unsigned c = 0; c < 3; ++c) {
        const unsigned passes = kGroups / cases[c].groups * 64; // kFunctions * 64 calls in each case
        sum += run(cases[c].groups, cases[c].groups == kGroups ? 3 : 64); // translate and link all of it first
        double best = 1e9;
        for (unsigned round = 0; round < 5; ++round) {
            const double start = seconds();
            sum += run(cases[c].groups, passes);
            const double took = seconds() - start;
            if (took < best) best = took;
        }
        printf("%s %.2f ns\n", cases[c].name, best * 1e9 / ((double)kFunctions * 64));
    }
    printf("check %llx\n", (unsigned long long)sum);
    return 0;
}
