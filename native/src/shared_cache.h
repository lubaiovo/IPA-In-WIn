// Maps an iOS dyld shared cache into the guest address space at its own
// (unslid) addresses and applies its slide info, so real Apple system
// libraries run as guest code ("route B").
//
// arm64e authenticated pointers are written as plain pointers: the JIT runs
// with pointer authentication disabled (native/dynarmic_ext/ipa_a64_ext.cpp).
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "dyld_cache.h"
#include "code_signature.h"
#include "guest_memory.h"
#include "loader.h"

namespace ipa {

struct SharedCacheStats {
    uint64_t bytes = 0;
    uint64_t mappings = 0;
    uint64_t plain_pointers = 0;
    uint64_t auth_pointers = 0;
    uint64_t cow_bytes = 0, reused = 0;
    uint32_t slide_info_version = 0;
    double ms = 0;
};

bool map_shared_cache(GuestMemory& mem, const DyldCache& cache, SharedCacheStats& stats, std::string& error,
                      SignaturePolicy policy);
uint64_t mach_ticks(); // mach_absolute_time
// Wall-clock microseconds at the virtual boot: the origin of the 24 MHz
// counter, kern.boottime and the virtual PMU RTC. Fixed on first use.
int64_t virtual_boot_us();

// A single set of host-writable, guest-read-only views per virtual boot (commpage.cpp).
struct CommPages {
    // HW_LOCAL_CPUFAMILY and _COMM_PAGE_CPUFAMILY both use cpuid_get_cpufamily().
    static constexpr uint32_t cpu_family(bool m2_ipad) {
        return m2_ipad ? 0xda33d83du /* BLIZZARD_AVALANCHE */ : 0x2876f5b5u /* COLL */;
    }
    explicit CommPages(bool m2_ipad = false);
    bool map(GuestMemory& mem) const;
    void set_multiuser_config(uint32_t config);
    // The calendar in microseconds since 1970. As the kernel's gettimeofday it
    // also publishes the time, so that user code can go on from it alone for a second.
    uint64_t calendar_usec(uint64_t& ticks);
    std::mutex calendar_mutex;
    uint64_t calendar_ticks = 0, calendar_100ns = 0; // published last
    std::shared_ptr<FilePage> data, ro;
};

// Resolves imports against the cache's exports by install name
// (library "" = search libSystem's re-exports).
class SharedCacheSymbols : public SystemSymbols {
public:
    explicit SharedCacheSymbols(const DyldCache& cache) : cache_(cache) {}
    std::optional<uint64_t> lookup(const std::string& library, const std::string& symbol) override;

private:
    const DyldCache& cache_;
};

}  // namespace ipa
