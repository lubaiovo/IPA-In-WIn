// BSD system calls (svc #0x80 with x16 > 0), Darwin arm64 convention:
// success clears PSTATE.C and returns in x0 (and x1); failure sets C and
// returns the errno in x0. Numbers follow xnu bsd/kern/syscalls.master.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <optional>
#include <map>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#else
#include <random>
#include <openssl/hmac.h>
#endif
#include "device_identity.h"
#include "device_tree.h"

#include "cpu.h"
#include "guest_process.h"
#include "network_interfaces.h"
#include "kernel.h"
#include "iosurface.h"
#include "layout.h"
#include "sandbox_user_state.h"
#include "sysctl_oids.h"
#include "quiescence.h"
#include "shared_cache.h"

namespace ipa {

namespace {

// Darwin errno values (sys/errno.h); not the host's.
constexpr int kDarwinENOENT = 2, kDarwinEFAULT = 14, kDarwinEINVAL = 22, kDarwinENOMEM = 12, kDarwinENOTSUP = 45;

void ok(Cpu& c, uint64_t v0, uint64_t v1 = 0) {
    c.set_x(0, v0);
    c.set_x(1, v1);
    c.set_pstate(c.pstate() & ~(1u << 29));
}

void fail(Cpu& c, int err) {
    c.set_x(0, uint64_t(err));
    c.set_pstate(c.pstate() | (1u << 29));
}

std::string mib_text(const std::vector<int32_t>& mib) {
    std::string s;
    for (size_t i = 0; i < mib.size(); ++i) s += (i ? "." : "") + std::to_string(mib[i]);
    return s;
}

// Value of a sysctl: integer, 64-bit integer, string or raw bytes.
struct SysctlValue {
    std::vector<uint8_t> bytes;
    // kern_newsysctl.c sysctl_io_string(trunc != 0): a short, nonzero buffer
    // receives a NUL-terminated prefix instead of ENOMEM.
    bool truncate = false;
    // Sizes of the SYSCTL_OUT records when a handler emits more than one.
    std::vector<size_t> chunks;
    static SysctlValue i32(int32_t v) { return {std::vector<uint8_t>(reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4)}; }
    static SysctlValue i64(int64_t v) { return {std::vector<uint8_t>(reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 8)}; }
};

SysctlValue str0(const std::string& s) {
    SysctlValue v;
    v.bytes.assign(s.begin(), s.end());
    v.bytes.push_back(0);
    return v;
}

// The host kernel implementation is linked into the runner. Its PE CodeView
// RSDS GUID is a per-build identity, independent of the guest app or device.
std::optional<std::string> kernel_build_uuid() {
#ifdef _WIN32
    const auto* image = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    if (!image) return {};
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return {};
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_DEBUG)
        return {};
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    const auto image_size = nt->OptionalHeader.SizeOfImage;
    if (!dir.VirtualAddress || dir.VirtualAddress >= image_size || dir.Size > image_size - dir.VirtualAddress)
        return {};
    const auto* entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(image + dir.VirtualAddress);
    for (size_t i = 0; i < dir.Size / sizeof(*entries); ++i) {
        const auto& entry = entries[i];
        if (entry.Type != IMAGE_DEBUG_TYPE_CODEVIEW || entry.SizeOfData < 24 || !entry.AddressOfRawData ||
            entry.AddressOfRawData >= image_size || entry.SizeOfData > image_size - entry.AddressOfRawData) continue;
        const auto* data = image + entry.AddressOfRawData;
        if (std::memcmp(data, "RSDS", 4)) continue;
        GUID id;
        std::memcpy(&id, data + 4, sizeof(id));
        if (id == GUID{}) continue;
        char uuid[37];
        std::snprintf(uuid, sizeof(uuid), "%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                      id.Data1, id.Data2, id.Data3, id.Data4[0], id.Data4[1], id.Data4[2], id.Data4[3],
                      id.Data4[4], id.Data4[5], id.Data4[6], id.Data4[7]);
        return uuid;
    }
#endif
    return {};
}

}  // namespace

// kern_mib.c leaves below hw with OID_AUTO. The features are those of the
// commpage. The virtual device has one kind of cores.
struct HardwareLeaf { const char* name; int64_t value; bool wide = false, cpus = false; };
static int64_t feature(uint64_t bit) { return (layout::cpu_capabilities() & bit) != 0; }
constexpr int64_t kPhysicalBytes = socket_abi::physical_bytes;
constexpr int32_t kArgMax = 256 * 1024; // xnu-10002.81.5 bsd/sys/syslimits.h, iOS
const HardwareLeaf hardware_leaves[] = {
    {"physicalcpu", 0, false, true}, {"logicalcpu", 0, false, true}, {"cpu64bit_capable", 1}, {"packages", 1},
    {"cachelinesize", 128, true}, {"l1icachesize", 131072, true}, {"l1dcachesize", 65536, true}, {"l2cachesize", 4194304, true},
    {"tbfrequency", 24000000, true}, {"pagesize32", 16384, true}, {"nperflevels", 1},
    {"perflevel0.physicalcpu", 0, false, true}, {"perflevel0.physicalcpu_max", 0, false, true},
    {"perflevel0.logicalcpu", 0, false, true}, {"perflevel0.logicalcpu_max", 0, false, true},
    {"perflevel0.l1icachesize", 131072}, {"perflevel0.l1dcachesize", 65536}, {"perflevel0.l2cachesize", 4194304},
    {"perflevel0.cpusperl2", 0, false, true},
    {"optional.floatingpoint", 1}, {"optional.arm64", 1}, {"optional.watchpoint", 0}, {"optional.breakpoint", 0},
    {"optional.neon", feature(0x100)}, {"optional.AdvSIMD", feature(0x100)},
    {"optional.neon_hpfp", feature(0x200)}, {"optional.AdvSIMD_HPFPCvt", feature(0x200)},
    {"optional.neon_fp16", feature(8)}, {"optional.arm.FEAT_FP16", feature(8)},
    {"optional.armv8_crc32", feature(0x4000000)}, {"optional.armv8_gpi", feature(0x0000800000000000)},
    {"optional.armv8_1_atomics", feature(0x2000000)}, {"optional.arm.FEAT_LSE", feature(0x2000000)},
    {"optional.arm.FEAT_LSE2", feature(0x0040000000000000)},
    {"optional.armv8_2_fhm", feature(0x4000)}, {"optional.arm.FEAT_FHM", feature(0x4000)},
    {"optional.armv8_2_sha512", feature(0x80000000)}, {"optional.arm.FEAT_SHA512", feature(0x80000000)},
    {"optional.armv8_2_sha3", feature(0x100000000)}, {"optional.arm.FEAT_SHA3", feature(0x100000000)},
    {"optional.armv8_3_compnum", feature(0x200000000)}, {"optional.arm.FEAT_FCMA", feature(0x200000000)},
    {"optional.arm.FEAT_SHA1", feature(0x1000000)}, {"optional.arm.FEAT_SHA256", feature(0x1000000)},
    {"optional.arm.FEAT_AES", feature(0x1000000)}, {"optional.arm.FEAT_PMULL", feature(0x1000000)},
    {"optional.arm.FEAT_FlagM", feature(0x0000010000000000)}, {"optional.arm.FEAT_FlagM2", feature(0x0000020000000000)},
    {"optional.arm.FEAT_DotProd", feature(0x0000040000000000)}, {"optional.arm.FEAT_RDM", feature(0x0000080000000000)},
    {"optional.arm.FEAT_SPECRES", feature(0x0000100000000000)}, {"optional.arm.FEAT_SB", feature(0x0000200000000000)},
    {"optional.arm.FEAT_FRINTTS", feature(0x0000400000000000)}, {"optional.arm.FEAT_LRCPC", feature(0x0001000000000000)},
    {"optional.arm.FEAT_LRCPC2", feature(0x0002000000000000)}, {"optional.arm.FEAT_JSCVT", feature(0x0004000000000000)},
    {"optional.arm.FEAT_PAuth", feature(0x0008000000000000)}, {"optional.arm.FEAT_DPB", feature(0x0010000000000000)},
    {"optional.arm.FEAT_DPB2", feature(0x0020000000000000)}, {"optional.arm.FEAT_CSV2", feature(0x0080000000000000)},
    {"optional.arm.FEAT_CSV3", feature(0x0100000000000000)}, {"optional.arm.FEAT_DIT", feature(0x0200000000000000)},
    {"optional.arm.FEAT_BF16", 0}, {"optional.arm.FEAT_I8MM", 0}, {"optional.arm.FEAT_PAuth2", 0},
    {"optional.arm.FEAT_FPAC", 0}, {"optional.arm.FEAT_ECV", 0},
    // kern_mib.c gUCNormalMem: commpage.c sets it with kHasUCNormalMemory,
    // which cpu_capabilities() does not advertise.
    {"optional.ucnormal_mem", 0},
    // kern_mib.c sysctl_serialdebugmode: no "serial" in our empty kern.bootargs.
    {"serialdebugmode", 0},
    {"use_kernelmanagerd", 0}, // kern_mib.c, !XNU_TARGET_OS_OSX
    // Not in cpu_capabilities(): BTI is a hint here, SSBS is not kept, and an
    // FP exception is not reported at its instruction.
    {"optional.arm.FEAT_BTI", 0}, {"optional.arm.FEAT_SSBS", 0}, {"optional.arm.FP_SyncExceptions", 0},
};

// sysctl_oids() arranged as kern_newsysctl.c sees sysctl__children: each
// list in ascending oid_number order (SYSCTL_OID_FOREACH_NUM_ORDER).
struct OidTreeNode {
    const SysctlOid* oid = nullptr;
    std::map<int32_t, OidTreeNode> children;
    // A CTLTYPE_NODE without a handler; anything else ends a lookup.
    bool plain_node() const { return oid && (oid->kind & 0xf) == 1 && !oid->handler; }
};

static const OidTreeNode& oid_tree() {
    static const OidTreeNode root = [] {
        OidTreeNode tree;
        for (const auto& oid : sysctl_oids()) {
            OidTreeNode* node = &tree;
            for (const int32_t number : oid.mib) node = &node->children[number];
            node->oid = &oid;
        }
        return tree;
    }();
    return root;
}

static const SysctlOid* registered_oid(const std::vector<int32_t>& mib) {
    const OidTreeNode* node = &oid_tree();
    for (const int32_t number : mib) {
        const auto found = node->children.find(number);
        if (found == node->children.end()) return nullptr;
        node = &found->second;
    }
    return node->oid;
}

// kern_newsysctl.c sysctl_sysctl_next_ls. True when an OID follows `name`;
// next[0..len) is filled, as with the XNU return value 0.
static bool next_oid(const OidTreeNode& list, const int32_t* name, size_t namelen, int32_t* next, size_t& len,
                     size_t level) {
    len = level;
    for (const auto& [number, oid] : list.children) {
        *next = number;
        if (!namelen) {
            if (!oid.plain_node()) return true;
            if (oid.children.empty()) continue; // "This node had no children - skip it!"
            if (next_oid(oid, nullptr, 0, next + 1, len, level + 1)) return true;
        } else if (number < *name) {
            continue;
        } else if (number > *name) {
            if (!oid.plain_node()) return true;
            if (next_oid(oid, name + 1, namelen - 1, next + 1, len, level + 1)) return true;
        } else {
            if (!oid.plain_node()) continue;
            if (next_oid(oid, name + 1, namelen - 1, next + 1, len, level + 1)) return true;
        }
        namelen = name ? 1 : 0; // XNU would dereference a null name here; no registered node has only empty children
        len = level;
    }
    return false;
}

// MIB lookup. Values describe the virtual device (see docs: not a hardware
// emulation of a specific iPhone model).
// A sysctl is asked for often (each clock_gettime(CLOCK_MONOTONIC) takes kern.boottime twice): compare without allocating.
static bool is(const std::vector<int32_t>& mib, std::initializer_list<int32_t> name) {
    return std::equal(mib.begin(), mib.end(), name.begin(), name.end());
}

static std::optional<SysctlValue> sysctl_value(Cpu& c, const std::vector<int32_t>& mib) {
    Process& p = c.proc;
    const int32_t ncpu = int32_t(std::max(1u, std::min(8u, std::thread::hardware_concurrency())));
    // xnu-10002.81.5 bsd/vm/vm_unix.c SYSCTL_INT(_vm, OID_AUTO, pagesize).
    if (is(mib, {2, 100})) return SysctlValue::i32(int32_t(GuestMemory::kPage));
    if (is(mib, {0, 100})) return SysctlValue::i32(1); // sysctl.proc_native (OID_AUTO)
    if (is(mib, {0, 101})) return SysctlValue::i32(0x100000c); // sysctl.proc_cputype
    // kern_sysctl.c sysctl_exclaves_status: EXCLAVES_STATUS_NOT_SUPPORTED, the
    // constant of 21D61 too (0xfffffff028273db8).
    if (is(mib, {1, 121})) return SysctlValue::i32(0xff);
    // bsd/dev/arm64/sysctl.c: arm_host_info gives the counts of
    // HOST_BASIC_INFO; virtual_address_size is 64 - T0SZ_BOOT, in 21D61
    // the constant 47 (0xfffffff02837992c).
    if (mib.size() == 3 && mib[0] == 7 && mib[1] == 100 && mib[2] >= 101 && mib[2] <= 104) return SysctlValue::i32(ncpu);
    if (is(mib, {7, 101})) return SysctlValue::i32(47);
    if (is(mib, {7, 102})) return SysctlValue::i64(0); // wake_abstime, see do_sysctl
    if (is(mib, {6, 127}) || is(mib, {6, 128})) {
        // kern_mib.c: uint64_t[10]. cacheconfig is how many processors share
        // the memory, the L1 and the L2; cachesize is the size of each.
        uint64_t table[10] = {uint64_t(ncpu), 1, uint64_t(ncpu)};
        if (mib[1] == 128) table[0] = kPhysicalBytes, table[1] = 65536, table[2] = 4194304;
        const auto bytes = reinterpret_cast<const uint8_t*>(table);
        return SysctlValue{{bytes, bytes + sizeof table}};
    }
    // ml_get_cluster_type_name: one kind of processor is CLUSTER_TYPE_SMP.
    if (is(mib, {6, 119, 110})) return str0("Standard");
    if (mib.size() == 2 && mib[0] == 1) {  // CTL_KERN
        switch (mib[1]) {
        case 1: return str0("Darwin");                                     // KERN_OSTYPE
        case 2: return str0("23.3.0");                                     // KERN_OSRELEASE (iOS 17.3)
        case 3: return SysctlValue::i32(199506);                           // KERN_OSREV
        case 4: return str0(kKernelVersion);                              // KERN_VERSION
        case 10: {                                                         // KERN_HOSTNAME
            // kern_sysctl.c sysctl_hostname (!XNU_TARGET_OS_OSX): a task that
            // is neither a platform binary nor entitled to the user-assigned
            // device name reads "localhost"; sysctl_io_string truncates.
            const auto& sig = p.executable_signature;
            const auto entitled = sig ? signed_boolean_entitlement(*sig,
                "com.apple.developer.device-information.user-assigned-device-name") : std::optional<bool>(false);
            if (!entitled) return std::nullopt;
            auto v = str0(*entitled ? "ipa-runner" : "localhost");
            v.truncate = true;
            return v;
        }
        // kern_sysctl.c SYSCTL_INT(_kern, KERN_HOSTID): the kernel's hostid,
        // never set on iOS (initial value 0).
        case 11: return SysctlValue::i32(0);                               // KERN_HOSTID
        // param.c and unix_startup.c: the xsmall iPhoneOS configuration clips
        // desiredvnodes to CONFIG_VNODES (1024). osfmk startup.c scales a
        // 3..8 GB device by 2: maxproc NPROC (1000) * 2, maxprocperuid 2/3 of it.
        case 5: return SysctlValue::i32(1024);                             // KERN_MAXVNODES
        case 6: return SysctlValue::i32(2000);                             // KERN_MAXPROC
        case 30: return SysctlValue::i32(1333);                            // KERN_MAXPROCPERUID
        case 9: return SysctlValue::i32(0);      // KERN_SECURELVL: kern_sysctl.c, not INSECURE
        case 12: {                               // KERN_CLOCKRATE: kern_clock.c sysctl_clockrate
            const int32_t info[5] = {100, 10000, 0, 100, 100}; // hz, tick, tickadj, stathz, profhz
            const auto bytes = reinterpret_cast<const uint8_t*>(info);
            return SysctlValue{{bytes, bytes + sizeof info}};
        }
        case 22: return str0("");                // KERN_NISDOMAINNAME: domainname is never set
        // sysctl_usrstack: the low 32 bits of p->user_stack.
        case 35: return SysctlValue::i32(int32_t(c.thread.stack_low + c.thread.stack_size)); // KERN_USRSTACK32
        // MASTER xsmall: CONFIG_AIO_MAX, CONFIG_AIO_PROCESS_MAX, CONFIG_AIO_THREAD_COUNT.
        case 46: return SysctlValue::i32(20);                              // KERN_AIOMAX
        case 47: return SysctlValue::i32(8);                               // KERN_AIOPROCMAX
        case 48: return SysctlValue::i32(2);                               // KERN_AIOTHREADS
        // Process and thread flags this kernel never sets: P_LDELAYTERM,
        // P_LRAGE_VNODES / UT_RAGE_VNODES, P_CHECKOPENEVT; RB_SAFEBOOT.
        case 53: case 68: case 70: case 66: return SysctlValue::i32(0);
        case 54: return SysctlValue::i32(0);     // KERN_SHREG_PRIVATIZABLE: not implemented by XNU
        case 64: return SysctlValue::i32(0);     // KERN_SPECULATIVE_READS: vfs_cluster.c default
        case 62: {                               // KERN_PROCNAME: p_name, 2 * MAXCOMLEN, truncating
            const auto& path = p.files.executable_path;
            auto v = str0(path.substr(path.find_last_of('/') + 1).substr(0, 32));
            v.truncate = true;
            return v;
        }
        case 14: break;                                                    // KERN_PROC: needs arguments
        case 7: return SysctlValue::i32(10240);                            // KERN_MAXFILES
        case 29: return SysctlValue::i32(KernelFiles::max_files_per_process); // KERN_MAXFILESPERPROC
        case 59: return SysctlValue::i64(int64_t(c.thread.stack_low + c.thread.stack_size));  // KERN_USRSTACK64
        case 65: return str0("21D61");                                     // KERN_OSVERSION
        case 8: return SysctlValue::i32(kArgMax);                          // KERN_ARGMAX
        case 17: return SysctlValue::i32(200112);                          // KERN_POSIX1
        case 18: return SysctlValue::i32(16);                              // KERN_NGROUPS
        case 19: case 20: return SysctlValue::i32(1);                      // KERN_JOB_CONTROL, KERN_SAVED_IDS
        default: break;
        }
    }
    if (mib.size() == 2 && mib[0] == 6) {  // CTL_HW
        switch (mib[1]) {
        case 1: return str0(p.opts.display.product_type[0] ? p.opts.display.product_type : device_model); // HW_MACHINE
        case 2: return str0(p.opts.display.hardware_model[0] ? p.opts.display.hardware_model : "D84AP"); // HW_MODEL
        case 3: return SysctlValue::i32(ncpu);                             // HW_NCPU
        case 4: return SysctlValue::i32(1234);                             // HW_BYTEORDER (little endian)
        // XNU 10002.81.5 kern_mib.c registers HW_PHYSMEM with SYSCTL_COMPAT_UINT.
        // sysctl_handle_int reads the low word of arm64 mem_size.
        case 5: return SysctlValue::i32(static_cast<int32_t>(kPhysicalBytes)); // HW_PHYSMEM
        case 7: return SysctlValue::i32(16384);                            // HW_PAGESIZE
        // ARM ml_cpu_get_info_type (machine_routines_common.c): the legacy
        // vector_unit field is zero and ARMv8 l2_settings is one.
        case 13: return SysctlValue::i32(0);
        case 19: return SysctlValue::i32(1);
        case 24: return SysctlValue::i64(kPhysicalBytes);                   // HW_MEMSIZE
        case 25: return SysctlValue::i32(ncpu);                            // HW_AVAILCPU
        case 100: return SysctlValue::i64(16384);                         // kern_mib.c pagesize (OID_AUTO, QUAD)
        case 16: return SysctlValue::i32(128);                             // HW_CACHELINE
        case 17: return SysctlValue::i32(131072);                          // HW_L1ICACHESIZE, of the efficiency cores
        case 18: return SysctlValue::i32(65536);                           // HW_L1DCACHESIZE
        case 20: return SysctlValue::i32(4194304);                         // HW_L2CACHESIZE
        case 23: return SysctlValue::i32(24000000);                        // HW_TB_FREQ
        default: break;
        }
    }
    if (mib.size() >= 2 && mib[0] == 6) {
        const auto* oid = registered_oid(mib);
        if (oid && oid->hardware_leaf >= 0 && size_t(oid->hardware_leaf) < std::size(hardware_leaves)) {
            const auto& leaf = hardware_leaves[oid->hardware_leaf];
            if (leaf.cpus) return SysctlValue::i32(ncpu);
            return leaf.wide ? SysctlValue::i64(leaf.value) : SysctlValue::i32(int32_t(leaf.value));
        }
    }
    (void)p;
    return std::nullopt;
}

constexpr uint32_t kLaunchd = 1; // the parent of every App

static SysctlValue process_info(Process& task) {
    // xnu-10002.81.5 bsd/kern/kern_sysctl.c fill_user64_{externproc,eproc}:
    // begin with a zeroed user64_kinfo_proc. arm64 offsets from
    // bsd/sys/{proc_internal,sysctl}.h, checked with clang's record layout.
    SysctlValue v{std::vector<uint8_t>(648)};
    auto put = [&](size_t at, auto value) { std::memcpy(v.bytes.data() + at, &value, sizeof value); };
    put(0, task.start_time_us / 1000000);
    put(8, int32_t(task.start_time_us % 1000000));
    put(32, uint32_t(0x4004)); // proc.h P_EXEC | P_LP64
    put(36, uint8_t(2));       // SRUN
    put(40, int32_t(task.pid));
    uint32_t ignored = 0, caught = 0;
    {
        std::lock_guard lock(task.kernel.bsd_mutex);
        // bsd/kern/kern_sig.c siginit/setsigvec, bsd/sys/signalvar.h sigprop.
        for (unsigned sig = 1; sig < 32; ++sig) {
            auto handler = task.kernel.sigactions[sig].handler;
            if (signal_ignored(sig, handler)) ignored |= 1u << (sig - 1);
            if (handler > 1) caught |= 1u << (sig - 1);
        }
    }
    put(232, ignored);
    put(236, caught);
    const auto& path = task.files.executable_path;
    auto name = path.substr(path.find_last_of('/') + 1);
    std::memcpy(v.bytes.data() + 243, name.data(), std::min<size_t>(16, name.size()));
    // One guest credential with one group (sys/sysctl.h eproc: e_pcred
    // p_ruid, p_svuid, p_rgid, p_svgid; e_ucred cr_uid, cr_groups[0]), no
    // controlling tty.
    for (auto at : {392, 396, 420}) put(at, task.euid());
    for (auto at : {400, 404, 428}) put(at, task.egid());
    put(416, uint32_t(1));
    put(424, int16_t(1));
    put(560, kLaunchd); // e_ppid
    put(564, uint32_t(task.pid)); // e_pgid (process_calls.cpp)
    put(612, int32_t(2)); // e_flag: EPROC_SLEADER
    put(572, int32_t(-1)); // NODEV
    return v;
}

static std::optional<std::vector<int32_t>> sysctl_oid(const std::string& key);

// kern_sysctl.c sysctl_procargsx(argc_yes=1). Read the calling task's live
// exec string area. The short-buffer ABI returns a suffix with page-dependent
// trailing zeros, not a prefix of argv.
static bool self_procargs(Cpu& c, IpcDomain& domain, const std::vector<int32_t>& mib) {
    if (c.x(4)) return fail(c, 1 /* EPERM */), true;
    if (mib.size() < 3) return fail(c, kDarwinEINVAL), true;
    if (uint32_t(mib[2]) != c.proc.pid) {
        std::lock_guard lock(domain.mutex);
        if (!domain.live_tasks.contains(uint32_t(mib[2]))) return fail(c, kDarwinEINVAL), true;
        c.fault("kern.procargs2 for another live task is not implemented", c.pc()-4, 0);
        return true;
    }
    const auto payload = c.proc.exec_args_length;
    if (!payload) return fail(c, kDarwinEINVAL), true;
    uint64_t length = (payload + sizeof(int32_t) + 3) & ~uint64_t(3);
    const auto out = c.x(2), lenp = c.x(3);
    if (out) {
        auto capacity = lenp ? c.proc.mem.load<uint64_t>(lenp) : std::optional<uint64_t>{0};
        if (!capacity) return fail(c, kDarwinEFAULT), true;
        if (*capacity <= 4 || *capacity - 4 > kArgMax) return fail(c, kDarwinEINVAL), true;
        const uint64_t n = std::min(payload, *capacity - 4);
        std::vector<uint8_t> result(4 + n);
        std::memcpy(result.data(), &c.proc.exec_argc, 4);
        const auto padding = n == payload ? 0 : std::min(n, GuestMemory::page_ceil(n) - n);
        if (n > padding && !c.proc.mem.read(c.proc.exec_args_start + payload - n, result.data()+4, n-padding))
            return fail(c, 5 /* EIO */), true;
        length = result.size();
        if (!c.proc.mem.write(out, result.data(), length)) return fail(c, kDarwinEFAULT), true;
    }
    if (lenp && !c.proc.mem.store(lenp, length)) return fail(c, kDarwinEFAULT), true;
    ok(c, 0);
    return true;
}

// The fixed CTL_KERN numbers below OID_AUTO_START (100), as the iPhoneOS
// RELEASE kernel registers them: xnu-10002.81.5 bsd/sys/sysctl.h numbers,
// config/MASTER.arm64.iPhoneOS (xsmall; BSD_RELEASE has no netboot, coredump,
// sysv or COUNT_SYSCALLS; kern.nx is DEVELOPMENT || DEBUG; kern.procargs is
// XNU_TARGET_OS_OSX). kern_newsysctl.c sysctl_root: an unknown number or a
// handlerless node is ENOENT, a leaf with extra components EISDIR, a write to
// a read-only leaf EPERM, and a write by a non-root caller to a leaf without
// CTLFLAG_ANYBODY EPERM before the handler runs. A value of nothing means the
// leaf's read continues to the ordinary path (sysctl_value or a later branch).
struct BootTime { int64_t sec; int32_t usec, pad; }; // bsd/sys/_types/_user64_timeval.h
static BootTime boot_time() {
    const int64_t us = virtual_boot_us(); // shared_cache.h
    return {us / 1000000, int32_t(us % 1000000), 0};
}

// The virtual PMU RTC (32768 Hz) at a 24 MHz counter value; it never sleeps.
static uint64_t virtual_rtc_ticks(uint64_t now) {
    return now / 24000000 * 32768 + now % 24000000 * 32768 / 24000000;
}

static std::optional<bool> legacy_kern_sysctl(Cpu& c, const std::vector<int32_t>& mib) {
    const uint64_t oldp = c.x(2), oldlenp = c.x(3), newp = c.x(4), newlen = c.x(5);
    const int32_t n = mib[1];
    switch (n) {
    case 13: case 15: case 16: case 23: case 25: case 26: case 27: case 28: case 31: case 33:
    case 34: case 36: case 38: case 39: case 40: case 41: case 42: case 43: case 44: case 45:
    case 50: case 51: case 52: case 55: case 56: case 57: case 60: case 63: case 67:
        return fail(c, kDarwinENOENT), true;
    // Handlerless nodes: proc, ipc, posix, tfp, tty.
    case 14: case 32: case 58: case 61: case 69:
        if (mib.size() == 2) return fail(c, kDarwinENOENT), true;
        return std::nullopt;
    case 24: // kdebug.c: CTLTYPE_NODE | CTLFLAG_RD with kdebug_sysctl
        if (newp) return fail(c, 1 /* EPERM */), true;
        if (mib.size() == 2) return fail(c, 45 /* ENOTSUP: no operation */), true;
        return std::nullopt;
    case 49: return std::nullopt; // procargs2 is a node with a handler
    default: break;
    }
    if (n >= 72) return fail(c, kDarwinENOENT), true; // below OID_AUTO_START, unregistered
    if (mib.size() != 2) return fail(c, 21 /* EISDIR */), true;
    if (n == 71) {
        // kern_sysctl.c sysctl_handle_kern_threadname (CTLFLAG_ANYBODY). The
        // length is strlen of the uthread's name, or MAXTHREADNAMESIZE - 1
        // before one is allocated; the name is copied without its NUL.
        auto& thread = c.thread;
        uint64_t len = 0;
        if (oldlenp) {
            auto stored = c.proc.mem.load<uint64_t>(oldlenp);
            if (!stored) return fail(c, kDarwinEFAULT), true;
            len = *stored;
        }
        const size_t current = thread.bsd_name_allocated
            ? std::find(thread.bsd_name.begin(), thread.bsd_name.end(), '\0') - thread.bsd_name.begin()
            : thread.bsd_name.size() - 1;
        if (oldp) {
            if (len < current) {
                if (oldlenp && !c.proc.mem.store<uint64_t>(oldlenp, 0)) return fail(c, kDarwinEFAULT), true;
                return fail(c, kDarwinENOMEM), true;
            }
            if (thread.bsd_name_allocated && current && !c.proc.mem.write(oldp, thread.bsd_name.data(), current))
                return fail(c, kDarwinEFAULT), true;
        }
        if (newp) {
            if (newlen > thread.bsd_name.size() - 1) return fail(c, 63 /* ENAMETOOLONG */), true;
            decltype(thread.bsd_name) name{};
            if (newlen && !c.proc.mem.read(newp, name.data(), size_t(newlen))) return fail(c, kDarwinEFAULT), true;
            thread.bsd_name = name;
            thread.bsd_name_allocated = true;
        }
        if (oldlenp && !c.proc.mem.store<uint64_t>(oldlenp, current)) return fail(c, kDarwinEFAULT), true;
        ok(c, 0);
        return true;
    }
    if (newp) {
        // procname, rage_vnode and check_openevt are CTLFLAG_ANYBODY; their
        // handlers change process state this kernel does not keep yet.
        if (n == 62 || n == 68 || n == 70) {
            c.fault("sysctl write to " + mib_text(mib) + " is not implemented", c.pc() - 4, 0);
            return true;
        }
        return fail(c, 1 /* EPERM */), true;
    }
    // kern_symfile.c get_kernel_symfile returns KERN_FAILURE (5), which
    // sysctl_symfile passes on as the error: EIO.
    if (n == 37) return fail(c, 5 /* EIO */), true;
    return std::nullopt;
}

// xnu-10002.81.5 kern_newsysctl.c sysctl_io_number and sysctl_new_user.
// Call only after SYSCTL_OUT succeeds.
static int sysctl_in_int(Cpu& c, uint64_t newp, uint64_t newlen, int32_t& value) {
    if (newlen == 8) {
        const auto wide = c.proc.mem.load<int64_t>(newp);
        if (!wide) return kDarwinEFAULT;
        if (*wide != int32_t(*wide)) return 34; // ERANGE
        value = int32_t(*wide);
    } else {
        if (newlen < 4) return kDarwinEINVAL;
        const auto narrow = c.proc.mem.load<int32_t>(newp);
        if (!narrow) return kDarwinEFAULT;
        value = *narrow;
    }
    return 0;
}

// IOPMrootDomain::initializeBootSessionUUID calls uuid_generate / uuid_unparse_upper once for each boot, and
// kern_exec.c exe_boothash_salt_generate reads the salt then. An IpcDomain is our virtual boot lifetime, including
// the App and its services: kern.boottime starts with it as well.
BootSession boot_session(IpcDomain& domain, std::string& error) {
    std::lock_guard lock(domain.boot_mutex);
    if (domain.boot_session) return *domain.boot_session;
    BootSession session;
    std::array<uint8_t, 20> bytes;
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, bytes.data(), ULONG(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG)) {
        error = "cannot generate virtual boot session UUID";
        return {};
    }
