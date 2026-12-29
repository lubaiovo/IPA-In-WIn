// Fixed guest address-space layout (all below 2^39, the fastmem window).
#pragma once

#include <cstdint>

namespace ipa::layout {

constexpr uint64_t kMainImage = 0x100000000;    // preferred main executable base (after __PAGEZERO)
constexpr uint64_t kSharedCacheStart = 0x180000000;  // iOS dyld shared cache (unslid), up to ~0x2_6000_0000
constexpr uint64_t kDylibBase = 0x300000000;    // embedded frameworks, allocated upward (above the shared cache)
constexpr uint32_t kTimebaseHz = 24000000;     // iOS arm64 mach_absolute_time frequency
// xnu-10002.81.5 mach/shared_region.h, arm/pmap/pmap.c
// ARM64_MAX_OFFSET_DEVICE_LARGE (>3 GiB RAM, no max-offset override).
// Choose deterministic allocation hints within the ordinary app map. The
// GPU carveout starting at 64 GiB is not an allocation arena for Mach-O.
constexpr uint64_t kSharedRegionEnd = kSharedCacheStart + 0x100000000;
constexpr uint64_t kAppMapEnd = kSharedRegionEnd + 0x20000000 + 0x138000000;
// xnu-10002.81.5 mach/arm/vm_param.h MACH_VM_MAX_ADDRESS_RAW on iOS.
constexpr uint64_t kJumboMapEnd = 0xfc0000000;
// xnu-10002.81.5 bsd/arm/vmparam.h USRSTACK64: the stack of the main thread ends here, those of the others follow.
// kSharedRegionEnd stays free: libmalloc wants its nano region at exactly 0x280000000..0x2a0000000 (21D61 nanov2_create_zone).
constexpr uint64_t kStackBase = 0x16fe00000;
// Where the kernel tells libpthread to look for the stacks of other threads
// (stack_addr_hint) and puts those of workqueue threads itself: above the shared
// region, which is never searched, and below the views of large files.
constexpr uint64_t kThreadStackHint = kSharedRegionEnd + 0x100000000;
constexpr uint64_t kHeapBase = 0x2000000000;    // malloc chunks and large blocks
// Shared by the commpage and the hw.optional sysctls.
uint64_t cpu_capabilities();
constexpr uint64_t kMmapBase = 0x2d4000000;     // images that are opened late go below, see vm_allocate_address
constexpr uint64_t kCommPageRO = 0xFFFFF4000;   // arm64 _COMM_PAGE64_RO_ADDRESS
constexpr uint64_t kCommPage = 0xFFFFFC000;     // arm64 _COMM_PAGE64_BASE_ADDRESS (= _COMM_PAGE_START_ADDRESS)
constexpr uint64_t kTrapBase = 0x7000000000;    // missing-symbol traps (never mapped, 4 GiB)
constexpr uint64_t kHleStubBase = 0x7800000000; // HLE function stubs (execute-only)
constexpr uint64_t kHleStubSize = 0x1000000;
constexpr uint64_t kHleDataBase = 0x7900000000; // HLE data symbols (read/write)
constexpr uint64_t kHleDataSize = 0x1000000;
constexpr uint64_t kThreadBase = 0x2a0000000;   // per-thread TSD blocks

}  // namespace ipa::layout
