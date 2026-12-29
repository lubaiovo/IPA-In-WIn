// Contend for the IPC domain with real MIG requests and independent port traffic.
// XNU 10002.81.5 ipc/ipc_mqueue.c, ipc/ipc_pset.c, kern/mk_timer.c,
// kern/task.c TASK_VM_INFO and vm/vm_user.c mach_vm_read_overwrite.
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <time.h>
#include <unistd.h>

extern mach_port_t mk_timer_create(void);
extern kern_return_t mk_timer_destroy(mach_port_t);
extern kern_return_t mk_timer_arm(mach_port_t, uint64_t);
extern kern_return_t mach_make_memory_entry_64(mach_port_t, memory_object_size_t *, memory_object_offset_t,
                                               vm_prot_t, mach_port_t *, mach_port_t);
extern kern_return_t mach_vm_map(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                 int, mach_port_t, memory_object_offset_t, boolean_t,
                                 vm_prot_t, vm_prot_t, vm_inherit_t);
struct event { uint64_t ident; int16_t filter; uint16_t flags; int32_t qos; uint64_t udata;
               uint32_t fflags, xflags; int64_t data; uint64_t ext[4]; };
extern int kevent_qos(int, const struct event*, int, struct event*, int, void*, size_t*, unsigned);
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"ipc line %d: %s\n",__LINE__,#x); exit(1); } } while (0)
enum { span = 1024 * 1024, rw = VM_PROT_READ | VM_PROT_WRITE };
static mach_port_t task, entry, port;
static semaphore_t start;
static vm_address_t src, dst;
static IOSurfaceRef surface;
static unsigned loops, mode;
static atomic_uint ready;
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }

static void *vm(void *arg) {
    ++ready;
    CHECK(!semaphore_wait(start));
    for (unsigned i = 0; i < loops; ++i) {
        if (!mode || mode == 1) {
            task_vm_info_data_t info;
            mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
            CHECK(!task_info(task, TASK_VM_INFO, (task_info_t)&info, &n));
            CHECK(n >= TASK_VM_INFO_REV1_COUNT && info.page_size == vm_page_size &&
                  info.resident_size >= 2 * span && info.phys_footprint);
        }
        if (!mode || mode == 2) {
            vm_size_t copied = 0;
            *(unsigned *)src = i;
            CHECK(!vm_read_overwrite(task, src, span, dst, &copied));
            CHECK(copied == span && *(unsigned *)dst == i && *(unsigned char *)(dst + span - 1) == 67);
        }
        if (!mode || mode == 3) {
            mach_vm_address_t at = 0;
            CHECK(!mach_vm_map(task, &at, span, 0, VM_FLAGS_ANYWHERE, entry, 0, TRUE, rw, rw, VM_INHERIT_NONE));
            CHECK(*(unsigned char *)at == 67 && *(unsigned char *)(at + span - 1) == 67);
            *(unsigned char *)at = 0;
            CHECK(!vm_deallocate(task, at, span));
        }
    }
    return NULL;
}

static void *producer(void *arg) {
    mach_port_t timer = mk_timer_create();
    CHECK(timer);
    ++ready;
    CHECK(!semaphore_wait(start));
    for (unsigned i = 0; i < loops * 4; ++i) {
        IOSurfaceIncrementUseCount(surface);
        CHECK(IOSurfaceGetUseCount(surface) == 1 && IOSurfaceIsInUse(surface));
        CHECK(!mk_timer_arm(timer, mach_absolute_time()));
        struct { mach_msg_header_t h; char rest[128]; } tick;
        CHECK(!mach_msg(&tick.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof tick, timer, 5000, 0));
        CHECK(!tick.h.msgh_id && tick.h.msgh_size == 48 && tick.h.msgh_local_port == timer);
        IOSurfaceDecrementUseCount(surface);
        CHECK(!IOSurfaceGetUseCount(surface) && !IOSurfaceIsInUse(surface));
        struct { mach_msg_header_t h; unsigned index; } m = {
            .h = {.msgh_remote_port=port, .msgh_id=987, .msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,0)},
            .index=i};
        CHECK(!mach_msg(&m.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m, 0, 0, 5000, 0));
    }
    CHECK(!mk_timer_destroy(timer));
    return NULL;
}