#else
    std::random_device random;
    for (auto& byte : bytes) byte = uint8_t(random());
#endif
    // libkern/uuid/uuid.c uuid_generate_random, RFC 4122 variant 1/v4.
    bytes[6] = (bytes[6] & 0x0f) | 0x40;
    bytes[8] = (bytes[8] & 0x3f) | 0x80;
    constexpr char hex[] = "0123456789ABCDEF";
    size_t at = 0;
    for (size_t i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) session.uuid[at++] = '-';
        session.uuid[at++] = hex[bytes[i] >> 4];
        session.uuid[at++] = hex[bytes[i] & 15];
    }
    std::memcpy(&session.salt, bytes.data() + 16, sizeof session.salt);
    return *(domain.boot_session = session);
}

void sample_load_average(IpcDomain& domain, uint64_t now) {
    constexpr uint64_t period = 5ull * 24000000, tick = 24000000 / 8; // SCHED_TICK_SHIFT 3
    constexpr uint32_t cexp[3] = {1884, 2014, 2036}, scale = 1000;    // LOAD_SCALE
    constexpr uint32_t fract[3] = {975, 995, 997};                    // sched_average.c: 5, 30 and 60 seconds
    if (now < domain.load_average_deadline && now < domain.mach_load_deadline) return;
    uint32_t nrun = 0;
    for (const auto& [pid, task] : domain.live_tasks) {
        for (const auto& thread : task->threads()) {
            int suspended = 0;
            if (thread->run_state(suspended) == 1) ++nrun;
        }
    }
    if (now >= domain.load_average_deadline) {
        const uint64_t invokes = std::min<uint64_t>(8, 1 + (now - domain.load_average_deadline) / period);
        for (uint64_t k = 0; k < invokes; ++k)
            for (int i = 0; i < 3; ++i)
                domain.load_average[i] = (cexp[i] * domain.load_average[i] + nrun * 2048u * (2048u - cexp[i])) >> 11;
        domain.load_average_deadline = now + period;
    }
    if (now >= domain.mach_load_deadline) {
        // compute_averages runs eight times a second there. Here somebody has to ask, and
        // the threads of that moment stand for the time since, up to a minute of it.
        const uint32_t cpus = std::clamp(std::thread::hardware_concurrency(), 1u, 8u), load = nrun * scale;
        const uint32_t factor = nrun > cpus ? cpus * scale / (nrun + 1) : (cpus - nrun) * scale;
        const uint64_t ticks = std::min<uint64_t>(480, 1 + (now - domain.mach_load_deadline) / tick);
        for (uint64_t k = 0; k < ticks; ++k)
            for (int i = 0; i < 3; ++i) {
                domain.mach_load[i] = (domain.mach_load[i] * fract[i] + load * (scale - fract[i])) / scale;
                domain.mach_factor[i] = (domain.mach_factor[i] * fract[i] + factor * (scale - fract[i])) / scale;
            }
        domain.mach_load_deadline = now + tick;
    }
}

// xnu-10002.81.5 kern_memorystatus.c: syscall 453 and the sysctl
// expose the same unsigned int. Sample the guest pages as for HOST_VM_INFO.
static std::optional<uint32_t> memory_status_level(Cpu& c, IpcDomain& domain) {
    std::array<uint64_t, 15> counts{};
    uint64_t external = 0;
    if (!domain.count_vm(counts, external, c.proc.mem)) {
        c.fault("kern.memorystatus_level: could not count guest VM pages", c.pc() - 4, 0);
        return {};
    }
    constexpr auto total = uint64_t(kPhysicalBytes) / GuestMemory::kPage;
    return uint32_t(std::min(total, counts[0] + external + counts[12]) * 100 / total);
}

static bool do_sysctl(Cpu& c, IpcDomain& domain, std::vector<int32_t> mib) {
    const uint64_t oldp = c.x(2), oldlenp = c.x(3), newp = c.x(4);
    std::optional<SysctlValue> v;
    // A handler's SYSCTL_IN, which follows its SYSCTL_OUT: run after the old
    // value has been copied out without error. Returns an errno.
    std::function<int()> commit;
    static const std::vector<int32_t> sandbox_audio_active{100, 100, 101, 100};
    // kern_newsysctl.c sysctl_root checks CTLFLAG_WR even for root.
    if (newp && mib.size() >= 2 && mib[0] == 6) {
        const auto* oid = registered_oid(mib);
        if (oid && oid->hardware_leaf >= 0 && !(oid->kind & 0x40000000u)) return fail(c, 1 /* EPERM */), true;
    }
    // xnu-10002.81.5 IOPMrootDomain.cpp sysctl_wakereason: the OID
    // exists, but without a root domain or a wake event its handler
    // returns ENOENT. bsd/dev/arm64/sysctl.c exports wake_abstime,
    // initialized to zero in arm/cpu_common.c until the first wake.
    if (is(mib, {1, 122})) return fail(c, newp ? 1 : kDarwinENOENT), true;
    if (newp && is(mib, {1, 123})) return fail(c, 1 /* EPERM */), true;
    if (newp && (is(mib, {7, 102}) || is(mib, {2, 100}))) return fail(c, 1), true;
    // The write authorization below is the non-root caller's (EPERM before a
    // handler without CTLFLAG_ANYBODY). A superuser's write reaches handlers
    // this kernel does not have, apart from the implemented writes below.
    // CTL_UNSPEC queries (sysctl.name2oid and the like) take
    // their input as "new".
    // kern.grade_cputype takes its input as "new" and changes nothing.
    if (newp && c.proc.euid() == 0 && !mib.empty() && mib[0] != 0 && !(mib.size() == 2 && mib[0] == 1 && mib[1] == 71) &&
        mib != sandbox_audio_active && mib != std::vector<int32_t>{1, 119} && mib != std::vector<int32_t>{1, 120} &&
        mib != std::vector<int32_t>{3, 100, 100}) {
        c.fault("sysctl write to " + mib_text(mib) + " by the superuser is not implemented", c.pc() - 4, 0);
        return true;
    }
    if (mib.size() >= 2 && mib[0] == 1 && mib[1] == 49) return self_procargs(c, domain, mib);
    // kern_newsysctl.c sysctl_root over the registered tree: naming a node
    // without a handler is ENOENT, components past a leaf are EISDIR. A
    // number this tree lacks continues to the fixed-number handling below.
    {
        const OidTreeNode* node = &oid_tree();
        size_t used = 0;
        while (used < mib.size()) {
            const auto found = node->children.find(mib[used]);
            if (found == node->children.end()) break;
            node = &found->second;
            ++used;
            if (!node->plain_node()) break;
        }
        if (node->oid && node->plain_node() && used == mib.size()) return fail(c, kDarwinENOENT), true;
        if (node->oid && !node->plain_node() && (node->oid->kind & 0xf) != 1 && used < mib.size())
            return fail(c, 21 /* EISDIR */), true;
    }
    if (mib.size() >= 2 && mib[0] == 0 && mib[1] <= 4 && mib[1] != 3) {
        // sysctl.debug, sysctl.name, sysctl.next, sysctl.oidfmt: read-only.
        if (newp) return fail(c, 1 /* EPERM */), true;
        const int32_t* name = mib.data() + 2;
        const size_t namelen = mib.size() - 2;
        std::array<int32_t, 12> padded{}; // the rest of sysctl()'s name[CTL_MAXNAME]
        std::copy(mib.begin() + 2, mib.end(), padded.begin());
        if (mib[1] == 0) {
            // sysctl_sysctl_debug dumps the tree to the kernel log and
            // returns ENOENT.
            return fail(c, kDarwinENOENT), true;
        } else if (mib[1] == 1) {
            // sysctl_sysctl_name: one SYSCTL_OUT per component (a dot before
            // all but the first), numbers once the tree ends, then a NUL.
            SysctlValue out;
            const auto emit = [&](const std::string& text) {
                out.bytes.insert(out.bytes.end(), text.begin(), text.end());
                out.chunks.push_back(text.size());
            };
            const OidTreeNode* list = &oid_tree();
            for (size_t i = 0; i < namelen;) {
                if (!list) {
                    if (!out.bytes.empty()) emit(".");
                    emit(std::to_string(name[i]));
                    ++i;
                    continue;
                }
                const OidTreeNode* deeper = nullptr;
                if (const auto found = list->children.find(name[i]); found != list->children.end()) {
                    if (!out.bytes.empty()) emit(".");
                    emit(found->second.oid->name + std::string(found->second.oid->name).rfind('.') + 1);
                    ++i;
                    if (found->second.plain_node()) deeper = &found->second;
                }
                list = deeper;
            }
            out.bytes.push_back(0);
            out.chunks.push_back(1);
            v = std::move(out);
        } else if (mib[1] == 2) {
            // sysctl_sysctl_next: ENOENT past the last registered leaf.
            std::array<int32_t, 12> next{};
            size_t len = 0;
            if (!next_oid(oid_tree(), padded.data(), namelen, next.data(), len, 1)) return fail(c, kDarwinENOENT), true;
            const auto* bytes = reinterpret_cast<const uint8_t*>(next.data());
            v = SysctlValue{{bytes, bytes + len * sizeof(int32_t)}};
        } else {
            // sysctl_sysctl_oidfmt: the oid_kind, then oid_fmt with its NUL;
            // ENOENT for an unknown name or an OID without a format.
            const OidTreeNode* node = &oid_tree();
            size_t used = 0;
            while (true) {
                if (used >= padded.size()) return fail(c, kDarwinENOENT), true;
                const auto found = node->children.find(padded[used]);
                if (found == node->children.end()) return fail(c, kDarwinENOENT), true;
                node = &found->second;
                ++used;
                if (!node->plain_node()) {
                    if ((node->oid->kind & 0xf) != 1 && used != namelen) return fail(c, 21 /* EISDIR */), true;
                    break;
                }
                if (used == namelen) break;
            }
            if (!node->oid->fmt) return fail(c, kDarwinENOENT), true;
            SysctlValue out;
            const auto* kind = reinterpret_cast<const uint8_t*>(&node->oid->kind);
            out.bytes.assign(kind, kind + sizeof(uint32_t));
            out.bytes.insert(out.bytes.end(), node->oid->fmt, node->oid->fmt + std::strlen(node->oid->fmt) + 1);
            out.chunks = {sizeof(uint32_t), std::strlen(node->oid->fmt) + 1};
            v = std::move(out);
        }
        (void)name;
    }
    // kern_mib.c and the 21D61 CTL_HW OID table omit DISKNAMES, DISKSTATS,
    // FLOATINGPT and MACHINE_ARCH. Lookup fails before checking write access.
    if (mib.size() >= 2 && mib[0] == 6 && (mib[1] == 8 || mib[1] == 9 || mib[1] == 11 || mib[1] == 12))
        return fail(c, kDarwinENOENT), true;
    // The fixed CTL_HW leaves in kern_mib.c are all read-only. A leaf with
    // extra components gives EISDIR in kern_newsysctl.c before dispatch.
    if (mib.size() >= 2 && mib[0] == 6 && mib[1] >= 1 && mib[1] <= 27) {
        if (mib.size() != 2) return fail(c, 21 /* EISDIR */), true;
        if (newp) return fail(c, 1 /* EPERM */), true;
        // IOPlatformExpert.cpp PEGetPlatformEpoch returns -1 without a
        // platform expert. kern_mib.c returns EINVAL for that case and for
        // the ARM ml_cpu_get_info_type L3 size sentinel UINT32_MAX.
        if (mib[1] == 10 || mib[1] == 21 || mib[1] == 22) return fail(c, kDarwinEINVAL), true;
        // sysctl_bus_frequency and sysctl_cpu_frequency on arm64 RELEASE.
        if (mib[1] == 14 || mib[1] == 15) return fail(c, kDarwinENOENT), true;
    }
    if (mib.size() >= 2 && mib[0] == 1 && mib[1] >= 1 && mib[1] < 100)
        if (auto handled = legacy_kern_sysctl(c, mib)) return *handled;
    if (is(mib, {1, 8}) && newp) return fail(c, 1 /* EPERM */), true;
    if (v) {
        // Produced by the sysctl.* handlers above.
    } else if (is(mib, {0, 3})) {
        // xnu-10002.81.5 kern_newsysctl.c sysctl_sysctl_name2oid(): input
        // is counted, need not be NUL terminated; one trailing dot is allowed.
        const auto length = c.x(5);
        if (!length) return fail(c, kDarwinENOENT), true;
        if (length >= 1024) return fail(c, 63), true;
        std::string key(size_t(length), '\0');
        if (!c.proc.mem.read(newp, key.data(), key.size())) return fail(c, kDarwinEFAULT), true;
        const auto oid = sysctl_oid(key);
        if (!oid) {
            c.fault("sysctl name '" + key + "' is not implemented", c.pc() - 4, 0);
            return true;
        }
        if (oid->empty()) return fail(c, kDarwinENOENT), true;
        const auto* data = reinterpret_cast<const uint8_t*>(oid->data());
        v = SysctlValue{{data, data + oid->size() * sizeof(int32_t)}};
    } else if (mib == sandbox_audio_active) {
        // 21D61 com.apple.security.sandbox OID 0xfffffff02a769c18:
        // CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY, registered before
        // sentinel (0xfffffff02a160128). Its handler 0xfffffff028274b40 is
        // sysctl_handle_int on the kext's int (initially 0): the old value
        // out, then a 4-byte new value, or an 8-byte one that must fit an int
        // (ERANGE). The CoreAudio HAL sets it while audio I/O runs; nothing
        // in this kernel suspends tasks by it.
        const uint64_t newlen = c.x(5);
        {
            std::lock_guard lock(domain.mutex);
            v = SysctlValue::i32(domain.sandbox_audio_active);
        }
        if (newp) commit = [&c, &domain, newp, newlen]() -> int {
            int32_t value;
            if (const int error = sysctl_in_int(c, newp, newlen, value)) return error;
            std::lock_guard lock(domain.mutex);
            domain.sandbox_audio_active = value;
            return 0;
        };
    } else if (mib.size() >= 4 && mib[0] == 100 && mib[1] == 100 && mib[2] == 101 && mib[3] == 101) {
        // 21D61 com.apple.security.sandbox: read-only CTLTYPE_STRING OID at
        // 0xfffffff02a769c80, arg1 0xfffffff027d933c0, arg2 13. Initialization
        // at 0xfffffff02a1605d4..608 fills the .sb-XXXXXXXX suffix with a
        // random uint32 formatted as %08x. The namespace is shared by this
        // virtual kernel; it is neither a device identifier nor a token.
        if (mib.size() != 4) return fail(c, 21 /* EISDIR */), true;
        if (newp) return fail(c, 1 /* EPERM */), true;
        std::lock_guard lock(domain.mutex);
        if (!domain.sandbox_sentinel) {
            uint32_t random;
#ifdef _WIN32
            if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&random), sizeof random, BCRYPT_USE_SYSTEM_PREFERRED_RNG)) {
                c.fault("cannot generate sandbox extension sentinel", c.pc() - 4, 0);
                return true;
            }
#else
            random = std::random_device{}();
