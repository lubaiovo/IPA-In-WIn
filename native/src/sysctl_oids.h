#pragma once
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string_view>
#include <vector>

#include "code_signature.h"

namespace ipa {

// The virtual kernel's registrations, not an inventory of the device.
// xnu-10002.81.5 bsd/sys/sysctl.h and bsd/kern/kern_newsysctl.c:
// fixed MIB numbers and local OID_AUTO allocation from 100 per parent.
// Only a CTLTYPE_NODE without a handler can have traversable children.
struct SysctlOid {
    const char* name;
    std::vector<int32_t> mib;
    bool handler;
    int hardware_leaf; // index in bsd.cpp hardware_leaves, or -1
    uint32_t kind = 0;
    const char* fmt = nullptr;
};

inline std::vector<SysctlOid> sysctl_registrations() {
    return {
    {"sysctl", {0}, false, -1},
    {"kern", {1}, false, -1},
    {"vm", {2}, false, -1},
    {"vfs", {3}, false, -1},
    {"net", {4}, false, -1},
    {"hw", {6}, false, -1},
    {"machdep", {7}, false, -1},
    {"security", {100}, false, -1},
    {"sysctl.debug", {0, 0}, true, -1},
    {"sysctl.name", {0, 1}, true, -1},
    {"sysctl.next", {0, 2}, true, -1},
    {"sysctl.name2oid", {0, 3}, true, -1},
    {"sysctl.oidfmt", {0, 4}, true, -1},
    {"sysctl.proc_native", {0, 100}, true, -1},
    {"sysctl.proc_cputype", {0, 101}, true, -1},
    {"kern.ostype", {1, 1}, true, -1},
    {"kern.osrelease", {1, 2}, true, -1},
    {"kern.osrevision", {1, 3}, true, -1},
    {"kern.version", {1, 4}, true, -1},
    {"kern.maxvnodes", {1, 5}, true, -1},
    {"kern.maxproc", {1, 6}, true, -1},
    {"kern.maxfiles", {1, 7}, true, -1},
    {"kern.argmax", {1, 8}, true, -1},
    {"kern.securelevel", {1, 9}, true, -1},
    {"kern.hostname", {1, 10}, true, -1},
    {"kern.hostid", {1, 11}, true, -1},
    {"kern.clockrate", {1, 12}, true, -1},
    {"kern.proc", {1, 14}, false, -1},
    {"kern.posix1version", {1, 17}, true, -1},
    {"kern.ngroups", {1, 18}, true, -1},
    {"kern.job_control", {1, 19}, true, -1},
    {"kern.saved_ids", {1, 20}, true, -1},
    {"kern.boottime", {1, 21}, true, -1},
    {"kern.nisdomainname", {1, 22}, true, -1},
    {"kern.kdebug", {1, 24}, true, -1},
    {"kern.maxfilesperproc", {1, 29}, true, -1},
    {"kern.maxprocperuid", {1, 30}, true, -1},
    {"kern.ipc", {1, 32}, false, -1},
    {"kern.ipc.maxsockbuf", {1, 32, 1}, true, -1},
    {"kern.usrstack", {1, 35}, true, -1},
    {"kern.symfile", {1, 37}, true, -1},
    {"kern.aiomax", {1, 46}, true, -1},
    {"kern.aioprocmax", {1, 47}, true, -1},
    {"kern.aiothreads", {1, 48}, true, -1},
    {"kern.procargs2", {1, 49}, true, -1},
    {"kern.delayterm", {1, 53}, true, -1},
    {"kern.shreg_private", {1, 54}, true, -1},
    {"kern.usrstack64", {1, 59}, true, -1},
    {"kern.procname", {1, 62}, true, -1},
    {"kern.speculative_reads_disabled", {1, 64}, true, -1},
    {"kern.osversion", {1, 65}, true, -1},
    {"kern.safeboot", {1, 66}, true, -1},
    {"kern.rage_vnode", {1, 68}, true, -1},
    {"kern.check_openevt", {1, 70}, true, -1},
    {"kern.threadname", {1, 71}, true, -1},
    {"kern.dyld_flags", {1, 100}, true, -1},
    {"kern.bootargs", {1, 101}, true, -1},
    {"kern.osvariant_status", {1, 102}, true, -1},
    {"kern.osbuildconfig", {1, 103}, true, -1},
    {"kern.secure_kernel", {1, 104}, true, -1},
    {"kern.osproductversion", {1, 105}, true, -1},
    {"kern.willshutdown", {1, 106}, true, -1},
    {"kern.willuserspacereboot", {1, 107}, true, -1},
    {"kern.uuid", {1, 108}, true, -1},
    {"kern.hv_vmm_present", {1, 109}, true, -1},
    {"kern.iossupportversion", {1, 110}, true, -1},
    {"kern.bootsessionuuid", {1, 111}, true, -1},
    {"kern.memorystatus_level", {1, 112}, true, -1},
    // iokit/Kernel/IOPMrootDomain.cpp SYSCTL_PROC(_kern, OID_AUTO, waketime).
    {"kern.waketime", {1, 113}, true, -1},
    // Registered at run time by com.apple.driver.AppleSPMIPMU (no CTLFLAG_PERMANENT),
    // in this order at 0xfffffff029337264..0xfffffff0293372ac.
    {"kern.monotonicclock", {1, 114}, true, -1},
    {"kern.monotonicclock_usecs", {1, 115}, true, -1},
    {"kern.monotonicclock_rate_usecs", {1, 116}, true, -1},
    {"kern.monotoniclock_offset_usecs", {1, 117}, true, -1},
    {"kern.stackshot_stats", {1, 118}, true, -1},
    // kern_sysctl.c SYSCTL_PROC(_kern, OID_AUTO, grade_cputype): 21D61 OID at
    // 0xfffffff02792a280.
    {"kern.grade_cputype", {1, 119}, true, -1},
    // kern_sysctl.c sysctl_cpu_quiescent_counter_interval, 21D61 0xfffffff027929968.
    {"kern.cpu_checkin_interval", {1, 120}, true, -1},
    {"kern.exclaves_status", {1, 121}, true, -1},
    {"kern.wakereason", {1, 122}, true, -1},
    {"kern.memorystatus_vm_pressure_level", {1, 123}, true, -1},
    {"kern.proc.all", {1, 14, 0}, true, -1},
    {"kern.proc.pid", {1, 14, 1}, true, -1},
    {"kern.proc.pgrp", {1, 14, 2}, true, -1},
    {"kern.proc.tty", {1, 14, 4}, true, -1},
    {"kern.proc.uid", {1, 14, 5}, true, -1},
    {"kern.proc.ruid", {1, 14, 6}, true, -1},
    {"kern.proc.lcid", {1, 14, 7}, true, -1},
    {"vm.loadavg", {2, 2}, true, -1},
    {"vm.swapusage", {2, 5}, true, -1},
    {"vm.pagesize", {2, 100}, true, -1},
    {"vfs.generic", {3, 0}, false, -1},
    {"vfs.generic.maxtypenum", {3, 0, 1}, true, -1},
    {"vfs.generic.conf", {3, 0, 2}, true, -1},
    {"vfs.nspace", {3, 100}, false, -1},
    {"vfs.nspace.resolver", {3, 100, 100}, true, -1},
    {"net.routetable", {4, 17}, true, -1},
    {"hw.machine", {6, 1}, true, -1},
    {"hw.model", {6, 2}, true, -1},
    {"hw.ncpu", {6, 3}, true, -1},
    {"hw.byteorder", {6, 4}, true, -1},
    {"hw.physmem", {6, 5}, true, -1},
    {"hw.usermem", {6, 6}, true, -1},
    {"hw.pagesize_compat", {6, 7}, true, -1},
    {"hw.epoch", {6, 10}, true, -1},
    {"hw.vectorunit", {6, 13}, true, -1},
    {"hw.busfrequency_compat", {6, 14}, true, -1},
    {"hw.cpufrequency_compat", {6, 15}, true, -1},
    {"hw.cachelinesize_compat", {6, 16}, true, -1},
    {"hw.l1icachesize_compat", {6, 17}, true, -1},
    {"hw.l1dcachesize_compat", {6, 18}, true, -1},
    {"hw.l2settings", {6, 19}, true, -1},
    {"hw.l2cachesize_compat", {6, 20}, true, -1},
    {"hw.l3settings", {6, 21}, true, -1},
    {"hw.l3cachesize_compat", {6, 22}, true, -1},
    {"hw.tbfrequency_compat", {6, 23}, true, -1},
    {"hw.memsize", {6, 24}, true, -1},
    {"hw.activecpu", {6, 25}, true, -1},
    {"hw.target", {6, 26}, true, -1},
    {"hw.product", {6, 27}, true, -1},
    {"hw.pagesize", {6, 100}, true, -1},
    {"hw.ephemeral_storage", {6, 101}, true, -1},
    {"hw.targettype", {6, 102}, true, -1},
    {"hw.logicalcpu_max", {6, 103}, true, -1},
    {"hw.physicalcpu_max", {6, 104}, true, -1},
    {"hw.cpufamily", {6, 105}, true, -1},
    {"hw.cputype", {6, 106}, true, -1},
    {"hw.cpusubtype", {6, 107}, true, -1},
    {"hw.physicalcpu", {6, 108}, true, 0},
    {"hw.logicalcpu", {6, 109}, true, 1},
    {"hw.cpu64bit_capable", {6, 110}, true, 2},
    {"hw.packages", {6, 111}, true, 3},
    {"hw.cachelinesize", {6, 112}, true, 4},
    {"hw.l1icachesize", {6, 113}, true, 5},
    {"hw.l1dcachesize", {6, 114}, true, 6},
    {"hw.l2cachesize", {6, 115}, true, 7},
    {"hw.tbfrequency", {6, 116}, true, 8},
    {"hw.pagesize32", {6, 117}, true, 9},
    {"hw.nperflevels", {6, 118}, true, 10},
    {"hw.perflevel0", {6, 119}, false, -1},
    {"hw.perflevel0.physicalcpu", {6, 119, 100}, true, 11},
    {"hw.perflevel0.physicalcpu_max", {6, 119, 101}, true, 12},
    {"hw.perflevel0.logicalcpu", {6, 119, 102}, true, 13},
    {"hw.perflevel0.logicalcpu_max", {6, 119, 103}, true, 14},
    {"hw.perflevel0.l1icachesize", {6, 119, 104}, true, 15},
    {"hw.perflevel0.l1dcachesize", {6, 119, 105}, true, 16},
    {"hw.perflevel0.l2cachesize", {6, 119, 106}, true, 17},
    {"hw.perflevel0.cpusperl2", {6, 119, 107}, true, 18},
    {"hw.perflevel0.l3cachesize", {6, 119, 108}, true, -1},
    {"hw.perflevel0.cpusperl3", {6, 119, 109}, true, -1},
    {"hw.perflevel0.name", {6, 119, 110}, true, -1},
    {"hw.optional", {6, 120}, false, -1},
    {"hw.optional.floatingpoint", {6, 120, 100}, true, 19},
    {"hw.optional.arm64", {6, 120, 101}, true, 20},
    {"hw.optional.watchpoint", {6, 120, 102}, true, 21},
    {"hw.optional.breakpoint", {6, 120, 103}, true, 22},
    {"hw.optional.neon", {6, 120, 104}, true, 23},
    {"hw.optional.AdvSIMD", {6, 120, 105}, true, 24},
    {"hw.optional.neon_hpfp", {6, 120, 106}, true, 25},
    {"hw.optional.AdvSIMD_HPFPCvt", {6, 120, 107}, true, 26},
    {"hw.optional.neon_fp16", {6, 120, 108}, true, 27},
    {"hw.optional.arm", {6, 120, 109}, false, -1},
    {"hw.optional.arm.FEAT_FP16", {6, 120, 109, 100}, true, 28},
    {"hw.optional.armv8_crc32", {6, 120, 110}, true, 29},
    {"hw.optional.armv8_gpi", {6, 120, 111}, true, 30},
    {"hw.optional.armv8_1_atomics", {6, 120, 112}, true, 31},
    {"hw.optional.arm.FEAT_LSE", {6, 120, 109, 101}, true, 32},
    {"hw.optional.arm.FEAT_LSE2", {6, 120, 109, 102}, true, 33},
    {"hw.optional.armv8_2_fhm", {6, 120, 113}, true, 34},
    {"hw.optional.arm.FEAT_FHM", {6, 120, 109, 103}, true, 35},
    {"hw.optional.armv8_2_sha512", {6, 120, 114}, true, 36},
    {"hw.optional.arm.FEAT_SHA512", {6, 120, 109, 104}, true, 37},
    {"hw.optional.armv8_2_sha3", {6, 120, 115}, true, 38},
    {"hw.optional.arm.FEAT_SHA3", {6, 120, 109, 105}, true, 39},
    {"hw.optional.armv8_3_compnum", {6, 120, 116}, true, 40},
    {"hw.optional.arm.FEAT_FCMA", {6, 120, 109, 106}, true, 41},
    {"hw.optional.arm.FEAT_SHA1", {6, 120, 109, 107}, true, 42},
    {"hw.optional.arm.FEAT_SHA256", {6, 120, 109, 108}, true, 43},
    {"hw.optional.arm.FEAT_AES", {6, 120, 109, 109}, true, 44},
    {"hw.optional.arm.FEAT_PMULL", {6, 120, 109, 110}, true, 45},
    {"hw.optional.arm.FEAT_FlagM", {6, 120, 109, 111}, true, 46},
    {"hw.optional.arm.FEAT_FlagM2", {6, 120, 109, 112}, true, 47},
    {"hw.optional.arm.FEAT_DotProd", {6, 120, 109, 113}, true, 48},
    {"hw.optional.arm.FEAT_RDM", {6, 120, 109, 114}, true, 49},
    {"hw.optional.arm.FEAT_SPECRES", {6, 120, 109, 115}, true, 50},
    {"hw.optional.arm.FEAT_SB", {6, 120, 109, 116}, true, 51},
    {"hw.optional.arm.FEAT_FRINTTS", {6, 120, 109, 117}, true, 52},
    {"hw.optional.arm.FEAT_LRCPC", {6, 120, 109, 118}, true, 53},
    {"hw.optional.arm.FEAT_LRCPC2", {6, 120, 109, 119}, true, 54},
    {"hw.optional.arm.FEAT_JSCVT", {6, 120, 109, 120}, true, 55},
    {"hw.optional.arm.FEAT_PAuth", {6, 120, 109, 121}, true, 56},
    {"hw.optional.arm.FEAT_DPB", {6, 120, 109, 122}, true, 57},
    {"hw.optional.arm.FEAT_DPB2", {6, 120, 109, 123}, true, 58},
    {"hw.optional.arm.FEAT_CSV2", {6, 120, 109, 124}, true, 59},
    {"hw.optional.arm.FEAT_CSV3", {6, 120, 109, 125}, true, 60},
    {"hw.optional.arm.FEAT_DIT", {6, 120, 109, 126}, true, 61},
    {"hw.optional.arm.FEAT_BF16", {6, 120, 109, 127}, true, 62},
    {"hw.optional.arm.FEAT_I8MM", {6, 120, 109, 128}, true, 63},
    {"hw.optional.arm.FEAT_PAuth2", {6, 120, 109, 129}, true, 64},
    {"hw.optional.arm.FEAT_FPAC", {6, 120, 109, 130}, true, 65},
    {"hw.optional.arm.FEAT_ECV", {6, 120, 109, 131}, true, 66},
    {"hw.optional.arm.FEAT_BTI", {6, 120, 109, 132}, true, 70},
    {"hw.optional.arm.FEAT_SSBS", {6, 120, 109, 133}, true, 71},
    {"hw.optional.arm.FP_SyncExceptions", {6, 120, 109, 134}, true, 72},
    {"hw.optional.ucnormal_mem", {6, 120, 117}, true, 67},
    {"hw.cpusubfamily", {6, 121}, true, -1},
    // 21D61 0xfffffff02792cde8: OID_AUTO, next hw registration on this kernel.
    {"hw.serialdebugmode", {6, 122}, true, 68},
    {"hw.osenvironment", {6, 123}, true, -1},
    {"hw.use_recovery_securityd", {6, 124}, true, -1},
    {"hw.use_kernelmanagerd", {6, 125}, true, 69},
    {"hw.l3cachesize", {6, 126}, true, -1},
    {"hw.cacheconfig", {6, 127}, true, -1},
    {"hw.cachesize", {6, 128}, true, -1},
    {"hw.features", {6, 129}, false, -1},
    {"machdep.cpu", {7, 100}, false, -1},
    {"machdep.cpu.brand_string", {7, 100, 100}, true, -1},
    {"machdep.cpu.cores_per_package", {7, 100, 101}, true, -1},
    {"machdep.cpu.core_count", {7, 100, 102}, true, -1},
    {"machdep.cpu.logical_per_package", {7, 100, 103}, true, -1},
    {"machdep.cpu.thread_count", {7, 100, 104}, true, -1},
    {"machdep.virtual_address_size", {7, 101}, true, -1},
    {"machdep.wake_abstime", {7, 102}, true, -1},
    {"security.mac", {100, 100}, false, -1},
    {"security.mac.lockdown_mode_state", {100, 100, 100}, true, -1},
    {"security.mac.sandbox", {100, 100, 101}, false, -1},
    {"security.mac.sandbox.audio_active", {100, 100, 101, 100}, true, -1},
    {"security.mac.sandbox.sentinel", {100, 100, 101, 101}, true, -1},
    // 21D61 com.apple.driver.AppleMobileFileIntegrity sysctl_oids at __DATA
    // 0x340c8..0x34300, in that order: the amfi node and its leaves.
    {"security.mac.amfi", {100, 100, 102}, false, -1},
    {"security.mac.amfi.developer_mode_status", {100, 100, 102, 100}, true, -1},
    {"security.mac.amfi.developer_mode_resolved", {100, 100, 102, 101}, true, -1},
    {"security.mac.amfi.launch_constraints_enforced", {100, 100, 102, 102}, true, -1},
    {"security.mac.amfi.launch_constraints_3rd_party_allowed", {100, 100, 102, 103}, true, -1},
    {"security.mac.amfi.launch_constraints_cc_types_enforced", {100, 100, 102, 104}, true, -1},
    {"security.mac.amfi.launch_env_logging", {100, 100, 102, 105}, true, -1},
    {"security.mac.amfi.trust_cache_interface", {100, 100, 102, 106}, true, -1},
    };
}

// Construct once in main, before any guest threads or bsd.cpp's immutable
// OID tree. All views and format pointers refer to this object's storage.
struct SysctlCatalogue {
    std::vector<uint8_t> bytes;
    std::vector<std::string_view> names;
    std::vector<SysctlOid> oids;

