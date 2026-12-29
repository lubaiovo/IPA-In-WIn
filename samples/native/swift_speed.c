// Warm Swift runtime paths using the system libraries and a real box of Int.
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "check failed: %s\n", #expr); exit(1); } } while (0)

typedef struct { void *object; intptr_t *value; } Box;
typedef struct { void *type; uintptr_t state; } MetadataResponse;

static void *symbol(void *image, const char *name) {
    void *p = dlsym(image, name);
    if (!p) {
        fprintf(stderr, "%s: %s\n", name, dlerror());
        exit(1);
    }
    return p;
}

static void *(*retain)(void *);
static void (*release)(void *);
static void *(*bridge_retain)(void *);
static void (*bridge_release)(void *);

static void *stress(void *object) {
    for (int i = 0; i < 100000; ++i) {
        release(retain(object));
        bridge_release(bridge_retain(object));
    }
    return NULL;
}

static void initialize(void *context) {
    ++*(int *)context;
}

// Keep lookup, cold initialization and thread startup outside the intervals.
#define BENCH(label, n, body) do {                                         \
    for (int round = 0; round <= 5; ++round) {                             \
        int count = round ? (n) : 1000;                                    \
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);          \
        for (int i = 0; i < count; ++i) { body; }                         \
        uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;\
        if (round) printf(label " %.3f ns\n", (double)elapsed / count);    \
    }                                                                      \
} while (0)

int main(void) {
    void *lib = dlopen("/usr/lib/swift/libswiftCore.dylib", RTLD_NOW);
    if (!lib) {
        fprintf(stderr, "%s\n", dlerror());
        return 1;
    }
    Box (*alloc_box)(void *) = symbol(lib, "swift_allocBox");
    uintptr_t (*refs)(void *) = symbol(lib, "swift_retainCount");
    retain = symbol(lib, "swift_retain");
    release = symbol(lib, "swift_release");
    bridge_retain = symbol(lib, "swift_bridgeObjectRetain");
    bridge_release = symbol(lib, "swift_bridgeObjectRelease");
    void (*begin)(void *, void *, uintptr_t, void *) = symbol(lib, "swift_beginAccess");
    void (*end)(void *) = symbol(lib, "swift_endAccess");
    void (*once)(intptr_t *, void (*)(void *), void *) = symbol(lib, "swift_once");
    MetadataResponse (*generic)(uintptr_t, void **, void *) = symbol(lib, "swift_getGenericMetadata");
    void *(*conforms)(void *, void *) = symbol(lib, "swift_conformsToProtocol");
    void *(*witness)(void *, void *, void **) = symbol(lib, "swift_getWitnessTable");
    _Bool (*cast)(void *, void *, void *, void *, uintptr_t) = symbol(lib, "swift_dynamicCast");
    void *integer = symbol(lib, "$sSiN");
    void *optional = symbol(lib, "$sSqMn");
    void *equatable = symbol(lib, "$sSQMp");
    void *conformance = symbol(lib, "$sSiSQsMc");
    void *args[] = {integer};
    Box box = alloc_box(integer);
    *box.value = 42;
    BENCH("pair", 500000, release(retain(box.object)));
    BENCH("bridge", 500000, bridge_release(bridge_retain(box.object)));
    CHECK(refs(box.object) == 1);
    intptr_t token = 0;
    int initialized = 0;
    BENCH("once", 1000000, once(&token, initialize, &initialized));
    CHECK(initialized == 1);
    uintptr_t scratch[3];
    BENCH("access", 150000, {
        begin(box.value, scratch, 0x21, NULL); // Modify, track this access.
        end(scratch);
    });
    MetadataResponse opt = generic(0, args, optional);
    CHECK(opt.type && opt.state == 0);
    BENCH("generic", 50000, CHECK(generic(0, args, optional).type == opt.type));
    void *table = conforms(integer, equatable);
    CHECK(table);
    BENCH("conforms", 30000, CHECK(conforms(integer, equatable) == table));
    BENCH("witness", 100000, CHECK(witness(conformance, integer, NULL) == table));
    // Conditional cast from Int to Optional<Int>, keeping the source alive.
    intptr_t result[2] = {0};
    BENCH("cast", 30000, CHECK(cast(result, box.value, integer, opt.type, 0)));
    CHECK(result[0] == 42 && !((unsigned char *)result)[sizeof(intptr_t)]);

    pthread_t worker;
    if (pthread_create(&worker, NULL, stress, box.object)) return 2;
    stress(box.object);
    if (pthread_join(worker, NULL)) return 3;
    CHECK(refs(box.object) == 1 && *box.value == 42);
    release(box.object);
    puts("swift_speed ok");
    return 0;
}
