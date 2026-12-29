// CAImageQueueCreate registers its type without a lock (21D61 QuartzCore
// 0x1894daef0): when the first queues of a process are made at once, some of
// them have another type ID than CAImageQueueGetTypeID says. mediaplaybackd
// does that for a page with two videos. They are image queues all the same.
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

enum { THREADS = 8 };
static CFTypeRef (*create)(uint32_t, uint32_t, uint32_t);
static _Atomic int ready;
static CFTypeRef queues[THREADS];
static void *maker(void *at) {
    atomic_fetch_add(&ready, 1);
    while (atomic_load(&ready) < THREADS) ;
    *(CFTypeRef *)at = create(16, 16, 4);
    return NULL;
}

int main(void) {
    @autoreleasepool {
        create = dlsym(RTLD_DEFAULT, "CAImageQueueCreate");
        CFTypeID (*typeID)(void) = dlsym(RTLD_DEFAULT, "CAImageQueueGetTypeID");
        const void *(*classOf)(CFTypeID) = dlsym(RTLD_DEFAULT, "_CFRuntimeGetClassWithTypeID");
        CFTypeID (*registerClass)(const void *) = dlsym(RTLD_DEFAULT, "_CFRuntimeRegisterClass");
        void (*setType)(CFTypeRef, CFTypeID) = dlsym(RTLD_DEFAULT, "_CFRuntimeSetInstanceTypeID");
        BOOL (*isQueue)(id) = dlsym(RTLD_DEFAULT, "ipa_image_queue");
        CHECK(create && typeID && classOf && registerClass && setType && isQueue);
        pthread_t threads[THREADS];
        for (int i = 0; i < THREADS; ++i) CHECK(!pthread_create(&threads[i], NULL, maker, &queues[i]));
        for (int i = 0; i < THREADS; ++i) pthread_join(threads[i], NULL);
        NSMutableSet *types = [NSMutableSet set];
        for (int i = 0; i < THREADS; ++i) {
            CHECK(queues[i] && isQueue((__bridge id)queues[i]));
            [types addObject:@(CFGetTypeID(queues[i]))];
        }
        // The loser of such a race, made on purpose.
        const CFTypeID second = registerClass(classOf(typeID()));
        CHECK(second && second != typeID());
        setType(queues[0], second);
        CHECK(CFGetTypeID(queues[0]) == second && isQueue((__bridge id)queues[0]));
        CHECK(!isQueue(nil) && !isQueue(@"text") && !isQueue([CALayer layer]));
        printf("image-queue-type ok, %lu type IDs from %d threads\n", (unsigned long)types.count, THREADS);
    }
    return 0;
}
