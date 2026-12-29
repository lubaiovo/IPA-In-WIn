#pragma once

namespace ipa {
// A guest thread that waits inside a host call (a GPU fence, the shader
// compiler) runs no guest code and is not in the guest kernel either. The
// workqueue must not count it as active: pthread_workqueue.c
// workq_thread_state_callback drops a worker as soon as it blocks.
// Declare one only where no Metal lock is held: the report takes the IPC lock.
inline void (*host_wait_changed)(bool waiting) = nullptr;
struct HostWait {
    HostWait() { if (host_wait_changed) host_wait_changed(true); }
    ~HostWait() { if (host_wait_changed) host_wait_changed(false); }
    HostWait(const HostWait&) = delete;
    HostWait& operator=(const HostWait&) = delete;
};
}