int main(int argc, char **argv) {
    loops = argc > 1 ? atoi(argv[1]) : 300;
    mode = argc > 2 ? atoi(argv[2]) : 0;
    CHECK(loops && loops <= 100000 && mode <= 3);
    task = mach_task_self();
    int width = 4;
    CFNumberRef value = CFNumberCreate(NULL, kCFNumberIntType, &width);
    const void *keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement};
    const void *values[] = {value, value, value};
    CFDictionaryRef props = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
    surface = IOSurfaceCreate(props);
    CHECK(surface);
    CFRelease(props);
    CFRelease(value);
    CHECK(!vm_allocate(task, &src, 2 * span, VM_FLAGS_ANYWHERE));
    dst = src + span;
    memset((void *)src, 67, 2 * span);
    memory_object_size_t size = span;
    CHECK(!mach_make_memory_entry_64(task, &size, src, 0x200000 | rw, &entry, 0)); // MAP_MEM_VM_COPY
    // Keep a fragmented map with partly committed regions during TASK_VM_INFO.
    vm_address_t regions[128] = {0};
    for (unsigned i = 0; (!mode || mode == 1) && i < 128; ++i) {
        CHECK(!vm_allocate(task, &regions[i], span, VM_FLAGS_ANYWHERE));
        *(volatile char *)regions[i] = 1;
    }
    mach_port_t set;
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port));
    CHECK(!mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND));
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_PORT_SET, &set));
    CHECK(!mach_port_insert_member(task, port, set));
    int fd = kqueue();
    struct event ev = {.ident=set, .filter=EVFILT_MACHPORT, .flags=EV_ADD, .udata=29}, out;
    CHECK(fd >= 0 && !kevent_qos(fd, &ev, 1, NULL, 0, NULL, NULL, 0));
    CHECK(!semaphore_create(task, &start, SYNC_POLICY_FIFO, 0));
    pthread_t a, b;
    CHECK(!pthread_create(&a, NULL, vm, NULL) && !pthread_create(&b, NULL, producer, NULL));
    while (ready < 2) usleep(100);
    uint64_t begin = now(), worst = 0;
    CHECK(!semaphore_signal(start) && !semaphore_signal(start));
    for (unsigned i = 0; i < loops * 4; ++i) {
        uint64_t t = now();
        CHECK(kevent_qos(fd, NULL, 0, &out, 1, NULL, NULL, 0) == 1);
        CHECK(out.data == port && out.ident == set && !out.fflags && out.udata == 29);
        struct { mach_msg_header_t h; unsigned index; mach_msg_seqno_trailer_t tr; char pad[64]; } rx;
        CHECK(!mach_msg(&rx.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_SEQNO),
                        0, sizeof rx, set, 5000, 0));
        CHECK(rx.h.msgh_id == 987 && rx.h.msgh_local_port == port && rx.index == i && rx.tr.msgh_seqno == i);
        uint64_t elapsed = now() - t;
        if (elapsed > worst) worst = elapsed;
    }
    uint64_t end = now();
    CHECK(!pthread_join(a, NULL) && !pthread_join(b, NULL));
    uint64_t done = now();
    mach_port_urefs_t refs;
    CHECK(!mach_port_get_refs(task, port, MACH_PORT_RIGHT_SEND, &refs) && refs == 1);
    CHECK(!mach_port_get_refs(task, entry, MACH_PORT_RIGHT_SEND, &refs) && refs == 1);
    CHECK(!kevent_qos(fd, NULL, 0, &out, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE));
    CHECK(!close(fd) && !mach_port_extract_member(task, port, set));
    CHECK(!mach_port_destroy(task, set) && !mach_port_destroy(task, port));
    CHECK(!semaphore_destroy(task, start) && !mach_port_deallocate(task, entry));
    for (unsigned i = 0; (!mode || mode == 1) && i < 128; ++i)
        CHECK(!vm_deallocate(task, regions[i], span));
    CHECK(!vm_deallocate(task, src, 2 * span));
    CFRelease(surface);
    printf("ipc verified mode=%u loops=%u main_us=%llu worst_us=%llu all_us=%llu\n",
           mode, loops, (end-begin)/1000, worst/1000, (done-begin)/1000);
    return 0;
}
