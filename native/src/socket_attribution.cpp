// xnu-10002.81.5 bsd/kern/uipc_socket.c and uipc_syscalls.c.
// Attribution is guest socket state, independent of the host transport.
#include "kernel_files.h"
#include "guest_process.h"
#include "multipath.h"
#include <algorithm>
#include <cstdio>

namespace ipa {
namespace {
using Uuid = std::array<uint8_t, 16>;
// bsd/sys/socket.h so_application_id_t
struct ApplicationId { uint32_t uid; Uuid effective_uuid; uint32_t persona; };
static_assert(sizeof(ApplicationId) == 24 && offsetof(ApplicationId, persona) == 20);
constexpr int delegated = 0x1107, delegated_uuid = 0x1108, application_id = 0x1133;
}

// socreate_internal: capture creation credentials separately from the owner.
KernelFiles::Socket::Socket(int family, int kind, const Process& p)
    : domain(family), type(kind), uid(p.audit_token[1]), gid(p.audit_token[2]),
      last{p.pid, p.unique_id, p.executable_uuid} {}

void KernelFiles::Socket::update_owner(const Process& p) {
    // so_update_last_owner_locked does not change an in-kernel socket.
    if (last.pid && (last.pid != p.pid || last.unique_id != p.unique_id))
        last = {p.pid, p.unique_id, p.executable_uuid};
}

bool KernelFiles::socket_attribution(Cpu& c, bool set, std::unique_lock<std::mutex>& lock) {
    const int name = int(c.x(2));
    if (name != delegated && name != delegated_uuid && name != application_id) return false;
    auto finish = [&](int error) {
        if (c.proc.opts.trace_network)
            std::fprintf(stderr, "[network] attribution fd=%d %s name=%#x error=%d\n",
                         int(c.x(0)), set ? "set" : "get", name, error);
        c.set_x(0, error);
        c.set_pstate(error ? c.pstate() | (1u << 29) : c.pstate() & ~(1u << 29));
        return true;
    };
    // setsockopt checks a null, nonempty buffer before file_socket.
    auto& memory = c.proc.mem;
    const auto data = c.x(3);
    uint32_t size = set ? uint32_t(c.x(4)) : 0;
    if (!data && size) return finish(14);
    const auto it = descriptors_.find(int(c.x(0)));
    if (it == descriptors_.end()) return finish(9);
    const auto file = it->second.file; // retain across proc_find, even if fd is reused
    if (!file->socket) return finish(38);
    auto& socket = *file->socket;
    if (!set && data) {
        const auto capacity = memory.load<uint32_t>(c.x(4));
        if (!capacity) return finish(14);
        size = *capacity;
    }
    if (socket.mp) {
        if (int e = socket.mp->check_option(0xffff, name, size, set)) return finish(e);
    }
    if (name == application_id && socket.domain != 2 && socket.domain != 30) return finish(22);
    if (!set) {
        // sogetoptlock has no SO_DELEGATED or SO_DELEGATED_UUID getter.
        if (name != application_id) return finish(42);
        const auto& d = socket.delegate;
        const ApplicationId id{socket.uid, d && d->uuid != Uuid{} ? d->uuid : socket.last.uuid, socket.persona};
        const uint32_t copied = std::min<uint32_t>(size, sizeof id); // sooptcopyout
        if (copied && !memory.write(data, &id, copied)) return finish(14);
        return finish(memory.store<uint32_t>(c.x(4), copied) ? 0 : 14);
    }

    // sosetoptlock / sooptcopyin: check minimum length before copyin,
    // ignore trailing bytes, and commit persona only after UUID validation.
    uint32_t pid = 0;
    ApplicationId id{socket.uid, {}, UINT32_MAX};
    const bool by_pid = name == delegated;
    const auto bytes = by_pid ? sizeof pid : name == delegated_uuid ? sizeof(Uuid) : sizeof id;
    if (size < bytes) return finish(22);
    void* destination = &id;
    if (by_pid) destination = &pid;
    else if (name == delegated_uuid) destination = id.effective_uuid.data();
    if (!memory.read(data, destination, bytes)) return finish(14);
    if (id.uid != socket.uid || (by_pid ? !pid : id.effective_uuid == Uuid{})) return finish(22);
    if (!socket.last.pid && c.proc.pid) return finish(13);

    // so_set_effective_pid / so_set_effective_uuid require a match against
    // BOTH the calling process and the last owner to skip the privilege check.
    const bool self = by_pid ? pid == c.proc.pid : id.effective_uuid == c.proc.executable_uuid;
    const bool owner = by_pid ? pid == socket.last.pid : id.effective_uuid == socket.last.uuid;
    if (!self || !owner) {
        // 21D61 AMFI privilege list, PRIV_NET_PRIVILEGED_SOCKET_DELEGATE.
        const auto& sig = c.proc.executable_signature;
        const auto entitled = sig ? signed_boolean_entitlement(*sig, "com.apple.private.network.socket-delegate")
                                  : std::optional<bool>(false);
        if (!entitled) {
            c.fault("network socket delegation with undecodable entitlements is not implemented", c.pc()-4, 0);
            return true;
        }
        if (!*entitled) return finish(13);
    }
    if (self) {
        socket.delegate.reset();
    } else if (by_pid) {
        lock.unlock();
        const auto task = c.proc.kernel.live_task_executable(pid);
        lock.lock();
        if (!task) return finish(3); // ESRCH
        socket.delegate = Socket::Owner{pid, task->unique_id, task->uuid};
    } else {
        // No proc_find by UUID. The effective pid and upid come from the real owner.
        socket.delegate = Socket::Owner{socket.last.pid, socket.last.unique_id, id.effective_uuid};
    }
    if (id.persona != UINT32_MAX) socket.persona = id.persona;
    return finish(0);
}
}
