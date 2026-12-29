// What an App finds of the nano allocator. launchd starts processes of type "App" with _POSIX_SPAWN_NANO_ALLOCATOR and
// exec_extract_strings (bsd/kern/kern_exec.c) hands libmalloc "MallocNanoZone=1"; libmalloc then maps 512 MB at
// 0x280000000 and gives up small blocks from there if anything is in the way. The main stack ends at USRSTACK64
// (bsd/arm/vmparam.h), far from that place.
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int nano(const void* p) { return (uintptr_t)p >= 0x280000000 && (uintptr_t)p < 0x2a0000000; }
static void* small_blocks(void* unused) {
    (void)unused;
    for (int i = 0; i < 100000; ++i) {
        const size_t size = 1 + i % 256;
        uint8_t* p = malloc(size);
        if (!nano(p)) return p;
        memset(p, i, size);
        p = realloc(p, size + 200);
        for (size_t k = 0; k < size; ++k) if (p[k] != (uint8_t)i) return p;
        free(p);
    }
    return NULL;
}

int main(int argc, char** argv, char** envp, char** apple) {
    (void)argc, (void)argv, (void)envp;
    int told = 0;
    for (char** each = apple; *each; ++each) told += !strcmp(*each, "MallocNanoZone=1");
    const uintptr_t top = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
    void* large = malloc(300);
    int images = 0;
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) images += nano(_dyld_get_image_header(i));
    pthread_t threads[4];
    void* bad = NULL;
    for (int i = 0; i < 4; ++i) pthread_create(&threads[i], NULL, small_blocks, NULL);
    for (int i = 0; i < 4; ++i) {
        void* result;
        pthread_join(threads[i], &result);
        if (result) bad = result;
    }
    if (told != 1 || bad || nano(large) || images || top > 0x16fe00000 || top < 0x16fdf0000) {
        printf("FAIL told %d, block %p, large %p, images there %d, top of the stack %lx\n", told, bad, large, images, top);
        return 1;
    }
    puts("PASS nano allocator");
    return 0;
}
