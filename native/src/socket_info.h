// xnu-10002.81.5 bsd/sys/proc_info.h, socketvar.h, kern_control.h.
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace ipa {
namespace socket_abi {
// Keep kern.ipc.maxsockbuf and the allocator on the same guest memory budget.
// unix_startup.c mbuf_default_ncl, uipc_mbuf.c mbinit, uipc_socket2.c sbreserve.
constexpr int64_t physical_bytes = int64_t(6) << 30;
constexpr uint64_t pool = physical_bytes >= (int64_t(32) << 30) ? 512ull << 20
    : physical_bytes >= (int64_t(16) << 30) ? 256ull << 20
    : physical_bytes >= (int64_t(8) << 30) ? 128ull << 20
    : physical_bytes >= (int64_t(4) << 30) ? 96ull << 20 : 64ull << 20;
constexpr uint64_t clusters = pool >> 11, high_max = clusters << (11 - 4);
constexpr uint32_t sb_max = uint32_t(std::min<uint64_t>(8192 * 1024, high_max)); // all above pools exceed LOW_SB_MAX and 1 MiB
constexpr uint32_t cluster_bytes = 2048; // arm/param.h MCLBYTES
constexpr int32_t max_reservation = int32_t(uint64_t(sb_max) * cluster_bytes / (256 + cluster_bytes));

struct BufferInfo {
    uint32_t bytes, high, memory, max_memory, low;
    uint16_t flags;
    int16_t ticks;
};
struct KernelControlInfo {
    uint32_t id, registered_unit, flags, receive_size, send_size, unit;
    char name[96];
};
struct SocketInfo {
    uint8_t stat[136];
    uint64_t socket, pcb;
    int32_t type, protocol, family;
    uint16_t options;
    int16_t linger;
    uint16_t state, queued, incomplete, limit, timeout, error;
    uint32_t oob_mark;
    BufferInfo receive, send;
    int32_t kind;
    uint32_t reserved;
    KernelControlInfo control;
    uint8_t rest[528 - sizeof(KernelControlInfo)];
};
struct FdInfo {
    uint32_t open_flags, status;
    int64_t offset;
    int32_t type;
    uint32_t guard_flags;
    SocketInfo info;
};
static_assert(sizeof(BufferInfo) == 24 && sizeof(KernelControlInfo) == 120);
static_assert(offsetof(SocketInfo, socket) == 136 && offsetof(SocketInfo, receive) == 184 &&
              offsetof(SocketInfo, send) == 208 && offsetof(SocketInfo, control) == 240);
static_assert(offsetof(FdInfo, info) == 24 && sizeof(FdInfo) == 792);

// netsrc_init registers the first controller in the guest. ctl_register
// dynamically assigns ID 1, reg_unit -1 and CTL_SENDSIZE / CTL_RECVSIZE.
constexpr uint32_t netsrc_id = 1;
constexpr char netsrc_name[] = "com.apple.netsrc";
constexpr std::array<int32_t, 2> control_space{2048, 8192};
}

// ctl_attach allocates one ctl_cb for the life of its socket. These opaque
// guest IDs never depend on an fd, host pointer or Winsock handle.
struct ControlEndpoint {
    uint64_t socket_id, pcb_id;
    uint32_t unit = 0, queued_bytes = 0;
    std::array<uint32_t, 2> low{};
    std::array<bool, 2> user_size{}, selected{};
    struct Watch { std::weak_ptr<uint8_t> fd, note; };
    std::array<std::vector<Watch>, 2> watches;
    static bool expired(const Watch& w) { return w.fd.expired() || w.note.expired(); }
    void watch(size_t side, const std::shared_ptr<uint8_t>& fd, const std::shared_ptr<uint8_t>& note) {
        auto& list = watches[side];
        std::erase_if(list, expired);
        list.push_back({fd, note});
    }
};
}
