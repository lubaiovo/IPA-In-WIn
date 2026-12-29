// Reservations as dyld makes them for a late image (dyld-1122.1.2 Loader.cpp
// mapImage: vm_allocate, anywhere, no tag). The kernel may choose any free
// range. This checks the ranges and prints the places, so that two launches
// with different unrelated mappings can be compared.
//   image_places NOISE
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { kPage = 0x4000, kImages = 24, kSame = 64 };
static const unsigned sizes[kImages] = { // pages
    4, 5, 7, 11, 17, 23, 41, 64, 97, 130, 188, 251, 303, 377, 512, 640, 801, 1024, 1290, 1777, 2048, 2600, 3300, 8192};
static int noise;

static void* disturb(void* arg) { // ordinary mappings, a different number in each launch
    for (int i = 0; i < noise * 40; i++) {
        void* p = mmap(0, (size_t)(1 + (i * 7 + noise) % 60) * kPage, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (p == MAP_FAILED) exit(20);
        memset(p, 0x5a, kPage);
        if (i % 3 == 0) munmap(p, kPage);
    }
    return 0;
}

static vm_address_t reserve(vm_size_t bytes) {
    vm_address_t at = 0x1234; // ANYWHERE ignores the input
    if (vm_allocate(mach_task_self(), &at, bytes, VM_FLAGS_ANYWHERE) || at % kPage) exit(21);
    const char* p = (const char*)at;
    for (vm_size_t i = 0; i < bytes; i += kPage) if (p[i] || p[i + kPage - 1]) exit(22); // zero filled
    memset((void*)at, 0xa5, bytes);
    return at;
}

int main(int argc, char** argv) {
    noise = argc > 1 ? atoi(argv[1]) : 0;
    pthread_t threads[4];
    for (int i = 0; i < 4; i++) if (pthread_create(&threads[i], 0, disturb, 0)) return 23;
    vm_address_t at[kImages];
    for (int i = 0; i < kImages; i++) at[i] = reserve((vm_size_t)sizes[i] * kPage);
    for (int i = 0; i < 4; i++) pthread_join(threads[i], 0);
    for (int i = 0; i < kImages; i++)
        for (int j = 0; j < i; j++)
            if (at[i] < at[j] + (vm_size_t)sizes[j] * kPage && at[j] < at[i] + (vm_size_t)sizes[i] * kPage) return 24;
    // More of one size than there are preferred places, then all of them again.
    vm_address_t same[kSame];
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < kSame; i++) same[i] = reserve(9 * kPage);
        for (int i = 0; i < kSame; i++) for (int j = 0; j < i; j++)
            if (same[i] < same[j] + 9 * kPage && same[j] < same[i] + 9 * kPage) return 25;
        for (int i = 0; i < kSame; i++) if (vm_deallocate(mach_task_self(), same[i], 9 * kPage)) return 26;
    }
    // Larger than any preferred place, and one that cannot fit at all.
    vm_address_t big = 0;
    if (vm_allocate(mach_task_self(), &big, 0x30000000, VM_FLAGS_ANYWHERE)) return 27;
    *(volatile char*)(big + 0x2fffffff) = 1;
    if (vm_deallocate(mach_task_self(), big, 0x30000000)) return 28;
    if (vm_allocate(mach_task_self(), &big, 0x8000000000, VM_FLAGS_ANYWHERE) != KERN_NO_SPACE) return 29;
    for (int i = 0; i < kImages; i++)
        for (vm_size_t k = 0; k < (vm_size_t)sizes[i] * kPage; k += kPage)
            if (*(unsigned char*)(at[i] + k) != 0xa5) return 30;
    printf("image places");
    for (int i = 0; i < kImages; i++) printf(" %lx", (unsigned long)at[i]);
    printf("\nreservations verified\n");
    return 0;
}