#endif
            std::array<char, 13> sentinel{};
            std::snprintf(sentinel.data(), sentinel.size(), ".sb-%08x", random);
            domain.sandbox_sentinel = sentinel;
        }
        v = str0(domain.sandbox_sentinel->data());
    } else if (mib.size() >= 4 && mib[0] == 100 && mib[1] == 100 && mib[2] == 102 &&
               mib[3] >= 100 && mib[3] <= 106 && mib[3] != 105) {
        // 21D61 AppleMobileFileIntegrity, read-only ints (CTLFLAG_RD: a new
        // value is EPERM in sysctl_root before the handler):
        // developer_mode_status (its own handler) is Developer Mode, off on
        // this virtual device as on any device until enabled in Settings;
        // developer_mode_resolved (sysctl_handle_int on the kext's int) is 1
        // once AMFI has settled that state at boot; trust_cache_interface is
        // sysctl_handle_int with arg1 NULL and arg2 3: the constant 3. The
        // launch constraint leaves read the kext's __DATA_CONST,__const ints
        // (kernelcache file offsets 0xb4f764/768/76c): enforced 1, third
        // party 0, ConstraintCategory types 3.
        if (mib.size() != 4) return fail(c, 21 /* EISDIR */), true;
        if (newp) return fail(c, 1 /* EPERM */), true;
        static constexpr int32_t values[] = {0, 1, 1, 0, 3, 0, 3};
        v = SysctlValue::i32(values[mib[3] - 100]);
    } else if (mib.size() >= 4 && mib[0] == 100 && mib[1] == 100 && mib[2] == 102 && mib[3] == 105) {
        // launch_env_logging: CTLFLAG_RW without CTLFLAG_ANYBODY, so
        // sysctl_root asks proc_suser for a new value (EPERM otherwise);
        // the handler is sysctl_handle_int on the kext's zeroed int.
        if (mib.size() != 4) return fail(c, 21 /* EISDIR */), true;
        if (newp && c.proc.euid() != 0) return fail(c, 1 /* EPERM */), true;
        const uint64_t newlen = c.x(5);
        {
            std::lock_guard lock(domain.mutex);
            v = SysctlValue::i32(domain.amfi_launch_env_logging);
        }
        if (newp) commit = [&c, &domain, newp, newlen]() -> int {
            int32_t value;
            if (newlen == 8) {
                const auto wide = c.proc.mem.load<int64_t>(newp);
                if (!wide) return kDarwinEFAULT;
                if (*wide != int32_t(*wide)) return 34; // ERANGE
                value = int32_t(*wide);
            } else {
                if (newlen < 4) return kDarwinEINVAL; // sysctl_new_user
                const auto narrow = c.proc.mem.load<int32_t>(newp);
                if (!narrow) return kDarwinEFAULT;
                value = *narrow;
            }
            std::lock_guard lock(domain.mutex);
            domain.amfi_launch_env_logging = value;
            return 0;
        };
    } else if (is(mib, {100,100,100})) {
        // xnu-10002.81.5 bsd/kern/lockdown_mode.c sets this read-only int
        // from NVRAM at boot, initially zero. This virtual device has no
        // lockdown-mode NVRAM setting.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue::i32(0);
    } else if (mib.size() >= 3 && mib[0] == 1 && mib[1] == 14) {
        // kern_sysctl.c sysctl_prochandle and its filters: one argument, or
        // none for KERN_PROC_ALL (0); whole records only, five extra slots on a
        // size query. An App sees only itself.
        if (newp) return fail(c, 1), true;
        const int command = mib[2];
        if (command < 0 || command == 3 || command > 7) return fail(c, kDarwinENOENT), true; // SESSION has no node
        if (mib.size() != 4 && !(mib.size() == 3 && !command)) return fail(c, kDarwinEINVAL), true;
        if (command == 7) return fail(c, 45 /* ENOTSUP */), true; // LCID
        const int wanted = mib.size() == 4 ? mib[3] : 0;
        const bool listed = !command || (command == 1 && wanted == int(c.proc.pid)) || (command == 2 && wanted == int(c.proc.pid)) || // ALL, PID, PGRP
                            (command == 5 && uint32_t(wanted) == c.proc.euid()) || (command == 6 && uint32_t(wanted) == c.proc.audit_token[3]); // UID, RUID
        v = listed ? process_info(c.proc) : SysctlValue{}; // TTY (4): no controlling terminal
        // xnu-10002.81.5 bsd/kern/kern_sysctl.c:713,868, sysdoproc_filt_KERN_PROC_PID
        // matches the requested PID, not just the caller. Give the audio
        // service visibility of its App client for that lookup only. 21D61
        // MediaExperience 0x1995f3e20 falls back to kp_proc.p_comm when
        // RunningBoard has no bundle for a recording session's displayID.
        if (command == 1 && !listed && c.proc.audio_hal && domain.microphone) {
            std::lock_guard lock(domain.mutex);
            const auto it = domain.live_tasks.find(uint32_t(wanted));
            if (it != domain.live_tasks.end() && it->second->foreground_application && !it->second->exiting)
                v = process_info(*it->second);
        }
        if (!oldp) v->bytes.resize(v->bytes.size() + 5 * 648);
    } else if (is(mib, {7, 100, 100})) {
        // xnu-10002.81.5 bsd/dev/arm64/sysctl.c::make_brand_string.
        // Both machdep.cpu and its brand_string leaf use OID_AUTO. The guest
        // has neither a /product/product-soc-name nor a modeled MIDR
        // implementor, so use XNU's unknown-implementor description.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = str0("ARM architecture processor");
    } else if (is(mib, {6, 6})) {
        // kern_mib.c sysctl_hw_generic(HW_USERMEM): legacy 32-bit mem_size
        // minus wired pages. Use the same live VM ledger as HOST_VM_INFO.
        uint64_t wired = 0;
        if (!domain.count_wired(wired))
            return c.fault("hw.usermem: could not count wired VM pages", c.pc() - 4, 0), true;
        v = SysctlValue::i32(static_cast<int32_t>(kPhysicalBytes - wired * GuestMemory::kPage));
    } else if (is(mib, {6,106}) || is(mib, {6,107})) {
        // kern_mib.c HW_LOCAL_CPUTYPE / HW_LOCAL_CPUSUBTYPE use the boot CPU.
        // Match mach/machine.h and the HOST_BASIC_INFO returned by this kernel.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue::i32(mib[1] == 106 ? 0x0100000c : 2);
    } else if (is(mib, {6, 105})) {
        // xnu-10002.81.5 bsd/kern/kern_mib.c: HW_LOCAL_CPUFAMILY returns
        // a read-only int. mach/machine.h CPUFAMILY_ARM_BLIZZARD_AVALANCHE
        // (LLVM TargetParser/Host.cpp: A15/M2) and CPUFAMILY_ARM_COLL (A17 Pro).
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue::i32(int32_t(CommPages::cpu_family(ipa_device_is_m2_ipad(&c.proc.opts.display))));
    } else if (is(mib, {6, 121})) {
        // xnu-10002.81.5 kern_mib.c HW_LOCAL_CPUSUBFAMILY: a read-only int from
        // osfmk/arm/cpuid.c cpuid_get_cpusubfamily. Its list stops at A14/M1:
        // the iPhone cores (Typhoon .. Firestorm) are CPUSUBFAMILY_ARM_HP and
        // their iPad variants (Capri, Elba, Myst, Aruba, Tonga) CPUSUBFAMILY_ARM_HG
        // (mach/machine.h). The A17 Pro iPhone and the M2 iPad follow the same split.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue::i32(ipa_device_is_m2_ipad(&c.proc.opts.display) ? 2 /* ARM_HG */ : 1 /* ARM_HP */);
    } else if (is(mib, {6, 103}) || is(mib, {6, 104})) {
        // xnu-10002.81.5 kern_mib.c::sysctl_hw_generic reads logical_cpu_max
        // or physical_cpu_max from HOST_BASIC_INFO. Each virtual core has one thread.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = sysctl_value(c, {6, 3});
    } else if (mib.size() == 6 && mib[0] == 4 && mib[1] == 17 &&
               (mib[4] == 1 || mib[4] == 3 || mib[4] == 6 || mib[4] == 7 || (mib[4] == 2 && mib[5] == 2))) {
        // xnu-10002.81.5 bsd/net/rtsock.c::sysctl_rtsock dispatches
        // NET_RT_IFLIST / NET_RT_IFLIST2 (route.h). Both walk ifnet_head
        // and SYSCTL_OUT actual record bytes. Without a network only lo0 is
        // attached, and no route leads anywhere: the route lists are empty.
        if (newp) return fail(c, 1 /* EPERM */), true;
        const int family = uint8_t(mib[3]);
        const bool route_table = mib[4] != 3 && mib[4] != 6;
        if (route_table && family != 0 && family != 2 && family != 30) return fail(c, kDarwinEINVAL), true;
        if (c.proc.opts.network || !route_table) {
            try { v = SysctlValue{route_table ? network_route_list(family, mib[4] == 2, mib[4] == 7) :
                network_interface_list(family, uint32_t(mib[5]), mib[4] == 6, c.proc.opts.network)}; }
            catch (const std::exception& e) { c.fault(e.what(), c.pc() - 4, 0); return true; }
        } else {
            v = SysctlValue{};
        }
        if (oldp && oldlenp) {
            const auto capacity = c.proc.mem.load<uint64_t>(oldlenp);
            if (!capacity) return fail(c, kDarwinEFAULT), true;
            if (*capacity < v->bytes.size()) {
                // rtsock.c issues one SYSCTL_OUT per routing message.
                // ENOMEM preserves messages already returned and their byte count.
                size_t used = 0;
                while (used < v->bytes.size()) {
                    uint16_t count;
                    std::memcpy(&count, v->bytes.data() + used, sizeof count);
                    if (count > *capacity - used) break;
                    if (!c.proc.mem.write(oldp + used, v->bytes.data() + used, count))
                        return fail(c, kDarwinEFAULT), true;
                    used += count;
                }
                return fail(c, c.proc.mem.store<uint64_t>(oldlenp, used) ? kDarwinENOMEM : kDarwinEFAULT), true;
            }
        }
    } else if (is(mib, {6, 26})) {
        // xnu-10002.81.5 bsd/sys/sysctl.h: HW_TARGET=26. kern_mib.c
        // sysctl_hw_generic copies PEGetTargetName including its NUL.
        // IODTPlatformExpert::getTargetName delegates to getModelName on arm64.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = sysctl_value(c, {6, 2});
    } else if (is(mib, {6, 27})) {
        // xnu-10002.81.5 bsd/sys/sysctl.h HW_PRODUCT and bsd/kern/kern_mib.c
        // sysctl_hw_generic: read-only PEGetProductName, including the NUL.
        // IOPlatformExpert.cpp IODTPlatformExpert::getProductName delegates to
        // getMachineName on arm64. Reuse HW_MACHINE for this boot environment.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = sysctl_value(c, {6, 1});
    } else if (is(mib, {6, 102})) {
        // xnu-10002.81.5 sys/sysctl.h sysctl_oid layout, kern_newsysctl.c
        // OID_AUTO registration. 21D61 kernel OID name at 0xfffffff02797e368,
        // kind 0x81e00003 (RD, STRING). Handler 0xfffffff0284ea83c zeroes
        // the buffer; absent provider/property at a84c/a884 branches to a8cc
        // and performs SYSCTL_OUT(strlen(buffer)+1). No provider in this boot.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = str0("");
    } else if (is(mib, {6, 101}) || is(mib, {6, 123}) || is(mib, {6, 124})) {
        // xnu-10002.81.5 bsd/kern/kern_mib.c sysctl_ephemeral_storage,
        // sysctl_osenvironment and sysctl_use_recovery_securityd: the bytes
        // of the property of /chosen (sysctl_load_devicetree_entries takes
        // the two numbers only in four bytes), EINVAL without one.
        if (newp) return fail(c, 1 /* EPERM */), true;
        const auto* chosen = domain.device_tree ? domain.device_tree->from_path("/chosen") : nullptr;
        const auto* property = chosen ? chosen->property(mib[1] == 101 ? "ephemeral-storage" : mib[1] == 123 ? "osenvironment"
                                                                                                          : "use-recovery-securityd") : nullptr;
        if (!property || property->value.empty() || (mib[1] != 123 && property->value.size() != 4)) return fail(c, kDarwinEINVAL), true;
        v = SysctlValue{property->value};
    } else if (is(mib, {6, 126}) || is(mib, {6, 119, 108}) || is(mib, {6, 119, 109})) {
        // kern_mib.c HW_L3CACHESIZE, HW_PERFLEVEL_L3CACHESIZE and _CPUSPERL3:
        // EINVAL for the l3_cache_size UINT32_MAX of a processor without one.
        return fail(c, newp ? 1 /* EPERM */ : kDarwinEINVAL), true;
    } else if (is(mib, {1, 21})) {
        // xnu-10002.81.5 bsd/kern/kern_sysctl.c sysctl_boottime and
        // bsd/sys/_types/_user64_timeval.h: seconds, useconds, zero padding.
        // Anchor the virtual 24 MHz uptime counter to the guest wall clock.
        if (newp) return fail(c, 1), true; // kern_newsysctl.c: CTLFLAG_RD -> EPERM
        const auto tv = boot_time();
        const auto bytes = reinterpret_cast<const uint8_t*>(&tv);
        v = SysctlValue{{bytes, bytes + sizeof tv}};
    } else if (is(mib, {1, 32, 1})) {
        // xnu-10002.81.5 uipc_socket2.c sysctl_sb_max (KIPC_MAXSOCKBUF,
        // CTLTYPE_INT | CTLFLAG_RW, no CTLFLAG_ANYBODY): sb_max starts at
        // SB_MAX (8 MB). uipc_mbuf.c mbinit lowers it to high_sb_max =
        // nmbclusters << (MCLSHIFT - 4) when that is smaller and above 1 MB;
        // unix_startup.c / mbuf_default_ncl size the pool from mem_actual
        // (ncl_table: 96 MB for 4..8 GB), so nmbclusters = 96 MB >> MCLSHIFT.
        if (newp) return fail(c, 1 /* EPERM: mobile, no CTLFLAG_ANYBODY */), true;
        v = SysctlValue::i32(int32_t(socket_abi::sb_max));
    } else if (is(mib, {1, 113})) {
        // iokit/Kernel/IOPMrootDomain.cpp sysctl_sleepwaketime over
        // gIOLastWakeTime, a static timeval set only on wake from sleep. This
        // virtual device has never slept: user64_timeval {0, 0} (16 bytes).
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue{std::vector<uint8_t>(16, 0)};
    } else if (is(mib, {1, 118})) {
        // xnu-10002.81.5 bsd/kern/stackshot.c sysctl_stackshot_stats: for
        // root and for tasks with the stats entitlement. stackshot_get_timing
        // reports {last start, last end, count, total duration}, which only a
        // stackshot changes; this kernel has no stack_snapshot_with_config,
        // so they keep their initial zeros. SYSCTL_OUT of MIN(32, oldlen).
        if (c.proc.euid() != 0) {
            const auto& sig = c.proc.executable_signature;
            const auto entitled = sig ? signed_boolean_entitlement(*sig, "com.apple.private.stackshot.stats")
                                      : std::optional<bool>(false);
            if (!entitled.has_value()) {
                c.fault("kern.stackshot_stats cannot decode the verified task entitlements", c.pc() - 4, 0);
                return true;
            }
            if (!*entitled) return fail(c, 1 /* EPERM */), true;
        }
        if (newp) return fail(c, 1 /* EPERM */), true;
        size_t size = 32;
        if (oldp && oldlenp) {
            const auto room = c.proc.mem.load<uint64_t>(oldlenp);
            if (!room) return fail(c, kDarwinEFAULT), true;
            size = size_t(std::min<uint64_t>(size, *room));
        }
        v = SysctlValue{std::vector<uint8_t>(size, 0)};
    } else if (is(mib, {3, 100, 100})) {
        // xnu-10002.81.5 bsd/vfs/vfs_syscalls.c sysctl_nspace_resolver: the
        // process that gets the contents of a dataless file when somebody
        // reads it (filecoordinationd). Files here have their contents, so
        // this is only the registration: superuser with the entitlement, one
        // at a time, until it exits (nspace_resolver_exited).
        const auto resolver = [&domain] { // under the mutex
            if (!domain.live_tasks.contains(domain.nspace_resolver)) domain.nspace_resolver = 0;
            return domain.nspace_resolver;
        };
        const uint32_t pid = c.proc.pid;
        {
            std::lock_guard lock(domain.mutex);
            v = SysctlValue::i32(resolver() == pid);
        }
        std::optional<bool> entitled = false;
        if (newp && c.proc.euid() == 0) {
            const auto& sig = c.proc.executable_signature;
            if (sig) entitled = signed_boolean_entitlement(*sig, "com.apple.private.vfs.dataless-resolver");
            if (!entitled) {
                c.fault("vfs.nspace.resolver cannot decode the verified task entitlements", c.pc() - 4, 0);
                return true;
            }
        }
        if (newp) commit = [&c, &domain, resolver, pid, entitled, newp, newlen = c.x(5)]() -> int {
            int32_t value;
            if (const int error = sysctl_in_int(c, newp, newlen, value)) return error;
            if (!*entitled) return 1; // EPERM
            std::lock_guard lock(domain.mutex);
            if (value) {
                if (resolver()) return 16; // EBUSY
                domain.nspace_resolver = pid;
            } else if (resolver() == pid) domain.nspace_resolver = 0;
            return 0;
        };
    } else if (is(mib, {1, 120})) {
        // kern_sysctl.c sysctl_cpu_quiescent_counter_interval: CTLFLAG_RW
        // without CTLFLAG_ANYBODY. smr.c clamps the uint32_t after copyin.
        if (newp && c.proc.euid() != 0) return fail(c, 1 /* EPERM */), true;
        {
            std::lock_guard lock(domain.mutex);
            v = SysctlValue::i32(domain.cpu_checkin_interval_us);
        }
        if (newp) commit = [&c, &domain, newp, newlen = c.x(5)]() -> int {
            int32_t value;
            if (const int error = sysctl_in_int(c, newp, newlen, value)) return error;
            std::lock_guard lock(domain.mutex);
            domain.cpu_checkin_interval_us = std::min(uint32_t(value), 1000000u);
            if (domain.quiescence) domain.quiescence->set_interval(domain.cpu_checkin_interval_us);
            return 0;
        };
    } else if (is(mib, {1, 119})) {
        // xnu-10002.81.5 bsd/kern/kern_sysctl.c sysctl_grade_cputype
        // (CTLFLAG_RW | CTLFLAG_ANYBODY; 21D61 OID 0xfffffff02792a280, kind
        // 0xd4e00005 "S"): SYSCTL_IN of {cpu_type_t, cpu_subtype_t} first,
        // then SYSCTL_OUT of the int grade. sysctl_new_user: no new pointer
        // leaves the tuple zero; fewer than 8 bytes is EINVAL.
        std::array<int32_t, 2> tuple{};
        if (newp) {
            if (c.x(5) < sizeof tuple) return fail(c, kDarwinEINVAL), true;
            if (!c.proc.mem.read(newp, tuple.data(), sizeof tuple)) return fail(c, kDarwinEFAULT), true;
        }
        // bsd/dev/arm/kern_machdep.c grade_binary on this arm64e host
        // (cpu_subtype() is CPU_SUBTYPE_ARM64E, as hw.cpusubtype reports).
        // A 32-bit type maps through cpu_subtype32 to 0 and the CPU_TYPE_ARM
        // table is not built for __arm64__: every non-ARM64 type grades 0.
        const int32_t type = tuple[0];
        const uint32_t subtype = uint32_t(tuple[1]) & ~0xff000000u; // ~CPU_SUBTYPE_MASK
        const uint32_t features = uint32_t(tuple[1]) & 0xff000000u;
        int32_t grade = 0;
        if (type == 0x0100000c /* CPU_TYPE_ARM64 */) {
            if (subtype == 2 /* CPU_SUBTYPE_ARM64E */) {
                // grade_arm64e_binary (XNU_TARGET_OS_IOS): unversioned arm64e
                // slices are not ABI compatible; the current ptrauth ABI
                // version (0) is preferred over arm64, a future one is 11.
                if (features & 0x80000000u /* CPU_SUBTYPE_PTRAUTH_ABI */)
                    grade = ((features & 0x0f000000u) >> 24) == 0 ? 12 : 11;
            } else if (subtype == 1 /* CPU_SUBTYPE_ARM64_V8 */) {
                grade = 10;
            } else if (subtype == 0 /* CPU_SUBTYPE_ARM64_ALL */) {
                grade = 9;
            }
        }
        v = SysctlValue::i32(grade);
    } else if (is(mib, {1, 114})) {
        // 21D61 AppleSPMIPMU kern.monotonicclock (handler 0xfffffff029337594):
        // vtable +0x598 (0xfffffff029339340) returns the +0x5a8 RTC tick read
        // >> 15, the 32768 Hz counter in seconds; SYSCTL_OUT of 4 bytes.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue::i32(int32_t(uint32_t(virtual_rtc_ticks(c.GetCNTPCT()) >> 15)));
    } else if (is(mib, {1, 116})) {
        // AppleSPMIPMU kern.monotonicclock_rate_usecs: SYSCTL_QUAD over a
        // global initialised to 1000000 and shifted right by 15 at
        // registration (0xfffffff029337284..290); sysctl_handle_quad ->
        // sysctl_io_number, which returns an int to a 4-byte buffer.
        if (newp) return fail(c, 1 /* EPERM */), true;
        uint64_t capacity = 0;
        if (oldlenp) {
            const auto stored = c.proc.mem.load<uint64_t>(oldlenp);
            if (!stored) return fail(c, kDarwinEFAULT), true;
            capacity = *stored;
        }
        constexpr int64_t rate = 1000000 >> 15;
        v = oldp && capacity == 4 ? SysctlValue::i32(int32_t(rate)) : SysctlValue::i64(rate);
    } else if (is(mib, {1, 117})) {
        // AppleSPMIPMU kern.monotoniclock_offset_usecs (handler
        // 0xfffffff029337788): the PMU's signed 48-bit RTC offset, converted
        // with trunc(t / 32768) * 1e6 + ((t % 32768) * 1e6 >> 15); RTC plus
        // offset is calendar time. The virtual RTC starts at the virtual
        // boot, so its offset is kern.boottime in 32768 Hz ticks.
        if (newp) {
            // The handler would SYSCTL_IN the value and reprogram the PMU.
            c.fault("sysctl write to kern.monotoniclock_offset_usecs (PMU RTC offset) is not implemented", c.pc() - 4, 0);
            return true;
        }
        const int64_t t = int64_t(uint64_t(virtual_boot_us()) * 32768 / 1000000);
        const int64_t whole = t / 32768, rest = t - whole * 32768;
        v = SysctlValue::i64(whole * 1000000 + int64_t(uint64_t(rest * 1000000) >> 15));
    } else if (is(mib, {1, 115})) {
        // 21D61 com.apple.driver.AppleSPMIPMU registers this read-only QUAD
        // (handler 0xfffffff029337608). It latches the PMU RTC, a 32768 Hz
        // counter, as microseconds, (ticks >> 15) * 1e6 + ((ticks & 0x7fff)
        // * 1e6 >> 15); when req->oldlen >= 9 it also returns the mach time
        // of the latch (struct latched_time, osfmk clock.c), else only the
        // first 8 bytes. The virtual PMU counts from the virtual boot, the
        // origin of the 24 MHz counter and of kern.boottime; it never sleeps.
        if (newp) return fail(c, 1 /* EPERM */), true;
        uint64_t capacity = 0;
        if (oldlenp) {
            const auto stored = c.proc.mem.load<uint64_t>(oldlenp);
            if (!stored) return fail(c, kDarwinEFAULT), true;
            capacity = *stored;
        }
        const uint64_t now = c.GetCNTPCT();
        const uint64_t ticks = virtual_rtc_ticks(now);
        const uint64_t latched[2] = {(ticks >> 15) * 1000000 + (((ticks & 0x7fff) * 1000000) >> 15), now};
        const auto bytes = reinterpret_cast<const uint8_t*>(latched);
        v = SysctlValue{{bytes, bytes + (capacity >= 9 ? 16 : 8)}};
    } else if (is(mib, {1, 100})) {
        // kern_sysctl.c sysctl_dyld_flags(): only pid 1 can write it.
        // This process is an App, never launchd. Initial value 0
        // is from TUNABLE_WRITEABLE(..., "dyld_flags", 0).
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue::i64(0);
    } else if (mib.size() >= 2 && mib[0] == 1 && mib[1] == 111) {
        // xnu-10002.81.5 kern_sysctl.c SYSCTL_STRING(bootsessionuuid,
        // CTLFLAG_RD). OID_AUTO uses our own registration number, not a device's number.
        if (mib.size() != 2) return fail(c, 21 /* EISDIR */), true;
        if (newp) return fail(c, 1 /* EPERM */), true;
        std::string error;
        const auto session = boot_session(domain, error);
        if (!error.empty()) {
            c.fault(error, c.pc() - 4, 0);
            return true;
        }
        v = str0(session.uuid.data());
    } else if (mib.size() >= 2 && mib[0] == 1 && mib[1] == 112) {
        // xnu-10002.81.5 kern_memorystatus.c registers the read-only uint.
        // vm_page.h VM_CHECK_MEMORYSTATUS: pageable external + free +
        // non-swapped purgeable pages; vm_pageout.c vm_pressure_response
        // reports this as a percentage of total pages. This guest has no
        // secluded pool or swap. Use the same live ledger as HOST_VM_INFO.
        if (mib.size() != 2) return fail(c, 21 /* EISDIR */), true;
        if (newp) return fail(c, 1 /* EPERM */), true;
        const auto level = memory_status_level(c, domain);
        if (!level) return true;
        v = SysctlValue::i32(*level);
    } else if (is(mib, {1, 123})) {
        // XNU 10002.81.5 bsd/kern/kern_memorystatus_notify.c
        // sysctl_memorystatus_vm_pressure_level checks PRIV_VM_PRESSURE
        // before SYSCTL_OUT, even on a size query. kern_priv.c priv_check_cred
        // grants root; 21D61 Sandbox's profile names the vm-pressure-level
        // entitlement (also on dasd). Use the verified signature only.
        if (c.proc.euid() != 0) {
            const auto& sig = c.proc.executable_signature;
            const auto entitled = sig ? signed_boolean_entitlement(*sig, "vm-pressure-level") : std::optional<bool>(false);
            if (!entitled.has_value()) {
                c.fault("VM pressure query cannot decode the verified task entitlements", c.pc() - 4, 0);
                return true;
            }
            if (!*entitled) return fail(c, 1 /* EPERM */), true;
        }
        // The system-wide level starts at kVMPressureNormal. This kernel
        // only issues per-task footprint warnings (kqueue.cpp), not global
        // VM transitions. convert_internal_pressure_level_to_dispatch_level
        // returns NOTE_MEMORYSTATUS_PRESSURE_NORMAL (bsd/sys/event_private.h).
        v = SysctlValue::i32(1);
    } else if (is(mib, {1, 110})) {
        // XNU 10002.81.5 kern_sysctl.c::sysctl_iossupportversion. The node
        // exists on iOS. The 21D61 SystemVersion.plist has no iOSSupportVersion
        // entry, leaving the launchd-initialized buffer at its empty default.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = str0("");
    } else if (is(mib, {1, 109})) {
        // hvg_sysctl.c sysctl_vmm_present: ARM64 reads the device-tree
        // vmm-present default, initially zero. This boot has no such property.
        if (newp) return fail(c, 1), true;
        v = SysctlValue::i32(0);
    } else if (is(mib, {1, 108})) {
        // xnu-10002.81.5 kern_sysctl.c: SYSCTL_STRING(_kern, OID_AUTO, uuid,
        // CTLFLAG_RD). kern/debug.c uses uuid_unparse_upper for the kernel image.
        if (newp) return fail(c, 1 /* EPERM */), true;
        static const auto uuid = kernel_build_uuid();
        if (!uuid) {
            c.fault("kern.uuid unavailable: this kernel build has no PE CodeView GUID", c.pc() - 4, 0);
            return true;
        }
        v = str0(*uuid);
    } else if (mib.size() >= 2 && mib[0] == 2 && mib[1] < 100) {
        // CTL_VM fixed numbers: xnu-10002.81.5 kern_sysctl.c registers only
        // VM_LOADAVG and VM_SWAPUSAGE (read-only structs); vmmeter and
        // machfactor have no OID, so sysctl_root reports ENOENT.
        if (mib[1] != 2 && mib[1] != 5) return fail(c, kDarwinENOENT), true;
        if (mib.size() != 2) return fail(c, 21 /* EISDIR */), true;
        if (newp) return fail(c, 1 /* EPERM */), true;
        if (mib[1] == 5) {
            // dp_backing_file.c macx_swapinfo without VM_CONFIG_SWAP_IS_PRESENT:
            // zero total, available, page size and encryption (struct xsw_usage).
            v = SysctlValue{std::vector<uint8_t>(32)};
        } else {
            // osfmk sched_average.c: when the 5 s deadline has passed,
            // compute_averunnable runs 1 + overdue periods times (at most
            // SCHED_TICK_MAX_DELTA) with sched_nrun, the runnable threads of
            // the system; kern_synch.c applies exp(-1/12), exp(-1/60) and
            // exp(-1/180) in FSCALE (2048) fixed point. Every task in this
            // IpcDomain is the system; a thread waiting in the kernel is not runnable.
            std::array<uint32_t, 3> ldavg;
            {
                std::lock_guard lock(domain.mutex);
                sample_load_average(domain, c.GetCNTPCT());
                ldavg = domain.load_average;
            }
            // bsd/sys/sysctl.h user64_loadavg: fixpt_t ldavg[3], user64_long_t fscale.
            struct { uint32_t ldavg[3], pad; int64_t fscale; } info{{ldavg[0], ldavg[1], ldavg[2]}, 0, 2048};
            const auto bytes = reinterpret_cast<const uint8_t*>(&info);
            v = SysctlValue{{bytes, bytes + sizeof info}};
        }
    } else if (mib.size() >= 3 && mib[0] == 3 && mib[1] == 0 && (mib[2] == 1 || mib[2] == 2)) {
        // xnu-10002.81.5 vfs_subr.c vfs.generic: VFS_MAXTYPENUM (read-only
        // int, one past the highest type number) and VFS_CONF
        // (sysctl_vfs_generic_conf, struct vfsconf of sys/mount.h, 40 bytes).
        // The registered types are the ones getfsstat reports as f_type:
        // ipa-rofs (1, "/" and the cache files) and ipa-memfs (2, the data volume).
        if (newp) return fail(c, 1 /* EPERM: read-only */), true;
        if (mib[2] == 1) {
            if (mib.size() != 3) return fail(c, 20 /* ENOTDIR */), true;
            v = SysctlValue::i32(3);
        } else {
            if (mib.size() == 3) return fail(c, 21 /* EISDIR */), true;
            if (mib.size() > 4) return fail(c, 20 /* ENOTDIR */), true;
            if (mib[3] != 1 && mib[3] != 2) return fail(c, 45 /* ENOTSUP: no such type */), true;
            const bool rofs = mib[3] == 1;
            const int32_t mounted = rofs ? 1 + bool(c.proc.cache) : bool(c.proc.rootfs);
            SysctlValue conf;
            conf.bytes.assign(40, 0);
            const char* name = rofs ? "ipa-rofs" : "ipa-memfs";
            std::memcpy(conf.bytes.data() + 4, name, std::strlen(name));
            const int32_t fields[3] = {mib[3], mounted, 0x1000 /* MNT_LOCAL */};
            std::memcpy(conf.bytes.data() + 20, fields, sizeof fields);
            v = conf;
        }
    } else if (mib.size() >= 2 && mib[0] == 5 && mib[1] < 100) {
        // sys/sysctl.h CTL_DEBUG: XNU registers only OID_AUTO children under
        // debug, numbered from OID_AUTO_START (100). kern_newsysctl.c
        // sysctl_root finds no OID for a smaller number, read or write.
        return fail(c, kDarwinENOENT), true;
    } else if (mib.size() >= 2 && mib[0] == 4 && mib[1] == 17) {
        // rtsock.c: net.routetable is a node with the sysctl_rtsock handler,
        // which rejects writes with EPERM and anything but {0, af, op, arg}.
        // The supported operations are handled above.
        if (newp) return fail(c, 1 /* EPERM */), true;
        if (mib.size() != 6) return fail(c, kDarwinEINVAL), true;
        c.fault("sysctl " + mib_text(mib) + " (routing operation) is not implemented", c.pc() - 4, 0);
        return true;
    } else if ((mib.size() == 2 && mib[0] == 4 && mib[1] < 100) || (mib.size() >= 2 && mib[0] == 7 && mib[1] < 100)) {
        // CTL_NET: the other fixed children are protocol-family nodes without
        // a handler (uipc_proto.c, in_proto.c, if.c, keysock.c, in6_proto.c,
        // sys_domain.c), so naming the node alone is ENOENT.
        // CTL_MACHDEP: bsd/dev/arm64/sysctl.c registers only OID_AUTO children.
        return fail(c, kDarwinENOENT), true;
    } else if (is(mib, {1, 107})) {
        // xnu-10002.81.5 libkern/c++/OSKext.cpp::sysctl_willuserspacereboot
        // passes a local int old_value = 0 to sysctl_io_number on every read.
        // The write triggers a kext notification and requires root.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue::i32(0);
    } else if (is(mib, {1, 106})) {
        // xnu-10002.81.5 IOPMrootDomain.cpp registers this permanent OID_AUTO
        // leaf independently of IOPMrootDomain::start. sysctl_willshutdown
        // returns ENOENT until the root domain starts; our IOService tree has
        // no power root domain. kern_newsysctl.c checks mobile writes before
        // calling the handler because this RW leaf lacks CTLFLAG_ANYBODY.
        return fail(c, newp ? 1 /* EPERM */ : kDarwinENOENT), true;
    } else if (is(mib, {1, 105})) {
        // xnu-10002.81.5 bsd/kern/kern_sysctl.c sysctl_osproductversion:
        // OID_AUTO, initialized once by launchd from SystemVersion.plist.
        // iOS uses the NUL-terminated ProductVersion (build 21D61).
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = str0("17.3.1");
    } else if (is(mib, {1, 104})) {
        // xnu-10002.81.5 bsd/vm/vm_unix.c: read-only integer, OID_AUTO.
        // config/MASTER.arm64.iPhoneOS enables SECURE_KERNEL for BSD_RELEASE.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue::i32(1);
    } else if (is(mib, {1, 103})) {
        // xnu-10002.81.5 kern_sysctl.c SYSCTL_STRING(_kern, ... osbuildconfig)
        // exposes config/version.c.template's CURRENT_KERNEL_CONFIG_LC
        // (config/newvers.pl). This virtual kernel implements the release profile.
        if (newp) return fail(c, 1 /* EPERM: read-only */), true;
        v = str0("release");
    } else if (is(mib, {1, 102})) {
        // xnu-10002.81.5 kern_sysctl.c sysctl_osvariant_status: OID_AUTO,
        // initial uint64_t value 0. No pid 1 has written it in this kernel.
        if (newp) return fail(c, 1 /* EPERM: only pid 1 can set it */), true;
        v = SysctlValue::i64(0);
    } else if (is(mib, {1, 101})) {
        // kern_sysctl.c sysctl_sysctl_bootargs(): PE_boot_args() as a
        // NUL-terminated string. This virtual kernel has no boot arguments.
        if (newp) return fail(c, 1 /* read-only node */), true;
        v = str0("");
    } else if (newp) {
        c.fault("sysctl write to " + mib_text(mib) + " is not implemented", c.pc() - 4, 0);
        return true;
    } else v = sysctl_value(c, mib);
    if (!v) {
        c.fault("sysctl " + mib_text(mib) + " is not implemented", c.pc() - 4, 0);
        return true;
    }
    if (oldlenp) {
        auto len = c.proc.mem.load<uint64_t>(oldlenp);
        if (!len) return fail(c, kDarwinEFAULT), true;
        if (oldp && v->truncate && *len && *len < v->bytes.size()) {
            v->bytes.resize(size_t(*len));
            v->bytes.back() = 0;
        }
        if (oldp) {
            if (*len < v->bytes.size()) {
                // kern_newsysctl.c::sysctl_old_user rejects a short buffer
                // before incrementing oldidx. __sysctl copies oldidx back on
                // ENOMEM. A handler that emits several SYSCTL_OUT records
                // keeps the ones that fit before the first that does not.
                size_t written = 0;
                for (const size_t chunk : v->chunks) {
                    if (chunk > *len - written) break;
                    written += chunk;
                }
                if (written && !c.proc.mem.write(oldp, v->bytes.data(), written)) return fail(c, kDarwinEFAULT), true;
                return fail(c, c.proc.mem.store<uint64_t>(oldlenp, written) ? kDarwinENOMEM : kDarwinEFAULT), true;
            }
            if (!v->bytes.empty() && !c.proc.mem.write(oldp, v->bytes.data(), v->bytes.size()))
                return fail(c, kDarwinEFAULT), true;
        }
        if (!c.proc.mem.store<uint64_t>(oldlenp, v->bytes.size())) return fail(c, kDarwinEFAULT), true;
    }
    if (commit)
        if (const int error = commit()) return fail(c, error), true;
    ok(c, 0);
    return true;
}

// The MIB of a name. Empty: this kernel has no such node. No value: not implemented.
static std::optional<std::vector<int32_t>> sysctl_oid(const std::string& name) {
    std::string key(name.c_str());
    if (!key.empty() && key.back() == '.') key.pop_back();
    // sysctl_oids.h is the registered tree: XNU's fixed numbers, and our own
    // OID_AUTO numbers in registration order from OID_AUTO_START (100).
    for (const auto& oid : sysctl_oids())
        if (key == oid.name) return oid.mib;
    // xnu-10002.81.5 kern_mib.c: hw.machine_arch has no OID on arm64.
    if (key == "hw.machine_arch") return std::vector<int32_t>{};
    // xnu-10002.81.5 kern_mib.c:979 registers hw.features as an
    // extensible node. No hardware driver registers children in this
    // virtual kernel. kern_newsysctl.c name2oid returns ENOENT when
    // traversal reaches the end of its child list.
    if (key.starts_with("hw.features.")) return std::vector<int32_t>{};
    // xnu-10002.81.5 bsd/vm/vm_unix.c registers this OID only for
    // DEVELOPMENT/DEBUG kernels. Our 21D61 release has no such node.
    if (key == "vm.footprint_suspend") return std::vector<int32_t>{};
    // xnu-10002.81.5 bsd/net/ntstat.c registers net.statistics only
    // #if (DEBUG || DEVELOPMENT); kern_sysctl.c registers
    // kern.system_version_compat only #if XNU_TARGET_OS_OSX.
    if (key == "net.statistics" || key == "kern.system_version_compat") return std::vector<int32_t>{};
    // Names of other hardware and the frequencies, which sysctl_cpu_frequency hides on arm64.
    for (const char* absent : {"hw.cpufrequency", "hw.cpufrequency_min", "hw.cpufrequency_max", "hw.busfrequency", "hw.busfrequency_min",
                               "hw.busfrequency_max", "hw.optional.mmx", "hw.optional.sse", "hw.optional.sse2", "hw.optional.sse3",
                               "hw.optional.supplementalsse3", "hw.optional.sse4_1", "hw.optional.sse4_2", "hw.optional.x86_64",
                               "hw.optional.aes", "hw.optional.avx1_0", "hw.optional.avx2_0", "hw.optional.fma", "hw.optional.avx512f",
                               "sysctl.proc_translated", "hw.cputhreadtype"})
        if (key == absent) return std::vector<int32_t>{};
    // xnu-10002.81.5 kern_mib.c has no SME leaves under hw.optional.arm
    // (they come with later kernels); 21D61 audio code asks for this one.
    if (key == "hw.optional.arm.FEAT_SME") return std::vector<int32_t>{};
    // xnu-10002.81.5 kern_mib.c registers hw.perflevel<n> only for n below
    // hw.nperflevels, which is 1 on this virtual device (one kind of cores).
    if (key.starts_with("hw.perflevel") && !key.starts_with("hw.perflevel0.") && key != "hw.perflevel0")
        return std::vector<int32_t>{};
    // The phone's kernel registers no such name: ENOENT there too.
    if (!sysctl_name_exists(key)) return std::vector<int32_t>{};
    return std::nullopt;
}

static bool sysctl_by_mib(Cpu& c, IpcDomain& domain) { // __sysctl(name, namelen, oldp, oldlenp, newp, newlen)
    const uint32_t count = uint32_t(c.x(1));
    if (count < 1 || count > 12) return fail(c, kDarwinEINVAL), true;
    // clock_gettime(CLOCK_MONOTONIC) reads kern.boottime before and after the time of day. Whatever is not
    // this plain read goes the long way.
    if (int32_t name[2]; count == 2 && !c.x(4) && c.x(2) && c.x(3) && c.proc.mem.read(c.x(0), name, sizeof name) &&
        name[0] == 1 && name[1] == 21) {
        const auto tv = boot_time();
        const auto length = c.proc.mem.load<uint64_t>(c.x(3));
        if (length && *length >= sizeof tv && c.proc.mem.write(c.x(2), &tv, sizeof tv) &&
            c.proc.mem.store<uint64_t>(c.x(3), sizeof tv)) return ok(c, 0), true;
    }
    std::vector<int32_t> mib(count);
    if (!c.proc.mem.read(c.x(0), mib.data(), count * 4)) return fail(c, kDarwinEFAULT), true;
    return do_sysctl(c, domain, std::move(mib));
}

static bool sysctl_by_name(Cpu& c, IpcDomain& domain) { // __sysctlbyname(name, namelen, oldp, oldlenp, newp, newlen)
    const uint64_t length = c.x(1);
    if (length >= 1024) return fail(c, 63), true; // ENAMETOOLONG
    std::string key(size_t(length), '\0');
    if (!c.proc.mem.read(c.x(0), key.data(), key.size())) return fail(c, kDarwinEFAULT), true;
    const auto mib = sysctl_oid(key);
    if (!mib) return c.fault("sysctl name '" + key + "' is not implemented", c.pc() - 4, 0), true;
    if (mib->empty()) return fail(c, kDarwinENOENT), true;
    return do_sysctl(c, domain, *mib);
}

// bsdthread_register(threadstart, wqthread, pthsize, pthread_init_data, init_data_size, dispatchqueue_offset)
static bool do_bsdthread_register(Cpu& c, Kernel::PthreadRegistration& reg) {
    if (reg.registered) return fail(c, kDarwinEINVAL), true;  // xnu: EINVAL on second registration
    reg.threadstart = c.x(0);
    reg.wqthread = c.x(1);
    reg.pthread_size = uint32_t(c.x(2));
    reg.dispatch_queue_offset = uint32_t(c.x(5));
    const uint64_t data = c.x(3), size = c.x(4);
    // struct _pthread_registration_data (packed): version@0 dispatch_queue_offset@8 main_qos@16
    // tsd_offset@24 return_to_kernel_offset@28 mach_thread_self_offset@32 stack_addr_hint@36
    // mutex_default_policy@44 joinable_offset_bits@48
    if (data && size >= 52) {
        uint8_t d[52];
        if (!c.proc.mem.read(data, d, sizeof d)) return fail(c, kDarwinEFAULT), true;
        std::memcpy(&reg.tsd_offset, d + 24, 4);
        std::memcpy(&reg.return_to_kernel_offset, d + 28, 4);
        std::memcpy(&reg.mach_thread_self_offset, d + 32, 4);
        // xnu-10002.81.5 task_policy.c task_compute_main_thread_qos (app /
        // standard daemon), priority_private.h _pthread_priority_make_from_thread_qos.
        // libpthread-519 kern_support.c _bsdthread_register returns relpri 0 as 0xff.
        const uint64_t main_qos = c.proc.bundle ? 0x20ff : 0x08ff;
        const uint64_t stack_hint = layout::kThreadStackHint;
        const uint32_t mutex_policy = 3;           // PTHREAD_MUTEX_POLICY_FIRSTFIT_NP (xnu default)
        std::memcpy(d + 16, &main_qos, 8);
        std::memcpy(d + 36, &stack_hint, 8);
        std::memcpy(d + 44, &mutex_policy, 4);
        if (!c.proc.mem.write(data, d, sizeof d)) return fail(c, kDarwinEFAULT), true;
        c.thread.pthread_priority = uint32_t(main_qos);
    }
    reg.registered = true;
    // PTHREAD_FEATURE_SUPPORTED: DISPATCHFUNC FINEPRIO BSDTHREADCTL SETSELF QOS_MAINTENANCE KEVENT WORKLOOP QOS_DEFAULT
    ok(c, 0x400000DFull);
    return true;
}

static constexpr int kDarwinEPERM = 1;

// kern_sig.c sigprocmask applies to every uthread. __pthread_sigmask
// changes only the caller. Both ignore failures when copying out the old set.
static bool do_sigmask(Cpu& c, bool process_wide) {
    const uint64_t how = c.x(0), set = c.x(1), oset = c.x(2);
    const uint32_t old = c.thread.sigmask;
    if (set) {
        auto s = c.proc.mem.load<uint32_t>(set);
        if (!s) return fail(c, kDarwinEFAULT), true;
        if (how < 1 || how > 3) return fail(c, kDarwinEINVAL), true;
        const auto mask = *s & ~((1u << (9 - 1)) | (1u << (17 - 1)));
        auto apply = [&](GuestThread& t) {
            if (how == 1) t.sigmask |= mask;
            else if (how == 2) t.sigmask &= ~mask;
            else t.sigmask = mask;
        };
        if (process_wide) {
            for (auto& t : c.proc.threads()) apply(*t);
        } else apply(c.thread);
        if (c.thread.deliverable_signals()) c.request_suspend();
    }
    if (oset) c.proc.mem.store<uint32_t>(oset, old);
    ok(c, 0);
    return true;
}

// 21D61 Sandbox 0xfffffff02a1760bc..6214. The public token carries a
// 64-character authenticator and a semicolon-delimited resource description.
// The virtual kernel uses its own boot-scoped HMAC instead of Apple's
// hardware-keyed digest (0xfffffff02a176538).
// The process an extension is issued for (flag 0x10000), else none.
struct ExtensionTarget { uint32_t pid = 0, version = 0; };