    explicit SysctlCatalogue(const std::filesystem::path& path) {
        // SHA-256 of scripts/firmware_sysctls.py's canonical 21D61 TSV.
        constexpr std::array<uint8_t, 32> expected = {
            0x85, 0x39, 0x32, 0x1e, 0xf2, 0xd8, 0x14, 0x81, 0x70, 0xa1, 0xbc, 0x0e, 0x46, 0xb2, 0x2c, 0x07,
            0x95, 0xdd, 0x93, 0xb9, 0x09, 0x5a, 0x26, 0x7a, 0x73, 0x5d, 0x75, 0x2b, 0x3e, 0x38, 0xbb, 0x32};
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in || in.tellg() != std::streampos(73245)) return;
        bytes.resize(73245);
        if (!in.seekg(0).read(reinterpret_cast<char*>(bytes.data()), bytes.size()) ||
            !matches_sha256(bytes, expected)) return;

        auto registrations = sysctl_registrations();
        std::map<std::string_view, SysctlOid*> pending;
        for (auto& oid : registrations) pending.emplace(oid.name, &oid);
        std::string_view rows(reinterpret_cast<char*>(bytes.data()), bytes.size());
        names.reserve(1880);
        while (!rows.empty()) {
            const auto end = rows.find('\n');
            const auto tab = rows.find('\t');
            if (end == rows.npos || tab >= end || end - tab < 10 || rows[tab + 9] != '\t') return;
            const auto name = rows.substr(0, tab);
            const auto* digits = rows.data() + tab + 1;
            uint32_t kind = 0;
            if (std::from_chars(digits, digits + 8, kind, 16).ptr != digits + 8) return;
            // Preserve the typed-name lookup (CTLTYPE 1..6). Type-zero
            // handlers still supply metadata to explicitly registered OIDs.
            if (kind & 15) names.push_back(name);
            if (auto it = pending.find(name); it != pending.end()) {
                bytes[bytes.size() - rows.size() + end] = 0;
                it->second->kind = kind;
                if (end != tab + 10) it->second->fmt = digits + 9;
                pending.erase(it);
            }
            rows.remove_prefix(end + 1);
        }
        if (pending.empty()) oids = std::move(registrations);
    }

    SysctlCatalogue(const SysctlCatalogue&) = delete;
    SysctlCatalogue& operator=(const SysctlCatalogue&) = delete;
};

inline const SysctlCatalogue& sysctl_catalogue(const std::filesystem::path& path = {}) {
    static const SysctlCatalogue catalogue(path);
    return catalogue;
}

inline const std::vector<SysctlOid>& sysctl_oids() {
    return sysctl_catalogue().oids;
}

inline bool sysctl_name_exists(std::string_view name) {
    const auto& names = sysctl_catalogue().names;
    return std::binary_search(names.begin(), names.end(), name);
}

}  // namespace ipa
