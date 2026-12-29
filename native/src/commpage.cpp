// The pages the kernel shares with every process (xnu osfmk/arm/commpage).
#include "shared_cache.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>

#include "file_page.h"
#include "layout.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#if defined(_M_X64) && !defined(_M_ARM64EC)
#include <intrin.h>
#endif
#endif

namespace ipa {

uint64_t layout::cpu_capabilities() {
    // xnu-10002.81.5 osfmk/arm/cpu_capabilities.h: AdvSIMD + FP16 conversions,
    // VFP, FMA, AES/SHA1/SHA256/PMULL, LSE, CRC32, LRCPC, SHA512, SHA3,
    // DotProd and JSCVT. Mixed-sign dot products alone do not imply I8MM.
    constexpr uint64_t common = 0x100 | 0x200 | 0x400 | 0x2000 | 0x1000000 | 0x2000000 | 0x4000000 |
                                0x0001000000000000 | 0x80000000ULL | 0x100000000ULL |
                                0x0000040000000000 | 0x0004000000000000;
    // Select the libraries' FP16/FHM kernels only with the JIT's fast path.
    // CPUID.1:ECX FMA, OSXSAVE, AVX, F16C; XCR0 XMM/YMM; CPUID.7.0:EBX AVX2.
    static const bool fast_half = [] {
#if defined(_M_X64) && !defined(_M_ARM64EC)
        int info[4];
        __cpuid(info, 0);
        if (info[0] < 7) return false;
        __cpuid(info, 1);
        constexpr int required = (1 << 12) | (1 << 27) | (1 << 28) | (1 << 29);
        if ((info[2] & required) != required || (_xgetbv(0) & 6) != 6) return false;
        __cpuidex(info, 7, 0);
        return (info[1] & (1 << 5)) != 0;
#else
        return false;
#endif
    }();
    return common | (fast_half ? 0x00000008 | 0x00004000 : 0);  // kHasFeatFP16, kHasFeatFHM
}

uint64_t mach_ticks() {
#ifdef _WIN32
    static const uint64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return uint64_t(f.QuadPart);
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    const uint64_t t = uint64_t(c.QuadPart);
    // The rate of nearly every PC. Division by a constant: mach_absolute_time comes here.
    if (freq == 10000000) return t / 5 * 12 + t % 5 * 12 / 5;
    return (t / freq) * layout::kTimebaseHz + (t % freq) * layout::kTimebaseHz / freq;
#else
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    return uint64_t(ns / 125) * 3 + uint64_t(ns % 125) * 3 / 125;
#endif
}

int64_t virtual_boot_us() {
    static const int64_t boot_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count() - int64_t(mach_ticks() / 24);
    return boot_us;
}

CommPages::CommPages(bool m2_ipad) : data(std::make_shared<FilePage>()), ro(std::make_shared<FilePage>()) {
    // Layout from xnu-10002.81.5 osfmk/arm/cpu_capabilities.h (iOS 17): a
    // read/write-for-kernel page at 0xFFFFFC000 and a read-only page at
    // 0xFFFFF4000 (_COMM_PAGE_LAYOUT_VERSION >= 1). Unlisted fields stay 0:
    // no kdebug, no approximate time, no dyld flags, timebase offset 0.
    const unsigned ncpu = std::max(1u, std::min(8u, std::thread::hardware_concurrency()));
    // xnu-10002.81.5 osfmk/arm/commpage/commpage.c: commpage_init_cpu_capabilities
    // sets kFastThreadLocalStorage (TPIDRRO_EL0) unconditionally, kUP for one CPU.
    const uint64_t caps = layout::cpu_capabilities() | 0x40 /* 128-byte lines */ | 0x80 |
                          (ncpu == 1 ? 0x8000 : 0) | (uint64_t(ncpu) << 16);
    // FilePage uses zero-filled pages. Only the kernel view is writable.
    auto* rw = data->data();
    std::memcpy(rw + 0x000, "commpage 64-bit", 16);  // _COMM_PAGE_SIGNATURE
    std::memcpy(rw + 0x010, &caps, 8);                 // _COMM_PAGE_CPU_CAPABILITIES64
    const uint32_t caps32 = uint32_t(caps);
    std::memcpy(rw + 0x020, &caps32, 4);               // _COMM_PAGE_CPU_CAPABILITIES (legacy)
    const uint16_t version = 3;
    std::memcpy(rw + 0x01E, &version, 2);              // _COMM_PAGE_VERSION
    rw[0x022] = uint8_t(ncpu);                         // _COMM_PAGE_NCPUS
    rw[0x024] = rw[0x025] = 14;                        // USER_PAGE_SHIFT_32/64 (legacy copies)
    const uint16_t line = 128;
    std::memcpy(rw + 0x026, &line, 2);                 // _COMM_PAGE_CACHE_LINESIZE
    rw[0x02F] = 1;                                     // _COMM_PAGE_CPU_CLUSTERS
    rw[0x034] = rw[0x035] = rw[0x036] = uint8_t(ncpu); // ACTIVE / PHYSICAL / LOGICAL CPUs
    rw[0x037] = 14;                                    // KERNEL_PAGE_SHIFT (legacy)
    const uint64_t memsize = uint64_t(6) << 30;        // virtual device: 6 GiB
    std::memcpy(rw + 0x038, &memsize, 8);              // _COMM_PAGE_MEMORY_SIZE
    const uint32_t family = cpu_family(m2_ipad);
    std::memcpy(rw + 0x080, &family, 4);               // commpage_populate: _COMM_PAGE_CPUFAMILY
    rw[0x090] = 1;                                     // _COMM_PAGE_USER_TIMEBASE = USER_TIMEBASE_SPEC
    // _COMM_PAGE_BOOTTIME_USEC (commpage.c commpage_update_boottime), as kern.boottime.
    // Without it every clock_gettime(CLOCK_MONOTONIC) asks sysctl twice.
    const uint64_t boot = uint64_t(virtual_boot_us());
    std::memcpy(rw + 0x0A0, &boot, 8);
    ro->data()[0x024] = ro->data()[0x025] = 14;         // _COMM_PAGE_USER_PAGE_SHIFT_32/64
    ro->data()[0x037] = 14;                             // _COMM_PAGE_KERNEL_PAGE_SHIFT
}

bool CommPages::map(GuestMemory& mem) const {
    return mem.map_file_pages(layout::kCommPage, {data}, kProtRead, kProtRead, "commpage") &&
           mem.map_file_pages(layout::kCommPageRO, {ro}, kProtRead, kProtRead, "commpage");
}

void CommPages::set_multiuser_config(uint32_t config) {
    // arm/commpage/commpage.c commpage_update_multiuser_config.
    std::atomic_ref(*reinterpret_cast<uint32_t*>(data->data() + 0x108)).store(config);
}

uint64_t CommPages::calendar_usec(uint64_t& ticks) {
    // xnu-10002.81.5 osfmk/kern/clock.c clock_gettimeofday_and_absolute_time and
    // osfmk/arm/commpage/commpage.c commpage_set_timestamp, read by
    // libsyscall/wrappers/__commpage_gettimeofday.c.
    std::lock_guard lock(calendar_mutex);
    uint64_t now = 0, wide = 0;
    for (int i = 0; i < 4; ++i) {
        // The two clocks belong together: a thread that lost its core between
        // them would put the calendar ahead for a second.
        ticks = mach_ticks();
        now = uint64_t(std::chrono::duration_cast<std::chrono::duration<int64_t, std::ratio<1, 10000000>>>(
            std::chrono::system_clock::now().time_since_epoch()).count());
        wide = mach_ticks() - ticks;
        if (wide < layout::kTimebaseHz / 100000) break; // 10 us
    }
    if (calendar_ticks && ticks >= calendar_ticks) {
        // Windows slews its clock, so a new reading can be a little behind what
        // user code computed from the last one. The calendar does not go back
        // for that; a step (somebody set the clock) is taken over.
        const uint64_t expected = calendar_100ns + (ticks - calendar_ticks) * 5 / 12;
        if (now < expected && expected - now < 10000) now = expected;
    }
    if (wide < layout::kTimebaseHz / 100000 && ticks) {
        calendar_ticks = ticks;
        calendar_100ns = now;
        // new_commpage_timeofday_data_t at _COMM_PAGE_NEWTIMEOFDAY_DATA: tick, sec,
        // frac (2^-64 s), scale (2^64 / ticks per second), ticks per second.
        auto* page = reinterpret_cast<uint64_t*>(data->data() + 0x120);
        const auto put = [&](int i, uint64_t value) { std::atomic_ref(page[i]).store(value); };
        put(0, 0); // readers use the system call until the rest is in place
        put(1, now / 10000000);
        put(2, now % 10000000 * 1844674407371ull); // rounded up: a whole microsecond stays one
        put(3, 768614336404ull);
        put(4, layout::kTimebaseHz);
        put(0, ticks);
    }
    return now / 10;
}

}  // namespace ipa