static int issue_extension(IpcDomain& domain, Cpu& c, unsigned type, const std::string& extension_class,
                           const std::string& resource, const KernelFiles::ExtensionFile* file, uint64_t output,
                           const ExtensionTarget& target = {}) {
    char description[2048 - 64];
    // 0xfffffff02a176128: ";%0*llx;%0*llx;%0*llx;%0*llx;%0*llx;%s" with the
    // type, the extension flags, the target PID and its pidversion, the class
    // length and the class. A target adds flags 0x30000 (0xfffffff02a175e10).
    // No policy constraint (0x4000) or vnode category (0x2000) on these mounts.
    const uint32_t flags = target.pid ? 0x30000u : 0u;
    const int header = std::snprintf(description, sizeof description,
        ";%02x;%08x;%08x;%08x;%016llx;%s", type, flags, target.pid, target.version,
        static_cast<unsigned long long>(extension_class.size()), extension_class.c_str());
    if (header < 0 || size_t(header) >= sizeof description) return kDarwinEINVAL;
    const size_t remaining = sizeof description - header;
    // At 0xfffffff02a176168 the file case emits vnode attributes. At
    // 0xfffffff02a1761b8 the Mach case appends only the resource name. A
    // generic extension (3) is its class alone (cbnz at 0xfffffff02a176168).
    const int tail = type == 3 ? 0 : file
        ? std::snprintf(description + header, remaining, ";%02x;%08x;%016llx;00;%s", unsigned(file->exists),
                        file->device, static_cast<unsigned long long>(file->inode), file->path.c_str())
        : std::snprintf(description + header, remaining, ";%s", resource.c_str());
    if (tail < 0 || size_t(tail) >= remaining) return kDarwinEINVAL;
    const size_t size = size_t(header + tail);
    std::array<uint8_t, 32> digest;
    {
        std::lock_guard lock(domain.mutex);
        if (!domain.sandbox_signing_key) {
            std::array<uint8_t, 64> key;
#ifdef _WIN32
            if (BCryptGenRandom(nullptr, key.data(), ULONG(key.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG))
                return 5; // EIO
#else
            std::random_device random;
            for (auto& byte : key) byte = uint8_t(random());
#endif
            domain.sandbox_signing_key = key;
        }
        auto& key = *domain.sandbox_signing_key;
        // Include the trailing NUL as at 0xfffffff02a1761ec..6200.
        auto bytes = reinterpret_cast<unsigned char*>(description);
#ifdef _WIN32
        if (BCryptHash(BCRYPT_HMAC_SHA256_ALG_HANDLE, key.data(), ULONG(key.size()), bytes,
                       ULONG(size + 1), digest.data(), ULONG(digest.size()))) return 5;
#else
        if (!HMAC(EVP_sha256(), key.data(), int(key.size()), bytes, size + 1, digest.data(), nullptr)) return 5;
#endif
    }
    constexpr char hex[] = "0123456789abcdef";
    std::string token;
    token.reserve(64 + size);
    for (auto byte : digest) {
        token.push_back(hex[byte >> 4]);
        token.push_back(hex[byte & 15]);
    }
    token.append(description, size);
    return c.proc.mem.write(output, token.c_str(), token.size() + 1) ? 0 : kDarwinEFAULT;
}

// xnu-10002.81.5 bsd/kern/sys_persona.c persona(operation, flags, info, id,
// idlen, path) and the persona list of bsd/kern/kern_persona.c. A process has
// the persona launchd spawned it in (Process::persona_id). A thread never
// takes over another one from a voucher here (current_persona_get_id).
void Kernel::persona(Cpu& c) {
    constexpr uint32_t kNone = UINT32_MAX;              // PERSONA_ID_NONE
    constexpr uint32_t kUidNone = ~uint32_t(0) - 100;   // kauth.h KAUTH_UID_NONE
    constexpr size_t kV1Size = 344, kV2Size = 348;      // offsetof(persona_uid), sizeof(kpersona_info)
    constexpr size_t kNameAt = 88, kNameSize = 256;     // persona_name[MAXLOGNAME + 1]
    constexpr uint32_t kMaxPersonas = 512;              // MAX_PERSONAS
    const uint32_t operation = uint32_t(c.x(0));
    const uint64_t info = c.x(2), idp = c.x(3), idlenp = c.x(4), path = c.x(5);
    auto entitled = [&]() -> std::optional<bool> {
        const auto& sig = c.proc.executable_signature;
        auto allowed = sig ? signed_boolean_entitlement(*sig, "com.apple.private.persona-mgmt") : std::optional<bool>(false);
        if (!allowed) c.fault("persona cannot decode the task entitlements", c.pc() - 4, 0);
        return allowed;
    };
    auto info_size = [&](size_t& size) -> int {
        const auto version = c.proc.mem.load<uint32_t>(info);
        if (!version) return kDarwinEFAULT;
        if (*version == 1) size = kV1Size;
        else if (*version == 2) size = kV2Size;
        else return kDarwinEINVAL;
        return 0;
    };
    // kpersona_copyin: zeroed, persona_uid KAUTH_UID_NONE unless a v2 caller
    // gives one, the name NUL-terminated at MAXLOGNAME.
    std::array<uint8_t, kV2Size> kinfo{};
    auto copyin_info = [&]() -> int {
        kinfo.fill(0);
        std::memcpy(kinfo.data() + kV1Size, &kUidNone, 4);
        size_t size = 0;
        if (int e = info_size(size)) return e;
        if (!c.proc.mem.read(info, kinfo.data(), size)) return kDarwinEFAULT;
        kinfo[kNameAt + kNameSize - 1] = 0;
        return 0;
    };
    auto field = [&](size_t at) { uint32_t v; std::memcpy(&v, kinfo.data() + at, 4); return v; };
    // kpersona_copyout: the caller's version and its size.
    auto copyout_info = [&](std::array<uint8_t, kV2Size> out) -> int {
        size_t size = 0;
        const auto version = c.proc.mem.load<uint32_t>(info);
        if (!version) return kDarwinEFAULT;
        if (int e = info_size(size)) return e;
        std::memcpy(out.data(), &*version, 4);
        return c.proc.mem.write(info, out.data(), size) ? 0 : kDarwinEFAULT;
    };
    // kpersona_populate.
    auto populate = [&](const IpcDomain::Persona& p) {
        std::array<uint8_t, kV2Size> out{};
        const uint32_t version = 2;
        std::memcpy(out.data(), &version, 4);
        std::memcpy(out.data() + 4, &p.id, 4);
        std::memcpy(out.data() + 8, &p.type, 4);
        std::memcpy(out.data() + kNameAt, p.login.data(), std::min(p.login.size(), kNameSize - 1));
        std::memcpy(out.data() + kV1Size, &p.uid, 4);
        return out;
    };
    auto find = [&](uint32_t id) {
        return std::find_if(domain_->personas.begin(), domain_->personas.end(),
                            [&](const IpcDomain::Persona& p) { return p.id == id; });
    };
    // A foreign persona needs the superuser or the management entitlement
    // (kpersona_info_syscall, kpersona_getpath_syscall).
    auto lookup_id = [&](uint32_t id, uint32_t& lookup) -> int {
        lookup = c.proc.persona_id; // current_persona_get_id()
        if (id && id != lookup) {
            if (c.proc.euid() != 0) {
                auto allowed = entitled();
                if (!allowed) return -1;
                if (!*allowed) return kDarwinEPERM;
            }
            lookup = id;
        }
        return 0;
    };
    switch (operation) {
    case 1:   // PERSONA_OP_ALLOC
    case 2: { // PERSONA_OP_PALLOC: kpersona_alloc_syscall
        auto allowed = entitled();
        if (!allowed) return;
        if (!*allowed) return fail(c, kDarwinEPERM);
        if (int e = copyin_info()) return fail(c, e);
        const std::string login(reinterpret_cast<const char*>(kinfo.data() + kNameAt));
        const uint32_t given = field(4);
        const uint32_t id = given != kNone && given != 0 ? given : kNone;
        std::optional<std::string> persona_path;
        if (operation == 2 && path) {
            std::string text;
            for (size_t i = 0;; ++i) {
                if (i == 1024) return fail(c, 63); // MAXPATHLEN: ENAMETOOLONG
                const auto byte = c.proc.mem.load<char>(path + i);
                if (!byte) return fail(c, kDarwinEFAULT);
                if (!*byte) break;
                text.push_back(*byte);
            }
            persona_path = std::move(text);
        }
        // persona_alloc
        const int32_t type = int32_t(field(8));
        if (login.empty() || type <= 0 || type > 8) return fail(c, kDarwinEINVAL); // PERSONA_TYPE_MAX: PERSONA_ENTERPRISE
        std::unique_lock lock(mutex_);
        auto& list = domain_->personas;
        if (list.size() + 1 > kMaxPersonas) return fail(c, 16); // EBUSY
        // persona_init_begin: a kernel-chosen ID skips claimed ones in steps
        // of PERSONA_ID_STEP; a repeated login or ID is EEXIST.
        uint32_t chosen = id;
        for (bool retry = true; retry;) {
            retry = false;
            if (id == kNone) chosen = domain_->next_persona_id;
            for (const auto& other : list) {
                if (id == kNone && other.id == chosen) {
                    domain_->next_persona_id += 10;
                    retry = true;
                    break;
                }
                if (other.login == login || other.id == chosen) return fail(c, 17); // EEXIST
            }
        }
        if (id == kNone) domain_->next_persona_id += 10;
        if (!c.proc.mem.store<uint32_t>(idp, chosen)) return fail(c, kDarwinEFAULT);
        std::memcpy(kinfo.data() + 4, &chosen, 4);
        if (int e = copyout_info(kinfo)) return fail(c, e);
        // persona_init_end: visible to the rest of the system.
        list.push_front({chosen, field(kV1Size), type, login, std::move(persona_path)});
        return ok(c, 0);
    }
    case 3: { // PERSONA_OP_DEALLOC: kpersona_dealloc_syscall
        auto allowed = entitled();
        if (!allowed) return;
        if (!*allowed) return fail(c, kDarwinEPERM);
        const auto id = c.proc.mem.load<uint32_t>(idp);
        if (!id) return fail(c, kDarwinEFAULT);
        std::unique_lock lock(mutex_);
        const auto found = find(*id);
        if (found == domain_->personas.end()) return fail(c, 3); // ESRCH
        domain_->personas.erase(found);
        return ok(c, 0);
    }
    case 4: { // PERSONA_OP_GET: kpersona_get_syscall
        std::unique_lock lock(mutex_);
        if (find(c.proc.persona_id) == domain_->personas.end()) return fail(c, 3); // ESRCH
        return c.proc.mem.store<uint32_t>(idp, c.proc.persona_id) ? ok(c, 0) : fail(c, kDarwinEFAULT);
    }
    case 5:   // PERSONA_OP_INFO: kpersona_info_syscall
    case 8: { // PERSONA_OP_GETPATH: kpersona_getpath_syscall
        if (operation == 8 && !path) return fail(c, kDarwinEINVAL);
        const auto id = c.proc.mem.load<uint32_t>(idp);
        if (!id) return fail(c, kDarwinEFAULT);
        uint32_t lookup = kNone;
        if (int e = lookup_id(*id, lookup)) { if (e > 0) fail(c, e); return; }
        std::unique_lock lock(mutex_);
        const auto found = find(lookup);
        if (found == domain_->personas.end()) return fail(c, 3);
        if (operation == 5) {
            const auto out = populate(*found);
            lock.unlock();
            if (int e = copyout_info(out)) return fail(c, e);
            return ok(c, 0);
        }
        const auto stored = found->path;
        lock.unlock();
        // copyoutstr: the string and its NUL.
        if (stored && !c.proc.mem.write(path, stored->c_str(), stored->size() + 1)) return fail(c, kDarwinEFAULT);
        return ok(c, 0);
    }
    case 6: { // PERSONA_OP_PIDINFO: kpersona_pidinfo_syscall
        const auto pid = c.proc.mem.load<int32_t>(idp);
        if (!pid) return fail(c, kDarwinEFAULT);
        if (c.proc.euid() != 0 && uint32_t(*pid) != c.proc.pid) return fail(c, kDarwinEPERM);
        // persona_proc_get
        std::unique_lock lock(mutex_);
        const auto task = domain_->live_tasks.find(uint32_t(*pid));
        const auto found = task == domain_->live_tasks.end() ? domain_->personas.end() : find(task->second->persona_id);
        if (found == domain_->personas.end()) return fail(c, 3);
        const auto out = populate(*found);
        lock.unlock();
        if (int e = copyout_info(out)) return fail(c, e);
        return ok(c, 0);
    }
    case 7:   // PERSONA_OP_FIND
    case 9: { // PERSONA_OP_FIND_BY_TYPE: kpersona_find_syscall
        const auto requested = c.proc.mem.load<uint64_t>(idlenp);
        if (!requested) return fail(c, kDarwinEFAULT);
        const uint64_t room = std::min<uint64_t>(*requested, kMaxPersonas);
        uint64_t count = 0;
        int error = copyin_info();
        if (!error) {
            count = room;
            const std::string login(reinterpret_cast<const char*>(kinfo.data() + kNameAt));
            const uint32_t id = field(4);
            const int32_t type = int32_t(field(8));
            // persona_find_all
            int match = !login.empty() + (id != kNone);
            if (type > 0 && type <= 8) ++match;
            else if (type != 0) error = kDarwinEINVAL;
            if (!error && !match) error = kDarwinEINVAL;
            if (!error) {
                std::vector<uint32_t> ids;
                {
                    std::unique_lock lock(mutex_);
                    for (const auto& p : domain_->personas) {
                        const int m = (!login.empty() && p.login == login) + (id != kNone && id == p.id) + (type != 0 && type == p.type);
                        if (m == match) ids.push_back(p.id);
                    }
                }
                count = ids.size();
                if (ids.empty()) error = 3; // ESRCH
                for (size_t i = 0; !error && i < ids.size() && i < room; ++i)
                    if (!c.proc.mem.store<uint32_t>(idp + i * 4, ids[i])) error = kDarwinEFAULT;
            }
        }
        (void)c.proc.mem.store<uint64_t>(idlenp, count);
        return error ? fail(c, error) : ok(c, 0);
    }
    default:
        return fail(c, 78); // ENOSYS
    }
}

bool Kernel::sandbox_query(Cpu& c) {
    // xnu-10002.81.5 security/mac_policy.h mpo_policy_syscall(proc, call,
    // arg). The private payload layouts and copyin/copyout ordering come
    // from the matching 21D61 com.apple.security.sandbox policy vector.
    // This exec has no Seatbelt credential label or global Seatbelt profile.
    auto& mem = c.proc.mem;
    const int call = int32_t(c.x(1));
    if (call == 5) {
        // 21D61 Sandbox 0xfffffff02a175bc4 copies seven user_addr_t words.
        // It validates the full-width type before copying either string.
        uint64_t request[7];
        if (!mem.read(c.x(2), request, sizeof request)) return fail(c, kDarwinEFAULT), true;
        const auto type = request[1], given_flags = request[3];
        if (type > 6) return fail(c, kDarwinEINVAL), true;
        // 0xfffffff02a175d08..5d20 takes bit 4 out of the flags. Its only
        // use is the eighth argument of the issuer's policy check
        // (0xfffffff02a175f80 -> 0xfffffff02a176238, where it selects 3
        // instead of 1 for the 16-bit field at +4 of the evaluation
        // request). This exec has no Seatbelt profile to evaluate, so the
        // bit changes nothing here.
        auto flags = given_flags & ~uint64_t(0x10);
        // 0xfffffff02a175c78..5d04: class string (256 bytes including NUL),
        // followed by the optional resource string (1024 bytes including NUL).
        auto copy_error = [&](uint64_t address, size_t limit, std::optional<std::string>& out) {
            out = mem.cstring(address, limit);
            if (out) return 0;
            return mem.check(address, limit, kProtRead) ? 63 /* ENAMETOOLONG */ : kDarwinEFAULT;
        };
        std::optional<std::string> extension_class, resource;
        if (const int error = copy_error(request[0], 256, extension_class)) return fail(c, error), true;
        if (request[2]) {
            if (const int error = copy_error(request[2], 1024, resource)) return fail(c, error), true;
        }
        // 0xfffffff02a175d38..5d70: these flag/type combinations have no
        // supported issue operation. Do not expose paths or token contents.
        if (((flags & 4) && !type) || ((flags & 8) && type)) return fail(c, kDarwinENOTSUP), true;
        // 0xfffffff02a175de8..5e60: flag 0x10000 issues the extension for the
        // process request[5] (an int, found by proc_find), and with 0x20000
        // only if its pidversion equals request[6]; otherwise ESRCH.
        ExtensionTarget target;
        if (flags & 0x10000) {
            if (int64_t(request[5]) != int64_t(int32_t(request[5]))) return fail(c, 3), true;
            const auto version = resident_pid_version(uint32_t(request[5]));
            if (!version) return fail(c, 3), true;
            if ((flags & 0x20000) && int64_t(request[6]) != int64_t(int32_t(*version))) return fail(c, 3), true;
            target = {uint32_t(request[5]), *version};
            flags &= ~uint64_t(0x30000);
        } else if (flags & 0x20000) {
            // 0xfffffff02a175d74..5dd0: without a PID the version bit
            // survives the mask and fails the residual flags check.
            return fail(c, kDarwinEINVAL), true;
        }
        if (type == 1 && !flags) {
            // 21D61 libsystem_sandbox 0x1f1e2b5ec (sandbox_extension_issue_mach).
            // 0xfffffff02a175dbc requires a resource for this type. Issuance
            // does not look up or register the service in the Mach namespace.
            if (!resource) return fail(c, kDarwinEINVAL), true;
            if (const int error = issue_extension(*domain_, c, 1, *extension_class, *resource, nullptr, request[4], target))
                return fail(c, error), true;
            return ok(c, 0), true;
        }
        if (type == 3 && !flags) {
            // 21D61 libsystem_sandbox 0x1f1e2b6d4 (sandbox_extension_issue_generic) passes no resource, and
            // 0xfffffff02a175dbc does not ask for one.
            if (const int error = issue_extension(*domain_, c, 3, *extension_class, {}, nullptr, request[4], target))
                return fail(c, error), true;
            return ok(c, 0), true;
        }
        if (!type && !(flags & ~uint64_t(0x22))) {
            // 0xfffffff02a175ef8: SANDBOX_EXTENSION_NOFOLLOW (0x20) is the flag
            // of vnode_lookup, for the last component only.
            // 0xfffffff02a175db8 requires a resource. The file case at 5ef4
            // resolves the vnode, then 0xfffffff02a176024 compares the exact
            // length and bytes with the caller's claimed canonical path.
            if (!resource) return fail(c,kDarwinEINVAL), true;
            KernelFiles::ExtensionFile file;
            if (const int error = c.proc.files.canonical_extension_path(c, *resource, flags & 0x20, file))
                return fail(c,error), true;
            if ((flags & 2) && *resource != file.path) return fail(c,kDarwinEPERM), true;
            if (const int error = issue_extension(*domain_, c, 0, *extension_class, file.path, &file, request[4], target))
                return fail(c, error), true;
            return ok(c, 0), true;
        }
        c.fault("Sandbox extension issuance type " + std::to_string(type) +
                " flags " + std::to_string(given_flags) + " is not implemented", c.pc() - 4, 0);
        return true;
    }
    if (call == 6) {
        // 21D61 Sandbox 0xfffffff02a176710..6748 and 67a8..67c0.
        // With no label there is no extension table to update. Only the
        // request and the eight-byte handle output are accessed.
        uint64_t request[3];
        if (!mem.read(c.x(2), request, sizeof request) || !mem.store<uint64_t>(request[2], 0))
            return fail(c, kDarwinEFAULT), true;
        return ok(c, 0), true;
    }
    if (call == 7) {
        // 21D61 Sandbox 0xfffffff02a176ecc..6ed0 -> 6f10. The credential
        // label is looked up before copying in the handle or file request.
        return ok(c, 0), true;
    }
    if (call == 4) {
        // 21D61 Sandbox 0xfffffff02a173658 copies 40 bytes. Its lookup at
        // 0xfffffff02a154770 uses proc_find and checks proc_pidversion when
        // bit 0 of flags is set (xnu-10002.81.5 bsd/kern/kern_proc.c).
        uint64_t request[5];
        if (!mem.read(c.x(2), request, sizeof request)) return fail(c, kDarwinEFAULT), true;
        auto version = c.proc.kernel.resident_pid_version(request[0]);
        if (!version || ((request[4] & 1) && request[1] != *version))
            return fail(c, 3 /* ESRCH, 0xfffffff02a17372c */), true;
        // All resident tasks use the same mobile credentials. With no
        // Seatbelt container label, 0xfffffff02a173778 branches to ENOTSUP
        // before touching the output buffer. This differs from a VFS path.
        return fail(c, kDarwinENOTSUP), true;
    }
    if (call == 65) {
        // 21D61 Sandbox 0xfffffff02a15fd4c (sandbox_enable_state_flag):
        // copy the 24-byte request, then copyinstr(name, 255), then resolve
        // the full PID/version. The string helper at 0xfffffff02a16444c
        // rejects NULL with EINVAL before copyinstr.
        uint64_t request[3];
        if (!mem.read(c.x(2), request, sizeof request)) return fail(c, kDarwinEFAULT), true;
        if (!request[2]) return fail(c, kDarwinEINVAL), true;
        const auto name = mem.cstring(request[2], 255);
        if (!name) return fail(c, mem.check(request[2], 255, kProtRead) ? 63 /* ENAMETOOLONG */ : kDarwinEFAULT), true;
        const auto version = resident_pid_version(request[0]);
        if (!version || request[1] != uint64_t(int64_t(int32_t(*version))))
            return fail(c, 3 /* ESRCH */), true;
        // 0xfffffff02a15fe40 -> ff44/ff4c: no target Seatbelt label means
        // EINVAL, before checking flag entitlements or changing state. This
        // kernel has no such labels; do not claim to have enabled the flag.
        return fail(c, kDarwinEINVAL), true;
    }
    if (call == 67) {
        // 21D61 handler 0xfffffff02a173a70: initialize both values to zero,
        // update from the label when present, copy each optional uint64_t
        // separately in order. A later EFAULT leaves an earlier copyout.
        uint64_t outputs[2];
        if (!mem.read(c.x(2), outputs, sizeof outputs)) return fail(c, kDarwinEFAULT), true;
        for (auto out : outputs)
            if (out && !mem.store<uint64_t>(out, 0)) return fail(c, kDarwinEFAULT), true;
        ok(c, 0);
        return true;
    }
    if (call == 2) {
        // 21D61 handler 0xfffffff02a17a228 copies 128 bytes, then looks up
        // the target process. With no process/global profile the branch at
        // 0xfffffff02a17a5ac writes zero. If lookup fails it writes ESRCH
        // to the result (not the syscall errno). Extra reply modes have
        // separate copyouts and require their own implementation.
        uint64_t request[16];
        if (!mem.read(c.x(2), request, sizeof request)) return fail(c, kDarwinEFAULT), true;
        // In the PID lookup mode (bits 30:31 clear), the provider resolves the
        // PID at 0xfffffff02a17a408. With no profile, 0xfffffff02a17a5b8 falls
        // through to copyout before the operation, the filter or the other
        // flags are looked at. After it only bits 28, 27 and 25 are tested
        // (0xfffffff02a17a5f0, a7dc and a808), for three more results.
        // 21D61 0xfffffff02a17a408..41c passes request[6] as pidversion
        // when the top bits are 01. The helper at 0xfffffff02a1547a4
        // compares the full value against the sign-extended proc_pidversion.
        constexpr uint64_t match_version = 1u << 30;
        constexpr uint64_t unsupported_flags = (1u << 31) | (1u << 28) | (1u << 27) | (1u << 25);
        if (request[5] & unsupported_flags) {
            c.fault("Sandbox check flags " + std::to_string(request[5]) + " are not implemented", c.pc() - 4, 0);
            return true;
        }
        const auto version = c.proc.kernel.resident_pid_version(request[1]);
        const bool resident = version && (!(request[5] & match_version) ||
            request[6] == uint64_t(int64_t(int32_t(*version))));
        // What the container profile keeps from an App (see network_ifconf): the hardware addresses. libMobileGestalt
        // asks before it works out WifiAddress, SerialNumber or UniqueDeviceID by itself (21D61 0x1a117dacc). Allowed,
        // it waits 5 s for a network controller to appear in the registry, for StoreKit, Game Center or an icon.
        const auto withheld = [&] {
            if (request[1] != uint64_t(c.proc.pid) || !c.proc.bundle || c.proc.bundle_identifier.empty() || !request[4]) return false;
            const auto operation = mem.cstring(request[2], 64);
            if (!operation || *operation != "system-info") return false;
            const auto name = mem.cstring(request[4], 64);
            return name && *name == "net.link.addr";
        };
        if (!mem.store<uint64_t>(request[0], !resident ? 3 : withheld() ? 1 : 0))
            return fail(c, kDarwinEFAULT), true;
        ok(c, 0);
        return true;
    }
    if (call == 261) {
        // 21D61 libsystem_sandbox 0x1f1e2cbb8..bd0, Sandbox
        // 0xfffffff02a15de38 -> 0xfffffff02a17d3f0: copyin, copyinstr
        // (128 including NUL), check the class before vnode_getfromfd.
        uint64_t request[2];
        if (!mem.read(c.x(2), request, sizeof request)) return fail(c, kDarwinEFAULT), true;
        const auto name = mem.cstring(request[1], 128);
        if (!name) return fail(c, mem.check(request[1], 128, kProtRead) ? 63 : kDarwinEFAULT), true;
        const int error = c.proc.files.set_storage_class(c, int(request[0]), *name);
        if (c.proc.opts.trace_kernel)
            std::fprintf(stderr, "[sandbox] set storage class %s fd=%d error=%d\n", name->c_str(), int(request[0]), error);
        return error ? (fail(c, error), true) : (ok(c, 0), true);
    }
    if (call == 12) {
        // 21D61 libsystem_sandbox sandbox_passthrough_access (0x1f1e2b11c)
        // passes {sign-extended fd, flags}; the handler (switch at
        // 0xfffffff02a15d9b4, body 0xfffffff02a15fa1c) copies in 16 bytes.
        uint64_t request[2];
        if (!mem.read(c.x(2), request, sizeof request)) return fail(c, kDarwinEFAULT), true;
        if (const int error = c.proc.files.passthrough_access(c.proc, request[0], request[1]))
            return fail(c, error), true;
        return ok(c, 0), true;
    }
    if (call == 16) {
        // 21D61 libsandbox sb_inspect_subsystem (0x1f4d271f4) passes
        // {subsystem, argument, buffer, size, size out}; the handler at
        // 0xfffffff02a15fb38 copies in 40 bytes and selects 4, 2 or 1,
        // anything else ENOTSUP. Subsystem 2 is the per-user state that
        // sandbox_user_state_iterate_items reads: the argument is a uid
        // (wider values EINVAL), and the caller needs the
        // com.apple.private.security.container-manager entitlement (EPERM).
        uint64_t request[5];
        if (!mem.read(c.x(2), request, sizeof request)) return fail(c, kDarwinEFAULT), true;
        if (request[0] != 1 && request[0] != 2 && request[0] != 4) return fail(c, kDarwinENOTSUP), true;
        if (request[0] != 2) {
            c.fault("Sandbox inspection of subsystem " + std::to_string(request[0]) + " is not implemented", c.pc() - 4, 0);
            return true;
        }
        if (request[1] >> 32) return fail(c, kDarwinEINVAL), true;
        const auto& sig = c.proc.executable_signature;
        const auto entitled = sig ? signed_boolean_entitlement(*sig, "com.apple.private.security.container-manager")
                                  : std::optional<bool>(false);
        if (!entitled.has_value()) {
            c.fault("Sandbox user-state inspection cannot decode the verified task entitlements", c.pc() - 4, 0);
            return true;
        }
        if (!*entitled) return fail(c, kDarwinEPERM), true;
        // 0xfffffff02a1722f0 serializes the state of the uid, or of every
        // uid for -1 (ESRCH when there is none, before anything is
        // written); 0xfffffff02a15ffe8 then copies out the size (8 bytes)
        // when request[4] is set, and the buffer when request[2] and [3]
        // are nonzero: ENAMETOOLONG if it is smaller than the data.
        std::vector<uint8_t> packed;
        int error;
        {
            std::lock_guard lock(domain_->mutex);
            if (!domain_->sandbox_user_states) domain_->sandbox_user_states = std::make_shared<SandboxUserStates>();
            error = domain_->sandbox_user_states->serialize(uint32_t(request[1]), packed);
        }
        if (error) return fail(c, error), true;
        const uint64_t used = packed.size();
        if (request[4] && !mem.write(request[4], &used, sizeof used)) return fail(c, kDarwinEFAULT), true;
        if (!request[2] || !request[3]) return ok(c, 0), true;
        if (request[3] < used) return fail(c, 63 /* ENAMETOOLONG */), true;
        if (!mem.write(request[2], packed.data(), packed.size())) return fail(c, kDarwinEFAULT), true;
        return ok(c, 0), true;
    }
    if (call == 15) {
        // 21D61 sandbox_user_state_item_buffer_send: the handler at
        // 0xfffffff02a15e330 checks the container-manager entitlement
        // (EPERM), copies in {buffer, size}, takes 1..0x80000 bytes
        // (EINVAL otherwise) and applies the packed items (sandbox_user_state.cpp).
        const auto& sig = c.proc.executable_signature;
        const auto entitled = sig ? signed_boolean_entitlement(*sig, "com.apple.private.security.container-manager")
                                  : std::optional<bool>(false);
        if (!entitled.has_value()) {
            c.fault("Sandbox user-state update cannot decode the verified task entitlements", c.pc() - 4, 0);
            return true;
        }
        if (!*entitled) return fail(c, kDarwinEPERM), true;
        uint64_t request[2];
        if (!mem.read(c.x(2), request, sizeof request)) return fail(c, kDarwinEFAULT), true;
        if (request[1] - 1 >= 0x80000) return fail(c, kDarwinEINVAL), true;
        std::vector<uint8_t> bytes(static_cast<size_t>(request[1]));
        if (!mem.read(request[0], bytes.data(), bytes.size())) return fail(c, kDarwinEFAULT), true;
        int error;
        {
            std::lock_guard lock(domain_->mutex);
            if (!domain_->sandbox_user_states) domain_->sandbox_user_states = std::make_shared<SandboxUserStates>();
            error = domain_->sandbox_user_states->apply(bytes.data(), bytes.size());
        }
        if (c.proc.opts.trace_kernel)
            std::fprintf(stderr, "[sandbox] user state update pid=%u size=%zu error=%d\n", c.proc.pid, bytes.size(), error);
        return error ? (fail(c, error), true) : (ok(c, 0), true);
    }
    c.fault("Sandbox policy call "+ std::to_string(call) + " is not implemented", c.pc() - 4, 0);
    return true;
}

// xnu-10002.81.5 bsd/kern/kern_credential.c posix_cred_access: owner, then
// group membership, then other bits must each hold every requested right
// (mode_req in owner position, S_IRUSR/S_IWUSR/S_IXUSR).
static bool posix_cred_access(const Process& proc, uint32_t uid, uint32_t gid, uint32_t mode, uint32_t request) {
    if (proc.euid() == uid && ((mode & 0700) & request) == request) return true;
    if (proc.group_member(gid) && (((mode & 0070) << 3) & request) == request) return true;
    return (((mode & 0007) << 6) & request) == request;
}

bool Kernel::named_semaphore_call(Cpu& c, int64_t number) {
    // xnu-10002.81.5 bsd/kern/posix_sem.c::sem_open, sem_unlink, sem_close,
    // sem_wait_nocancel, sem_trywait and sem_post. A name retains the object
    // until unlink; open descriptors retain it independently (including dup).
    if (number == 268 || number == 270) {
        auto name = c.proc.mem.cstring(c.x(0), 1024);
        if (!name) {
            // copyinstr returns ENAMETOOLONG when all MAXPATHLEN bytes are
            // readable without a terminator, otherwise EFAULT.
            uint8_t probe[1024];
            fail(c, c.proc.mem.read(c.x(0), probe, sizeof probe) ? 63 : 14);
            return true;
        }
        if (name->size() + 1 > 31) return fail(c, 63), true; // posix_sem.h PSEMNAMLEN
        const uint32_t flags = uint32_t(c.x(1));
        if (number == 268 && (flags & ~(3u | 0x200u | 0x800u) || (flags & 3u) == 3u)) {
            c.fault("sem_open flags " + std::to_string(flags) + " are not implemented", c.pc() - 4, 0);
            return true;
        }
        auto& names = domain_->named_semaphores;
        std::lock_guard lock(domain_->named_semaphore_mutex);
        auto it = names.find(*name);
        const bool create = number == 268 && (c.x(1) & 0x200);
        const int value = int(c.x(3));
        if (create && (value < 0 || value > 32767)) return fail(c, 22), true; // sys/semaphore.h
        if (it == names.end() && !create) return fail(c, 2), true;
        if (it != names.end()) {
            if (create && (c.x(1) & 0x800)) return fail(c, 17), true;
            // psem_access: the superuser passes, others posix_cred_access.
            const uint32_t mode = it->second.mode;
            const uint32_t fmode = number == 270 ? mode : uint32_t(c.x(1)) + 1;
            const uint32_t rights = ((fmode & 1) ? 0400 : 0) | ((fmode & 2) ? 0200 : 0);
            if (c.proc.euid() != 0 && !posix_cred_access(c.proc, it->second.uid, it->second.gid, mode, rights))
                return fail(c, 13), true;
            if (number == 270) {
                names.erase(it);
                return ok(c, 0), true;
            }
        }
        bool added = it == names.end();
        if (added) {
            // posix_sem.c::psem_cache_add, default posix_sem_max.
            if (names.size() >= 10000) return fail(c, 28), true;
            auto semaphore = std::make_shared<Port>();
            semaphore->kind = PortKind::Semaphore;
            semaphore->sem_count = value;
            it = names.emplace(*name, IpcDomain::NamedSemaphore{uint32_t(c.x(2)) & 07777u, c.proc.euid(), c.proc.egid(),
                                                                 semaphore}).first;
        }
        const int fd = c.proc.files.open_semaphore(it->second.object, flags & 3u);
        if (fd < 0) {
            if (added) names.erase(it);
            return fail(c, 24), true;
        }
        return ok(c, fd), true;
    }
    auto object = c.proc.files.semaphore_fd(int(c.x(0)), number == 269);
    if (!object) return fail(c, 9), true;
    if (number == 269) return ok(c, 0), true;
    std::unique_lock lock(mutex_);
    auto kr = number == 273 ? post_semaphore(*object, false)
                            : wait_on_semaphore(c, lock, object, {}, number == 272, 0, 0, number == 271, nullptr);
    if (kr == 49 && number == 272) fail(c, 35); // timed trywait -> EAGAIN
    else if (kr == 14) fail(c, 4); // KERN_ABORTED -> EINTR
    else if (kr) fail(c, 22);
    else ok(c, 0);
    return true;
}

// work_interval_ctl (syscall 499) as the 21D61 kernel implements it at
// 0xfffffff0282a115c (operations 2..11 by jump table; others ENOTSUP), which
// differs from xnu-10002.81.5 bsd/kern/sys_work_interval.c: CREATE2 skips
// priv_check_cred(PRIV_WORK_INTERVAL) for WORK_INTERVAL_FLAG_UNRESTRICTED
// (0x4, which then needs GROUP and type DEFAULT, COREAUDIO or CA_CLIENT) and
// for CA_CLIENT, and operations 6/7/8 (instance start/update/finish) take
// a 0x60-byte work_interval_instance. osfmk/kern/work_interval.c
// kern_work_interval_create/notify/destroy/join/get_flags_from_port/
// set_name/set_workload_id supply the rest. This virtual device has no CLPC:
// the perfcontrol callouts stay the default stubs (0xfffffff027f692fc), so a
// started instance keeps id 0 and libsystem_kernel skips update/finish for
// it. Thread groups exist for CLPC only, so an interval records just whether
// it has one. Auto-join (a realtime thread inheriting the interval of the
// realtime thread that wakes it until it blocks) is a scheduler path that is
// not modelled: such a thread has no interval here.
static std::atomic<uint64_t> unique_work_interval_id{1}; // 0 is not a valid id

namespace {
constexpr uint32_t kWiJoinable = 0x1, kWiGroup = 0x2, kWiUnrestricted = 0x4, kWiAutoJoin = 0x8,
                   kWiDeferredFinish = 0x10, kWiHasWorkloadId = 0x80, kWiTelemetry = 0x100;
constexpr uint32_t kWiTypeMask = 0xf0000000u, kWiCoreAudio = 0x10000000u, kWiCaClient = 0x30000000u;
constexpr uint32_t kWlidHasId = 1u << 0, kWlidRtAllowed = 1u << 1, kWlidComplexityAllowed = 1u << 30,
                   kWlidAlreadyJoined = 1u << 31;

} // namespace

static void work_interval_ctl(Cpu& c) {
    constexpr int kEALREADY = 37;
    const uint32_t operation = uint32_t(c.x(0));
    const uint64_t id = c.x(1), arg = c.x(2), len = c.x(3);
    const uint32_t port = uint32_t(id);
    const bool valid_port = port - 1 < 0xfffffffdu; // MACH_PORT_VALID
    auto& thread = c.thread;
    auto copyinstr = [&](uint64_t from, size_t room, std::string& text) -> int {
        text.clear();
        for (size_t i = 0; i < room; ++i) {
            const auto byte = c.proc.mem.load<char>(from + i);
            if (!byte) return kDarwinEFAULT;
            if (!*byte) return 0;
            text.push_back(*byte);
        }
        return 63; // ENAMETOOLONG
    };
    // th_work_interval with the given id, or nothing.
    auto adopted = [&]() -> WorkInterval* {
        auto* interval = thread.work_interval.get();
        return interval && interval->id == id ? interval : nullptr;
    };
    switch (operation) {
    case 2: // DESTROY -> kern_work_interval_destroy
        if (arg || !id) return fail(c, kDarwinEINVAL);
        if (!adopted()) return fail(c, kDarwinEINVAL);
        thread.set_work_interval(nullptr);
        return ok(c, 0);
    case 3: { // NOTIFY: struct work_interval_notification (40 bytes)
        if (!arg || !id || len < 40) return fail(c, kDarwinEINVAL);
        uint8_t notification[40];
        if (!c.proc.mem.read(arg, notification, sizeof notification)) return fail(c, kDarwinEFAULT);
        // kern_work_interval_notify: the thread must have adopted it, and
        // only the creating task notifies.
        const auto* interval = adopted();
        if (!interval) return fail(c, kDarwinEINVAL);
        if (interval->creator_uniqueid != c.proc.unique_id || interval->creator_pidversion != c.proc.pid_version)
            return fail(c, kDarwinEINVAL);
        return ok(c, 0);
    }
    case 4: { // CREATE2: struct work_interval_create_params {id, port, flags}
        if (!arg || id || len < 16) return fail(c, kDarwinEINVAL);
        uint8_t params[16];
        if (!c.proc.mem.read(arg, params, sizeof params)) return fail(c, kDarwinEFAULT);
        uint32_t flags;
        std::memcpy(&flags, params + 12, 4);
        const uint32_t type = flags & kWiTypeMask;
        if (flags & kWiUnrestricted) {
            if (!(flags & kWiGroup) || ((flags >> 29) && type != kWiCaClient)) return fail(c, kDarwinEINVAL);
        } else if (type != kWiCaClient) {
            const auto& sig = c.proc.executable_signature;
            const auto entitled = sig ? signed_boolean_entitlement(*sig, "com.apple.private.kernel.work-interval")
                                      : std::optional<bool>(false);
            if (!entitled.has_value()) {
                c.fault("work_interval_ctl cannot decode the verified task entitlements", c.pc() - 4, 0);
                return;
            }
            // priv_check_cred(PRIV_WORK_INTERVAL): root has every privilege.
            if (!*entitled && c.proc.euid() != 0) return fail(c, 1 /* EPERM */);
        }
        // kern_work_interval_create
        const bool joinable = flags & kWiJoinable;
        if (!joinable && thread.work_interval) return fail(c, kEALREADY); // KERN_FAILURE
        if (type == kWiCaClient) {
            if (flags & kWiGroup) return fail(c, kEALREADY);
            if (!c.proc.foreground_application) return fail(c, kDarwinEINVAL); // iOS: KERN_NOT_SUPPORTED
        }
        if ((flags & kWiAutoJoin) && (type != kWiCoreAudio || !(flags & kWiGroup))) return fail(c, kDarwinEINVAL);
        if ((flags & kWiDeferredFinish) && !(flags & kWiAutoJoin)) return fail(c, kDarwinEINVAL);
        if (type == kWiCaClient && c.proc.ca_client_work_interval.exchange(true)) return fail(c, kEALREADY);
        auto interval = std::make_shared<WorkInterval>();
        interval->id = unique_work_interval_id.fetch_add(1);
        interval->create_flags = flags;
        interval->creator_uniqueid = c.proc.unique_id;
        interval->creator_pid = c.proc.pid;
        interval->creator_pidversion = c.proc.pid_version;
        // A new group waits for kern_work_interval_set_workload_id when the
        // interval will have a workload id; otherwise the interval has its
        // own or the thread's home group from the start.
        interval->has_group = (flags & (kWiGroup | kWiHasWorkloadId)) != (kWiGroup | kWiHasWorkloadId);
        uint32_t name = 0;
        if (joinable) {
            name = c.proc.kernel.work_interval_port(interval);
            if (!name) return fail(c, 12 /* ENOMEM: KERN_RESOURCE_SHORTAGE */);
        } else if (thread.set_work_interval(interval)) {
            return fail(c, kDarwinEINVAL);
        }
        std::memcpy(params, &interval->id, 8);
        std::memcpy(params + 8, &name, 4);
        std::memcpy(params + 12, &flags, 4);
        if (!c.proc.mem.write(arg, params, sizeof params)) {
            // kern_work_interval_destroy: a joinable interval is not the
            // thread's, so only a combined create-and-join is undone.
            if (auto* mine = thread.work_interval.get(); mine && mine->id == interval->id)
                thread.set_work_interval(nullptr);
            // 0xfffffff0282a16a8: task_set_ca_client_wi(task, false).
            if (type == kWiCaClient) c.proc.ca_client_work_interval = false;
            return fail(c, kDarwinEFAULT);
        }
        return ok(c, 0);
    }
    case 5: { // JOIN -> kern_work_interval_join
        if (arg) return fail(c, kDarwinEINVAL);
        if (port == 0) {
            thread.set_work_interval(nullptr);
            return ok(c, 0);
        }
        std::shared_ptr<WorkInterval> interval;
        if (c.proc.kernel.work_interval_from_port(port, interval)) return fail(c, kDarwinEINVAL);
        if (thread.set_work_interval(std::move(interval))) return fail(c, kDarwinEINVAL);
        return ok(c, 0);
    }
    case 6: case 7: case 8: { // instance start / update / finish
        if (!arg || !id || len < 0x60) return fail(c, kDarwinEINVAL);
        uint8_t instance[0x60];
        if (!c.proc.mem.read(arg, instance, sizeof instance)) return fail(c, kDarwinEFAULT);
        uint64_t instance_id, complexity;
        uint32_t instance_flags;
        std::memcpy(&instance_id, instance + 8, 8);
        std::memcpy(&complexity, instance + 0x28, 8);
        std::memcpy(&instance_flags, instance + 0x30, 4);
        if (operation != 6) {
            if (!instance_id) return ok(c, 0);
            c.fault("work_interval_ctl update/finish of instance " + std::to_string(instance_id) +
                    " (no CLPC issues instance ids) is not implemented", c.pc() - 4, 0);
            return;
        }
        // 0xfffffff027e985c8: the thread's work interval must match.
        // Complexity needs a workload id that allows it (wi_wlid_flags at
        // +0x28), unless the interval has no workload id at all.
        auto* interval = adopted();
        if (!interval) return fail(c, kDarwinEINVAL);
        if (!(instance_flags & 0x20)) {
            if (complexity && (interval->wlid_flags.load() & (kWlidComplexityAllowed | kWlidHasId)) == kWlidHasId)
                return fail(c, kDarwinEINVAL);
        }
        const uint64_t none = 0; // default perfcontrol callout: no instance id
        std::memcpy(instance + 8, &none, 8);
        if (!(instance_flags & 0x20) && (interval->create_flags & kWiTelemetry)) {
            // 0xfffffff027e98720: the interval's telemetry goes to instance +
            // 0x38 as {external wakeups, total wakeups (u32), user time,
            // system time, cycles, instructions (u64)}. thread_unblock counts
            // the wakeups (0xfffffff027e57754); this scheduler keeps no such
            // count, and the virtual CPU has no cycle or instruction counter,
            // as in proc_pid_rusage.
            uint64_t telemetry[5] = {};
            if (!interval->usage(telemetry[1], telemetry[2])) {
                c.fault("work_interval_ctl cannot read the host CPU time of the interval's threads", c.pc() - 4, 0);
                return;
            }
            std::memcpy(instance + 0x38, telemetry, sizeof telemetry);
        }
        if (!c.proc.mem.write(arg, instance, sizeof instance)) return fail(c, kDarwinEFAULT);
        return ok(c, 0);
    }
    case 9: { // GET_FLAGS -> kern_work_interval_get_flags_from_port
        if (!arg || len < 16 || !valid_port) return fail(c, kDarwinEINVAL);
        std::shared_ptr<WorkInterval> interval;
        if (c.proc.kernel.work_interval_from_port(port, interval)) return fail(c, kDarwinEINVAL);
        uint8_t params[16] = {};
        std::memcpy(params + 8, &port, 4);
        std::memcpy(params + 12, &interval->create_flags, 4);
        if (!c.proc.mem.write(arg, params, sizeof params)) return fail(c, kDarwinEFAULT);
        return ok(c, 0);
    }
    case 10: { // SET_NAME: char[WORK_INTERVAL_NAME_MAX = 32]
        if (!arg || len < 32 || !valid_port) return fail(c, kDarwinEINVAL);
        std::string name;
        if (int e = copyinstr(arg, 32, name)) return fail(c, e);
        // kern_work_interval_set_name names the thread group, which nothing
        // on this device reads back; only its conditions are visible.
        std::shared_ptr<WorkInterval> interval;
        if (c.proc.kernel.work_interval_from_port(port, interval)) return fail(c, kDarwinEINVAL);
        if ((interval->group_flags.load() & 1) || !interval->has_group) return fail(c, kDarwinEINVAL);
        return ok(c, 0);
    }
    case 11: { // SET_WORKLOAD_ID: struct work_interval_workload_id_params (32 bytes)
        if (!arg || len < 32 || !valid_port) return fail(c, kDarwinEINVAL);
        uint8_t params[32];
        if (!c.proc.mem.read(arg, params, sizeof params)) return fail(c, kDarwinEFAULT);
        uint32_t in_flags, in_create_flags;
        uint64_t name_address;
        std::memcpy(&in_flags, params, 4);
        std::memcpy(&in_create_flags, params + 4, 4);
        std::memcpy(&name_address, params + 8, 8);
        std::string name;
        if (name_address)
            if (int e = copyinstr(name_address, 64, name)) return fail(c, e); // WORK_INTERVAL_WORKLOAD_ID_NAME_MAX
        // kern_work_interval_set_workload_id
        if (name.empty()) return fail(c, kDarwinEINVAL);
        std::shared_ptr<WorkInterval> interval;
        if (c.proc.kernel.work_interval_from_port(port, interval)) return fail(c, kDarwinEINVAL);
        const uint32_t create_flags = interval->create_flags;
        if (!(create_flags & kWiJoinable) || !(create_flags & kWiHasWorkloadId)) return fail(c, kDarwinEINVAL);
        // launchd loads kern.workload_config from
        // /System/Library/xpc/WorkloadProperties.plist, which the 21D61 root
        // file system does not have: workload_config_lookup_default fails and
        // workload_config_available() is false, so every id is RT_ALLOWED and
        // a deferred group gets the default thread group flags.
        if ((in_create_flags & kWiTypeMask) != (create_flags & kWiTypeMask)) return fail(c, kDarwinEINVAL);
        uint32_t out_flags = in_flags, previous = 0;
        if (interval->wlid_flags.compare_exchange_strong(previous, kWlidRtAllowed | kWlidHasId)) {
            if (create_flags & kWiGroup) interval->has_group = true; // the deferred thread group
        } else {
            if (previous & kWlidAlreadyJoined) return fail(c, kDarwinEINVAL);
            out_flags = previous; // a query for the id's flags
        }
        std::memset(params, 0, sizeof params); // wlidp_name and the syscall mask come back zero
        std::memcpy(params, &out_flags, 4);
        std::memcpy(params + 4, &create_flags, 4);
        if (!c.proc.mem.write(arg, params, sizeof params)) return fail(c, kDarwinEFAULT);
        return ok(c, 0);
    }
    default:
        return fail(c, 45 /* ENOTSUP */);
    }
}
int32_t Kernel::memory_limit(bool active) const {
    // The D84AP device tree, /defaults kern.max_task_pmem and
    // kern.entitled_max_task_pmem: what every iPhone16,2 app gets, and
    // memorystatus_act_on_entitled_task_limit, which only raises a limit.
    constexpr int32_t max_task = 3376, entitled = 6144;
    const int32_t limit = memory_limits ? (active ? memory_limits->active : memory_limits->inactive).mb : max_task;
    return process_.increased_memory_limit ? std::max(limit, entitled) : limit;
}

uint64_t Kernel::available_memory(uint64_t footprint) const {
    // xnu-10002.81.5 kern_memorystatus.c memorystatus_available_memory_internal,
    // kern_memorystatus.h isApp: this domain does not set P_MEMSTAT_MANAGED.
    if (activity_control & 1 /* PROC_DIRTY_TRACK */) return 0;
    // kern_exec.c POSIX_SPAWN_JETSAM_SET, kern_memorystatus.c
    // proc_jetsam_state_is_active_locked. Without dirty tracking or pressure
    // demotions, foreground begins at JETSAM_PRIORITY_FOREGROUND (100).
    const uint64_t limit = uint64_t(memory_limit(!memory_limits || memory_limits->priority >= 100)) << 20;
    return limit > footprint ? limit - footprint : 0;
}

bool Kernel::bsd(Cpu& c, int64_t number) {
    if (number == 499) return work_interval_ctl(c), true;
    if (number == 430) {
        // xnu-10002.81.5 kern_descrip.c sys_fileport_makeport(fd, portnamep).
        std::shared_ptr<void> file, space;
        std::string what;
        const int error = c.proc.files.fileport_reference(c.proc, int32_t(c.x(0)), file, space, what);
        if (error < 0) what = "EXC_GUARD FD FILEPORT fd=" + std::to_string(int32_t(c.x(0)));
        if (!what.empty()) return c.fault(what, c.pc() - 4, 0), true;
        if (error) return fail(c, error), true;
        // A failed copyout leaves the send right with the task, as there.
        const uint32_t name = fileport_port(file, space);
        if (!name) return KernelFiles::fileport_release(std::move(file), space), fail(c, 22), true;
        if (!c.proc.mem.store<uint32_t>(c.x(1), name)) return fail(c, kDarwinEFAULT), true;
        return ok(c, 0), true;
    }
    if (number == 431) {
        // sys_fileport_makefd(port): EINVAL unless the name is a send right
        // to a fileport; the new descriptor is close-on-exec.
        std::shared_ptr<void> file, space;
        if (!fileport_from_port(uint32_t(c.x(0)), file, space)) return fail(c, kDarwinEINVAL), true;
        int fd = -1;
        std::string what;
        const int error = c.proc.files.fileport_descriptor(c.proc, file, space, fd, what);
        KernelFiles::fileport_release(std::move(file), space);
        if (!what.empty()) return c.fault(what, c.pc() - 4, 0), true;
        if (error) return fail(c, error), true;
        return ok(c, uint64_t(fd)), true;
    }
    if (number == 142) {
        // xnu-10002.81.5 sys_generic.c gethostuuid: without
        // com.apple.private.getprivatesysid, mac_system_check_info(cred,
        // "hw.uuid") runs on iOS. The App sandbox denies it (21D61
        // Sandbox.kext names hw.uuid only beside system daemons; the SDK's
        // gethostuuid.h: "no longer supported", unavailable on iOS): EPERM
        // before the timeout is read or anything is copied out.
        const auto& sig = c.proc.executable_signature;
        const auto entitled = sig ? signed_boolean_entitlement(*sig, "com.apple.private.getprivatesysid")
                                  : std::optional<bool>(false);
        if (!entitled.has_value()) {
            c.fault("gethostuuid cannot decode the verified task entitlements", c.pc() - 4, 0);
            return true;
        }
        if (!*entitled && c.proc.bundle && !c.proc.bundle_identifier.empty()) return fail(c, 1 /* EPERM */), true;
        c.fault(std::string("gethostuuid for ") + (*entitled ? "an entitled task" : "a task outside the App sandbox") +
                " (IOBSDGetPlatformUUID) is not implemented", c.pc() - 4, 0);
        return true;
    }
    if (number == 0) {
        // xnu-10002.81.5 bsd/dev/arm/systemcalls.c: x16 == 0 is syscall(2).
        // arm_get_syscall_number takes (unsigned short)x0 and
        // arm_get_u64_syscall_args copies the arguments from x1 on. Only
        // x0/x1 and the carry come back (arm_prepare_u64_syscall_return), so
        // the other argument registers are put back after a plain return.
        const uint16_t code = uint16_t(c.x(0));
        if (code == 0) {
            c.fault("indirect syscall of syscall 0 (nosys, SIGSYS) is not implemented", c.pc() - 4, 0);
            return true;
        }
        std::array<uint64_t, 9> saved;
        for (int i = 0; i < 9; ++i) saved[i] = c.x(i);
        for (int i = 0; i < 8; ++i) c.set_x(i, saved[i + 1]);
        const uint64_t resume = c.pc();
        if (!bsd(c, code)) {
            for (int i = 0; i < 9; ++i) c.set_x(i, saved[i]);
            c.fault("unimplemented BSD syscall #" + std::to_string(code) + " via syscall(2) (x1=" +
                    std::to_string(saved[1]) + " x2=" + std::to_string(saved[2]) + ")", c.pc() - 4, 0);
            return true;
        }
        if (c.pc() == resume || c.pc() == resume - 4) // the second to be issued again
            for (int i = c.pc() == resume ? 2 : 0; i < 9; ++i) c.set_x(i, saved[i]);
        return true;
    }
    // xnu-10002.81.5 bsd/kern/{sys_generic,kern_descrip,uipc_syscalls}.c
    // and bsd/vfs/vfs_syscalls.c: cancellable file entry points call
    // __pthread_testcancel(1) before examining their arguments.
    // It also clears UT_NOTCANCELPT: only the waits of these can be cancelled.
    switch (number) {
    case 3: case 4: case 5: case 6: case 7: case 27: case 28: case 29: case 30: case 65: case 92: case 93: case 95:
    case 98: case 111: case 120: case 121: case 133: case 153: case 154: case 173: case 187: case 230: case 271:
    case 315: case 394: case 447: case 448: case 449: case 463: case 540: case 541:
        c.thread.cancel_point = true;
        if (!c.thread.cancellation_requested()) break;
        fail(c, 4); // EINTR
        return true;
    default: c.thread.cancel_point = false;
    }
    if ((number >= 268 && number <= 273) || number == 420) return named_semaphore_call(c, number);
    if (number == 446) {
        // xnu-10002.81.5 bsd/kern/kern_resource.c::proc_rlimit_control
        // resolves the task and checks credentials before flavor/argument
        // validation. No interrupt-wakeups ledger limit has been
        // installed for these tasks. osfmk/kern/task.c::task_wakeups_monitor_ctl
        // returns DISABLE/-1 on GET and prioritizes GET over ENABLE/DISABLE.
        int32_t pid = int32_t(c.x(0));
        if (pid == -1) pid = int32_t(c.proc.pid);
        const int32_t flavor = int32_t(c.x(1));
        {
            std::lock_guard lock(mutex_);
            const auto it = domain_->live_tasks.find(uint32_t(pid));
            if (it == domain_->live_tasks.end()) return fail(c, 3), true;
            auto& task = *it->second;
            const auto uid = c.proc.euid(), ruid = c.proc.audit_token[3];
            if (uid && ruid && uid != task.euid() && ruid != task.euid()) return fail(c, 13), true;
            if (flavor == 4) { // RLIMIT_FOOTPRINT_INTERVAL: flags in arg itself
                if (!(c.x(2) & 1)) return fail(c, 22), true;
                // osfmk/kern/ledger.c ledger_get_interval_max(reset=TRUE)
                // starts the new interval at the current balance, not zero.
                SurfaceLedger surfaces;
                if (!surface_ledger(*domain_, task.pid, surfaces)) return fail(c, 5), true;
                task.observe_footprint(surfaces.task_footprint(task.mem.task_usage().internal), true);
                return ok(c, 0), true;
            }
        }
        if (flavor < 1 || flavor > 4) return fail(c, 22), true;
        if (flavor == 3) { // RLIMIT_THREAD_CPULIMITS: percentage and milliseconds in arg itself
            const uint32_t limits = uint32_t(c.x(2)), percentage = limits & 0xff, interval = limits >> 8;
            // thread_set_cpulimit refuses an interval below 1 ms.
            if (int32_t(c.x(0)) != -1 || !percentage || percentage >= 100 || !interval) return fail(c, 22), true;
            c.thread.limit_cpu(uint8_t(percentage), interval * 1000000ull);
            return ok(c, 0), true;
        }
        if (flavor != 1) {
            c.fault("proc_rlimit_control flavor " + std::to_string(flavor), c.pc() - 4, 0);
            return true;
        }
        struct WakeupMonitor { uint32_t flags; int32_t rate; };
        auto args = c.proc.mem.load<WakeupMonitor>(c.x(2));
        if (!args) return fail(c, 14), true;
        if (args->flags & 4) *args = {2, -1};
        else if (args->flags & 1) {
            if (!(args->flags & 8) && args->rate <= 0) return fail(c, 22), true;
            c.fault("proc_rlimit_control enable interrupt wakeups monitor", c.pc() - 4, 0);
            return true;
        }
        if (!c.proc.mem.store(c.x(2), *args)) return fail(c, 14), true;
        return ok(c, 0), true;
    }
    if (number == 534) { // bsd/kern/kern_memorystatus.c::memorystatus_available_memory
        std::unique_lock lock(mutex_);
        SurfaceLedger surfaces;
        if (!surface_ledger(*domain_, c.proc.pid, surfaces)) {
            lock.unlock();
            c.fault("memorystatus_available_memory cannot account for IOSurface residency", c.pc() - 4, 0);
            return true;
        }
        return ok(c, available_memory(surfaces.task_footprint(c.proc.mem.task_usage().internal))), true;
    }
    if (number == 440) {
        // xnu-10002.81.5 kern_memorystatus.c::memorystatus_control permits
        // freezer preference/status queries without the outer entitlement
        // check, with the usual 64 KiB buffer limit. The individual commands
        // have different PID lookup and authorization orders below.
        const uint32_t command = uint32_t(c.x(0));
        // Commands 18/19/24 (SET/GET_PROCESS_IS_FREEZABLE, GET_PROCESS_IS_FROZEN)
        // skip the authorization check; every other command needs root or the
        // com.apple.private.memorystatus entitlement, else EPERM before any
        // argument is examined.
        if (command != 18 && command != 19 && command != 24) {
            const auto& sig = c.proc.executable_signature;
            const auto entitled = sig ? signed_boolean_entitlement(*sig, "com.apple.private.memorystatus")
                                      : std::optional<bool>(false);
            if (!entitled.has_value()) {
                c.fault("memorystatus_control cannot decode the verified task entitlements", c.pc() - 4, 0);
                return true;
            }
            if (!*entitled && c.proc.euid() != 0) return fail(c, 1 /* EPERM */), true;
            if (command == 3) { // MEMORYSTATUS_CMD_GET_JETSAM_SNAPSHOT
                // xnu-10002.81.5 kern_memorystatus.c:6782,6864,6893,8146
                // and kern_memorystatus.h:404..415. No jetsam kills or
                // freezer kills in this domain. Both histories therefore
                // have zero bytes, even for a non-null buffer. This command
                // is exempt from the general 64 KiB cap.
                const auto flags = uint32_t(c.x(2));
                if (!flags || flags == 0x80) return ok(c, 0), true;
                if (flags != 1 && flags != 2) return fail(c, kDarwinEINVAL), true;
                // On-demand and boot snapshots need actual system statistics.
            }
            if (command == 8) { // MEMORYSTATUS_CMD_GET_MEMLIMIT_PROPERTIES
                // kern_memorystatus.c memorystatus_cmd_get_memlimit_properties:
                // authorization precedes validation, proc_find precedes copyout.
                // kern_memorystatus.h v1/v2 are 16/24 bytes; flags are unused.
                const uint32_t pid = uint32_t(c.x(1));
                const uint64_t buffer = c.x(3), size = c.x(4);
                if (size > 65536 || !pid || !buffer || (size != 16 && size != 24))
                    return fail(c, kDarwinEINVAL), true;
                // kern_fork.c initializes unconfigured tasks' fields to zero;
                // task.c task_convert_phys_footprint_limit(-1) gives max_task_footprint.
                // Release XNU leaves both optional v2 increase fields zero.
                std::array<uint32_t, 6> properties{};
                {
                    std::unique_lock lock(mutex_);
                    const auto found = domain_->live_tasks.find(pid);
                    if (found == domain_->live_tasks.end()) return fail(c, 3 /* ESRCH */), true;
                    // memorystatus_get_memlimit_properties_internal returns
                    // both spawn slots, MEMORYSTATUS_MEMLIMIT_ATTR_FATAL=1.
                    const auto& kernel = found->second->kernel;
                    properties[0] = uint32_t(kernel.memory_limit(true));
                    properties[2] = uint32_t(kernel.memory_limit(false));
                    if (const auto& limits = kernel.memory_limits) {
                        properties[1] = limits->active.fatal;
                        properties[3] = limits->inactive.fatal;
                    }
                }
                if (!c.proc.mem.write(buffer, properties.data(), size)) return fail(c, kDarwinEFAULT), true;
                return ok(c, 0), true;
            }
            if (command == 13) {
                // xnu-10002.81.5 kern_memorystatus.c:7613
                // memorystatus_cmd_get_memlimit_excess_np. Always compare
                // with the inactive slot, even while the target is active.
                const uint32_t pid = uint32_t(c.x(1));
                const uint64_t buffer = c.x(3);
                if (!pid || !buffer || c.x(4) != sizeof(uint64_t) || uint32_t(c.x(2)))
                    return fail(c, kDarwinEINVAL), true;
                uint64_t delta = 0;
                {
                    std::unique_lock lock(mutex_);
                    const auto found = domain_->live_tasks.find(pid);
                    if (found == domain_->live_tasks.end()) return fail(c, 3 /* ESRCH */), true;
                    const auto& task = *found->second;
                    // The system-wide cap of 3376 MiB overflows the int product
                    // memlimit_mb * 1024 * 1024, whose uint64_t is then above
                    // any footprint: no excess without limits of its own.
                    if (const auto& limits = task.kernel.memory_limits) {
                        SurfaceLedger surfaces;
                        if (!surface_ledger(*domain_, pid, surfaces)) {
                            lock.unlock();
                            c.fault("memorystatus_control 13 cannot account for IOSurface residency", c.pc() - 4, 0);
                            return true;
                        }
                        const uint64_t limit = uint64_t(limits->inactive.mb) << 20;
                        const uint64_t footprint = surfaces.task_footprint(task.mem.task_usage().internal);
                        if (footprint > limit) delta = footprint - limit;
                        if (c.proc.opts.trace_kernel)
                            std::fprintf(stderr, "[memlimit] pid=%u footprint=%llu inactive=%llu excess=%llu\n",
                                         pid, footprint, limit, delta);
                    }
                }
                if (!c.proc.mem.store(buffer, delta)) return fail(c, kDarwinEFAULT), true;
                return ok(c, 0), true;
            }
            if (command == 14 || command == 15) {
                // MEMORYSTATUS_CMD_ELEVATED_INACTIVEJETSAMPRIORITY_{ENABLE,DISABLE}:
                // memorystatus_update_inactive_jetsam_priority_band(pid, command,
                // JETSAM_PRIORITY_ELEVATED_INACTIVE, flags != 0) after the
                // 64 KiB buffer-size check. proc_find failure is ESRCH; the
                // band change itself cannot fail. The effective-now priority
                // move has no counterpart: no jetsam bands run here.
                if (c.x(4) > 65536) return fail(c, kDarwinEINVAL), true;
                std::unique_lock lock(mutex_);
                auto target = domain_->live_tasks.find(uint32_t(c.x(1)));
                if (target == domain_->live_tasks.end()) return fail(c, 3 /* ESRCH */), true;
                target->second->elevated_inactive_band = command == 14;
                return ok(c, 0), true;
            }
            c.fault("memorystatus_control command " + std::to_string(command) + " for an entitled task is not implemented",
                    c.pc() - 4, 0);
            return true;
        }
        const uint32_t pid = uint32_t(c.x(1));
        if (c.x(4) > 65536 || !pid) return fail(c, kDarwinEINVAL), true;
        if (command == 24) {
            // memorystatus_get_process_is_frozen never proc_find()s a foreign
            // PID: even an absent one gets EPERM rather than ESRCH.
            if (pid != c.proc.pid) return fail(c, kDarwinEPERM), true;
            return ok(c, 0), true; // No freezer has set P_MEMSTAT_FROZEN.
        }
        if (command == 19) {
            // memorystatus_get_process_is_freezable resolves the PID first,
            // then permits only current_proc, even for an entitled caller.
            std::unique_lock lock(mutex_);
            auto target = domain_->live_tasks.find(pid);
            if (target == domain_->live_tasks.end()) return fail(c, 3 /* ESRCH */), true;
            if (target->second != &c.proc) return fail(c, kDarwinEPERM), true;
            return ok(c, target->second->freeze_disabled ? 0 : 1), true;
        }
        // memorystatus_set_process_is_freezable: flags is a boolean, not a
        // bitmask. Enabling requires privilege before PID lookup; disabling
        // one's own task requires no entitlement at all. Buffers are ignored.
        const bool enable = uint32_t(c.x(2)) != 0;
        auto has_privilege = [&]() -> std::optional<bool> {
            const auto& sig = c.proc.executable_signature;
            auto entitled = sig ? signed_boolean_entitlement(*sig, "com.apple.private.memorystatus")
                                : std::optional<bool>(false);
            if (!entitled.has_value())
                c.fault("memorystatus_control cannot decode the verified task entitlements", c.pc() - 4, 0);
            return entitled;
        };
        std::optional<bool> privileged;
        if (enable) {
            privileged = has_privilege();
            if (!privileged.has_value()) return true;
            if (!*privileged) return fail(c, kDarwinEPERM), true;
        }
        std::unique_lock lock(mutex_);
        auto target = domain_->live_tasks.find(pid);
        if (target == domain_->live_tasks.end()) return fail(c, 3 /* ESRCH */), true;
        if (target->second != &c.proc) {
            if (!privileged.has_value()) {
                privileged = has_privilege();
                if (!privileged.has_value()) return true;
            }
            // Each launched task currently owns its own Jetsam coalition;
            // no foreign task qualifies for the coalition-leader exception.
            if (!*privileged) return fail(c, kDarwinEPERM), true;
        }
        target->second->freeze_disabled = !enable;
        return ok(c, 0), true;
    }
    if (number == 494) return persona(c), true;
    if (number == 374 || number == 375) return kevent(c, number == 375);
    if (number == 363) return kevent(c, false, EventABI::Legacy);
    if (number == 369) return kevent(c, false, EventABI::Wide); // syscalls.master: kevent64
    if (number == 117) {
        // xnu-10002.81.5 bsd/kern/kern_resource.c getrusage: RUSAGE_SELF (0)
        // fills ru_utime/ru_stime from calcru (all threads of the task),
        // RUSAGE_CHILDREN (-1) copies p_cru (no children here: zeros), other
        // values EINVAL; the 64-bit user_rusage is 144 bytes (two 16-byte
        // timevals, 14 longs). calcru here sums the host CPU time of this
        // task's guest threads that are running; the remaining counters
        // (faults, signals, context switches...) are not tracked and stay 0.
        const int who = int32_t(c.x(0));
        if (who != 0 && who != -1) return fail(c, kDarwinEINVAL), true;
        uint8_t usage[144]{};
        if (who == 0) {
            uint64_t user100ns = 0, kernel100ns = 0;
            auto add = [&](HANDLE h) {
                FILETIME created, exited, kernel, user;
                if (!GetThreadTimes(h, &created, &exited, &kernel, &user)) return;
                user100ns += (uint64_t(user.dwHighDateTime) << 32) | user.dwLowDateTime;
                kernel100ns += (uint64_t(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
            };
            for (const auto& t : c.proc.threads()) {
                if (t.get() == &c.thread) add(GetCurrentThread());
                else if (t->host.joinable() && !t->finished) add(t->host.native_handle());
            }
            auto timeval = [&](size_t at, uint64_t ticks) {
                const int64_t sec = int64_t(ticks / 10000000);
                const int32_t usec = int32_t((ticks % 10000000) / 10);
                std::memcpy(usage + at, &sec, 8);
                std::memcpy(usage + at + 8, &usec, 4);
            };
            timeval(0, user100ns);
            timeval(16, kernel100ns);
            // calcru: ru_maxrss is resident_size_max of MACH_TASK_BASIC_INFO.
            uint64_t virtual_size = 0, resident = 0;
            if (c.proc.mem.resident_size(virtual_size, resident)) {
                std::lock_guard lock(mutex_);
                c.proc.peak_resident = std::max(c.proc.peak_resident, resident);
                std::memcpy(usage + 32, &c.proc.peak_resident, 8);
            }
        }
        if (!c.proc.mem.write(c.x(1), usage, sizeof usage)) return fail(c, kDarwinEFAULT), true;
        return ok(c, 0), true;
    }
    if (number == 530) {
        const int error = workloop_ctl(c);
        if (error) fail(c, error); else ok(c, 0);
        return true;
    }
    if (number == 367 || number == 368) return workqueue_call(c, number);
    if (number == 301 || number == 302) return psynch_mutex(c, number == 302);
    if ((number >= 303 && number <= 305) || number == 312) return psynch_condition(c, number);
    if (number >= 306 && number <= 308) return psynch_rwlock(c, number);
    if (number == 515 || number == 516 || number == 544) return ulock(c, number);
    {
        const std::array saved{c.x(0), c.x(1)};
        if (c.proc.files.handle(c, number)) {
            if (c.x(0) != KernelFiles::wait_aborted || !(c.pstate() & (1u << 29))) return true;
            // kern_synch.c _sleep: ps_sigintr of the signal that comes next.
            // Without a signal, after thread_abort_safely, the wait goes on.
            bool again = !c.thread.cancel_point || !c.thread.cancellation_requested();
            if (const auto signals = c.thread.deliverable_signals(); signals && again) {
                std::lock_guard lock(bsd_mutex);
                again = sigactions[std::countr_zero(signals) + 1].flags & 2; // SA_RESTART
            }
            if (!again) return fail(c, 4), true;
            // arm_prepare_u64_syscall_return: ERESTART issues the same call after the handler.
            c.set_x(0, saved[0]);
            c.set_x(1, saved[1]);
            c.set_pc(c.pc() - 4);
            return true;
        }
    }
    if (process_call(c, number)) return true;
    if (number == 322) {
        // xnu-10002.81.5 bsd/kern/kern_resource.c iopolicysys,
        // iopolicysys_vfs_allow_lowspace_writes; bsd/sys/resource.h.
        struct { int32_t scope, type, policy; } args{};
        if (!c.proc.mem.read(c.x(1), &args, sizeof args)) { fail(c, kDarwinEFAULT); return true; }
        if (args.type == 3) {
            // xnu-10002.81.5 kern_resource.c::iopolicysys_vfs_materialize_dataless_files
            // and get/set_{proc,thread}_materialize_policy. All local vnodes
            // have contents; this policy controls faults on dataless vnodes only.
            if (args.scope != 0 && args.scope != 1) return fail(c, kDarwinEINVAL), true;
            if (int32_t(c.x(0)) == 1) {
                args.policy = args.scope ? c.thread.dataless_policy : (c.proc.materialize_dataless.load() ? 2 : 1);
                if (!c.proc.mem.write(c.x(1), &args, sizeof args)) return fail(c, kDarwinEFAULT), true;
            } else if (int32_t(c.x(0)) == 2 && args.policy >= 0 && args.policy <= 2) {
                if (args.scope) c.thread.dataless_policy = args.policy;
                else c.proc.materialize_dataless.store(args.policy == 2);
            } else return fail(c, kDarwinEINVAL), true;
            return ok(c, 0), true;
        }
        if (args.type != 9) {
            c.fault("iopolicysys type " + std::to_string(args.type) + " is not implemented", c.pc() - 4, 0);
            return true;
        }
        if (args.scope != 0) { fail(c, kDarwinEINVAL); return true; }
        if (int32_t(c.x(0)) == 1) { // IOPOL_CMD_GET
            args.policy = c.proc.allow_low_space_writes.load() ? 1 : 0;
            if (!c.proc.mem.write(c.x(1), &args, sizeof args)) fail(c, kDarwinEFAULT);
            else ok(c, 0);
            return true;
        }
        const auto& sig = c.proc.executable_signature;
        const auto entitlement = sig ? signed_boolean_entitlement(*sig, "com.apple.private.vfs.allow-low-space-writes")
                                     : std::optional<bool>(false);
        if (!entitlement.has_value()) {
            c.fault("iopolicysys cannot decode the verified task entitlements", c.pc() - 4, 0); return true;
        }
        if (!*entitlement) { fail(c, kDarwinEPERM); return true; }
        if (!c.proc.static_trust.has_value()) {
            c.fault("iopolicysys private entitlement requires the device static trust cache", c.pc() - 4, 0);
            return true;
        }
        if (!*c.proc.static_trust) {
            if (sig->cms_signed) {
                c.fault("iopolicysys non-static CMS entitlement policy is not implemented", c.pc() - 4, 0);
            } else fail(c, kDarwinEPERM);
            return true;
        }
        // This particular xnu handler falls through for non-GET commands;
        // after checking the entitlement, an unknown policy changes no bit.
        if (args.policy == 0 || args.policy == 1) c.proc.allow_low_space_writes.store(args.policy == 1);
        if (c.proc.opts.trace_kernel)
            std::fprintf(stderr, "[iopolicy] static trust, low-space writes=%d\n", int(c.proc.allow_low_space_writes.load()));
        ok(c, 0);
        return true;
    }
    if (number == 381) {
        // xnu-10002.81.5 security/mac_base.c __mac_syscall: copyinstr the
        // MAC_MAX_POLICY_NAME (security/mac.h: 32), dispatch by exact name.
        // A missing policy returns ENOPOLICY without inspecting its arguments.
        std::string name;
        for (uint64_t i = 0; i < 32; ++i) {
            const auto ch = c.proc.mem.load<uint8_t>(c.x(0) + i);
            if (!ch) return fail(c, kDarwinEFAULT), true;
            if (!*ch) {
                if (name == "Sandbox") return sandbox_query(c);
                if (name == "AMFI" && c.proc.native_exec) {
                    // xnu-10002.81.5 security/mac_base.c __mac_syscall.
                    // 21D61 AMFI 0xfffffff02904b100 initializes w19 to ENOSYS;
                    // bootarg query 96 (slot 6 at 0xfffffff02904ba28) jumps
                    // straight to 0xfffffff02904b490, without reading the argument.
                    if (int32_t(c.x(1)) == 96) return fail(c, 78), true;
                    // 21D61 AppleMobileFileIntegrity mpo_policy_syscall case 90
                    // (0xfffffff02904b138): copyin two words and copyout eight
                    // bytes via the second word. dyld-1122.1.2 DyldDelegates.cpp.
                    if (int32_t(c.x(1)) != 90) {
                        c.fault("AMFI policy call " + std::to_string(int32_t(c.x(1))) +
                                " is not implemented", c.pc() - 4, 0);
                        return true;
                    }
                    if (!c.x(2)) return fail(c, kDarwinEINVAL), true;
                    uint64_t req[2];
                    if (!c.proc.mem.read(c.x(2), req, sizeof req)) return fail(c, kDarwinEFAULT), true;
                    // 21D61 policy at 0xfffffff02904c4b4 for an ordinary,
                    // unentitled process with developer mode off: 0x49;
                    // cs_require_lv() on this build adds bit 5 at +0x9c.
                    // For ordinary App jobs the development profile disables
                    // global and per-job LV independently of OS Developer Mode.
                    // 21D61 0xfffffff02904c550 ORs cs_require_lv() into bit 5.
                    // 21D61 AMFI 0xfffffff02904c4b4 (disassembled from the local kext):
                    //   restricted proc (proc+0x454 bit 8)                 -> 0x49
                    //   developer mode && CS_GET_TASK_ALLOW (csflags bit 2) -> 0x5f, plus 0x100
                    //   swift-playgrounds-app.development-build entitlement -> 0x5b
                    //   otherwise                                          -> 0x49
                    //   | cs_require_lv() << 5
                    // dyld-1122 AMFI_DYLD_OUTPUT_*: 0x5f = AT_PATH | PATH_VARS | CUSTOM_SHARED_CACHE |
                    // FALLBACK_PATHS | PRINT_VARS | LIBRARY_INTERPOSING. Guest jobs are never restricted.
                    const bool strict = c.proc.opts.signature_policy == SignaturePolicy::Strict;
                    const bool debuggable = !strict && c.proc.opts.developer_mode && c.proc.opts.development_get_task_allow;
                    uint64_t policy = debuggable ? 0x15f : 0x49;
                    if (strict) policy |= 0x20; // cs_require_lv() in the strict profile
                    // Diagnostics only (--diag-amfi-policy): e.g. allow DYLD_PRINT_* to see dyld's own logs.
                    if (c.proc.opts.diag_amfi_policy) policy = *c.proc.opts.diag_amfi_policy;
                    if (!c.proc.mem.store<uint64_t>(req[1], policy)) return fail(c, kDarwinEFAULT), true;
                    if (c.proc.opts.trace_kernel) std::fprintf(stderr, "[amfi] dyld policy=%#llx\n", (unsigned long long)policy);
                    ok(c, 0);
                    return true;
                }
                return fail(c, 103 /* ENOPOLICY */), true;
            }
            name.push_back(char(*ch));
        }
        return fail(c, 63 /* ENAMETOOLONG */), true;
    }
    if (number == 73) {
        // xnu-10002.81.5 bsd/kern/kern_mman.c munmap(): page-aligned
        // start, nonzero rounded length, reject wrap and out-of-map range.
        const uint64_t address = c.x(0), length = c.x(1);
        if ((address & (GuestMemory::kPage - 1)) || !length || address >= GuestMemory::kAddressLimit ||
            length > GuestMemory::kAddressLimit - address) return fail(c, kDarwinEINVAL), true;
        if (!c.proc.mem.unmap(address, GuestMemory::page_ceil(length))) return fail(c, kDarwinEINVAL), true;
        ok(c, 0);
        return true;
    }
    if (number == 203 || number == 204) {
        int error = c.proc.mem.wire_pages(c.x(0), c.x(1), number == 203);
        if (error) fail(c, error); else ok(c, 0);
        return true;
    }
    if (number == 75) {
        // xnu-10002.81.5 syscalls.master BSD 75; kern_mman.c madvise,
        // vm_user.c mach_vm_behavior_set rounds reusable advice to hardware pages.
        const auto start = c.x(0), size = c.x(1);
        const int advice = int32_t(c.x(2));
        if (advice < 0 || advice > 10) return fail(c, kDarwinEINVAL), true;
        if (advice == 10) return fail(c, 45 /* ENOTSUP on release kernels */), true;
        if (advice <= 3) {
            // xnu-10002.81.5 kern_mman.c madvise maps NORMAL/RANDOM/SEQUENTIAL
            // to VM_BEHAVIOR_DEFAULT/RANDOM/SEQUENTIAL; vm_user.c rounds
            // nonempty ranges to map pages. vm_map_behavior_set preserves data.
            if (!size) return ok(c, 0), true; // vm_map_range_overflows and mach_vm_behavior_set
            if (start >= GuestMemory::kAddressLimit || size > GuestMemory::kAddressLimit - start)
                return fail(c, kDarwinEINVAL), true;
            const auto lo = GuestMemory::page_floor(start), hi = GuestMemory::page_ceil(start + size);
            const bool mapped = advice == 3 ? c.proc.mem.will_need(lo, hi)
                                            : c.proc.mem.set_access_behavior(lo, hi, uint8_t(advice));
            if (!mapped) return fail(c, kDarwinEINVAL), true;
            return ok(c, 0), true;
        }
        if (advice == 5) {
            // kern_mman.c madvise: arm64 rejects a nonempty range beginning
            // at NULL. mach_vm_behavior_set then rounds to map pages.
            if (!size) return ok(c, 0), true;
            if (!start || start >= GuestMemory::kAddressLimit || size > GuestMemory::kAddressLimit - start)
                return fail(c, kDarwinEINVAL), true;
            auto result = c.proc.mem.free_pages(GuestMemory::page_floor(start), GuestMemory::page_ceil(start + size));
            if (!result) c.fault("madvise MADV_FREE backing unsupported or host reset failed", c.pc()-4, start);
            else if (*result) ok(c, 0);
            else fail(c, kDarwinEINVAL);
            return true;
        }
        if (advice == 4) {
            // vm_user.c: DONTNEED is vm_map_msync(VM_SYNC_DEACTIVATE | VM_SYNC_CONTIGUOUS).
            // Darwin keeps the contents, unlike Linux. A hole is KERN_INVALID_ADDRESS.
            if (!size) return ok(c, 0), true;
            const auto lo = GuestMemory::page_floor(start);
            const bool mapped = start < GuestMemory::kAddressLimit && size <= GuestMemory::kAddressLimit - start &&
                                c.proc.mem.check(lo, GuestMemory::page_ceil(start + size) - lo, kProtNone);
            return mapped ? ok(c, 0) : fail(c, kDarwinEINVAL), true;
        }
        if (advice == 6) {
            // MADV_ZERO_WIRED_PAGES marks the entries, for the time when wired
            // pages are taken away. Unmapped pages are never seen again here.
            if (!size) return ok(c, 0), true;
            const auto lo = GuestMemory::page_floor(start);
            const bool mapped = start < GuestMemory::kAddressLimit && size <= GuestMemory::kAddressLimit - start &&
                                c.proc.mem.check(lo, GuestMemory::page_ceil(start + size) - lo, kProtNone);
            return mapped ? ok(c, 0) : fail(c, kDarwinEINVAL), true;
        }
        if (start >= GuestMemory::kAddressLimit || size > GuestMemory::kAddressLimit - start ||
            (!start && size && advice == 7)) return fail(c, kDarwinEINVAL), true;
        std::string why;
        const auto result = c.proc.mem.advise_reusable(GuestMemory::page_floor(start),
                                                      GuestMemory::page_ceil(start + size), advice, &why);
        if (!result.has_value()) c.fault("madvise: reusable backing unsupported or discard failed: " + why, c.pc() - 4, start);
        else if (*result) ok(c, 0);
        else fail(c, kDarwinEINVAL);
        return true;
    }
    if (number == 74) {
        // xnu-10002.81.5 bsd/kern/kern_mman.c mprotect() -> mach_vm_protect:
        // aligned address, rounded length; EINVAL on overflow, ENOMEM on a
        // hole, EACCES when requested protection exceeds the mapping maximum.
        const uint64_t address = c.x(0), length = c.x(1);
        uint64_t requested = c.x(2);
        if ((address & (GuestMemory::kPage - 1)) || address >= GuestMemory::kAddressLimit ||
            length > GuestMemory::kAddressLimit - address) return fail(c, kDarwinEINVAL), true;
        if (requested & ~uint64_t(7)) {
            c.fault("mprotect extended protection flags are not implemented", c.pc() - 4, address);
            return true;
        }
        // kern_mman.c mprotect(): write/execute also imply read (#if 3936456).
        if (requested & (kProtWrite | kProtExec)) requested |= kProtRead;
        const auto size = GuestMemory::page_ceil(length);
        std::string unsupported;
        const auto kr = c.proc.mem.mach_protect(address, size, int(requested), false, false, unsupported);
        if (kr) return fail(c, kr == 2 ? 13 /* EACCES */ : kr == 1 ? kDarwinENOMEM : kDarwinEINVAL), true;
        ok(c, 0);
        return true;
    }
    if (number == 49) {
        // xnu-10002.81.5 bsd/kern/kern_prot.c getlogin: copy namelen bytes
        // (capped at MAXLOGNAME 255) of the session's s_login. 21D61 launchd
        // spawns each job with posix_spawnattr_set_login_np(UserName), and
        // kern_exec.c applies POSIX_SPAWN_POSIX_CRED_LOGIN by setlogin_internal
        // after setsid. Every job here runs as its passwd account (the guest's
        // /private/etc/passwd entry for the task's uid), so that is s_login.
        const uint32_t size = std::min<uint32_t>(uint32_t(c.x(1)), 255);
        std::vector<uint8_t> login(size, 0);
        const auto passwd = c.proc.rootfs ? c.proc.rootfs->find("/private/etc/passwd") : std::nullopt;
        if (!passwd || passwd->type != RootVolume::Type::File) {
            c.fault("getlogin: guest passwd database unavailable", c.pc() - 4, 0);
            return true;
        }
        std::string_view database(reinterpret_cast<const char*>(c.proc.rootfs->data(*passwd)), size_t(passwd->size));
        const std::string uid = std::to_string(c.proc.audit_token[1]);
        std::string_view account;
        while (!database.empty() && account.empty()) {
            const auto newline = database.find('\n');
            auto line = database.substr(0, newline);
            database.remove_prefix(newline == database.npos ? database.size() : newline + 1);
            if (line.empty() || line.front() == '#') continue;
            const auto first = line.find(':'), second = line.find(':', first + 1), third = line.find(':', second + 1);
            if (third == line.npos || line.substr(second + 1, third - second - 1) != uid) continue;
            account = line.substr(0, first);
        }
        if (account.empty() || account.size() >= 255) {
            c.fault("getlogin: no guest passwd account for uid " + uid, c.pc() - 4, 0);
            return true;
        }
        std::memcpy(login.data(), account.data(), std::min<size_t>(account.size(), size));
        if (size && !c.proc.mem.write(c.x(0), login.data(), size)) return fail(c, kDarwinEFAULT), true;
        ok(c, 0);
        return true;
    }
    if (number == 294) {
        // xnu-10002.81.5 bsd/vm/vm_unix.c shared_region_check_np():
        // first mapping's base; EINVAL for no region, EFAULT on copyout.
        std::lock_guard lock(bsd_mutex);
        if (c.x(0) == ~uint64_t(0)) { // mach/dyld_pager.h DYLD_VM_END_MWL
            disallow_map_with_linking = true;
            ok(c, 0);
            return true;
        }
        if (!c.proc.cache || shared_region_detached) return fail(c, kDarwinEINVAL), true;
        if (!c.x(0)) {
            // vm_shared_region_remove has the kernel-only overwrite_immutable flag.
            for (const auto& mapping : c.proc.cache->mappings()) c.proc.mem.unmap(mapping.address, mapping.size, true);
            if (c.proc.cache->dynamic_data_max_size)
                c.proc.mem.unmap(c.proc.cache->dynamic_data_address, GuestMemory::kPage, true);
            shared_region_detached = true;
            ok(c, 0);
            return true;
        }
        if (c.proc.cache->mappings().empty()) return fail(c, kDarwinENOMEM), true;
        if (!c.proc.mem.store<uint64_t>(c.x(0), c.proc.cache->mappings().front().address))
            return fail(c, kDarwinEFAULT), true;
        ok(c, 0);
        return true;
    }
    if (number == 545) {
        // xnu-10002.81.5 proc_info.c proc_info_extended_id: both compare
        // flags (proc_info_private.h PIF_COMPARE_IDVERSION 1, _UNIQUEID 2) at
        // once is EINVAL; otherwise proc_info_internal with flags and ext_id,
        // which only PROC_INFO_CALL_PIDINFO reads: after proc_find, a pid
        // version or unique ID other than ext_id is ESRCH. The remaining
        // arguments follow flags and ext_id, two registers later than in 336.
        const uint32_t flags = uint32_t(c.x(3));
        if ((flags & 3) == 3) return fail(c, kDarwinEINVAL), true;
        if (int32_t(c.x(0)) != 2) {
            c.fault("proc_info_extended_id call " + std::to_string(int32_t(c.x(0))) + " is not implemented", c.pc() - 4, 0);
            return true;
        }
        if (flags & 3) {
            std::lock_guard lock(mutex_);
            const auto live = domain_->live_tasks.find(uint32_t(c.x(1)));
            if (live != domain_->live_tasks.end() && !live->second->exiting) {
                const uint64_t expected = (flags & 1) ? uint64_t(live->second->pid_version) : live->second->unique_id;
                if (c.x(4) != expected) return fail(c, 3 /* ESRCH */), true;
            }
        }
        c.set_x(3, c.x(5));
        c.set_x(4, c.x(6));
        c.set_x(5, c.x(7));
        number = 336;
    }
    if (number == 336) {
        if (int32_t(c.x(0)) == 8) {
            // xnu-10002.81.5 proc_info.c proc_dirtycontrol, proc_info.h and
            // kern_memorystatus.c memorystatus_validate_track_flags/dirty_{set,get,clear}.
            constexpr uint32_t track = 1, allow_idle_exit = 2, defer = 4, launching = 8, defer_always = 16;
            const uint32_t pid = uint32_t(c.x(1)), flavor = uint32_t(c.x(2)), control = uint32_t(c.x(3));
            std::unique_lock lock(mutex_);
            const auto entry = domain_->live_tasks.find(pid);
            if (entry == domain_->live_tasks.end()) return fail(c, 3 /* ESRCH */), true;
            auto& target = *entry->second;
            auto& state = target.kernel;
            if (flavor == 3) {
                // DEFER is input only: its bit means IS_DIRTY in the result.
                uint32_t flags = state.activity_control & (track | allow_idle_exit | launching);
                if (state.activity_dirty) flags |= 4; // PROC_DIRTY_IS_DIRTY
                return ok(c,flags), true;
            }
            if (flavor < 1 || flavor > 4) return ok(c,0), true; // no matching case in proc_dirtycontrol
            if (target.exiting) return fail(c,16 /* EBUSY */), true;
            if (flavor == 1) {
                // In this process domain the common parent is launchd (PID 1).
                if (pid != c.proc.pid) return fail(c,kDarwinEPERM), true;
                if (state.activity_terminated) return fail(c,16 /* EBUSY */), true;
                if (((control & (allow_idle_exit | launching)) && !(control & track)) ||
                    ((control & defer) && (control & defer_always)) ||
                    ((control & (defer | defer_always)) && !(control & allow_idle_exit)))
                    return fail(c,kDarwinEINVAL), true;
                // memorystatus_dirty_track accumulates these bits. This domain
                // has no Jetsam pressure or priority bands; deferral affects
                // idle demotion there, not the process's clean/dirty state.
                state.activity_control |= control & (track | allow_idle_exit | launching | defer | defer_always);
                return ok(c,0), true;
            }
            if (!(state.activity_control & track)) return fail(c,kDarwinEINVAL), true;
            if (flavor == 4) {
                if (!(control & (launching | defer | defer_always))) return fail(c,kDarwinEINVAL), true;
                if (control & launching) state.activity_control &= ~launching;
                if (control & (defer | defer_always)) state.activity_control &= ~(defer | defer_always);
                return ok(c,0), true;
            }
            if (pid != c.proc.pid) {
                lock.unlock();
                c.fault("memorystatus external dirty shutdown signal is not implemented",c.pc()-4,0);
                return true;
            }
            // memorystatus_dirty_set: after proc_terminate no new dirty
            // period is allowed. Ending the current one posts SIGKILL.
            if (control && state.activity_terminated) return fail(c,16 /* EBUSY */), true;
            if (state.activity_dirty == bool(control)) return fail(c,37 /* EALREADY */), true;
            // kern_memorystatus.c memorystatus_dirty_set: account only transitions.
            const auto now = Cpu::counter_ticks();
            if (control) state.dirty_start = now;
            else state.dirty_ticks += now - state.dirty_start;
            state.activity_dirty = bool(control);
            if (state.activity_terminated) {
                lock.unlock();
                ok(c,0);
                raise_signal(c,9); // SIGKILL cannot be blocked or caught
                return true;
            }
            return ok(c,0), true;
        }
        // xnu-10002.81.5 bsd/kern/proc_info.c proc_setcontrol,
        // PROC_SELFSET_THREADNAME, bsd_setthreadname. Only the caller's
        // uthread changes. Stage copyin so failure preserves its old name.
        if (int32_t(c.x(0)) == 5) {
            if (int32_t(c.x(1)) != c.proc.pid) return fail(c, kDarwinEINVAL), true;
            if (int32_t(c.x(2)) != 2) {
                c.fault("proc_setcontrol flavor " + std::to_string(int32_t(c.x(2))) + " is not implemented",
                        c.pc() - 4, 0);
                return true;
            }
            decltype(c.thread.bsd_name) name{};
            const auto size = uint32_t(c.x(5));
            if (size >= name.size()) return fail(c, 63 /* ENAMETOOLONG */), true;
            if (size && !c.proc.mem.read(c.x(4), name.data(), size)) return fail(c, kDarwinEFAULT), true;
            // strncpy in bsd_setthreadname zero-fills after an embedded NUL.
            std::fill(std::find(name.begin(), name.end(), '\0'), name.end(), '\0');
            c.thread.bsd_name = name;
            c.thread.bsd_name_allocated = true;
            ok(c, 0);
            return true;
        }
        // xnu-10002.81.5 bsd/sys/proc_info_private.h,
        // bsd/kern/proc_info.c proc_pidinfo and proc_piduniqidentifierinfo.
        if (int32_t(c.x(0)) == 3) {
            // xnu-10002.81.5 bsd/kern/proc_info.c::proc_pidfdinfo (lines
            // 2757-2839): flavor size is checked before proc_find, same-user
            // security before fp_get_ftype. arm64 clang against
            // XNU 10002.81.5 bsd/sys/proc_info.h gives 24 + 768 = 792 bytes.
            // socket_info has a 240-byte prefix before its protocol union;
            // un_sockinfo is the largest arm at
            // 16 + 2 * SOCK_MAXADDRLEN (255) = 526 bytes, rounded to 528
            // for 8-byte alignment. Copy out only completed protocol arms.
            constexpr uint32_t socket_fdinfo_size = sizeof(socket_abi::FdInfo);
            constexpr int proc_pidfd_socketinfo = 3;
            const auto flavor = int32_t(c.x(2));
            if (flavor != proc_pidfd_socketinfo) {
                return fail(c, kDarwinEINVAL), true;
            }
            if (uint32_t(c.x(5)) < socket_fdinfo_size) return fail(c, kDarwinENOMEM), true;

            Process* target = &c.proc;
            std::unique_lock other_lock(mutex_, std::defer_lock);
            const auto pid = int32_t(c.x(1));
            if (pid != c.proc.pid) {
                other_lock.lock();
                const auto live = domain_->live_tasks.find(uint32_t(pid));
                if (live == domain_->live_tasks.end() || live->second->exiting)
                    return fail(c, 3 /* ESRCH */), true;
                target = live->second;
                // proc_security_policy(CHECK_SAME_USER): root may inspect
                // any live process; other callers must share the euid.
                if (c.proc.euid() && c.proc.euid() != target->euid())
                    return fail(c, kDarwinEPERM), true;
            }

            const int32_t fd = int32_t(c.x(3));
            KernelFiles::ProcFdSocketInfoSnapshot snapshot;
            if (int error = target->files.proc_fd_socketinfo_snapshot(fd, snapshot))
                return fail(c, error), true;
            if (c.proc.opts.trace_kernel)
                std::fprintf(stderr, "[socketinfo] fd=%d family=%d type=%d bound=%d host=%d "
                    "open=%#x fd_status=%#x guard=%#x snd_ticks=%d rcv_ticks=%d protocol=%d "
                    "last_connected=%d last_connecting=%d last_rx_bytes=%lld last_error=%d\n",
                    fd, snapshot.domain, snapshot.type, snapshot.bound, snapshot.host, snapshot.open_flags,
                    snapshot.status, snapshot.guard_flags, snapshot.timeout_ticks[0], snapshot.timeout_ticks[1],
                    snapshot.protocol, snapshot.transport ? int(snapshot.transport->connected) : -1,
                    snapshot.transport ? int(snapshot.transport->connecting) : -1,
                    snapshot.transport ? static_cast<long long>(snapshot.transport->bytes) : -1LL,
                    snapshot.transport ? snapshot.transport->error : -1);
            // pid_socketinfo copies out only after fill_socketinfo succeeds.
            if (snapshot.output) {
                if (other_lock.owns_lock()) other_lock.unlock();
                if (!c.proc.mem.write(c.x(4), &*snapshot.output, socket_fdinfo_size))
                    return fail(c, kDarwinEFAULT), true;
                return ok(c, socket_fdinfo_size), true;
            }
            c.fault("PROC_PIDFDSOCKETINFO unsupported: socket " + std::to_string(snapshot.domain) + "/" +
                    std::to_string(snapshot.type) + "/" + std::to_string(snapshot.protocol) +
                    ": guest socket/PCB identity, sockbuf accounting and protocol control block state are not modeled",
                    c.pc() - 4, 0);
            return true;
        }
        if (int32_t(c.x(0)) == 2) {
            const auto flavor = int32_t(c.x(2));
            if (flavor == 1) {
                // proc_info.c proc_pidinfo / proc_pidfdlist: a null buffer
                // asks for allocated capacity plus 20, not the active count.
                constexpr auto stride = sizeof(KernelFiles::FdInfo);
                const uint32_t size = uint32_t(c.x(5));
                if (c.x(4) && size < stride) return fail(c, kDarwinENOMEM), true;
                if (int32_t(c.x(1)) != c.proc.pid) {
                    std::lock_guard lock(mutex_);
                    const auto live = domain_->live_tasks.find(uint32_t(c.x(1)));
                    if (live == domain_->live_tasks.end() || live->second->exiting) return fail(c, 3), true;
                    if (c.proc.euid() && c.proc.euid() != live->second->euid()) return fail(c, kDarwinEPERM), true;
                    c.fault("PROC_PIDLISTFDS of another process is not implemented", c.pc() - 4, 0);
                    return true;
                }
                if (!c.x(4)) return ok(c, (c.proc.files.descriptor_capacity() + 20) * stride), true;
                std::vector<KernelFiles::FdInfo> list;
                if (!c.proc.files.descriptor_list(size / stride, list)) {
                    c.fault("PROC_PIDLISTFDS unknown file type", c.pc() - 4, 0);
                    return true;
                }
                const auto bytes = list.size() * stride;
                if (bytes && !c.proc.mem.write(c.x(4), list.data(), bytes)) return fail(c, kDarwinEFAULT), true;
                return ok(c, bytes), true;
            }
            if (flavor == 11) {
                // PROC_PIDPATHINFO: proc_info.c proc_pidinfo sizes it at
                // MAXPATHLEN (smaller buffers get ENOMEM), caps it at
                // PROC_PIDPATHINFO_MAXSIZE (EOVERFLOW) and performs no
                // same-user check; proc_pidpathinfo copies the whole zeroed
                // buffer holding the text vnode's path (vn_getpath: ENOSPC
                // when it does not fit). Other tasks resolve through the
                // shared job table (this runner launched them).
                const uint32_t size = uint32_t(c.x(5));
                if (size < 1024) return fail(c, kDarwinENOMEM), true;
                if (size > 4 * 1024) return fail(c, 84 /* EOVERFLOW */), true;
                std::string path;
                const auto pid = uint32_t(c.x(1));
                if (int32_t(pid) == c.proc.pid) path = c.proc.files.executable_path;
                else {
                    std::lock_guard lock(mutex_);
                    if (auto job = domain_->jobs.find(pid); job != domain_->jobs.end()) path = job->second.program;
                }
                if (path.empty()) return fail(c, 3 /* ESRCH */), true;
                if (path.size() + 1 > size) return fail(c, 28 /* ENOSPC */), true;
                std::vector<char> buffer(size, 0);
                std::memcpy(buffer.data(), path.data(), path.size());
                if (!c.proc.mem.write(c.x(4), buffer.data(), size)) return fail(c, kDarwinEFAULT), true;
                ok(c, 0);
                return true;
            }
            if (flavor == 7 || flavor == 8 || flavor == 22 || flavor == 23 || flavor == 31) return region_information(c, uint32_t(flavor));
            if (flavor == 5 || flavor == 6 || flavor == 15 || flavor == 28) return thread_information(c, uint32_t(flavor));
            if (flavor == 29) return rt_fault_information(c);
            if (flavor != 2 && flavor != 3 && flavor != 4 && flavor != 9 && flavor != 13 && flavor != 17 && flavor != 19 && flavor != 30) {
                c.fault("proc_pidinfo flavor " + std::to_string(flavor) + " is not implemented", c.pc() - 4, 0);
                return true;
            }
            auto copy_info = [&](const auto& info) {
                if (uint32_t(c.x(5)) < sizeof info) return fail(c, kDarwinENOMEM), true;
                if (int32_t(c.x(1)) != c.proc.pid) return fail(c, 3 /* ESRCH */), true;
                if (!c.proc.mem.write(c.x(4), &info, sizeof info)) return fail(c, kDarwinEFAULT), true;
                ok(c, sizeof info);
                return true;
            };
            if (flavor == 19) return copy_info(std::array<uint32_t, 2>{0x100000c, 0}); // proc_archinfo: arm64
            if (flavor == 30) return copy_info(uint32_t(2));                          // PLATFORM_IOS
            if (flavor == 9) { // proc_vnodepathinfo: the working directory and no chroot
                std::array<uint8_t, 2 * KernelFiles::kPathInfo> paths{};
                if (!c.proc.files.path_information(c.proc, c.proc.files.working_directory(), paths.data())) return fail(c, kDarwinENOENT), true;
                return copy_info(paths);
            }
            if (flavor == 2 || flavor == 3 || flavor == 4 || flavor == 13) {
                // PROC_PIDTBSDINFO and PROC_PIDT_SHORTBSDINFO of another task:
                // proc_info.c proc_pidinfo finds it (a task that is exiting
                // is gone, ESRCH) and applies proc_security_policy
                // CHECK_SAME_USER (same effective uid, or the caller is root)
                // to the BSD info; the short info is NO_CHECK_SAME_USER.
                Process* target = &c.proc;
                std::unique_lock other_lock(mutex_, std::defer_lock);
                if (int32_t(c.x(1)) != c.proc.pid && (flavor == 3 || flavor == 13)) {
                    other_lock.lock();
                    const auto live = domain_->live_tasks.find(uint32_t(c.x(1)));
                    if (live == domain_->live_tasks.end() || live->second->exiting) return fail(c, 3 /* ESRCH */), true;
                    if (flavor == 3 && c.proc.euid() && c.proc.euid() != live->second->euid()) return fail(c, kDarwinEPERM), true;
                    target = live->second;
                }
                auto copy_info = [&](const auto& info) {
                    if (uint32_t(c.x(5)) < sizeof info) return fail(c, kDarwinENOMEM), true;
                    if (int32_t(c.x(1)) != target->pid) return fail(c, 3 /* ESRCH */), true;
                    if (other_lock.owns_lock()) other_lock.unlock(); // the copy is complete
                    if (!c.proc.mem.write(c.x(4), &info, sizeof info)) return fail(c, kDarwinEFAULT), true;
                    ok(c, sizeof info);
                    return true;
                };
                // bsd/sys/proc_info.h proc_bsdshortinfo, proc_info.c
                // proc_pidshortbsdinfo: copy p_comm then NUL its last byte.
                // Every task leads its process group (process_calls.cpp), uses
                // its credential, is SRUN (proc.h), LP64 and has executed its
                // main image.
                struct {
                    uint32_t pid, ppid, pgid, status;
                    char comm[16];
                    uint32_t flags, uid, gid, ruid, rgid, svuid, svgid, reserved;
                } info{uint32_t(target->pid), kLaunchd, uint32_t(target->pid), 2, {}, 0x4010, target->euid(), target->egid(), target->audit_token[3],
                       target->audit_token[4], target->euid(), target->egid(), 0};
                static_assert(sizeof info == 64);
                const auto& path = target->files.executable_path;
                auto name = path.substr(path.find_last_of('/') + 1);
                std::memcpy(info.comm, name.data(), std::min(name.size(), sizeof info.comm - 1));
                if (flavor == 13) return copy_info(info);
                // xnu-10002.81.5 bsd/sys/proc_info.h proc_bsdinfo and
                // proc_info.c proc_pidbsdinfo: fd_nfiles is allocated capacity.
                // The guest has no controlling terminal (NODEV) or job-control children.
                struct {
                    uint32_t flags, status, xstatus, pid, ppid, uid, gid, ruid, rgid, svuid, svgid, reserved;
                    char comm[16], name[32];
                    uint32_t nfiles, pgid, jobc, tdev, tpgid;
                    int32_t nice;
                    uint64_t sec, usec;
                } full{info.flags | 0x20 /* PROC_FLAG_SLEADER */, info.status, 0, info.pid, info.ppid, info.uid, info.gid,
                       info.ruid, info.rgid, info.svuid, info.svgid};
                static_assert(sizeof full == 136);
                std::memcpy(full.comm, info.comm, sizeof full.comm);
                std::memcpy(full.name, name.data(), std::min(name.size(), sizeof full.name - 1));
                full.nfiles = target->files.descriptor_capacity();
                full.pgid = info.pgid;
                full.tdev = UINT32_MAX;
                full.sec = target->start_time_us / 1000000;
                full.usec = target->start_time_us % 1000000;
                if (flavor == 2 || flavor == 4) {
                    // proc_info.c PROC_PIDTASKALLINFO: BSD info followed by
                    // the 96-byte proc_taskinfo from bsd_kern.c fill_taskprocinfo.
                    struct TaskInfo {
                        uint64_t virtual_size, resident_size, total_user, total_system, threads_user, threads_system;
                        int32_t policy, faults, pageins, cow, sent, received, mach, unix_calls, csw, threads, runnable, priority;
                    } task{};
                    struct { decltype(full) bsd; TaskInfo task; } all{full, {}};
                    static_assert(sizeof all == 232);
                    if (uint32_t(c.x(5)) < (flavor == 4 ? sizeof all.task : sizeof all)) return fail(c, kDarwinENOMEM), true;
                    if (int32_t(c.x(1)) != c.proc.pid) return fail(c, 3), true;
#ifdef _WIN32
                    auto time = c.proc.cpu_clock.snapshot();
                    if (!time || !c.proc.mem.resident_size(task.virtual_size, task.resident_size)) return fail(c, 5), true;
                    // recount_times_mach uses mach absolute time, here 24 MHz.
                    auto ticks = [](uint64_t t) { return (t / 5) * 12 + (t % 5) * 12 / 5; };
                    task.total_user = ticks(time->total.user); task.total_system = ticks(time->total.system);
                    task.threads_user = ticks(time->live.user); task.threads_system = ticks(time->live.system);
                    task.threads = time->threads; task.runnable = time->runnable;
                    task.policy = 1; task.priority = 31; // POLICY_TIMESHARE, BASEPRI_DEFAULT
                    auto clamp = [](uint64_t n) { return int32_t(std::min<uint64_t>(n, INT32_MAX)); };
                    task.faults = clamp(c.proc.task_events.faults.load());
                    task.mach = clamp(c.proc.task_events.syscalls_mach.load());
                    task.unix_calls = clamp(c.proc.task_events.syscalls_unix.load());
                    {
                        std::lock_guard guard(mutex_);
                        task.sent = clamp(c.proc.task_events.messages_sent);
                        task.received = clamp(c.proc.task_events.messages_received);
                    }
                    // As in TASK_EVENTS_INFO: no guest pager, COW faults or CPU dispatcher.
                    all.task = task;
                    return flavor == 4 ? copy_info(task) : copy_info(all);
#else
                    c.fault("task process statistics require host accounting", c.pc()-4, 0); return true;
#endif
                }
                return copy_info(full);
            }
            // PROC_PIDUNIQIDENTIFIERINFO (proc_piduniqidentifierinfo), also of
            // another live task: NO_CHECK_SAME_USER. libnetwork reads it for
            // the process a daemon works for (network delegation).
            // proc_pidinfo checks the buffer size before it finds the task.
            if (uint32_t(c.x(5)) < 56) return fail(c, kDarwinENOMEM), true;
            const Process* target = &c.proc;
            std::unique_lock other_lock(mutex_, std::defer_lock);
            if (int32_t(c.x(1)) != c.proc.pid) {
                other_lock.lock();
                const auto live = domain_->live_tasks.find(uint32_t(c.x(1)));
                if (live == domain_->live_tasks.end() || live->second->exiting) return fail(c, 3 /* ESRCH */), true;
                target = live->second;
            }
            struct {
                std::array<uint8_t, 16> uuid;
                uint64_t unique_id, parent_id;
                uint32_t version, reserved2;
                uint64_t reserved3, reserved4;
            } info{target->executable_uuid, target->unique_id, kLaunchd, target->pid_version, 0, 0, 0};
            static_assert(sizeof info == 56);
            if (other_lock.owns_lock()) other_lock.unlock();
            if (!c.proc.mem.write(c.x(4), &info, sizeof info)) return fail(c, kDarwinEFAULT), true;
            ok(c, sizeof info);
            return true;
        }
        if (c.x(0) == 9) return pid_rusage(c), true;
        if (c.x(0) == 12) {
            // PROC_INFO_CALL_CANUSEFGHW: xnu-10002.81.5 proc_info.c
            // proc_can_use_foreground_hw with CONFIG_COALITIONS. Every task
            // here leads its own Jetsam coalition. Only the presented App task
            // is an application (PROC_FLAG_APPLICATION), shown as the focal
            // foreground scene: TASK_FOREGROUND_APPLICATION without DARWIN_BG. The reason code is copied out last, ignoring
            // copyout errors (sys/proc_info_private.h PROC_FGHW_*).
            const int32_t pid = int32_t(c.x(1));
            const uint64_t reason_address = c.x(4);
            const uint32_t reason_size = uint32_t(c.x(5));
            auto finish = [&](int error, uint32_t reason, uint64_t value) {
                if (reason_size >= sizeof reason && reason_address)
                    c.proc.mem.write(reason_address, &reason, sizeof reason);
                if (error) fail(c, error); else ok(c, value);
                return true;
            };
            if (pid <= 0) return finish(kDarwinEINVAL, 99, 0);
            bool application = false;
            {
                std::lock_guard lock(mutex_);
                const auto it = domain_->live_tasks.find(uint32_t(pid));
                if (it == domain_->live_tasks.end()) return finish(3 /* ESRCH */, 99, 0);
                if (it->second != &c.proc && c.proc.audit_token[1] != 0) return finish(kDarwinEPERM, 99, 0);
                application = it->second->foreground_application;
            }
            if (application) return finish(0, 0 /* PROC_FGHW_OK */, 1);
            // A daemon leader (PROC_FGHW_DAEMON_LEADER) falls back to the
            // voucher the calling thread adopted, only for the calling process.
            if (uint32_t(pid) != c.proc.pid) return finish(kDarwinEINVAL, 10, 0);
            uint32_t backgrounded = 1;
            switch (originator_bgstate(c, backgrounded)) {
            case 0: break;
            case 3: return finish(0, 15 /* PROC_FGHW_NO_ORIGINATOR */, 0);
            case 93: return finish(0, 14 /* PROC_FGHW_NO_VOUCHER_ATTR */, 0);
            case kDarwinEINVAL: return finish(0, 13 /* PROC_FGHW_DAEMON_NO_VOUCHER */, 0);
            default: return finish(kDarwinEINVAL, 98 /* PROC_FGHW_VOUCHER_ERROR */, 0);
            }
            if (backgrounded) return finish(0, 16 /* PROC_FGHW_ORIGINATOR_BACKGROUND */, 0);
            return finish(0, 1 /* PROC_FGHW_DAEMON_OK */, 1);
        }
        if (c.x(0) == 10) {
            // PROC_INFO_CALL_PIDORIGINATORINFO: xnu-10002.81.5 proc_info.c
            // proc_pidoriginatorinfo. The originator is the holder of the bank
            // value in the calling thread's voucher (bank.c BANK_ORIGINATOR_PID:
            // a BANK_TASK itself, a BANK_ACCOUNT's ba_holder, the current task
            // for BANK_DEFAULT_TASK_VALUE); mach_voucher_attr_command answers
            // KERN_INVALID_ARGUMENT without a voucher and KERN_INVALID_VALUE
            // without a bank value, which become EINVAL and ENOATTR.
            const int32_t pid = int32_t(c.x(1));
            const uint32_t flavor = uint32_t(c.x(2)), size = uint32_t(c.x(5));
            const uint64_t buffer = c.x(4);
            const uint32_t need = flavor == 1 ? 16 : flavor == 2 ? 4 : flavor == 3 ? 48 : 0;
            if (!need) return fail(c, kDarwinEINVAL), true;
            if (size < need) return fail(c, kDarwinENOMEM), true;
            if (pid != 0 && uint32_t(pid) != c.proc.pid) return fail(c, kDarwinEINVAL), true;
            constexpr int kDarwinESRCH = 3;
            if (flavor == 2) {
                uint32_t backgrounded = 0;
                if (const int error = originator_bgstate(c, backgrounded)) return fail(c, error), true;
                if (!c.proc.mem.write(buffer, &backgrounded, 4)) return fail(c, kDarwinEFAULT), true;
                return ok(c, 4), true;
            }
            int32_t origin = 0;
            if (const int error = voucher_originator(c, origin)) return fail(c, error), true;
            struct { std::array<uint8_t, 16> uuid; int32_t pid; uint32_t pad; uint64_t reserved[3]; } info{};
            static_assert(sizeof info == 48);
            {
                // proc_piduuidinfo: the executable UUID of the live task.
                std::lock_guard lock(mutex_);
                const auto it = domain_->live_tasks.find(uint32_t(origin));
                if (it == domain_->live_tasks.end()) return fail(c, kDarwinESRCH), true;
                info.uuid = it->second->executable_uuid;
            }
            info.pid = origin;
            if (!c.proc.mem.write(buffer, &info, need)) return fail(c, kDarwinEFAULT), true;
            return ok(c, need), true;
        }        // xnu-10002.81.5 syscalls.master; bsd/kern/proc_info.c
        // proc_set_dyld_images(), osfmk/kern/task.c task_set_dyld_info().
        // bsd/sys/proc_info_private.h: PROC_INFO_CALL_SET_DYLD_IMAGES = 15.
        if (c.x(0) != 15) {
            c.fault("proc_info call " + std::to_string(c.x(0)) + " is not implemented", c.pc() - 4, 0);
            return true;
        }
        std::lock_guard lock(bsd_mutex);
        const uint64_t address = c.x(4);
        const uint32_t size = uint32_t(c.x(5));
        if (c.x(1) != c.proc.pid || !address || address + size < address || dyld_info_final)
            return fail(c, kDarwinEINVAL), true;
        dyld_info_final = dyld_info_address != 0 || dyld_info_size != 0;
        dyld_info_address = address;
        dyld_info_size = size;
        ok(c, 0);
        return true;
    }
    switch (number) {
    case 1:
        // xnu-10002.81.5 bsd/kern/syscalls.master #1 and kern_exit.c exit()
        // -> exit1(W_EXITCODE(rval, 0)): no return to the caller. The runner
        // exposes the low eight bits as the host process status (sys/wait.h).
        c.proc.request_exit(int(uint32_t(c.x(0)) & 0xff));
        c.stop(Stop::Exit);
        return true;
    case 169: case 170: {
        // xnu-10002.81.5 bsd/kern/kern_proc.c csops_internal, CS_OPS_STATUS.
        // pid 0 denotes self. STATUS permits any target pid and copies exactly
        // four bytes when uaddr is non-null, regardless of usersize.
        if (number == 170 && !c.x(4)) return fail(c, kDarwinEINVAL), true;
        const auto op = int32_t(c.x(1));
        if (op != 0 && op != 5 && op != 11 && op != 14 && op != 16) {
            c.fault("csops operation " + std::to_string(int32_t(c.x(1))) + " is not implemented", c.pc() - 4, 0);
            return true;
        }
        // csops_internal: STATUS, CDHASH, IDENTITY, TEAMID and DER_ENTITLEMENTS_BLOB are
        // "not restricted to root", so any caller reads another process found
        // by proc_find (WebKit checks its helper processes' entitlements this
        // way). The domain lock keeps the target's Process alive meanwhile.
        std::unique_lock other_lock(mutex_, std::defer_lock);
        Process* target_process = &c.proc;
        if (int32_t(c.x(0)) != 0 && int32_t(c.x(0)) != c.proc.pid) {
            other_lock.lock();
            const auto found = domain_->live_tasks.find(uint32_t(c.x(0)));
            if (int32_t(c.x(0)) < 0 || found == domain_->live_tasks.end() || found->second->exiting)
                return fail(c, 3 /* ESRCH */), true;
            target_process = found->second;
        }
        // Snapshot what the operations read, then copy out without the lock.
        const struct {
            uint32_t pid, pid_version;
            bool unevaluated, invalid_pages, inherited, strict, get_task_allow, platform;
            std::optional<VerifiedCode> signature;
        } target{uint32_t(target_process->pid), target_process->pid_version,
                 target_process->executable_has_code_signature && !target_process->executable_signature,
                 target_process->invalid_code_pages.load(), target_process->exec_signature_flags_inherited,
                 target_process->opts.signature_policy == SignaturePolicy::Strict,
                 target_process->opts.development_get_task_allow,
                 target_process->static_trust == true || target_process->cryptex_trust == true,
                 target_process->executable_signature};
        if (other_lock.owns_lock()) other_lock.unlock();
        // kern_proc.c csops_audittoken / csops_internal validate only the
        // token's pid and pidversion after proc_find and before the operation.
        if (number == 170) {
            std::array<uint32_t, 8> token;
            if (!c.proc.mem.read(c.x(4), token.data(), sizeof token)) return fail(c, kDarwinEFAULT), true;
            if (token[5] != target.pid || token[7] != target.pid_version)
                return fail(c, 3 /* ESRCH */), true;
        }
        if (target.unevaluated) {
            c.fault("csops for an unevaluated executable signature is not implemented", c.pc() - 4, 0);
            return true;
        }
        const auto& sig = target.signature;
        if (op == 5) {
            // kern_proc.c CS_OPS_CDHASH -> ubc_subr.c ubc_cs_getcdhash:
            // use the exec slice's blob regardless of later CS_VALID changes.
            if (c.x(3) != 20) return fail(c, kDarwinEINVAL), true;
            if (!sig || !sig->end_offset) return fail(c, 85 /* EBADEXEC */), true;
            if (!c.proc.mem.write(c.x(2), sig->cdhash.data(), sig->cdhash.size())) return fail(c, kDarwinEFAULT), true;
            return ok(c, 0), true;
        }
        const bool valid = sig && !target.invalid_pages;
        if (op == 11 || op == 14) {
            // xnu-10002.81.5 kern_proc.c csops_internal CS_OPS_IDENTITY/TEAMID.
            if (c.x(3) < 8) return fail(c, 34), true;
            if (!valid) return fail(c, kDarwinEINVAL), true;
            if (op == 14 && sig->team.empty()) return fail(c, 2), true;
            const auto& identity = op == 14 ? sig->team : sig->identifier;
            const uint32_t size = uint32_t(8 + identity.size() + 1);
            const uint8_t header[8]{0, 0, 0, 0, uint8_t(size >> 24), uint8_t(size >> 16), uint8_t(size >> 8), uint8_t(size)};
            if (!c.proc.mem.write(c.x(2), header, sizeof header)) return fail(c, kDarwinEFAULT), true;
            if (c.x(3) < size) return fail(c, 34), true;
            if (!c.proc.mem.write(c.x(2) + 8, identity.c_str(), size - 8)) return fail(c, kDarwinEFAULT), true;
            ok(c, 0);
            return true;
        }
        if (op == 16) {
            // bsd/sys/codesign.h CS_OPS_DER_ENTITLEMENTS_BLOB;
            // kern_proc.c csops_copy_token; ubc_subr.c csblob_get_der_entitlements.
            if (!valid) return fail(c, kDarwinEINVAL), true; // no CS_VALID or CS_DEBUGGED
            const auto& blob = sig->der_entitlements;
            if (blob.empty()) {
                if (sig->has_xml_entitlements) {
                    c.fault("csops conversion of XML entitlements to DER is not implemented", c.pc() - 4, 0);
                    return true;
                }
                // csops_internal exits without csops_copy_token when both
                // the DER slot and OS entitlements object are absent.
                ok(c, 0);
                return true;
            }
            if (c.x(3) < 8) return fail(c, 34 /* ERANGE */), true;
            if (c.x(3) < blob.size()) {
                uint8_t header[8]{};
                std::memcpy(header + 4, blob.data() + 4, 4); // big-endian length
                if (!c.proc.mem.write(c.x(2), header, sizeof header)) return fail(c, kDarwinEFAULT), true;
                return fail(c, 34), true;
            }
            if (!c.proc.mem.write(c.x(2), blob.data(), blob.size())) return fail(c, kDarwinEFAULT), true;
            ok(c, 0);
            return true;
        }
        // kern_exec.c exec_mach_imgact transfers signing flags only for a
        // validated image. With no LC_CODE_SIGNATURE, attached signature,
        // inherited exec flags, or process signing enforcement in this guest,
        // none of the flags from kern_cs.c cs_process_enforcement or the
        // platform-binary/path queries apply.
        // ubc_subr.c csb_flags, kern_exec.c exec_mach_imgact and
        // osfmk/kern/cs_blobs.h: allow only the signed-image flags inherited
        // by exec, never team, entitlements or platform status from raw hashes.
        constexpr uint32_t inherited = 0x20000 | 0x10000 | 0x2000 | 0x1000 | 0x800 | 0x200 | 0x100;
        const bool strict = target.strict;
        // Development job has no forced global enforcement/LV, CS_HARD or
        // CS_KILL. kern_cs.c cs_invalid_page clears validity, not the blob.
        uint32_t status = target.inherited ? 0x20000000u | (valid ? 1u : 0u) |
            (sig->flags & (strict ? inherited : 0x30800u)) : 0;
        // xnu-10002.81.5 kern_proc.c csops_internal CS_OPS_STATUS ORs
        // csproc_get_platform_binary(pt) into the result. kern_cs.c reads
        // this bit from the executable blob, independently of CS_VALID.
        // exec.cpp verifies page hashes and pinned 21D61 CDHash membership
        // before setting either trust flag. Never infer it from the path,
        // entitlement keys or a CodeDirectory flag supplied by an App.
        if (sig && target.platform) status |= 0x04000000u; // CS_PLATFORM_BINARY
        if (strict && sig) status |= 0x1000u;
        // osfmk/kern/cs_blobs.h CS_GET_TASK_ALLOW: development (sideload) profile.
        // Only a validated image carries signing flags (kern_exec.c exec_mach_imgact).
        if (!strict && sig && target.inherited && target.get_task_allow)
            status |= 0x4u;
        if (c.x(2) && !c.proc.mem.store<uint32_t>(c.x(2), status)) return fail(c, kDarwinEFAULT), true;
        if (c.proc.opts.trace_kernel) std::fprintf(stderr, "[csops] status=%#x\n", status);
        ok(c, 0);
        return true;
    }
    case 535:
        // Public xnu-10002.81.5 bsd/kern/syscalls.master has a placeholder.
        // In the 21D61 arm64e sysent, objc_bp_assist_cfg_np(adr, ctl) at
        // 0xfffffff0282fd028 tests current_proc() == initproc before reading
        // either argument. See bsd/kern/bsd_stubs.c current_proc(), osfmk/kern/
        // thread.h thread_ro.tro_proc and bsd/kern/bsd_init.c initproc=proc_find(1)
        // (21D61 0xfffffff028217bbc). Our App process is a regular job. The
        // non-init branch at 0xfffffff0282fd070 returns EIO (bsd/sys/errno.h)
        // without accessing the privileged branch-predictor configuration.
        fail(c, 5);
        return true;
    case 478: {  // xnu-10002.81.5 bsd/pthread/pthread_workqueue.c bsdthread_ctl
        const uint64_t cmd = c.x(0);
        switch (cmd) {
        case 0x10:    // BSDTHREAD_CTL_SET_QOS
            return fail(c, kDarwinENOTSUP), true; // removed operation in this tag
        case 0x40: case 0x80: {
            int error = change_explicit_qos(c, cmd == 0x40);
            if (error) fail(c, error); else ok(c, 0);
            return true;
        }
        case 0x200: case 0x400: { // QOS_OVERRIDE_RESET / QOS_OVERRIDE_DISPATCH
            int error = dispatch_qos_override(c, cmd == 0x200);
            if (error) fail(c, error); else ok(c, 0);
            return true;
        }
        case 0x100: { // BSDTHREAD_CTL_SET_SELF
            const auto flags = uint32_t(c.x(3));
            if (flags & ~0x1fu) {
                c.fault("bsdthread_ctl SET_SELF with flags " + std::to_string(c.x(3)) +
                        " is not implemented", c.pc() - 4, 0);
                return true;
            }
            // bsd/pthread/bsdthread_private.h, pthread_workqueue.c
            // bsdthread_set_self: voucher adoption still runs after a QoS error.
            const int unbind = (flags & 0x10) ? unbind_workqueue_event(c) : 0;
            const int qos = (flags & 1) ? set_self_qos(c, uint32_t(c.x(1))) : 0;
            const int voucher = (flags & 2) ? set_self_voucher(c, uint32_t(c.x(2))) : 0;
            // WORKQ_SET_SELF_FIXEDPRIORITY_FLAG (4) / TIMESHARE_FLAG (8):
            // THREAD_EXTENDED_POLICY, skipped after a QoS error, ENOTSUP on
            // workqueue threads. The host scheduler does not model the policy;
            // it is recorded on the thread.
            int fixedpri = 0;
            if (!qos && (flags & 0xc)) {
                if (c.thread.workqueue_thread) fixedpri = 45; // ENOTSUP
                else {
                    std::lock_guard lock(mutex_);
                    if (c.thread.set_time_constraint(c.thread, {})) fixedpri = 22;
                    else {
                        c.thread.timeshare = !(flags & 4);
                        c.thread.refresh_host_schedule();
                    }
                }
            }
            if (qos && voucher) fail(c, 94); // EBADMSG
            else if (unbind) fail(c, unbind); // preceding errors win after both updates ran
            else if (qos || voucher || fixedpri) fail(c, qos ? qos : voucher ? voucher : fixedpri);
            else ok(c, 0);
            return true;
        }
        case 0x1000: { // BSDTHREAD_CTL_WORKQ_ALLOW_KILL
            if (c.x(2) || c.x(3)) return fail(c, kDarwinEINVAL), true;
            std::lock_guard lock(mutex_);
            if (c.thread.workqueue_thread) c.thread.workqueue_kill_allowed = bool(c.x(1));
            ok(c, 0);
            return true;
        }
        case 0x800: { // bsdthread_get_max_parallelism; flags in bsdthread_private.h
            const uint8_t qos = uint8_t(c.x(1)); // mach/thread_policy_private.h thread_qos_t
            const auto flags = c.x(2);
            if (c.x(3) || (flags & ~uint64_t(7))) return fail(c, kDarwinEINVAL), true;
            if (flags & 4) return fail(c, kDarwinENOTSUP), true;
            if ((flags & 2) ? qos != 0 : (qos == 0 || qos >= 7)) return fail(c, kDarwinEINVAL), true;
            // osfmk/kern/sched_prim.c sched_qos_max_parallelism: HOST_BASIC_INFO
            // logical/physical CPU counts are equal in this virtual machine.
            ok(c, std::max(1u, std::min(8u, std::thread::hardware_concurrency())));
            return true;
        }
        default:
            c.fault("bsdthread_ctl command 0x" + [&] { char b[20]; std::snprintf(b, sizeof b, "%llx", (unsigned long long)cmd); return std::string(b); }() + " is not implemented", c.pc() - 4, 0);
            return true;
        }
    }
    case 500: {  // getentropy(buffer, size): at most 256 bytes per call
        const uint64_t n = c.x(1);
        if (n > 256) return fail(c, kDarwinEINVAL), true;
        std::vector<uint8_t> b(n);
#ifdef _WIN32
        if (n && BCryptGenRandom(nullptr, b.data(), ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return fail(c, kDarwinEINVAL), true;
#else
        std::random_device rd;
        for (auto& x : b) x = uint8_t(rd());
#endif
        if (n && !c.proc.mem.write(c.x(0), b.data(), n)) return fail(c, kDarwinEFAULT), true;
        ok(c, 0);
        return true;
    }
    case 266:    // shm_open(name, oflag, mode)
    case 267: {  // shm_unlink(name)
        // xnu-10002.81.5 bsd/kern/posix_shm.c shm_open / shm_unlink. One
        // namespace for the virtual boot: every task of the domain sees it.
        // pshm_get_name: copyinstr of at most PSHMNAMLEN (31) characters.
        auto name = c.proc.mem.cstring(c.x(0), 32);
        if (!name) {
            uint8_t probe[32];
            return fail(c, c.proc.mem.read(c.x(0), probe, sizeof probe) ? 63 : kDarwinEFAULT), true;
        }
        if (name->empty()) return fail(c, 22), true;
        auto& names = domain_->posix_shm;
        if (number == 267) {
            // shm_unlink: the name goes; descriptors and mappings keep the object.
            std::lock_guard lock(domain_->named_semaphore_mutex);
            if (!names.erase(*name)) return fail(c, kDarwinENOENT), true;
            return ok(c, 0), true;
        }
        const uint32_t fmode = uint32_t(c.x(1)) + 1; // FFLAGS
        constexpr uint32_t FREAD = 1, FWRITE = 2, O_CREAT = 0x200, O_TRUNC = 0x400, O_EXCL = 0x800;
        if (!(fmode & (FREAD | FWRITE))) return fail(c, 22), true;
        std::lock_guard lock(domain_->named_semaphore_mutex);
        auto it = names.find(*name);
        bool added = false;
        if (it == names.end()) {
            if (!(fmode & O_CREAT)) return fail(c, kDarwinENOENT), true;
            auto object = std::make_shared<PosixShm>();
            object->mode = uint32_t(c.x(2)) & 07777u; // ALLPERMS, no umask
            object->uid = c.proc.euid();
            object->gid = c.proc.egid();
            it = names.emplace(*name, std::move(object)).first;
            added = true;
        } else {
            if ((fmode & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return fail(c, 17), true;
            {
                std::lock_guard object_lock(it->second->mutex);
                if (it->second->allocated && (fmode & O_TRUNC)) return fail(c, 22), true;
            }
            // pshm_access: the superuser always passes.
            const uint32_t rights = ((fmode & FREAD) ? 0400u : 0) | ((fmode & FWRITE) ? 0200u : 0);
            if (c.proc.euid() != 0 &&
                !posix_cred_access(c.proc, it->second->uid, it->second->gid, it->second->mode, rights))
                return fail(c, 13), true;
        }
        const int fd = c.proc.files.open_shm(it->second, (fmode - 1) & 3u);
        if (fd < 0) {
            if (added) names.erase(it);
            return fail(c, 24), true;
        }
        return ok(c, fd), true;
    }
    case 20: ok(c, c.proc.pid); return true;                   // getpid
    case 39: ok(c, kLaunchd); return true;                     // getppid
    case 0: {
        // xnu-10002.81.5 arm64/sleh.c handle_svc, bsd/dev/arm/systemcalls.c:
        // syscall(number, ...) has the number in x0 and the arguments from x1 on.
        // arm_get_syscall_number returns unsigned short, including indirect calls.
        const auto real = uint16_t(c.x(0));
        if (!real) return false;
        std::array<uint64_t, 9> saved;
        for (int i = 0; i < 9; ++i) saved[i] = c.x(i);
        for (int i = 0; i < 8; ++i) c.set_x(i, saved[i + 1]);
        const bool handled = handle(c, real);
        for (int i = handled ? 2 : 0; i < 9; ++i) c.set_x(i, saved[i]); // the results are in x0 and x1
        return handled;
    }
    case 78: { // mincore(addr, length, vec)
        const uint64_t at = GuestMemory::page_floor(c.x(0)), size = GuestMemory::page_ceil(c.x(1));
        if (size < c.x(1) || at + size < at) return fail(c, kDarwinEINVAL), true;
        if (at + size > GuestMemory::kAddressLimit) return fail(c, kDarwinEFAULT), true;
        const auto pages = c.proc.mem.residency(at, size);
        if (!pages) return c.fault("mincore: host residency query failed", c.pc() - 4, at), true;
        if (!pages->empty() && !c.proc.mem.write(c.x(2), pages->data(), pages->size())) return fail(c, kDarwinEFAULT), true;
        ok(c, 0);
        return true;
    }
    case 37: { // xnu-10002.81.5 bsd/kern/syscalls.master, kern_sig.c kill/psignal_internal
        const int32_t pid = int32_t(c.x(0));
        const auto sig = uint32_t(c.x(1));
        if (sig >= signal_posts_.size()) return fail(c, kDarwinEINVAL), true;
        // cansignal_nomac for another task: root, or a real or effective UID
        // that is the target's real or saved one (each exec saves the
        // effective UID). Every task leads its own session, so SIGCONT gets no
        // exception. The sandbox's own check (mac_proc_check_signal) is not
        // modelled.
        const auto allowed = [&, uid = c.proc.euid(), ruid = c.proc.audit_token[3]](Process& target) {
            const auto real = target.audit_token[3], saved = target.euid();
            return !uid || ruid == real || ruid == saved || uid == real || uid == saved;
        };
        if (pid <= 0) {
            // killpg1: -1 is every process but launchd and the kernel, 0 the
            // caller's process group, another negative number that group. A
            // group has one member here, its leader (see process_calls.cpp).
            // A process that is exiting counts as found and gets no signal;
            // the caller itself is always found, in a broadcast only with the
            // POSIX argument.
            const bool all = pid == -1, posix = uint32_t(c.x(2)) != 0;
            const uint32_t group = pid ? 0u - uint32_t(pid) : uint32_t(c.proc.pid);
            bool self = all ? posix : group == uint32_t(c.proc.pid), found = self;
            std::vector<std::pair<Process*, HostSignal>> posted;
            {
                std::unique_lock lock(mutex_);
                if (!all && !self && !domain_->live_tasks.contains(group)) return fail(c, 3 /* ESRCH: pgrp_find */), true;
                for (const auto& [id, task] : domain_->live_tasks) {
                    if (task == &c.proc || (!all && id != group) || !allowed(*task)) continue;
                    found = true;
                    if (!sig || task->exiting) continue;
                    std::lock_guard signal_lock(task->kernel.bsd_mutex);
                    posted.emplace_back(task, task->kernel.post_signal_locked(sig, &c));
                }
            }
            for (const auto& [task, result] : posted) {
                if (result == HostSignal::terminates) {
                    std::fprintf(stderr, "[exec] pid=%u ends pid=%u with signal %u\n", c.proc.pid, task->pid, sig);
                    task->request_signal_exit(sig);
                }
                else if (result == HostSignal::unscheduled && !task->exiting)
                    return c.fault("could not schedule signal " + std::to_string(sig) + " for another process", c.pc() - 4, 0), true;
            }
            if (!found) return fail(c, posix ? kDarwinEPERM : 3 /* ESRCH */), true;
            ok(c, 0);
            if (sig && self) raise_signal(c, sig);
            return true;
        }
        if (uint32_t(pid) != c.proc.audit_token[5]) {
            // kill: proc_find, then pzfind (a zombie succeeds without a
            // signal), then cansignal. launchd has no task of its own here,
            // but pid 1 is always there and root's.
            const auto uid = c.proc.euid(), ruid = c.proc.audit_token[3];
            std::unique_lock lock(mutex_);
            const auto live = domain_->live_tasks.find(uint32_t(pid));
            if (live == domain_->live_tasks.end()) {
                if (pid != 1) return fail(c, 3 /* ESRCH */), true;
                if (sig == 9 || (uid && ruid)) return fail(c, 1 /* EPERM */), true;
                if (sig) c.fault("signal " + std::to_string(sig) + " to launchd is not implemented", c.pc() - 4, 0);
                else ok(c, 0);
                return true;
            }
            auto& target = *live->second;
            if (target.exiting) return ok(c, 0), true;
            if (!allowed(target)) return fail(c, 1 /* EPERM */), true;
            ok(c, 0);
            if (!sig) return true;
            std::unique_lock signal_lock(target.kernel.bsd_mutex);
            const auto posted = target.kernel.post_signal_locked(sig, &c);
            signal_lock.unlock();
            lock.unlock();
            // The launcher keeps every Process until it shuts down.
            if (posted == HostSignal::terminates) {
                std::fprintf(stderr, "[exec] pid=%u ends pid=%u with signal %u\n", c.proc.pid, target.pid, sig);
                target.request_signal_exit(sig);
            } else if (posted == HostSignal::unscheduled && !target.exiting)
                c.fault("could not schedule signal " + std::to_string(sig) + " for another process", c.pc() - 4, 0);
            return true;
        }
        ok(c, 0);
        if (sig) raise_signal(c, sig);
        return true;
    }
    case 521: { // xnu-10002.81.5 kern_exit.c abort_with_payload(namespace, code, payload, size, string, flags)
        // abort_with_payload_internal builds the exit reason (the description
        // is at most EXIT_REASON_USER_DESC_MAX_LEN = 1024 bytes) and posts
        // SIGABRT to the calling thread with psignal_try_thread_with_reason;
        // the syscall itself returns 0. The reason is only reported here.
        std::string reason;
        if (c.x(4)) {
            char text[1024] = {};
            for (size_t i = 0; i + 1 < sizeof text; ++i) {
                if (!c.proc.mem.read(c.x(4) + i, text + i, 1) || !text[i]) break;
            }
            reason = text;
        }
        std::fprintf(stderr, "[exec] abort_with_payload namespace=%u code=0x%llx payload=%u bytes: %s\n",
                     uint32_t(c.x(0)), (unsigned long long)c.x(1), uint32_t(c.x(3)),
                     reason.empty() ? "(no reason string)" : reason.c_str());
        ok(c, 0);
        raise_signal(c, 6, true);
        return true;
    }
    case 328: { // kern_sig.c __pthread_kill(thread port, signal)
        const auto sig = uint32_t(c.x(1));
        std::unique_lock lock(mutex_);
        const auto* e = entry(uint32_t(c.x(0)));
        if (!e || !e->send_refs || !e->port || !e->port->active || e->port->kind != PortKind::Thread)
            return fail(c, 3), true;
        auto target = e->port->thread_object.lock();
        if (!target || target->finished) return fail(c, 3), true; // ESRCH
        if (sig >= signal_posts_.size()) return fail(c, kDarwinEINVAL), true;
        if (target->no_thread_signals) return fail(c, 3), true; // UT_NO_SIGMASK
        if (target->workqueue_thread && !target->workqueue_kill_allowed) return fail(c, 45), true;
        ok(c, 0);
        if (sig) {
            auto& kernel = target->proc.kernel;
            std::unique_lock signal_lock(kernel.bsd_mutex);
            const auto posted = kernel.post_signal_locked(sig, &c, target.get());
            signal_lock.unlock();
            lock.unlock();
            if (posted == HostSignal::terminates) {
                if (&target->proc == &c.proc) report_signal_end(c, sig);
                target->proc.request_signal_exit(sig);
            }
        }
        return true;
    }
    case 286:
        // xnu-10002.81.5 bsd/kern/kern_prot.c gettid: an ordinary thread
        // without a settid credential override returns ESRCH before copyout.
        fail(c, 3);
        return true;
    case 334: case 423: {
        // xnu-10002.81.5 bsd/kern/kern_sig.c __semwait_signal{,_nocancel}
        // and __posix_sem_syscall_return. The Mach timeout uses unsigned
        // seconds. An oversized timeout changes a synchronous success to EINTR;
        // a blocked waiter returns through the continuation without this flag.
        const bool timed = uint32_t(c.x(2)) != 0;
        const bool truncated = timed && (c.x(4) >> 32);
        uint32_t sec = truncated ? UINT32_MAX : uint32_t(c.x(4));
        int32_t nsec = truncated ? 0 : int32_t(c.x(5));
        if (timed && !uint32_t(c.x(3))) {
            using namespace std::chrono;
            const auto now = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
            const auto now_sec = now / 1000000000;
            const auto now_nsec = now % 1000000000;
            if (now_sec > sec || (now_sec == sec && now_nsec > nsec)) {
                sec = 0;
                nsec = 0;
            } else {
                sec -= uint32_t(now_sec);
                nsec = int32_t(int64_t(nsec) - now_nsec);
                if (nsec < 0) { --sec; nsec += 1000000000; }
            }
        }
        std::optional<uint32_t> signal;
        if (uint32_t(c.x(1))) signal = uint32_t(c.x(1));
        bool blocked = false;
        std::unique_lock lock(mutex_);
        const auto result = semaphore_wait(c, lock, uint32_t(c.x(0)), signal, timed, sec, uint32_t(nsec),
                                            number == 334, &blocked);
        if (result == 0 && (!truncated || blocked)) ok(c, 0);
        else if (result == 0 || result == 14) fail(c, 4); // KERN_ABORTED -> EINTR
        else if (result == 49) fail(c, 60); // KERN_OPERATION_TIMED_OUT -> ETIMEDOUT
        else fail(c, kDarwinEINVAL);
        return true;
    }
    case 24: ok(c, c.proc.audit_token[3]); return true;  // getuid (real)
    case 25: ok(c, c.proc.euid()); return true;          // geteuid
    case 43: ok(c, c.proc.egid()); return true;          // getegid
    case 47: ok(c, c.proc.audit_token[4]); return true;  // getgid (real)
    case 327: ok(c, 0); return true;                      // issetugid
    case 331: { // xnu-10002.81.5 bsd/kern/kern_sig.c __disable_threadsignal ignores value.
        std::lock_guard lock(mutex_);
        c.thread.no_thread_signals = c.thread.cancel_disabled = true;
        ok(c, 0);
        return true;
    }
    case 332: { // kern_sig.c __pthread_markcancel, port_name_to_thread in current task.
        std::lock_guard lock(mutex_);
        auto* e = entry(uint32_t(c.x(0)));
        if (!e || !e->send_refs || !e->port || !e->port->active || e->port->kind != PortKind::Thread)
            return fail(c, 3), true; // ESRCH
        // xnu-10002.81.5 kern_sig.c __pthread_markcancel requests
        // PORT_INTRANS_THREAD_IN_CURRENT_TASK (ipc_tt.c). The port may
        // have arrived in a message; pthread addresses are task-local.
        auto target = e->port->thread_object.lock();
        if (!target || &target->proc != &c.proc || target->finished) return fail(c, 3), true;
        if (!target->cancel_pending && !target->cancel_consumed) {
            target->no_thread_signals = true;
            target->cancel_pending = true;
            interrupt_ulocks();
            cv_.notify_all(); // only cancellable waits consult the pending bit
            c.proc.files.interrupt_waits();
        }
        ok(c, 0);
        return true;
    }
    case 333: { // kern_sig.c __pthread_canceled: enable, disable, else consume pending once.
        std::lock_guard lock(mutex_);
        const int32_t action = int32_t(c.x(0));
        if (action == 1 || action == 2) c.thread.cancel_disabled = action == 2;
        else if (c.thread.cancellation_requested()) {
            c.thread.cancel_pending = false;
            c.thread.cancel_consumed = c.thread.no_thread_signals = true;
        } else return fail(c, kDarwinEINVAL), true;
        ok(c, 0);
        return true;
    }
    case 330: case 422: { // kern_sig.c __sigwait, __sigwait_nocancel
        if (const auto error = wait_signal(c, number == 330)) fail(c, error);
        else ok(c, 0);
        return true;
    }
    case 111: case 410: {
        // xnu-10002.81.5 bsd/kern/kern_sig.c sigsuspend{,_nocancel},
        // sigcontinue and postsig_locked; kern_synch.c tsleep0(PPAUSE | PCATCH).
        // The mask is passed by value. A previously held signal can now fire.
        const uint32_t mask = uint32_t(c.x(0)) & ~((1u << (9-1)) | (1u << (17-1)));
        std::unique_lock lock(mutex_);
        c.thread.sigsuspend_oldmask = c.thread.sigmask.load();
        c.thread.sigmask = mask;
        if (c.proc.opts.trace_kernel)
            std::fprintf(stderr, "[sigsuspend] syscall=%lld mask=%#x oldmask=%#x\n",
                         (long long)number, mask, *c.thread.sigsuspend_oldmask);
        cv_.wait(lock, [&] { return c.proc.exiting || c.thread.safe_abort_pending() || c.thread.deliverable_signals() ||
                                    (number == 111 && c.thread.cancellation_requested()); });
        if (c.thread.deliverable_signals()) c.request_suspend();
        // postsig_locked consumes the saved mask upon delivery of a caught
        // signal. sigcontinue itself returns EINTR without restoring it.
        fail(c, 4);
        return true;
    }
    case 48: case 329: {
        std::lock_guard lock(mutex_);
        return do_sigmask(c, number == 48);
    }
    case 184: {
        // xnu-10002.81.5 bsd/dev/arm/unix_signal.c sigreturn: _longjmp only
        // updates SS_ONSTACK, with UC_SET_ALT_STACK or UC_RESET_ALT_STACK.
        const auto style = uint32_t(c.x(1));
        if (style == 0x40000000) c.thread.signal_stack.flags |= 1;
        else if (style == 0x80000000) c.thread.signal_stack.flags &= ~1u;
        else return (style == 1 || style == 0x1e) && signal_return(c);
        ok(c, 0);
        return true;
    }
    case 53: { // xnu-10002.81.5 bsd/kern/kern_sig.c::sigaltstack (64-bit ABI).
        auto& current = c.thread.signal_stack;
        static_assert(sizeof(current) == 24);
        if (c.x(1) && !c.proc.mem.store(c.x(1), current)) return fail(c, kDarwinEFAULT), true;
        if (c.x(0)) {
            auto stack = c.proc.mem.load<GuestThread::AltStack>(c.x(0));
            if (!stack) return fail(c, kDarwinEFAULT), true;
            if (stack->flags & ~4u) return fail(c, kDarwinEINVAL), true;
            if (current.flags & 1) return fail(c, stack->flags ? kDarwinEINVAL : 1), true;
            if (stack->flags == 4) current.flags = 4; // preserve last size and base
            else {
                if (stack->size < 8192) return fail(c, 12), true; // OLDMINSIGSTKSZ
                current = {stack->address, stack->size, 0, 0};
            }
        }
        ok(c, 0);
        return true;
    }
    case 46: {  // sigaction(sig, const struct __sigaction *nsa, struct sigaction *osa)
        const int sig = int(c.x(0));
        if (sig <= 0 || sig >= 32) return fail(c, kDarwinEINVAL), true;
        std::scoped_lock lock(mutex_, bsd_mutex);
        SigAction& a = sigactions[sig];
        if (c.x(2)) {  // struct sigaction: handler(8) mask(4) flags(4)
            uint8_t o[16];
            std::memcpy(o, &a.handler, 8);
            std::memcpy(o + 8, &a.mask, 4);
            std::memcpy(o + 12, &a.flags, 4);
            if (!c.proc.mem.write(c.x(2), o, sizeof o)) return fail(c, kDarwinEFAULT), true;
        }
        if (c.x(1)) {  // struct __sigaction: handler(8) tramp(8) mask(4) flags(4)
            if (sig == 9 || sig == 17) return fail(c, kDarwinEINVAL), true;
            uint8_t n[24];
            if (!c.proc.mem.read(c.x(1), n, sizeof n)) return fail(c, kDarwinEFAULT), true;
            std::memcpy(&a.handler, n, 8);
            std::memcpy(&a.tramp, n + 8, 8);
            std::memcpy(&a.mask, n + 16, 4);
            std::memcpy(&a.flags, n + 20, 4);
            // kern_sig.c setsigvec -> clear_procsiglist, including SIGCONT.
            if (signal_ignored(sig, a.handler) || (sig == 19 && a.handler <= 1))
                for (auto& thread : c.proc.threads()) thread->pending_signals &= ~(1u << (sig - 1));
        }
        ok(c, 0);
        return true;
    }
    case 482: {  // xnu-10002.81.5 bsd/kern/kern_resource.c: thread_selfusage
        // osfmk/kern/thread.c thread_get_runtime_self returns this thread's
        // user + kernel CPU time, in mach ticks.
        ok(c, c.thread.runtime());
        return true;
    }
    case 373: { // ledger (bsd/kern/syscalls.master)
        if (const int error = task_ledger(c)) fail(c, error);
        else ok(c, 0);
        return true;
    }
    case 372: {  // thread_selfid
        std::lock_guard lock(bsd_mutex);
        if (!c.thread.thread_id) c.thread.thread_id = next_thread_id++;
        ok(c, c.thread.thread_id);
        return true;
    }
    case 194: case 195: {  // getrlimit / setrlimit(resource, struct rlimit {cur, max})
        const uint32_t res = uint32_t(c.x(0)) & ~0x1000u; // sys/resource.h _RLIMIT_POSIX_FLAG
        if (res > 8) return fail(c, kDarwinEINVAL), true;
        std::array<uint64_t, 2> limit;
        if (number == 195) {
            if (!c.proc.mem.read(c.x(1), limit.data(), sizeof limit)) return fail(c, kDarwinEFAULT), true;
            const int error = set_resource_limit(c, res, limit);
            if (error > 0) fail(c, error);
            else if (!error) ok(c, 0);
            return true;
        }
        {
            std::lock_guard lock(bsd_mutex);
            limit = resource_limit(res);
        }
        if (!c.proc.mem.write(c.x(1), limit.data(), sizeof limit)) return fail(c, kDarwinEFAULT), true;
        ok(c, 0);
        return true;
    }
    case 116: {  // gettimeofday(struct timeval *tp, void *tzp, uint64_t *mach_absolute_time)
        uint64_t ticks = 0;
        int64_t usec;
        if (const auto& pages = domain_->commpages) usec = int64_t(pages->calendar_usec(ticks)); // set by map_commpage
        else {
            ticks = c.GetCNTPCT();
            usec = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        }
        const int64_t sec = usec / 1000000, us = usec % 1000000;
        if (c.x(2)) c.proc.mem.store<uint64_t>(c.x(2), ticks);
        if (c.x(0)) {
            const int64_t tv[2] = {sec, us};  // timeval: tv_sec(8) tv_usec(4, padded)
            if (!c.proc.mem.write(c.x(0), tv, sizeof tv)) return fail(c, kDarwinEFAULT), true;
            ok(c, 0);
        } else {
            ok(c, uint64_t(sec), uint64_t(us));
        }
        return true;
    }
    case 186:
        // xnu-10002.81.5 bsd/kern/sys_recount.c thread_selfcounts,
        // !CONFIG_PERVASIVE_CPI. The guest has no retired-instruction
        // counters. Host JIT cycles do not count guest instructions.
        return fail(c, 45 /* ENOTSUP */), true;
    case 178: case 179: case 180:
        // xnu-10002.81.5 kdebug.c kdebug_trace_string, kdebug_trace64
        // and kdebug_trace: kdebug_enable == 0 (see commpage.cpp) returns
        // before checking the debug id or touching the string pointer.
        return ok(c, 0), true;
    case 453: { // kern_memorystatus.c memorystatus_get_level: copyout, not the return register.
        const auto level = memory_status_level(c, *domain_);
        if (!level) return true;
        if (!c.proc.mem.store<uint32_t>(c.x(0), *level)) return fail(c, kDarwinEFAULT), true;
        return ok(c, 0), true;
    }
    case 274:
    case 202:
        if (sysctl_oids().empty())
            return c.fault("missing or invalid system file sysctl-21D61.tsv", c.pc() - 4, 0), true;
        return number == 274 ? sysctl_by_name(c, *domain_) : sysctl_by_mib(c, *domain_);
    case 360: { // xnu-10002.81.5 bsd/pthread/pthread_shims.c -> libpthread-519 kern/kern_support.c _bsdthread_create
        auto flags = uint32_t(c.x(4));
        if (!pthread_reg.registered || !(flags & 0x01000000)) return fail(c, kDarwinEINVAL), true;
        // libpthread-519 kern/kern_support.c::_bsdthread_create: SETSCHED
        // takes precedence over QOSCLASS; strip SUSPENDED before the upcall.
        const bool explicit_sched = flags & 0x02000000, suspended = flags & 0x20000000;
        flags &= ~0x20000000u;
        const bool set_qos = !explicit_sched && (flags & 0x08000000);
        const uint32_t qos = set_qos ? flags & 0xffffff : 0;
        if (set_qos) {
            // bsd/pthread/priority_private.h and osfmk/mach/thread_policy_private.h.
            const int relative = int(int8_t(qos & 255)) + 1;
            if (!(qos & 0x3f00) || relative > 0 || relative < -15)
                return fail(c, kDarwinEINVAL), true;
        }
        const uint64_t stack = c.x(2), user = c.x(3), fn = c.x(0), arg = c.x(1);
        const uint64_t tsd = user + pthread_reg.tsd_offset;
        auto child = c.proc.attach_pthread(stack);
        if (!child) return fail(c, kDarwinENOMEM), true;
        const auto port = thread_port(child->pthread_self());
        auto rollback = [&] {
            {
                std::lock_guard lock(mutex_);
                port_deallocate(task_port_, port);
            }
            // Thread teardown releases exception rights under the IPC lock.
            c.proc.forget_thread(child->pthread_self());
        };
        child->tpidrro_el0 = 0;
        if (pthread_reg.tsd_offset && tsd >= user && tsd < GuestMemory::kAddressLimit) {
            child->tpidrro_el0 = tsd;
            flags |= 0x10000000; // PTHREAD_START_TSD_BASE_SET
        }
        if (pthread_reg.mach_thread_self_offset && pthread_reg.tsd_offset &&
            (tsd < user || tsd >= GuestMemory::kAddressLimit ||
             !c.proc.mem.store<uint64_t>(tsd + pthread_reg.mach_thread_self_offset, port))) {
            rollback();
            return fail(c, kDarwinEFAULT), true;
        }
        {
            std::lock_guard lock(mutex_);
            child->pthread_priority = qos;
            if (explicit_sched) {
                child->timeshare = ((flags >> 16) & 0xff) == 1; // POLICY_TIMESHARE
                child->importance = int(flags & 0xffff) - 31;   // BASEPRI_DEFAULT
            }
            child->refresh_host_schedule(true);
        }
        child->sigmask = c.thread.sigmask.load();
        const auto entry = pthread_reg.threadstart;
        child->prepare_pthread({{user, port, fn, arg, stack, flags}, stack, entry, 0, 1}, suspended);
        // arm_thread_state64_t in _bsdthread_create: libpthread's registered
        // bootstrap gets x0..x5, SP supplied by libpthread and a zero LR.
        try {
            std::thread([hold = c.proc.host_thread(), child, entry, stack, user, port, fn, arg, flags]() mutable {
                GuestThread::current = child.get();
                try {
                    child->start(entry, stack, {user, port, fn, arg, stack, flags});
                } catch (const std::exception& e) {
                    child->fault = Fault{e.what(), entry};
                }
                if (child->fault) {
                    child->proc.record_fault(*child->fault);
                    child->proc.request_exit(134);
                }
                child->proc.forget_thread(child->pthread_self());
                GuestThread::current = nullptr;
                child.reset();
                hold.reset();
            }).detach();
        } catch (const std::system_error&) {
            rollback();
            return fail(c, kDarwinENOMEM), true;
        }
        ok(c, user);
        return true;
    }
    case 361: { // pthread_shims.c -> libpthread-519 kern_support.c _bsdthread_terminate
        const auto base = c.x(0), size = c.x(1);
        if (base && size && base < GuestMemory::kAddressLimit && size <= GuestMemory::kAddressLimit - base) {
            const auto low = GuestMemory::page_floor(base);
            if (c.thread.exec_main_thread) {
                // libpthread-519 kern/kern_support.c _bsdthread_terminate,
                // THREAD_TAG_MAINTHREAD. xnu-10002.81.5 vm/vm_user.c
                // mach_vm_behavior_set rounds the resulting range to pages.
                const auto length = GuestMemory::page_floor(size - 1);
                if (length) {
                    const auto bytes = GuestMemory::page_ceil(base + length) - low;
                    const bool reusable = c.proc.mem.mark_reusable(low, bytes);
                    const bool protected_stack = reusable && c.proc.mem.protect(low, bytes, kProtNone);
                    if (c.proc.opts.trace_kernel)
                        std::fprintf(stderr, "[main-thread] stack=%#llx bytes=%#llx reusable=%d protected=%d\n",
                                     (unsigned long long)low, (unsigned long long)bytes, int(reusable), int(protected_stack));
                }
            } else {
                c.proc.mem.unmap(low, GuestMemory::page_ceil(base + size) - low);
            }
        }
        std::lock_guard lock(mutex_);
        c.thread.terminated = true;
        retire_thread_port(c.thread);
        if (c.x(3)) semaphore_signal(uint32_t(c.x(3)), false);
        if (c.x(2)) port_deallocate(task_port_, uint32_t(c.x(2)));
        c.stop(Stop::ThreadExit);
        return true;
    }
    case 366: return do_bsdthread_register(c, pthread_reg);
    default: break;
    }
    // kern/subr_xxx.c nosys: ENOSYS, and SIGSYS for the thread that asked. sendfile and
    // the System V shared memory, semaphores and queues are among them: iOS has none.
    constexpr uint16_t absent[] = {
        40, 44, 45, 62, 63, 64, 66, 67, 68, 69, 70, 71, 72, 76, 77, 84, 87, 88, 91, 94, 99, 101, 102, 103, 107, 108,
        109, 110, 112, 113, 114, 115, 119, 125, 129, 130, 141, 143, 144, 145, 146, 148, 149, 150, 155, 156, 160, 161,
        162, 163, 164, 166, 168, 171, 172, 174, 175, 176, 193, 198, 206, 207, 208, 209, 210, 211, 212, 213, 214, 215,
        219, 224, 231, 232, 233, 246, 247, 248, 249, 251, 252, 253, 254, 255, 256, 257, 258, 259, 260, 261, 262, 263,
        264, 265, 293, 295, 321, 326, 335, 337, 352, 355, 356, 365, 370, 371, 376, 377, 378, 379, 418, 419, 437, 438};
    if (number < 0 || number > UINT16_MAX || !std::binary_search(std::begin(absent), std::end(absent), uint16_t(number)))
        return false;
    std::fprintf(stderr, "[exec] system call %d does not exist on iOS: SIGSYS\n", int(number));
    fail(c, 78);
    HostSignal posted;
    {
        std::scoped_lock lock(mutex_, bsd_mutex);
        posted = post_signal_locked(12, &c, &c.thread);
    }
    if (posted == HostSignal::terminates) {
        report_signal_end(c, 12);
        c.proc.request_signal_exit(12);
        c.stop(Stop::Exit);
    }
    return true;
}

int Kernel::voucher_originator(Cpu& c, int32_t& pid) {
    // xnu-10002.81.5 thread.c thread_get_voucher_origin_pid and bank.c
    // BANK_ORIGINATOR_PID: the holder of the bank value (a BANK_TASK itself, a
    // BANK_ACCOUNT's ba_holder, the current task for BANK_DEFAULT_TASK_VALUE).
    // mach_voucher_attr_command gives KERN_INVALID_ARGUMENT without a voucher
    // and KERN_INVALID_VALUE without a bank value: EINVAL and ENOATTR.
    std::lock_guard lock(mutex_);
    const auto& voucher = c.thread.voucher;
    if (!voucher) return 22;
    if (!voucher->bank) return 93;
    pid = voucher->bank->holder ? voucher->bank->holder->pid : int32_t(c.proc.pid);
    return 0;
}

int Kernel::originator_bgstate(Cpu& c, uint32_t& backgrounded) {
    // process_policy.c proc_get_originatorbgstate: the calling thread's
    // DARWIN_BG, then an App task is foreground, then the originator task's
    // DARWIN_BG (proc_pidbackgrounded), which no task here has.
    {
        std::lock_guard lock(mutex_);
        if (c.thread.effective_darwin_bg()) return backgrounded = 1, 0;
    }
    if (c.proc.foreground_application) return backgrounded = 0, 0;
    int32_t origin = 0;
    if (const int error = voucher_originator(c, origin)) return error;
    std::lock_guard lock(mutex_);
    if (!domain_->live_tasks.contains(uint32_t(origin))) return 3; // ESRCH
    backgrounded = 0;
    return 0;
}

}  // namespace ipa
