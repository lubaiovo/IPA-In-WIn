#include "kernel.h"
#include "main_svc_trace.h"
#include "microphone.h"
#include "camera.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <span>
#include <stdexcept>

#include "cpu.h"
#include "guest_process.h"
#include "host_schedule.h"
#include "layout.h"
#include "iosurface.h"
#include "vt_paravirt.h"
#include "ioaudio2.h"

namespace ipa {

namespace {

const char* port_kind_name(PortKind kind) {
    switch (kind) {
    case PortKind::Task: return "task";
    case PortKind::Host: return "host";
    case PortKind::Thread: return "thread";
    case PortKind::Receive: return "receive";
    case PortKind::Reply: return "reply";
    case PortKind::Clock: return "clock";
    case PortKind::Semaphore: return "semaphore";
    case PortKind::Bootstrap: return "bootstrap";
    case PortKind::Voucher: return "voucher";
    case PortKind::Timer: return "timer";
    case PortKind::MainDevice: return "main device";
    case PortKind::IOIterator: return "IOKit iterator";
    case PortKind::IOSurfaceRoot: return "IOSurface root";
    case PortKind::IOSurfaceConnection: return "IOSurface connection";
    case PortKind::BackBoardDisplay: return "BackBoard display";
    case PortKind::PowerSources: return "power sources";
    case PortKind::TaskName: return "task name";
    case PortKind::MemoryEntry: return "memory entry";
    case PortKind::TaskIdentityToken: return "task identity token";
    case PortKind::IOSurfaceSendRight: return "IOSurface send-right identity";
    case PortKind::IOSurfaceSharedEvent: return "IOSurface shared event";
    case PortKind::IOSurfaceMemoryPool: return "IOSurface memory pool";
    case PortKind::IOAccelerator: return "IOAcceleratorES service";
    case PortKind::CaptureDriver: return "camera service";
    case PortKind::VideoToolboxDriver: return "VideoToolbox paravirtualization service";
    case PortKind::VideoToolboxConnection: return "VideoToolbox paravirtualization connection";
    case PortKind::IOAudio2Device: return "IOAudio2Device service";
    case PortKind::IOAudio2Connection: return "IOAudio2Device user client";
    case PortKind::MobileFramebuffer: return "AppleCLCD2 service";
    case PortKind::MobileFramebufferConnection: return "IOMobileFramebufferUserClient";
    case PortKind::IOMedia: return "IOMedia service";
    case PortKind::KeyStore: return "AppleKeyStore service";
    case PortKind::KeyStoreConnection: return "AppleKeyStoreUserClient";
    case PortKind::WorkInterval: return "work interval";
    case PortKind::FilePort: return "fileport";
    case PortKind::RegistryEntry: return "IODeviceTree entry";
    }
    return "unknown";
}

// xnu osfmk/mach/syscall_sw.h trap numbers (negated in x16).
enum : int64_t {
    kVmAllocateTrap = -10,
    kVmPurgableControlTrap = -11,
    kVmDeallocateTrap = -12,
    kVmProtectTrap = -14,
    kVmMapTrap = -15,
    kPortAllocateTrap = -16,       // (task, right, *name)
    kPortDeallocateTrap = -18,     // (task, name)
    kPortModRefsTrap = -19,        // (task, name, right, delta)
    kPortMoveMemberTrap = -20,     // (task, member, after)
    kPortInsertRightTrap = -21,    // (task, name, poly, polyPoly)
    kPortInsertMemberTrap = -22,   // (task, name, pset)
    kPortExtractMemberTrap = -23,  // (task, name, pset)
    kPortConstructTrap = -24,      // (task, *options, context, *name)
    kPortDestructTrap = -25,       // (task, name, srdelta, guard)
    kMachReplyPort = -26,
    kThreadGetSpecialReplyPort = -50, // xnu-10002.81.5 kern/syscall_sw.c
    kThreadSelfTrap = -27,
    kTaskSelfTrap = -28,
    kHostSelfTrap = -29,
    kMachMsgTrap = -31,
    kMachMsgOverwriteTrap = -32,
    kSemaphoreSignalTrap = -33,             // (signal_name)
    kSemaphoreSignalAllTrap = -34,          // (signal_name)
    kSemaphoreSignalThreadTrap = -35,       // (signal_name, thread_name)
    kSemaphoreWaitTrap = -36,               // (wait_name)
    kSemaphoreWaitSignalTrap = -37,         // (wait_name, signal_name)
    kSemaphoreTimedwaitTrap = -38,          // (wait_name, sec, nsec)
    kSemaphoreTimedwaitSignalTrap = -39,    // (wait_name, signal_name, sec, nsec)
    kPortGetAttributesTrap = -40, // xnu-10002.81.5 kern/syscall_sw.c
    kPortGuardTrap = -41, kPortUnguardTrap = -42, // xnu-10002.81.5 osfmk/kern/syscall_sw.c
    kMachMsg2Trap = -47,
    kPortTypeTrap = -76, kPortRequestNotificationTrap = -77, // xnu-10002.81.5 kern/syscall_sw.c
    kTimebaseInfoTrap = -89,
    kMachWaitUntilTrap = -90,
    kClockSleepTrap = -62,                  // (clock_name, type, sec, nsec, wakeup)
};

// kern_return_t / mach_msg_return_t (mach/kern_return.h, mach/message.h).
constexpr uint64_t KERN_SUCCESS = 0, KERN_INVALID_ADDRESS = 1, KERN_NO_SPACE = 3, KERN_INVALID_ARGUMENT = 4,
                   KERN_INVALID_NAME = 15, KERN_INVALID_TASK = 16, KERN_INVALID_RIGHT = 17, KERN_INVALID_VALUE = 18,
                   KERN_UREFS_OVERFLOW = 19;
constexpr uint64_t MACH_SEND_INVALID_DATA = 0x10000002, MACH_SEND_INVALID_DEST = 0x10000003,
                   MACH_SEND_MSG_TOO_SMALL = 0x10000008, MACH_SEND_INVALID_REPLY = 0x10000009,
                   MACH_SEND_INVALID_RIGHT = 0x1000000a, MACH_SEND_INVALID_HEADER = 0x10000010,
                   MACH_SEND_INVALID_OPTIONS = 0x10000013, MACH_RCV_INVALID_NAME = 0x10004002,
                   MACH_RCV_TIMED_OUT = 0x10004003, MACH_RCV_TOO_LARGE = 0x10004004,
                   MACH_RCV_INTERRUPTED = 0x10004005, MACH_RCV_PORT_CHANGED = 0x10004006,
                   MACH_RCV_INVALID_DATA = 0x10004008;

constexpr uint64_t MACH_SEND_MSG = 0x1, MACH_RCV_MSG = 0x2, MACH_RCV_LARGE = 0x4, MACH_RCV_TIMEOUT = 0x100;
constexpr uint64_t MACH64_MSG_VECTOR = 0x0000000100000000ull;
// xnu-10002.81.5 mach/message.h, ipc/mach_msg.c ipc_kmsg_max_{body,aux_data}_space.
constexpr uint64_t kKobjectCall = 2ull << 32, kMqCall = 4ull << 32, kCfiOptions = 30ull << 32;
constexpr uint32_t kMaxBody = 48 * 1024 * 1024 - 68, kMaxAux = 1024;
constexpr uint32_t MACH_RCV_INVALID_ARGUMENTS = 0x10004013;
struct MsgVector { uint64_t data, receive; uint32_t send_size, receive_size; };
static_assert(sizeof(MsgVector) == 24);

// Dispositions / received right types.
enum : uint32_t {
    MOVE_RECEIVE = 16, MOVE_SEND = 17, MOVE_SEND_ONCE = 18, COPY_SEND = 19, MAKE_SEND = 20, MAKE_SEND_ONCE = 21,
    PORT_RECEIVE = 16, PORT_SEND = 17, PORT_SEND_ONCE = 18,
};
constexpr uint32_t MACH_MSGH_BITS_COMPLEX = 0x80000000u;
constexpr uint32_t MACH_MSG_VM_SPACE = 0x00001000u; // mach/message.h

// mach_port_right_t
enum : uint32_t { RIGHT_SEND = 0, RIGHT_RECEIVE = 1, RIGHT_SEND_ONCE = 2, RIGHT_PORT_SET = 3, RIGHT_DEAD_NAME = 4 };

// xnu-10002.81.5 mach/vm_statistics.h
constexpr uint32_t VM_FLAGS_ANYWHERE = 0x1, VM_FLAGS_PURGABLE = 0x2, VM_FLAGS_PERMANENT = 0x80,
                   VM_FLAGS_OVERWRITE = 0x4000;

// xnu-10002.81.5 mach/port.h, ipc/mach_port.c mach_port_guard_exception,
// mach_port_guard_ast, kern/task.c task_set_exc_guard_ctrl_port_default.
enum class GuardReason : uint32_t {
    Destroy = 1, ModRefs = 2, InvalidOptions = 3, SetContext = 4, Unguarded = 8, IncorrectGuard = 16,
    Immovable = 32, InvalidRight = 256, InvalidName = 512, InvalidValue = 1024, InvalidArgument = 2048,
    KernFailure = 1u << 14, SendInvalidVoucher = 1u << 17
};

uint32_t port_violation(Cpu& cpu, uint32_t name, uint64_t context, GuardReason reason, uint32_t error) {
    const uint32_t flavor = static_cast<uint32_t>(reason);
    if (flavor > 128 && !cpu.proc.static_trust.value_or(false)) {
        // The third-party bits of the stock iOS task_exc_guard_default are zero.
        // Runtime CMS platform classification isn't available for external signers.
        if (cpu.proc.executable_signature && cpu.proc.executable_signature->cms_signed)
            cpu.fault("EXC_GUARD task platform classification is not implemented for this CMS signer", cpu.pc() - 4, 0);
        return error;
    }
    // kern/exc_guard.h EXC_GUARD_ENCODE_*; the subcode is the port's context.
    const uint64_t code = (1ull << 61) | (uint64_t(flavor) << 32) | name;
    char detail[144];
    std::snprintf(detail, sizeof detail, "EXC_GUARD MACH_PORT flavor=%u code=%#llx subcode=%#llx",
                  flavor, (unsigned long long)code, (unsigned long long)context);
    cpu.fault(detail, cpu.pc() - 4, 0);
    return error;
}

int guest_prot(uint64_t vm_prot) {
    int p = kProtNone;
    if (vm_prot & 1) p |= kProtRead;
    if (vm_prot & 2) p |= kProtWrite;
    if (vm_prot & 4) p |= kProtExec;
    return p;
}

// Right type the receiver holds for a transferred disposition.
uint32_t received_type(uint32_t disposition) {
    switch (disposition) {
    case MOVE_RECEIVE: return PORT_RECEIVE;
    case MOVE_SEND: case COPY_SEND: case MAKE_SEND: return PORT_SEND;
    case MOVE_SEND_ONCE: case MAKE_SEND_ONCE: return PORT_SEND_ONCE;
    default: return 0;
    }
}

template <typename T>
void put(std::span<uint8_t> b, size_t at, T v) {
    std::memcpy(b.data() + at, &v, sizeof(T));
}
template <typename T>
T get(std::span<const uint8_t> b, size_t at) {
    T v;
    std::memcpy(&v, b.data() + at, sizeof(T));
    return v;
}

uint32_t trailer_size(uint64_t options) {
    switch ((options >> 24) & 0xf) {  // MACH_RCV_TRAILER_ELEMENTS
    case 0: return 8;    // mach_msg_trailer_t
    case 1: return 12;   // seqno
    case 2: return 20;   // security
    case 3: return 52;   // audit
    case 4: return 60;   // context
    case 7: return 64;   // av (msgh_ad)
    default: return 68;  // labels = mach_msg_mac_trailer_t = MAX_TRAILER_SIZE
    }
}

}  // namespace

// --- port name space ---------------------------------------------------------

uint32_t Kernel::new_name() {
    // xnu-10002.81.5 mach/port.h MACH_PORT_INDEX and ipc_entry.c
    // ipc_entry_claim: claim a free, nonzero index. After the first
    // sweep, never overwrite a live entry (including its waiters).
    constexpr uint32_t last = UINT32_MAX >> 8;
    if (next_index_ <= last) return (uint32_t(next_index_++) << 8) | 3;
    if (space_.size() >= last) throw std::runtime_error("Mach IPC space exhausted: KERN_NO_SPACE propagation not implemented");
    for (;;) {
        const auto serial = next_index_++;
        const auto index = uint32_t(serial) & last;
        if (!index) continue;
        const auto it = space_.lower_bound(index << 8);
        if (it != space_.end() && (it->first >> 8) == index) continue;
        // ipc_entry.h IE_BITS_GEN_ONE. This allocator cycles the table
        // instead of maintaining a per-slot free list.
        const auto generation = uint8_t(3 + 4 * (serial >> 24));
        const auto name = (index << 8) | generation;
        if (name != UINT32_MAX) return name;
    }
}

// xnu-10002.81.5 osfmk/kern/mk_timer.c and mach/mach_traps.h:
//   91 create() -> receive right name (MACH_PORT_NULL on failure)
//   92 destroy(name)                 ipc_right_destroy of the receive right
//   93 arm(name, expire_time)        deadline in mach_absolute_time units
//   94 cancel(name, *result_time)    previous armed deadline or 0
//   95 arm_leeway(name, flags, expire_time, leeway)
// ipc_port_translate_receive: unknown name KERN_INVALID_NAME, no receive
// right KERN_INVALID_RIGHT; not a timer port KERN_INVALID_ARGUMENT. A deadline
// already in the past fires immediately (thread_call_enter1). Leeway only
// widens coalescing, so firing at the deadline is within contract.
uint64_t Kernel::mk_timer_call(Cpu& cpu, int64_t number) {
    if (number == -91) {
        auto p = std::make_shared<Port>();
        p->kind = PortKind::Timer;
        const uint32_t name = insert_port(p, true, 0);
        mk_timers_[p] = {};
        if (!timer_service_.joinable()) {
            try { timer_service_ = std::thread(&Kernel::service_timers, this); }
            catch (const std::system_error&) { space_.erase(name); mk_timers_.erase(p); return 0; }
        }
        return name;
    }
    const uint32_t name = uint32_t(cpu.x(0));
    PortEntry* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (!e->receive || !e->port) return KERN_INVALID_RIGHT;
    if (e->port->kind != PortKind::Timer) return KERN_INVALID_ARGUMENT;
    auto timer = mk_timers_.find(e->port);
    if (timer == mk_timers_.end()) return KERN_INVALID_ARGUMENT;
    switch (number) {
    case -92:
        mk_timers_.erase(timer);
        clear_receiver(name, *e);
        discard_port(*e->port);
        space_.erase(name);
        // xnu-10002.81.5 mk_timer_destroy_trap -> ipc_right_destroy ->
        // ipc_mqueue_changed posts the terminal knote even on an empty port.
        notify_event_queues(cpu, EventSource::Mach);
        return KERN_SUCCESS;
    case -93:
    case -95:
        timer->second.deadline = number == -93 ? cpu.x(1) : cpu.x(2);
        // thread_call_enter1: the callout sends it before anything else. A
        // run loop does this ten thousand times a second for a mode that it is
        // not in; here the arming thread is that callout.
        timer->second.armed = timer->second.deadline > Cpu::counter_ticks();
        if (timer->second.armed) timer_armed(timer->second.deadline);
        else expire_mk_timer(*e->port);
        return KERN_SUCCESS;
    case -94: {
        const uint64_t armed = timer->second.armed ? timer->second.deadline : 0;
        timer->second.armed = false;
        if (cpu.x(1) && !cpu.proc.mem.store<uint64_t>(cpu.x(1), armed)) return 5; // KERN_FAILURE (copyout)
        return KERN_SUCCESS;
    }
    }
    return KERN_INVALID_ARGUMENT;
}

uint32_t Kernel::insert_port(std::shared_ptr<Port> port, bool receive, uint32_t send_refs) {
    const uint32_t name = new_name();
    PortEntry& e = space_[name];
    e.port = std::move(port);
    e.receive = receive;
    if (receive) {
        e.receive_id = next_receive_id_++;
        e.port->receiver = this;
        e.port->receiver_name = name;
    }
    set_named_sends(e, send_refs);
    return name;
}

// xnu-10002.81.5 ipc/mach_port.c mach_port_names_helper and mach_port_type:
// a dead send right reports a dead name. Live entries also expose requests.
PortEntry::~PortEntry() {
    if (auto loan = reply_loan.lock()) loan->end();
}

std::shared_ptr<HostLoan> PortEntry::take_reply_loan() {
    auto loan = reply_loan.lock();
    reply_loan.reset();
    if (loan) loan->pass(nullptr); // in transit, no longer owed by this thread
    return loan;
}

uint32_t PortEntry::right_types() const {
    if (port && !port->active) return 1u << 20;
    uint32_t type = 0;
    if (send_refs) type |= 1u << 16;
    if (receive) type |= 1u << 17;
    if (send_once) type |= 1u << 18;
    if (is_pset) type |= 1u << 19;
    if (send_possible && send_possible->notify)
        // mach/port.h: DNREQUEST, plus SPREQUEST(_DELAYED) for send-possible.
        type |= send_possible->dead_name_only ? 0x80000000u : 0xc0000000u | (send_possible->armed ? 0 : 0x20000000u);
    return type;
}

PortEntry* Kernel::entry(uint32_t name) {
    auto it = space_.find(name);
    if (it == space_.end()) return nullptr;
    auto& e = it->second;
    // xnu-10002.81.5 ipc_right.c ipc_right_check: convert a dead send-once
    // to one dead-name uref and account for the notification exactly once.
    if (e.port && !e.port->active) {
        if (e.send_once) { e.send_refs += e.send_once; e.send_once = 0; }
        if (e.send_possible && e.send_possible->dead_name_uref) {
            if (e.send_refs < 65535) ++e.send_refs;
            e.send_possible.reset();
        }
    }
    return &e;
}

uint32_t Kernel::thread_port(uint64_t pthread) {
    std::lock_guard lock(mutex_);
    ensure_task();
    return thread_port_for(process_.find_thread(pthread));
}

uint32_t Kernel::thread_port_for(const std::shared_ptr<GuestThread>& t) {
    // xnu-10002.81.5 kern/ipc_tt.c retrieve_thread_self_fast and
    // ipc/ipc_right.c ipc_right_copyout. A movable right may have left
    // this space while another space or an in-flight message still owns it.
    if (!t || t->control_retired) return 0;
    auto& port = t->control_port;
    if (!port) {
        port = std::make_shared<Port>();
        port->kind = PortKind::Thread;
        port->object = t->pthread_self();
        port->thread_object = t;
        return t->control_name = insert_port(port, false, 1);
    }
    auto* e = entry(t->control_name);
    if (e && e->port == port && port->active && e->send_refs) {
        set_named_sends(*e, e->send_refs + 1);
        return t->control_name;
    }
    return t->control_name = copyout_send_right(port, PORT_SEND);
}

void Kernel::retire_thread_port(GuestThread& t) {
    // kern/ipc_tt.c ipc_thread_disable / ipc_thread_terminate. The
    // thread's death affects all holders, even with no local send name.
    if (t.control_retired) return;
    t.control_retired = true;
    HostLoan::retire(*t.host_schedule);
    for (auto& [_, loop] : workloops_) {
        if (loop->owner.get() != &t) continue;
        loop->owner.reset();
        lend_workloop(*loop);
    }
    t.control_name = 0;
    if (auto port = std::move(t.control_port)) {
        ++t.control_epoch;
        port->active = false;
        fire_name_requests(*port, true);
    }
}

uint32_t Kernel::clock_port(uint32_t clock_id) {
    auto it = clock_ports_.find(clock_id);
    if (it != clock_ports_.end()) {
        ++space_[it->second].send_refs;
        return it->second;
    }
    auto p = std::make_shared<Port>();
    p->kind = PortKind::Clock;
    p->object = clock_id;
    const uint32_t name = insert_port(p, false, 1);
    clock_ports_[clock_id] = name;
    return name;
}

uint64_t Kernel::create_voucher(Cpu& cpu) {
    // xnu-10002.81.5 osfmk/ipc/mach_kernelrpc.c host_create_mach_voucher_trap,
    // bsd/libkern/copyio.h and osfmk/ipc/ipc_voucher.c ipc_create_mach_voucher:
    // copy the entire user recipe, validate item sizes, copy out a send name.
    auto* host = entry(uint32_t(cpu.x(0)));
    if (!host || !host->send_refs || host->port->kind != PortKind::Host) return MACH_SEND_INVALID_DEST;
    const int32_t size = int32_t(cpu.x(2));
    if (size < 0) return KERN_INVALID_ARGUMENT;
    if (size > 5120) return uint32_t(-307); // mach/{mach_voucher_types,mig_errors}.h
    std::vector<uint8_t> recipes(size);
    if (size && !cpu.proc.mem.read(cpu.x(1), recipes.data(), size)) return 10; // KERN_MEMORY_ERROR
    uint32_t name = 0;
    std::optional<BankValue> bank;
    for (size_t at = 0; at < recipes.size();) {
        if (recipes.size() - at < 16) return KERN_INVALID_ARGUMENT;
        const uint32_t key = get<uint32_t>(recipes, at), cmd = get<uint32_t>(recipes, at + 4);
        const uint32_t length = get<uint32_t>(recipes, at + 12);
        if (length > recipes.size() - at - 16) return KERN_INVALID_ARGUMENT;
        const auto previous = get<uint32_t>(recipes, at + 8);
        std::shared_ptr<Port> previous_port;
        if (previous) {
            const auto* e = entry(previous);
            if (!e || !e->send_refs || !e->port || e->port->kind != PortKind::Voucher)
                return 20; // KERN_INVALID_CAPABILITY, including a non-voucher send right
            previous_port = e->port;
        }
        // ipc_voucher.c ipc_execute_voucher_recipe_command: COPY validates
        // content before its null-previous no-op. A real empty previous voucher
        // clears the attribute instead. Embedded ipc_voucher.h has three keys;
        // the other two are absent in the vouchers this kernel can create.
        if (cmd == 1 /* MACH_VOUCHER_ATTR_COPY, mach_voucher_types.h */) {
            if (length) return KERN_INVALID_ARGUMENT;
            if (previous_port) {
                if (key != UINT32_MAX && (key == 0 || key > 3)) return KERN_INVALID_ARGUMENT;
                if (key == 3 || key == UINT32_MAX)
                    bank = previous_port->bank ? std::optional<BankValue>(*previous_port->bank) : std::nullopt;
            }
        } else if (key == 3 && cmd == 610) {
            // bank_get_value(BANK_CREATE) ignores content and previous values
            // and supplies the persistent BANK_DEFAULT_TASK_VALUE.
            bank = BankValue{};
        } else {
            cpu.fault("voucher recipe key " + std::to_string(key) + " command " + std::to_string(cmd) +
                      " is not implemented", cpu.pc() - 4, cpu.x(1) + at);
            return KERN_INVALID_ARGUMENT;
        }
        at += 16 + length;
    }
    // Only a zero-length recipe returns IV_NULL. An empty attribute table is a
    // real, deduplicated voucher, distinct from BANK_DEFAULT_TASK_VALUE.
    if (size) name = copyout_send_right(bank_port(std::move(bank)), PORT_SEND);
    return cpu.proc.mem.store<uint32_t>(cpu.x(3), name) ? KERN_SUCCESS : 10;
}

BankTaskRef Kernel::bank_task() {
    // bank.c bank_task_alloc_init; bsd/kern/kern_persona.c persona_get_id
    // and persona_is_adoption_allowed. Only a launchd job may have a persona (Process::persona_id).
    if (!bank_task_) {
        bank_task_ = std::make_shared<BankTask>(BankTask{process_.unique_id, int32_t(process_.pid), 0,
            process_.pid_version, process_.persona_id, process_.audit_token[3], process_.audit_token[4], process_.executable_uuid});
    }
    return bank_task_;
}

std::shared_ptr<Port> Kernel::bank_port(std::optional<BankValue> value) {
    // ipc_voucher.c iv_dedup and bank.c bank_account_alloc_init coalesce
    // equivalent live values. Keep the domain table independent of port names.
    auto& ports = domain_->bank_vouchers;
    std::erase_if(ports, [](const auto& weak) { return weak.expired(); });
    for (const auto& weak : ports)
        if (auto p = weak.lock(); p && bool(p->bank) == value.has_value() &&
            (!value || *p->bank == *value)) return p;
    auto p = std::make_shared<Port>();
    p->kind = PortKind::Voucher;
    if (value) p->bank = std::make_unique<BankValue>(std::move(*value));
    ports.push_back(p);
    return p;
}

std::shared_ptr<Port> Kernel::send_bank_voucher(Cpu& cpu, BankValue value) {
    // ipc_voucher_send_preprocessing; bank_get_value(SEND_PREPROCESS):
    // resolve DEFAULT_TASK at send time, always replace the proximate process.
    auto self = bank_task();
    if (!value.holder) return bank_port(BankValue{self, self, self, self, self});
    value.merchant = value.proximate = self;
    if (value.originator != self) {
        // bank_task_is_propagate_entitled: platform binary by default, unless
        // com.apple.private.personas.no.propagate. CMS platform policy outside
        // the device static cache has not been established.
        const auto& sig = process_.executable_signature;
        const bool platform = process_.static_trust.value_or(false);
        if (!platform && sig && sig->cms_signed) {
            cpu.fault("bank voucher CMS platform classification is not implemented", cpu.pc() - 4, 0);
            return {};
        }
        if (!platform) value.originator = self;
        else {
            auto denied = signed_boolean_entitlement(*sig, "com.apple.private.personas.no.propagate");
            if (!denied) {
                cpu.fault("bank voucher cannot decode no.propagate entitlement", cpu.pc() - 4, 0);
                return {};
            }
            if (*denied) value.originator = self;
        }
    }
    return bank_port(std::move(value));
}

uint32_t Kernel::receive_bank_voucher(BankValue value) {
    // ipc_voucher_receive_postprocessing; bank_get_value(AUTO_REDEEM).
    // Bundled jobs are launched with App policy. Each launched task has
    // its own coalition group. The holder and both attribution identities
    // survive redemption; the receiver becomes the merchant.
    value.merchant = bank_task();
    if (process_.bundle) value.group = value.merchant;
    if (value.is_task()) value = {};
    return copyout_send_right(bank_port(std::move(value)), PORT_SEND);
}

// --- semaphores --------------------------------------------------------------------

uint32_t Kernel::lookup_semaphore(uint32_t name, std::shared_ptr<Port>& result) {
    // xnu-10002.81.5 kern/sync_sema.c port_name_to_semaphore, ipc_port_translate_send.
    PortEntry* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (!e->send_refs || !e->port || !e->port->active) return KERN_INVALID_RIGHT;
    if (e->port->kind != PortKind::Semaphore) return 20; // KERN_INVALID_CAPABILITY
    result = e->port;
    return KERN_SUCCESS;
}

uint64_t Kernel::semaphore_signal(uint32_t name, bool all) {
    std::shared_ptr<Port> s;
    const auto kr = lookup_semaphore(name, s);
    return kr ? kr : post_semaphore(*s, all);
}

uint64_t Kernel::post_semaphore(Port& s, bool all) {
    // xnu-10002.81.5 kern/sync_sema.c semaphore_signal_internal and
    // semaphore_signal{,_all}_trap. Only the single-signal call preposts.
    if (!s.sem_active) return 37; // KERN_TERMINATED
    // clear_wait_internal removes an aborted waiter before a later
    // signal can grant it a token, even if its host thread has not run.
    bool granted = false;
    while (!s.sem_waiters.empty()) {
        auto* waiter = s.sem_waiters.front();
        s.sem_waiters.pop_front();
        if (waiter->thread.safe_abort_pending()) continue;
        waiter->granted.give();
        granted = true;
        if (!all) break;
    }
    if (!granted && !all) ++s.sem_count;
    return KERN_SUCCESS;
}

void Kernel::deactivate_semaphore(Port& s) {
    // xnu-10002.81.5 sync_sema.c semaphore_destroy_internal: detach the
    // owner and wake waits with THREAD_RESTART, preserving other send rights.
    s.sem_owner.reset();
    s.sem_active = false;
    s.sem_count = 0;
    cv_.notify_all(WaitSet::Source::Sync);
}

uint64_t Kernel::semaphore_wait(Cpu& cpu, IpcLock& lock, uint32_t wait_name,
                                std::optional<uint32_t> signal_name, bool timed, uint32_t sec, uint32_t nsec,
                                bool cancellable, bool* blocked) {
    // xnu-10002.81.5 kern/sync_sema.c semaphore_{timedwait,wait}_signal_trap_internal:
    // check the timespec, translate both names, decide the wait, then post the signal.
    if (timed && nsec >= 1000000000) return KERN_INVALID_VALUE; // BAD_MACH_TIMESPEC
    std::shared_ptr<Port> s, signal;
    if (signal_name) {
        if (auto kr = lookup_semaphore(*signal_name, signal)) return kr;
    }
    if (auto kr = lookup_semaphore(wait_name, s)) return kr;
    if (cpu.proc.opts.trace_kernel)
        std::fprintf(stderr, "[semaphore] wait=%#x signal=%#x timed=%d interval=%u.%09u\n",
                     wait_name, signal_name.value_or(0), int(timed), sec, nsec);
    return wait_on_semaphore(cpu, lock, s, signal, timed, sec, nsec, cancellable, blocked);
}

uint64_t Kernel::wait_on_semaphore(Cpu& cpu, IpcLock& lock, const std::shared_ptr<Port>& s,
                                   const std::shared_ptr<Port>& signal, bool timed, uint32_t sec, uint32_t nsec,
                                   bool cancellable, bool* blocked) {
    constexpr uint64_t KERN_OPERATION_TIMED_OUT = 49, KERN_ABORTED = 14;
    // sync_sema.c semaphore_wait_internal: THREAD_ABORTSAFE.
    Port::SemaphoreWaiter waiter{cpu.thread};
    const auto& granted = waiter.granted;
    bool waiting = false;
    uint64_t result = KERN_SUCCESS;
    if (!s->sem_active) result = 37;
    else if (s->sem_count > 0) --s->sem_count;
    else if (timed && !sec && !nsec) result = KERN_OPERATION_TIMED_OUT;
    else {
        waiting = true;
        if (s->sem_lifo) s->sem_waiters.push_front(&waiter);
        else s->sem_waiters.push_back(&waiter);
    }
    if (signal) {
        const auto signal_result = post_semaphore(*signal, false);
        if (signal_result && waiting && !granted) {
            s->sem_waiters.remove(&waiter);
            return signal_result;
        }
    }
    if (!waiting) return result;
    WaitCleanup cleanup{[&] {
        if (!granted) s->sem_waiters.remove(&waiter);
    }};
    if (blocked) *blocked = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(sec) + std::chrono::nanoseconds(nsec);
    auto interrupted = [&] { return !s->sem_active || cpu.proc.exiting || cpu.thread.safe_abort_pending() ||
                                    (cancellable && cpu.thread.cancellation_requested()); };
    cv_.wait_grant(lock, waiter.granted, interrupted, timed ? &deadline : nullptr);
    if (!granted) {
        if (!s->sem_active) return 37;
        if (cpu.proc.exiting || cpu.thread.safe_abort_pending() ||
            (cancellable && cpu.thread.cancellation_requested())) return KERN_ABORTED;
        return KERN_OPERATION_TIMED_OUT;
    }
    return KERN_SUCCESS;
}

// --- VM ------------------------------------------------------------------------

bool Kernel::current_vm_target(uint32_t name) {
    // XNU 10002.81.5 kern/ipc_tt.c port_name_to_current_task_internal_noref
    // releases the port lock before the VM operation. Cache positive
    // translations only. The current thread keeps its task alive, and
    // set_named_sends invalidates before the right leaves the space.
    if (!name || name == UINT32_MAX) return false;
    if (name == vm_self_name_.load()) return true;
    std::unique_lock lock(mutex_, std::defer_lock);
    acquire_ipc(lock);
    ensure_task();
    auto* e = entry(name);
    if (!e || !e->send_refs || !e->port || !e->port->active ||
        e->port->kind != PortKind::Task || e->port->object != process_.pid) return false;
    vm_self_name_.store(name);
    return true;
}

uint64_t Kernel::vm_allocate(Cpu& cpu, uint64_t address_ptr, uint64_t size, uint32_t flags) {
    // xnu-10002.81.5 ipc/mach_kernelrpc.c::_kernelrpc_mach_vm_allocate_trap
    // and vm/vm_user.c::mach_vm_allocate_kernel. ANYWHERE ignores *address;
    // mach_vm_map, in contrast, accepts a caller-supplied search hint.
    auto& mem = cpu.proc.mem;
    auto input = mem.load<uint64_t>(address_ptr);
    if (!input) return 10; // KERN_MEMORY_ERROR (mach_copyin)
    auto address = *input;
    if (auto kr = vm_allocate_address(cpu, address, size, flags)) return kr;
    return mem.store<uint64_t>(address_ptr, address) ? KERN_SUCCESS : 10;
}

uint64_t Kernel::vm_allocate_address(Cpu& cpu, uint64_t& address, uint64_t size, uint32_t flags) {
    constexpr uint32_t user_allocate = 0xff07509f; // mach/vm_statistics.h
    if (flags & ~user_allocate) return KERN_INVALID_ARGUMENT;
    address = !size || (flags & VM_FLAGS_ANYWHERE) ? 0 : GuestMemory::page_floor(address);
    // dyld-1122.1.2 Loader.cpp mapImage reserves the whole image like this:
    // anywhere, no tag. XNU (vm_map.c vm_map_locate_space) promises a free
    // range, not which one. Taking the first free range makes the address
    // depend on what other threads mapped before, so translations stored for
    // an image that is opened late are useless in the next launch. Use the
    // part between the thread blocks and the ordinary allocations: a few places
    // that follow from the size alone, then the first free range there, which
    // few other requests touch. Large images would not find room between
    // scattered ones and go to the upper half in the order they are opened.
    constexpr uint64_t arena = 0x2a4000000, upper = 0x2bc000000, step = 0x10000, scattered = 32 << 20;
    const uint64_t bytes = size <= layout::kMmapBase - arena ? GuestMemory::page_ceil(size) : 0;
    if (flags == VM_FLAGS_ANYWHERE && cpu.proc.native_exec && bytes >= 4 * GuestMemory::kPage) {
        auto& mem = cpu.proc.mem;
        int error = KERN_NO_SPACE;
        if (bytes <= scattered) {
            const uint64_t places = (upper - arena - bytes) / step + 1;
            uint64_t mixed = bytes / GuestMemory::kPage;
            for (unsigned attempt = 0; attempt < 8; ++attempt) {
                mixed = (mixed + 1) * 0x9E3779B97F4A7C15ull; // Fibonacci hashing, the high bits choose
                mixed ^= mixed >> 32;
                const uint64_t at = arena + mixed % places * step;
                // An occupied place fails without side effects.
                if (mem.map(at, bytes, 3, "vm_map", false, 7, 0, false, false, &error)) {
                    address = at;
                    return KERN_SUCCESS;
                }
                if (error != KERN_NO_SPACE) return error;
            }
        }
        if (const auto at = mem.map_anywhere(bytes, bytes <= scattered ? arena : upper, GuestMemory::kPage,
                                             layout::kMmapBase, 3, "vm_map", 7, 0, false, false, &error)) {
            address = *at;
            return KERN_SUCCESS;
        }
        if (error != KERN_NO_SPACE) return error;
    }
    return size ? map_anonymous(cpu, address, size, 0, flags, 3, 7) : KERN_SUCCESS;
}

int Kernel::vm_deallocate_address(uint64_t address, uint64_t size) {
    // XNU 10002.81.5 vm/vm_user.c mach_vm_deallocate rounds both endpoints.
    if (size > UINT64_MAX - address) return KERN_INVALID_ARGUMENT;
    if (!size) return KERN_SUCCESS;
    if (address >= GuestMemory::kAddressLimit || size > GuestMemory::kAddressLimit - address)
        return KERN_INVALID_ADDRESS;
    const uint64_t a = GuestMemory::page_floor(address), end = GuestMemory::page_ceil(address + size);
    int error = 0;
    return process_.mem.unmap(a, end-a, false, &error) ? KERN_SUCCESS : error;
}

int Kernel::vm_protect_address(Cpu& cpu, uint64_t address, uint64_t size, bool set_max, uint32_t requested) {
    // XNU 10002.81.5 vm/vm_user.c mach_vm_protect checks invalid
    // arguments before the zero-length fast path and page rounding.
    if (size > UINT64_MAX - address || (requested & ~0x17u)) return KERN_INVALID_ARGUMENT;
    if (!size) return KERN_SUCCESS;
    const auto start = GuestMemory::page_floor(address);
    const auto end = GuestMemory::page_ceil(address + size);
    if (end < start) return KERN_INVALID_ARGUMENT;
    std::string unsupported;
    auto kr = cpu.proc.mem.mach_protect(start, end - start, guest_prot(requested),
                                        set_max, requested & 0x10, unsupported);
    if (!unsupported.empty()) {
        cpu.fault("mach_vm_protect " + unsupported, cpu.pc() - 4, start);
        return KERN_INVALID_ARGUMENT;
    }
    return kr;
}

uint64_t Kernel::vm_map(Cpu& cpu, uint64_t address_ptr, uint64_t size, uint64_t mask,
                        uint64_t flags, uint64_t prot) {
    // ipc/mach_kernelrpc.c _kernelrpc_mach_vm_map_trap, libkern/copyio.h:
    // failed copyin precedes map validation, failed copyout keeps the map.
    GuestMemory& mem = cpu.proc.mem;
    auto addr = mem.load<uint64_t>(address_ptr);
    if (!addr) return 10; // KERN_MEMORY_ERROR
    if (size == 0) return KERN_INVALID_ARGUMENT;
    if (flags & VM_FLAGS_PERMANENT) {
        auto kr = map_anonymous(cpu, *addr, size, mask, uint32_t(flags), uint32_t(prot), 7);
        if (!kr && !mem.store<uint64_t>(address_ptr, *addr)) return 10; // mach_copyout
        return kr;
    }
    const bool purgeable = (flags & VM_FLAGS_PURGABLE) != 0;
    if (purgeable) {
        // xnu-10002.81.5 vm/vm_map.c::vm_map_enter and mach/vm_param.h:
        // anonymous purgeable objects have at most ANON_MAX_PAGES pages.
        if (size > 0xffffffffull * GuestMemory::kPage) return KERN_INVALID_ARGUMENT;
        if (uint32_t(flags) & ~(VM_FLAGS_ANYWHERE | VM_FLAGS_PURGABLE | VM_FLAGS_OVERWRITE | 0xff000000u)) {
            cpu.fault("VM_FLAGS_PURGABLE with unsupported allocation flags " + std::to_string(uint32_t(flags)),
                      cpu.pc() - 4, *addr);
            return KERN_INVALID_ARGUMENT;
        }
    }
    const uint64_t bytes = GuestMemory::page_ceil(size);
    const uint64_t align = std::max<uint64_t>(GuestMemory::kPage, GuestMemory::page_ceil(mask + 1));
    // mach/vm_statistics.h VM_GET_FLAGS_ALIAS: high byte records the VM tag.
    int error;
    uint64_t at;
    if (flags & VM_FLAGS_ANYWHERE) {
        auto f = mem.map_anywhere(bytes, std::max<uint64_t>(*addr, layout::kMmapBase), align,
                                  cpu.proc.map_limit(),
                                  guest_prot(prot), "vm_map", 7, uint8_t(flags >> 24), purgeable, false, &error);
        // vm_map_enter searches up from the hint or the start of the map (4 GiB).
        // The rest below the shared region is used once the space above is full.
        if (!f && error == KERN_NO_SPACE && *addr < GuestMemory::kCacheBase)
            f = mem.map_anywhere(bytes, std::max<uint64_t>(*addr, layout::kMainImage), align, GuestMemory::kCacheBase,
                                 guest_prot(prot), "vm_map", 7, uint8_t(flags >> 24), purgeable, false, &error);
        if (!f) return error;
        return mem.store<uint64_t>(address_ptr, *f) ? KERN_SUCCESS : 10;
    } else {
        at = *addr;
        if (at >= cpu.proc.map_limit() || bytes > cpu.proc.map_limit() - at) return KERN_NO_SPACE;
        if (at & (GuestMemory::kPage - 1)) return KERN_INVALID_ARGUMENT;
        if (!(flags & VM_FLAGS_OVERWRITE) && mem.region_at(at)) return KERN_NO_SPACE;
    }
    if (!mem.map(at, bytes, guest_prot(prot), "vm_map", (flags & VM_FLAGS_OVERWRITE) != 0, 7,
                 uint8_t(flags >> 24), purgeable, false, &error)) return error;
    return mem.store<uint64_t>(address_ptr, at) ? KERN_SUCCESS : 10;
}

uint64_t Kernel::map_anonymous(Cpu& cpu, uint64_t& address, uint64_t size, uint64_t mask, uint32_t flags,
                               unsigned current, unsigned maximum) {
    // xnu-10002.81.5 vm_user.c::mach_vm_map_external, vm_map.c::
    // vm_map_enter_mem_object_helper: a null object gives zero-filled pages;
    // the offset and copy argument are discarded. Round address and size separately.
    constexpr uint32_t user_flags = 0xff97509f; // VM_FLAGS_USER_MAP, mach/vm_statistics.h
    if ((flags & ~user_flags) || !size || size > UINT64_MAX - (GuestMemory::kPage - 1)) return KERN_INVALID_ARGUMENT;
    current &= ~0x40u; // VM_PROT_IS_MASK; no named entry to intersect with
    maximum &= ~0x40u;
    if ((current | maximum) & ~7u) return KERN_INVALID_ARGUMENT;
    if (flags & 0x70000) return KERN_INVALID_ARGUMENT; // vm_map_enter: arm64 has no superpages
    if ((flags & ~(0xff000000u | VM_FLAGS_ANYWHERE | VM_FLAGS_PURGABLE | VM_FLAGS_PERMANENT | VM_FLAGS_OVERWRITE)) ||
        (current & kProtExec) || (current & ~maximum)) {
        cpu.fault("mach_vm_map anonymous flags " + std::to_string(flags) + " protection " +
                  std::to_string(current) + "/" + std::to_string(maximum) + " is not implemented",
                  cpu.pc() - 4, address);
        return KERN_INVALID_ARGUMENT;
    }
    auto& mem = cpu.proc.mem;
    const uint64_t bytes = GuestMemory::page_ceil(size), limit = cpu.proc.map_limit();
    if ((flags & VM_FLAGS_PURGABLE) && bytes > 0xffffffffull * GuestMemory::kPage) return KERN_INVALID_ARGUMENT;
    uint64_t at = GuestMemory::page_floor(address);
    if (flags & VM_FLAGS_ANYWHERE) {
        if (mask >= limit || bytes > limit || at >= limit) return KERN_NO_SPACE;
        if (mask & (mask + 1)) {
            cpu.fault("mach_vm_map noncontiguous anywhere alignment mask", cpu.pc() - 4, address);
            return KERN_INVALID_ARGUMENT;
        }
        int error;
        auto found = mem.map_anywhere(bytes, std::max(at, layout::kMmapBase), std::max(mask + 1, GuestMemory::kPage),
                                      limit, int(current), "vm_map", int(maximum), uint8_t(flags >> 24),
                                      flags & VM_FLAGS_PURGABLE, flags & VM_FLAGS_PERMANENT, &error);
        if (!found && error == KERN_NO_SPACE && at < GuestMemory::kCacheBase) // as in vm_allocate above
            found = mem.map_anywhere(bytes, std::max(at, layout::kMainImage), std::max(mask + 1, GuestMemory::kPage),
                                     GuestMemory::kCacheBase, int(current), "vm_map", int(maximum), uint8_t(flags >> 24),
                                     flags & VM_FLAGS_PURGABLE, flags & VM_FLAGS_PERMANENT, &error);
        if (!found) return error;
        address = *found;
        return KERN_SUCCESS;
    } else {
        if (at & mask) return KERN_NO_SPACE;
        if (at < (cpu.proc.native_exec ? layout::kMainImage : GuestMemory::kPage) ||
            at >= limit || bytes > limit - at) return KERN_INVALID_ADDRESS;
    }
    const bool replace = !(flags & VM_FLAGS_ANYWHERE) && (flags & VM_FLAGS_OVERWRITE);
    if (replace) {
        // Replacing executable pages requires cross-thread JIT cache eviction.
        for (const auto& r : mem.regions(at, at + bytes)) {
            if (r.prot & kProtExec) {
                cpu.fault("mach_vm_map replacement of executable pages", cpu.pc() - 4, at);
                return KERN_INVALID_ARGUMENT;
            }
        }
    }
    int error;
    if (!mem.map(at, bytes, int(current), "vm_map", replace, int(maximum), uint8_t(flags >> 24),
                 flags & VM_FLAGS_PURGABLE, flags & VM_FLAGS_PERMANENT, &error)) return error;
    address = at;
    return KERN_SUCCESS;
}

// --- port traps -------------------------------------------------------------------

uint64_t Kernel::port_allocate(Cpu& cpu, uint32_t task, uint32_t right, uint64_t name_ptr) {
    if (task != task_port_) return KERN_INVALID_TASK;
    uint32_t name;
    if (right == RIGHT_RECEIVE) {
        name = insert_port(std::make_shared<Port>(), true, 0);
    } else if (right == RIGHT_PORT_SET) {
        name = new_name();
        space_[name].is_pset = true;
        space_[name].receive_id = next_receive_id_++;
    } else {
        return KERN_INVALID_VALUE;
    }
    if (!cpu.proc.mem.store<uint32_t>(name_ptr, name)) {
        space_.erase(name);
        return KERN_INVALID_ADDRESS;
    }
    return KERN_SUCCESS;
}

uint64_t Kernel::port_construct(Cpu& cpu, uint32_t task, uint64_t options_ptr, uint64_t context, uint64_t name_ptr) {
    if (task != task_port_) return KERN_INVALID_TASK;
    // mach_port_options_t: { uint32 flags; mach_port_limits_t mpl; ... }
    auto flags = cpu.proc.mem.load<uint32_t>(options_ptr);
    if (!flags) return KERN_INVALID_ADDRESS;
    // xnu-10002.81.5 ipc/mach_port.c mach_port_construct, mach/port.h.
    constexpr uint32_t MPO_CONTEXT_AS_GUARD = 1, MPO_QLIMIT = 2, MPO_INSERT_SEND_RIGHT = 0x10,
                       MPO_STRICT = 0x20, MPO_IMMOVABLE_RECEIVE = 0x80, MPO_SERVICE_PORT = 0x400,
                       MPO_CONNECTION_PORT = 0x800, MPO_TG_BLOCK_TRACKING = 0x200;
    const auto exclusive = *flags & (MPO_SERVICE_PORT | MPO_CONNECTION_PORT | MPO_TG_BLOCK_TRACKING);
    if (exclusive & (exclusive - 1)) return KERN_INVALID_ARGUMENT;
    if (*flags & MPO_CONNECTION_PORT) {
        // mach_port.c mach_port_construct, ipc/ipc_service_port.c
        // ipc_service_port_derive_sblabel: the union at +8 holds service_port_name.
        auto service = cpu.proc.mem.load<uint32_t>(options_ptr + 8);
        if (!service) return KERN_INVALID_ADDRESS;
        if (!*service) return KERN_INVALID_ARGUMENT;
        if (*service == UINT32_MAX) return KERN_INVALID_NAME;
        const auto* provider = entry(*service);
        if (!provider || (!provider->is_pset && (!provider->port || !provider->port->active)))
            return KERN_INVALID_NAME;
        if (!provider->send_refs) return KERN_INVALID_RIGHT;
        // ipc_object_translate / ipc_service_port_derive_sblabel require
        // a send right to a service port. Host-declared MachServices have
        // no Seatbelt label payload; this is the ispl_sblabel == NULL path.
        // mach_port_construct applies derived movement policy only when
        // port_splabel != NULL. Keep the caller's own guard/limit options.
        if (!provider->port->host_service_port())
            return 20; // mach/kern_return.h KERN_INVALID_CAPABILITY
    }
    auto p = std::make_shared<Port>();
    p->construct_flags = *flags;
    p->make_send_count = (*flags & MPO_INSERT_SEND_RIGHT) ? 1 : 0; // ipc_port_init
    if (*flags & MPO_QLIMIT) {
        auto limit = cpu.proc.mem.load<uint32_t>(options_ptr + 4);
        if (!limit) return KERN_INVALID_ADDRESS;
        if (*limit > Port::max_limit) return KERN_INVALID_VALUE;
        p->queue_limit = *limit;
    }
    p->context = context;
    p->guarded = (*flags & MPO_CONTEXT_AS_GUARD) != 0;
    p->strict_guard = p->guarded && (*flags & MPO_STRICT);
    p->immovable_receive = p->guarded && (*flags & MPO_IMMOVABLE_RECEIVE);
    const uint32_t name = insert_port(p, true, (*flags & MPO_INSERT_SEND_RIGHT) ? 1 : 0);
    if (cpu.proc.opts.trace_kernel)
        std::fprintf(stderr, "[port-construct] pid=%u name=%#x flags=%#x\n", process_.pid, name, *flags);
    if (!cpu.proc.mem.store<uint32_t>(name_ptr, name)) {
        space_.erase(name);
        return KERN_INVALID_ADDRESS;
    }
    return KERN_SUCCESS;
}

// Stack record of a blocking receive. Once selected, neither another
// receive nor removal of the port from the set can take the kmsg back.
struct ReceiveWait {
    GuestThread& thread;
    uint64_t options;
    uint32_t capacity, aux_capacity;
    ReceiveWait* next = nullptr;
    ReceiveWait** previous = nullptr;
    std::shared_ptr<Port> source;
    uint32_t member = 0, seqno = 0, size = 0, aux_size = 0;
    std::optional<MachMessage> message;

    void link(PortEntry& entry, uint32_t name) {
        thread.receive_wait_name = name;
        thread.receive_wait_interrupted = false;
        previous = &entry.receivers;
        while (*previous) previous = &(*previous)->next;
        *previous = this;
    }
    void unlink() {
        *previous = next;
        if (next) next->previous = previous;
        previous = nullptr;
        thread.receive_wait_name = 0;
    }
    // Also detach on timeout, interruption or host wait allocation failure.
    ~ReceiveWait() {
        if (previous) unlink();
        // Normal copyout/disposal moves the message out. If an allocation
        // threw after handoff, this thread never acquired the reply right.
        if (message) {
            if (message->loan) message->loan->end();
            for (const auto& d : message->rights)
                if (d.loan) d.loan->end();
        }
    }
};

// ipc_mqueue_changed wins over a subsequent clear_wait, even if the
// same name has already been rebound by the time the waiter runs.
static void restart_receivers(PortEntry& entry) {
    while (entry.receivers) entry.receivers->unlink();
}

void Kernel::clear_receiver(uint32_t name, PortEntry& e) {
    // xnu-10002.81.5 ipc_port_destroy/clear_receiver: the PORT_DESTROYED
    // backup preserves the queue, detaches the port set and clears sequence
    // and context. 21D61 launchd 0x100048aac clears the checked-in bit.
    auto& port = *e.port;
    for (uint32_t pset : port.port_sets)
        if (auto* set = entry(pset)) set->unlink_member(name);
    port.port_sets.clear();
    port.seqno = 0;
    port.make_send_count = 0; // ipc_port_clear_receiver
    port.context = 0;
    port.guarded = port.strict_guard = port.immovable_receive = false;
    e.receive = false;
    e.receive_id = 0;
    restart_receivers(e);
    e.service_checkin.reset();
    port.receiver = nullptr;
    port.receiver_name = 0;
    cv_.notify_all(WaitSet::Source::Mach);
}

void Kernel::send_name_notification(const std::shared_ptr<Port>& notify, uint32_t id, uint32_t name) {
    // xnu-10002.81.5 mach/notify.defs, mach/notify.h: deleted, send-possible
    // and dead-name carry NDR and a port name. The send-once message has no body.
    if (!notify || !notify->active) return;
    // ipc/ipc_notify.c ipc_notify_send_once_and_unlock drops at ip_full_kernel.
    if (id == 71 && notify->queue.size() + notify->reserved_slots >= Port::kernel_limit) return;
    MachMessage message;
    message.bytes.resize(id == 71 ? 24 : 36);
    put<uint32_t>(message.bytes, 0, PORT_SEND_ONCE << 8);
    put<uint32_t>(message.bytes, 4, uint32_t(message.bytes.size()));
    put<uint32_t>(message.bytes, 20, id);
    if (id != 71) { message.bytes[28] = 1; put<uint32_t>(message.bytes, 32, name); }
    queue_message(*notify, std::move(message));
    cv_.notify_all(WaitSet::Source::Mach);
    if (notify->receiver && !notify->receiver->process_.exiting && !notify->receiver->notify_event_queues(EventSource::Mach))
        process_.record_fault(Fault{"port name notification could not schedule receiver"});
}

void Kernel::delete_name_request(PortEntry& e) {
    // ipc_right.c ipc_right_dealloc/destruct: the name is deleted before the
    // notification fires. A request belongs to this task/name, not all senders.
    if (auto request = std::move(e.send_possible))
        send_name_notification(request->notify, 65, request->name);
}

void Kernel::fire_name_requests(Port& port, bool dying) {
    // ipc_port.c ipc_port_spnotify / ipc_port_dnnotify: claim the send-once
    // right before delivering. A request slot persists until its owner releases it.
    for (auto it = port.send_possible_requests.begin(); it != port.send_possible_requests.end();) {
        auto request = it->lock();
        auto notify = request ? request->notify : nullptr;
        if (request && notify && !dying && !request->armed) { ++it; continue; }
        it = port.send_possible_requests.erase(it);
        if (!notify) continue;
        request->notify.reset();
        // The extra dead-name uref is materialized by the owner on lookup.
        request->dead_name_uref = dying;
        send_name_notification(notify, dying ? 72 : 66, request->name);
    }
}

void Kernel::release_send(Port& port) {
    // xnu-10002.81.5 ipc_port_release_send_and_unlock: send-once rights
    // do not count. sync gates immediate registration only, not last release.
    if (!port.active) return;
    if (!port.send_rights) {
        process_.record_fault(Fault{"Mach send right reference count underflow"});
        return;
    }
    if (--port.send_rights) return;
    if (port.kind == PortKind::IOSurfaceConnection) {
        const auto owner = domain_->live_tasks.find(port.io_owner_pid);
        if (!port.io_connection_closed && owner != domain_->live_tasks.end() &&
            !close_surface_connection(owner->second->mem, port)) {
            process_.record_fault(Fault{"IOSurface final connection release of modified guest mapping"});
        }
        port.active = false;
        return;
    }
    if (port.kind == PortKind::VideoToolboxConnection) {
        // IOUserClient::clientDied on the last send right: the driver's
        // decoders stop. The shared buffers stay mapped until the task exits.
        if (port.video_toolbox) port.video_toolbox->close();
        port.io_notification_wake.reset();
        port.active = false;
        return;
    }
    if (port.kind == PortKind::IOAudio2Connection) {
        // IOUserClient::clientDied: IO stops and the device can be opened again.
        if (port.io_audio && !port.io_connection_closed) port.io_audio->close(process_.mem);
        port.io_connection_closed = true;
        port.io_notification_wake.reset();
        port.active = false;
        return;
    }
    if (port.kind == PortKind::IOSurfaceSendRight) {
        // IOUserClient.cpp noMoreSendersForObject removes the IOMachPort
        // and releases its unique wrapper, including its automatic use hold.
        port.surface_send_right.reset();
        port.active = false;
        return;
    }
    if (port.kind == PortKind::IOSurfaceMemoryPool) {
        if (port.surface_pool) domain_->surface_pools.erase(port.surface_pool->id);
        port.surface_pool.reset();
        port.active = false;
        return;
    }
    if (port.kind == PortKind::IOSurfaceSharedEvent) { // likewise
        port.shared_event.reset();
        port.active = false;
        return;
    }
    if (port.kind == PortKind::Semaphore) {
        // sync_sema.c semaphore_no_senders drops the send-right group's
        // object ref. The space/message drops its shared_ptr immediately
        // after this call. In-flight waits retain their own shared_ptr and
        // must not be deactivated merely because no send rights remain.
        return;
    }
    if (port.kind == PortKind::TaskIdentityToken) {
        // kern/task_ident.c task_id_token_no_senders -> tidt_release:
        // the final named or in-transit send right destroys the token.
        port.task_identity.reset();
        port.active = false;
        return;
    }
    if (port.kind == PortKind::WorkInterval) {
        // kern/work_interval.c work_interval_port_no_senders: the port goes
        // and drops its reference; joined threads keep the interval.
        port.work_interval.reset();
        port.active = false;
        return;
    }
    if (port.kind == PortKind::FilePort) {
        // osfmk/kern/ipc_misc.c fileport_no_senders: fg_drop of the fileglob.
        KernelFiles::fileport_release(std::move(port.fileport_file), port.fileport_space);
        port.fileport_space.reset();
        port.active = false;
        return;
    }
    if (port.kind == PortKind::MemoryEntry) {
        // xnu-10002.81.5 vm_user.c mach_memory_entry_no_senders: the last
        // space or in-transit send right releases the named entry. Existing
        // VM mappings retain their own object references.
        port.memory_backing.reset();
        port.active = false;
        return;
    }
    if (!port.no_senders_notify) return;
    auto notify = port.no_senders_notify->lock();
    port.no_senders_notify.reset();
    send_name_notification(notify, 70, port.make_send_count);
}

void Kernel::set_named_sends(PortEntry& e, uint32_t count) {
    // ipc_right.c ipc_right_copyout / ipc_right_dealloc: any number of
    // urefs in one space entry represents one port send right.
    const auto old = e.send_refs;
    // MACH_PORT_UREFS_MAX: a count that reached it stays there until all of it goes at once.
    count = old == 65535 && count ? old : std::min(count, 65535u);
    if (old && !count && e.port && e.port->kind == PortKind::Task) vm_self_name_.store(0);
    if (old && !count && e.port && e.port->active && e.port->kind == PortKind::Thread) {
        if (auto t = e.port->thread_object.lock(); t && &t->proc == &process_) ++t->control_epoch;
    }
    e.send_refs = count;
    if (!e.port || !e.port->active || !e.port->counts_send_rights()) return;
    if (!old && count) ++e.port->send_rights;
    if (old && !count) release_send(*e.port);
}

uint32_t Kernel::request_no_senders(Cpu& cpu, uint32_t name, uint32_t sync,
                                    const std::shared_ptr<Port>& notify, uint32_t& previous) {
    // xnu-10002.81.5 mach_port_request_notification / ipc_port_nsrequest.
    if (!name || name == UINT32_MAX) return KERN_INVALID_RIGHT;
    auto* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (!e->receive || !e->port) return KERN_INVALID_RIGHT;
    auto& port = *e->port;
    if (port.construct_flags & 0x1000) // MPO_REPLY_PORT
        return port_violation(cpu, name, 0, GuardReason::InvalidRight, KERN_INVALID_RIGHT);
    if (port.kind != PortKind::Receive && port.kind != PortKind::Reply) {
        cpu.fault("MACH_NOTIFY_NO_SENDERS on a kernel object port is not implemented", cpu.pc() - 4, name);
        return KERN_INVALID_RIGHT;
    }
    if (port.no_senders_notify) {
        auto old = port.no_senders_notify->lock();
        previous = old ? copyout_send_right(old, PORT_SEND_ONCE) : UINT32_MAX;
    } else previous = 0;
    port.no_senders_notify.reset();
    if (notify && !port.send_rights && sync <= port.make_send_count)
        send_name_notification(notify, 70, port.make_send_count);
    else if (notify) port.no_senders_notify = notify;
    return KERN_SUCCESS;
}

uint32_t Kernel::request_send_possible(uint32_t name, bool immediate, const std::shared_ptr<Port>& notify,
                                       uint32_t& previous, bool dead_name) {
    // ipc/mach_port.c MACH_NOTIFY_SEND_POSSIBLE and MACH_NOTIFY_DEAD_NAME ->
    // ipc_right.c ipc_right_request_alloc. A dead-name request has no
    // options: it never fires immediately, and on a name that is already
    // dead it is KERN_INVALID_ARGUMENT (only a send-possible request is
    // answered with a dead-name notification there).
    previous = 0;
    if (!name || name == UINT32_MAX) return KERN_INVALID_ARGUMENT;
    auto* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (!e->port) return notify ? KERN_INVALID_RIGHT : KERN_SUCCESS;
    auto& target = *e->port;
    if (!target.active && dead_name) return notify ? KERN_INVALID_ARGUMENT : KERN_SUCCESS;
    if (!target.active) {
        if (notify) {
            if (e->send_refs < 65535) ++e->send_refs;
            send_name_notification(notify, 72, name);
        }
        return KERN_SUCCESS;
    }
    if (auto old = std::move(e->send_possible)) {
        if (old->notify) previous = copyout_send_right(old->notify, PORT_SEND_ONCE);
    }
    if (!notify) return KERN_SUCCESS;
    const bool kernel_object = target.kind != PortKind::Receive && target.kind != PortKind::Reply;
    if (!dead_name && immediate &&
        (e->send_once || kernel_object || target.queue.size()+target.reserved_slots < target.queue_limit)) {
        send_name_notification(notify, 66, name);
    } else {
        target.send_possible_requests.remove_if([](const auto& slot) { return slot.expired(); });
        e->send_possible = std::make_shared<SendPossibleRequest>(SendPossibleRequest{name, notify, !dead_name && immediate});
        e->send_possible->dead_name_only = dead_name;
        target.send_possible_requests.push_back(e->send_possible);
    }
    return KERN_SUCCESS;
}

uint64_t Kernel::request_notification(Cpu& cpu) {
    // xnu-10002.81.5 ipc/mach_kernelrpc.c _kernelrpc_mach_port_request_notification_trap.
    const uint32_t name = uint32_t(cpu.x(1)), id = uint32_t(cpu.x(2)), notify = uint32_t(cpu.x(4));
    const uint32_t disposition = uint32_t(cpu.x(5));
    if (cpu.x(0) != task_port_ || received_type(disposition) != PORT_SEND_ONCE ||
        !notify || notify == UINT32_MAX) return MACH_SEND_INVALID_DEST;
    if (id != 69 && id != 66 && id != 70 && id != 72) {
        cpu.fault("mach_port_request_notification id " + std::to_string(id) + " is not implemented", cpu.pc() - 4, name);
        return KERN_INVALID_VALUE;
    }
    auto* n = entry(notify);
    if (!n) return KERN_INVALID_NAME;
    if (!n->port || !n->port->active || (disposition == MAKE_SEND_ONCE ? !n->receive : !n->send_once))
        return KERN_INVALID_RIGHT;
    auto backup = n->port;
    if (disposition == MOVE_SEND_ONCE) {
        if (!--n->send_once && !n->send_refs && !n->receive) {
            delete_name_request(*n);
            space_.erase(notify);
        }
    }
    // mach_port.c mach_port_request_notification, MACH_NOTIFY_PORT_DESTROYED:
    // registering twice is a guard violation. An unused send-once right is
    // destroyed on failure (ipc_notify.c ipc_notify_send_once_and_unlock).
    auto fail = [&](uint64_t error) {
        MachMessage unused;
        unused.bytes.resize(24);
        put<uint32_t>(unused.bytes, 0, PORT_SEND_ONCE << 8);
        put<uint32_t>(unused.bytes, 4, 24);
        put<uint32_t>(unused.bytes, 20, 71); // mach/notify.h MACH_NOTIFY_SEND_ONCE
        enqueue(cpu, backup, std::move(unused));
        return error;
    };
    if (id == 66 || id == 70 || id == 72) {
        uint32_t previous = 0;
        auto result = id == 70 ? request_no_senders(cpu, name, uint32_t(cpu.x(3)), backup, previous)
                    : id == 72 ? request_send_possible(name, false, backup, previous, true)
                               : request_send_possible(name, cpu.x(3) != 0, backup, previous);
        if (result) return fail(result);
        return cpu.proc.mem.store<uint32_t>(cpu.x(6), previous) ? KERN_SUCCESS : 10;
    }
    if (uint32_t(cpu.x(3))) return fail(KERN_INVALID_VALUE);
    if (!name || name == UINT32_MAX) return fail(KERN_INVALID_RIGHT);
    auto* e = entry(name);
    if (!e) return fail(KERN_INVALID_NAME);
    if (!e->receive || !e->port) return fail(KERN_INVALID_RIGHT);
    auto& port = *e->port;
    if (port.special_reply)
        return fail(port_violation(cpu, name, 0, GuardReason::InvalidRight, KERN_INVALID_RIGHT));
    if (port.destroyed_notify || e->service_checkin)
        return fail(port_violation(cpu, name, 0, GuardReason::KernFailure, 5)); // KERN_FAILURE
    port.destroyed_notify = backup;
    if (cpu.proc.opts.trace_kernel)
        std::fprintf(stderr, "[port-notify] pid=%u destroyed name=%#x notify=%#x\n", process_.pid, name, notify);
    return cpu.proc.mem.store<uint32_t>(cpu.x(6), 0) ? KERN_SUCCESS : 10; // mach_copyout: KERN_MEMORY_ERROR
}

void Kernel::discard_port(Port& port) {
    port.active = false;
    for (auto& requests : domain_->calendar_requests)
        requests.remove_if([&port](const auto& receiver) { return receiver.get() == &port; });
    // ipc_port_destroy consumes the unused notification right on port death.
    if (port.no_senders_notify) send_name_notification(port.no_senders_notify->lock(), 71, 0);
    port.no_senders_notify.reset();
    fire_name_requests(port, true);
    port.receiver = nullptr;
    port.receiver_name = 0;
    port.in_transit_to.reset();
    while (!port.queue.empty()) remove_message(port);
    cv_.notify_all(WaitSet::Source::Mach);
}

bool Kernel::release_receive(uint32_t name, PortEntry& e) {
    auto right = e.port;
    const bool managed = bool(e.service_checkin);
    if (!e.send_refs) delete_name_request(e);
    // ipc_port_clear_receiver removes set membership, seqno, context and guard.
    clear_receiver(name, e);
    return managed || destroy_receive(right);
}

bool Kernel::destroy_receive(const std::shared_ptr<Port>& right) {
    // ipc_port_destroy accepts receivers in limbo when ipc_kmsg_clean_body
    // destroys an undelivered descriptor. Its PD request is still effective.
    right->in_transit_to.reset();
    auto notify = right->destroyed_notify ? right->destroyed_notify->lock() : nullptr;
    right->destroyed_notify.reset();
    if (notify && notify->active) {
        // ipc_port_check_circularity; ipc_kmsg_send drops circular messages.
        for (auto dest = notify; dest; dest = dest->in_transit_to.lock()) {
            if (dest == right) {
                discard_port(*right);
                return true;
            }
        }
        // mach/notify.h mach_port_destroyed_notification_t, notify.defs 0105.
        MachMessage message;
        message.bytes.resize(40);
        put<uint32_t>(message.bytes, 0, MACH_MSGH_BITS_COMPLEX | (PORT_SEND_ONCE << 8));
        put<uint32_t>(message.bytes, 4, 40);
        put<uint32_t>(message.bytes, 20, 69);
        put<uint32_t>(message.bytes, 24, 1);
        message.bytes[38] = PORT_RECEIVE;
        right->in_transit_to = notify;
        message.service_right = right;
        queue_message(*notify, std::move(message));
        cv_.notify_all();
        return !notify->receiver || notify->receiver->process_.exiting || notify->receiver->notify_event_queues(EventSource::Mach);
    }
    discard_port(*right);
    return true;
}

uint64_t Kernel::port_guard(Cpu& cpu, uint32_t task, uint32_t name, uint64_t guard, bool strict, bool remove) {
    // xnu-10002.81.5 ipc/mach_kernelrpc.c current-task fast traps, ipc/mach_port.c
    // mach_port_{guard,unguard} and their _locked helpers. Guard value zero is legal.
    if (task != task_port_) return MACH_SEND_INVALID_DEST;
    if (!name || name == UINT32_MAX) return KERN_INVALID_NAME;
    const auto* e = entry(name);
    if (!e) return port_violation(cpu, name, 0, GuardReason::InvalidName, KERN_INVALID_NAME);
    if (!e->receive) return port_violation(cpu, name, 0, GuardReason::InvalidRight, KERN_INVALID_RIGHT);
    Port& p = *e->port;
    if (remove) {
        if (!p.guarded) return port_violation(cpu, name, 0, GuardReason::Unguarded, KERN_INVALID_ARGUMENT);
        if (p.context != guard)
            return port_violation(cpu, name, p.context, GuardReason::IncorrectGuard, KERN_INVALID_ARGUMENT);
        p.context = 0;
        p.guarded = p.strict_guard = false;
    } else {
        if (p.context) return port_violation(cpu, name, 0, GuardReason::InvalidArgument, KERN_INVALID_ARGUMENT);
        p.context = guard;
        p.guarded = true;
        p.strict_guard = strict;
    }
    return KERN_SUCCESS;
}

uint32_t Kernel::port_context(Cpu& cpu, uint32_t name, bool set, uint64_t& value) {
    // xnu-10002.81.5 ipc/mach_port.c mach_port_get_context and mach_port_set_context.
    if (!name || name == UINT32_MAX) return KERN_INVALID_RIGHT;
    const auto* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (!e->receive) return KERN_INVALID_RIGHT;
    Port& p = *e->port;
    if (set && p.strict_guard)
        return port_violation(cpu, name, p.context, GuardReason::SetContext, KERN_INVALID_ARGUMENT);
    if (set) p.context = value;
    else value = p.strict_guard ? 0 : p.context;
    return KERN_SUCCESS;
}

uint64_t Kernel::port_destruct(Cpu& cpu, uint32_t task, uint32_t name, int32_t srdelta, uint64_t guard) {
    if (task != task_port_) return MACH_SEND_INVALID_DEST;
    if (!name || name == UINT32_MAX) return KERN_INVALID_NAME;
    PortEntry* e = entry(name);
    if (!e) return port_violation(cpu, name, 0, GuardReason::InvalidName, KERN_INVALID_NAME);
    if (!e->receive) return KERN_INVALID_RIGHT;
    // xnu-10002.81.5 ipc_right_destruct: apply a nonpositive send uref
    // delta before destroying the receive right.
    if (srdelta && !e->send_refs) return port_violation(cpu, name, 0, GuardReason::InvalidRight, KERN_INVALID_RIGHT);
    if (srdelta > 0) return port_violation(cpu, name, 0, GuardReason::InvalidValue, KERN_INVALID_VALUE);
    if (e->port->guarded && e->port->context != guard)
        return port_violation(cpu, name, e->port->context, GuardReason::Destroy, KERN_INVALID_ARGUMENT);
    if (-int64_t(srdelta) > e->send_refs) return port_violation(cpu, name, 0, GuardReason::InvalidValue, KERN_INVALID_VALUE);
    // ipc_right.c ipc_right_destruct retains remaining send urefs as dead names.
    set_named_sends(*e, e->send_refs - uint32_t(-int64_t(srdelta)));
    if (!release_receive(name, *e))
        cpu.fault("port-destroyed notification could not schedule receiver", cpu.pc() - 4, name);
    if (!e->send_refs) space_.erase(name);
    return KERN_SUCCESS;
}

void Kernel::clear_port_set(uint32_t name, PortEntry& set) {
    // ipc_right.c::ipc_right_dealloc/delta -> ipc_pset_destroy unlinks the
    // waitq set without consuming messages or other sets' memberships.
    for (uint32_t member : set.members)
        if (auto* receiver = entry(member)) receiver->port->port_sets.erase(name);
    set.members.clear();
    set.ready_members.clear();
    set.is_pset = false;
    set.receive_id = 0;
    restart_receivers(set);
    cv_.notify_all(WaitSet::Source::Mach);
}

uint64_t Kernel::port_destroy(Cpu& cpu, uint32_t name) {
    // xnu-10002.81.5 ipc/mach_port.c::mach_port_destroy and
    // ipc/ipc_right.c::ipc_right_destroy: delete the entire name, rather than
    // a single uref or just its receive right. NULL and DEAD are no-ops.
    if (!name || name == UINT32_MAX) return KERN_SUCCESS;
    auto* e = entry(name);
    if (!e) return port_violation(cpu, name, 0, GuardReason::InvalidName, KERN_INVALID_NAME);
    const auto right = e->port;
    if (right && right->active && !e->is_pset) {
        // Kernel-object names can carry pinned rights or object-specific
        // teardown. Until those lifetimes are modeled, leave every right and
        // cached self name intact and identify the missing destroy operation.
        const char* unsupported = nullptr;
        switch (right->kind) {
        case PortKind::Receive: case PortKind::Reply: case PortKind::MemoryEntry:
        case PortKind::TaskIdentityToken: case PortKind::Semaphore: case PortKind::IOSurfaceSendRight:
        case PortKind::WorkInterval: case PortKind::FilePort: case PortKind::IOSurfaceSharedEvent:
        case PortKind::IOSurfaceMemoryPool: break;
        case PortKind::Task: unsupported = "task control port"; break;
        case PortKind::Host: unsupported = "host port"; break;
        // Only movable thread sends are currently issued. ipc_right_destroy
        // does not terminate the thread or destroy its control object.
        case PortKind::Thread: break;
        case PortKind::Clock: unsupported = "clock port"; break;
        case PortKind::Bootstrap: unsupported = "bootstrap port"; break;
        case PortKind::Voucher: unsupported = "voucher port"; break;
        case PortKind::Timer: unsupported = "timer port"; break;
        case PortKind::MainDevice: unsupported = "main device port"; break;
        case PortKind::IOIterator: unsupported = "IOKit iterator port"; break;
        case PortKind::IOSurfaceRoot: unsupported = "IOSurface root port"; break;
        case PortKind::IOSurfaceConnection: unsupported = "IOSurface connection port"; break;
        case PortKind::IOAccelerator: unsupported = "IOAcceleratorES service port"; break;
        case PortKind::CaptureDriver: unsupported = "camera service port"; break;
        case PortKind::VideoToolboxDriver: unsupported = "VideoToolbox paravirtualization service port"; break;
        case PortKind::VideoToolboxConnection: unsupported = "VideoToolbox paravirtualization connection port"; break;
        case PortKind::IOAudio2Device: unsupported = "IOAudio2Device service port"; break;
        case PortKind::IOAudio2Connection: unsupported = "IOAudio2Device user client port"; break;
        case PortKind::MobileFramebuffer: unsupported = "AppleCLCD2 service port"; break;
        case PortKind::MobileFramebufferConnection: unsupported = "IOMobileFramebufferUserClient port"; break;
        case PortKind::IOMedia: unsupported = "IOMedia service port"; break;
        case PortKind::KeyStore: unsupported = "AppleKeyStore service port"; break;
        case PortKind::KeyStoreConnection: unsupported = "AppleKeyStoreUserClient port"; break;
        case PortKind::BackBoardDisplay: unsupported = "BackBoard display port"; break;
        case PortKind::PowerSources: unsupported = "power sources port"; break;
        case PortKind::TaskName: unsupported = "task name port"; break;
        case PortKind::RegistryEntry: unsupported = "IODeviceTree entry port"; break;
        }
        if (unsupported) {
            cpu.fault(std::string("mach_port_destroy ") + unsupported + " is not implemented", cpu.pc() - 4, name);
            return KERN_INVALID_RIGHT;
        }
    }
    if (e->receive && right && right->guarded && right->context)
        return port_violation(cpu, name, right->context, GuardReason::Destroy, KERN_INVALID_RIGHT);

    // Cancel this name's request before destroying the receive right. It gets
    // PORT_DELETED, not DEAD_NAME; requests belonging to other names survive.
    auto request = std::move(e->send_possible);
    auto deleted = request ? std::move(request->notify) : nullptr;
    const bool send_once = right && right->active && e->send_once;
    e->send_once = 0;
    set_named_sends(*e, 0);
    if (e->is_pset) clear_port_set(name, *e);
    if (e->receive && !release_receive(name, *e))
        cpu.fault("mach_port_destroy notification could not schedule receiver", cpu.pc() - 4, name);
    space_.erase(name);
    std::erase_if(clock_ports_, [name](const auto& item) { return item.second == name; });
    if (send_once) send_name_notification(right, 71, 0);
    if (deleted) send_name_notification(deleted, 65, name);
    return KERN_SUCCESS;
}

uint64_t Kernel::port_deallocate(uint32_t task, uint32_t name) {
    if (task != task_port_) return KERN_INVALID_TASK;
    if (name == 0 || name == ~0u) return KERN_SUCCESS;
    PortEntry* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (e->send_refs) set_named_sends(*e, e->send_refs - 1);
    else if (e->send_once) {
        --e->send_once;
        // ipc_right.c ipc_right_dealloc consumes the unused send-once right.
        send_name_notification(e->port, 71, 0);
    }
    else if (e->is_pset) {
        clear_port_set(name, *e);
        // xnu-10002.81.5 ipc_right_dealloc -> ipc_pset_destroy ->
        // ipc_mqueue_changed. Waking scanners alone misses workq/workloop.
        if (!notify_event_queues(EventSource::Mach) && !process_.exiting)
            process_.record_fault(Fault{"port set deallocation could not schedule receiver"});
    }
    else if (!e->receive) return KERN_INVALID_RIGHT;
    // The task's own task/host ports stay in the space like xnu's cached names.
    if (!e->receive && !e->is_pset && !e->send_refs && !e->send_once && name != task_port_ && name != host_port_) {
        delete_name_request(*e);
        space_.erase(name);
    }
    return KERN_SUCCESS;
}

uint64_t Kernel::port_mod_refs(Cpu& cpu, uint32_t task, uint32_t name, uint32_t right, int32_t delta) {
    if (task != task_port_) return KERN_INVALID_TASK;
    PortEntry* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    auto adjust = [&](uint32_t& v, uint32_t max) -> uint64_t {
        if (delta < 0 && uint32_t(-delta) > v) return KERN_INVALID_VALUE;
        if (delta > 0 && v + uint32_t(delta) > max) return KERN_UREFS_OVERFLOW;
        v = uint32_t(int64_t(v) + delta);
        return KERN_SUCCESS;
    };
    uint64_t r = KERN_SUCCESS;
    switch (right) {
    case RIGHT_SEND: {
        if (!e->port || !e->port->active || !e->send_refs) return KERN_INVALID_RIGHT;
        auto count = e->send_refs;
        r = adjust(count, 0xFFFFFFFE);
        if (r == KERN_SUCCESS) set_named_sends(*e, count);
        break;
    }
    case RIGHT_DEAD_NAME:
        if (!e->port || e->port->active) return KERN_INVALID_RIGHT;
        r = adjust(e->send_refs, 65535);
        break;
    case RIGHT_SEND_ONCE: r = adjust(e->send_once, 1); break;
    case RIGHT_RECEIVE:
        if (!e->receive) return KERN_INVALID_RIGHT;
        // xnu-10002.81.5 ipc/ipc_right.c ipc_right_delta, guard_failure.
        if (delta == -1 && e->port->guarded)
            return port_violation(cpu, name, e->port->context, GuardReason::ModRefs, KERN_INVALID_RIGHT);
        if (delta == -1) {
            if (!release_receive(name, *e))
                cpu.fault("port-destroyed notification could not schedule receiver", cpu.pc() - 4, name);
        }
        else if (delta != 0) return KERN_INVALID_VALUE;
        break;
    case RIGHT_PORT_SET:
        if (!e->is_pset) return KERN_INVALID_RIGHT;
        if (delta == -1) clear_port_set(name, *e);
        else if (delta != 0) return KERN_INVALID_VALUE;
        break;
    default: return KERN_INVALID_VALUE;
    }
    if (r == KERN_SUCCESS && !e->receive && !e->is_pset && !e->send_refs && !e->send_once) {
        delete_name_request(*e);
        space_.erase(name);
    }
    return r;
}

bool Kernel::check_receive_move(Cpu& cpu, uint32_t name, bool ordinary_descriptor) {
    // xnu-10002.81.5 ipc/ipc_right.c ipc_right_copyin, MOVE_RECEIVE.
    const auto* e = entry(name);
    if (!e || !e->receive) return false;
    // mach/port.h MPO_SERVICE_PORT, MPO_CONNECTION_PORT, MPO_REPLY_PORT.
    // Labelled services and connections have additional movement policy.
    if (e->service_checkin || (e->port->construct_flags & 0x400)) {
        cpu.fault("Mach labeled service or connection receive-right transfer is not implemented", cpu.pc() - 4, name);
        return false;
    }
    if (e->port->immovable_receive || e->port->special_reply || (e->port->construct_flags & 0x1000)) {
        port_violation(cpu, name, 0, GuardReason::Immovable, KERN_INVALID_RIGHT);
        return false;
    }
    // ipc_kmsg_copyin_port_descriptor passes NULL guard_flags even when
    // the source port is guarded. ipc_right_copyin skips the guard comparison.
    if (e->port->guarded && !ordinary_descriptor) {
        cpu.fault("transfer of a guarded receive right is not implemented", cpu.pc() - 4, 0);
        return false;
    }
    return true;
}

uint64_t Kernel::port_insert_right(Cpu& cpu, uint32_t task, uint32_t name, uint32_t poly, uint32_t disposition) {
    if (task != task_port_) return KERN_INVALID_TASK;
    // One task: the right is inserted under the same name it already has.
    PortEntry* e = entry(poly);
    if (!e || name != poly) return KERN_INVALID_NAME;
    switch (disposition) {
    case MAKE_SEND:
        if (!e->receive) return KERN_INVALID_RIGHT;
        ++e->port->make_send_count;
        set_named_sends(*e, e->send_refs + 1);
        return KERN_SUCCESS;
    case COPY_SEND:
        if (!e->send_refs) return KERN_INVALID_RIGHT;
        ++e->send_refs;
        return KERN_SUCCESS;
    case MAKE_SEND_ONCE:
        if (!e->receive) return KERN_INVALID_RIGHT;
        ++e->send_once;
        return KERN_SUCCESS;
    case MOVE_RECEIVE:
        return check_receive_move(cpu, poly) ? KERN_SUCCESS : KERN_INVALID_RIGHT;
    case MOVE_SEND: case MOVE_SEND_ONCE:
        return KERN_SUCCESS;  // moved into the same name
    default: return KERN_INVALID_VALUE;
    }
}

// op: 0 insert, 1 extract, 2 move (pset 0 = remove from any set)
uint64_t Kernel::port_member(uint32_t task, uint32_t name, uint32_t pset, int op, bool& had_messages) {
    // xnu-10002.81.5 ipc/mach_port.c::mach_port_{insert,extract,move}_member,
    // ipc_mqueue_add_locked and kern/waitq.c::waitq_link_locked. A receive
    // right can be in multiple sets; a move preserves only the target.
    constexpr uint64_t already_in_set = 11, not_in_set = 12; // mach/kern_return.h
    if (task != task_port_) return KERN_INVALID_TASK;
    if (!name || name == UINT32_MAX || pset == UINT32_MAX || (!pset && op != 2))
        return KERN_INVALID_RIGHT;
    PortEntry* m = entry(name);
    PortEntry* s = pset ? entry(pset) : nullptr;
    if (!m || (pset && !s)) return KERN_INVALID_NAME;
    if (!m->receive || !m->port || (s && !s->is_pset)) return KERN_INVALID_RIGHT;
    had_messages = !m->port->queue.empty();
    auto& sets = m->port->port_sets;
    if (op == 1) {
        if (!sets.erase(pset)) return not_in_set;
        s->unlink_member(name);
    } else {
        if (op == 2) {
            if (!s && sets.empty()) return not_in_set;
            for (auto it = sets.begin(); it != sets.end();) {
                if (*it == pset) { ++it; continue; }
                entry(*it)->unlink_member(name);
                it = sets.erase(it);
            }
        }
        if (s) {
            if (sets.insert(pset).second) {
                s->members.insert(name);
                // ipc_mqueue_add_locked considers only the newly linked set.
                if (had_messages && s->receivers) hand_off(*m, *s);
                if (!m->port->queue.empty()) s->ready_members.push_back(name);
            } else if (op != 2) return already_in_set;
        }
    }
    return KERN_SUCCESS;
}

// --- messages ------------------------------------------------------------------------

// xnu-10002.81.5 ipc_mqueue_post / ipc_mqueue_add_locked. Select under
// the domain lock, leaving copyout (including guest faults) to the waiter.
void Kernel::hand_off(PortEntry& receiver, PortEntry& target) {
    auto& port = *receiver.port;
    while (target.receivers && !port.queue.empty() && !process_.exiting) {
        auto& wait = *target.receivers;
        wait.unlink(); // subsequent clear_wait cannot win
        if (wait.thread.safe_abort_pending()) continue;
        wait.source = receiver.port;
        wait.member = port.receiver_name;
        const auto& msg = port.queue.front();
        wait.size = uint32_t(msg.bytes.size());
        wait.aux_size = uint32_t(msg.aux.size());
        // MACH_RCV_LARGE reports sizes but leaves the message available
        // for the next receiver, even before the first one runs.
        if ((wait.options & MACH_RCV_LARGE) &&
            (msg.bytes.size() + trailer_size(wait.options) > wait.capacity ||
             ((wait.options & MACH64_MSG_VECTOR) && wait.aux_size > wait.aux_capacity))) continue;
        wait.seqno = port.seqno++;
        if (msg.preallocated) port.timer_message_in_transit = true;
        if (msg.loan) msg.loan->pass(wait.thread.host_schedule);
        for (const auto& d : msg.rights)
            if (d.loan) d.loan->pass(wait.thread.host_schedule);
        if (wait.thread.request_loan) {
            wait.thread.request_loan->trace.answered = std::chrono::steady_clock::now();
            wait.thread.request_loan->end();
        }
        wait.message = dequeue_message(port);
    }
}

void Kernel::queue_message(Port& port, MachMessage message) {
    port.queue.push_back(std::move(message));
    if (port.queue.size() != 1 || !port.receiver) return;
    // waitq.c do_waitq_select_n_locked tries the port before its sets.
    auto& owner = *port.receiver;
    auto& receiver = *owner.entry(port.receiver_name);
    if (receiver.receivers) owner.hand_off(receiver, receiver);
    if (port.queue.empty()) return;
    for (auto set : port.port_sets) {
        auto& target = *owner.entry(set);
        if (target.receivers) owner.hand_off(receiver, target);
        if (port.queue.empty()) return;
        target.ready_members.push_back(port.receiver_name);
    }
}

void Kernel::enqueue(Cpu& cpu, const std::shared_ptr<Port>& port, MachMessage msg) {
    queue_message(*port, std::move(msg));
    // xnu-10002.81.5 ipc_mqueue.c ipc_mqueue_post: signal the destination's
    // receive waitq and its attached knotes, including another task's workloop.
    if (port->receiver) port->receiver->notify_event_queues(cpu, EventSource::Mach);
    else {
        cv_.notify_all(WaitSet::Source::Mach); // service may still be awaiting check-in
        if (port->service_job_pid && !port->non_launching) demand_job(port->service_job_pid);
    }
}

uint32_t Kernel::get_queue_limit(uint32_t name, uint32_t& count, uint32_t& limit) {
    // ipc/mach_port.c mach_port_get_attributes, MACH_PORT_LIMITS_INFO.
    if (!count) return 5; // KERN_FAILURE
    if (!name || name == UINT32_MAX) { count = 0; return KERN_SUCCESS; }
    const auto* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (!e->receive || !e->port || !e->port->active) return KERN_INVALID_RIGHT;
    count = 1;
    limit = e->port->queue_limit;
    return KERN_SUCCESS;
}

uint32_t Kernel::get_port_status(uint32_t name, uint32_t flavor, uint32_t& count, std::array<uint32_t, 11>& status) {
    // ipc/mach_port.c mach_port_get_attributes, mach_port_get_status_helper;
    // mach/port.h mach_port_status_t, mach_port_info_ext_t (that and the boosts).
    const uint32_t words = flavor == 2 ? 10 : 17;
    if (count < words) return 5; // KERN_FAILURE
    if (!name || name == UINT32_MAX) return KERN_INVALID_RIGHT;
    const auto* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (!e->receive || !e->port || !e->port->active) return KERN_INVALID_RIGHT;
    const auto& port = *e->port;
    uint32_t once = 0;
    for (const auto& [other, right] : space_) if (right.port == e->port) once += right.send_once;
    status = {uint32_t(!port.port_sets.empty()), port.seqno, port.make_send_count, port.queue_limit, uint32_t(port.queue.size()),
              once, uint32_t(port.send_rights > 0), uint32_t(port.destroyed_notify.has_value()), uint32_t(port.no_senders_notify.has_value()),
              (port.guarded ? 2u : 0u) | (port.guarded && port.strict_guard ? 4u : 0u) | (port.guarded && port.immovable_receive ? 0x40u : 0u), 0};
    count = words;
    return KERN_SUCCESS;
}

void Kernel::grant_senders(Port& port, uint32_t slots) {
    // ipc_mqueue_set_qlimit_locked / ipc_mqueue_release_msgcount: each
    // granted slot counts immediately, before the chosen sender runs.
    while (slots-- && !port.send_waiters.empty()) {
        auto next = port.send_waiters.end();
        for (auto it = port.send_waiters.begin(); it != port.send_waiters.end(); ++it) {
            if ((*it)->thread.safe_abort_pending()) continue;
            if (next == port.send_waiters.end() ||
                (*it)->thread.effective_priority() > (*next)->thread.effective_priority()) next = it;
        }
        if (next == port.send_waiters.end()) break;
        (*next)->granted = true;
        port.send_waiters.erase(next);
        ++port.reserved_slots;
    }
    cv_.notify_all(WaitSet::Source::Sync);
}

void Kernel::release_message_sends(Port& dest, MachMessage& msg) {
    if (msg.holds_destination_send) release_send(dest);
    if (msg.holds_reply_send) release_send(*msg.header_reply);
    for (const auto& d : msg.rights) {
        if (msg.bytes[d.offset + 10] == PORT_SEND && d.port->counts_send_rights()) release_send(*d.port);
    }
    if (msg.service_right && msg.bytes[38] == PORT_SEND && msg.service_right->kind == PortKind::Receive)
        release_send(*msg.service_right);
}

MachMessage Kernel::dequeue_message(Port& port) {
    auto msg = std::move(port.queue.front());
    port.queue.pop_front();
    if (port.queue.empty())
        for (auto set : port.port_sets)
            std::erase(port.receiver->entry(set)->ready_members, port.receiver_name);
    if (!port.send_waiters.empty() && port.queue.size() + port.reserved_slots < port.queue_limit)
        grant_senders(port, 1);
    return msg;
}

void Kernel::remove_message(Port& port, bool delivered, ReceiveWait* selected) {
    // ipc_kmsg_clean_body: discarding an undelivered PD notification
    // destroys the receive right in its descriptor.
    auto msg = selected ? std::move(*selected->message) : dequeue_message(port);
    if (msg.preallocated) port.timer_message_in_transit = false;
    release_message_sends(port, msg);
    if (!delivered) destroy_message_rights(msg);
}

void Kernel::destroy_message_rights(MachMessage& msg) {
    if (msg.loan) msg.loan->end();
    for (const auto& d : msg.rights)
        if (d.loan) d.loan->end();
    auto destroy = [&](const std::shared_ptr<Port>& right) {
        if (!destroy_receive(right))
            process_.record_fault(Fault{"port-destroyed notification could not schedule receiver"});
    };
    if (msg.service_right && !msg.service_checkin && msg.bytes[38] == PORT_RECEIVE)
        destroy(msg.service_right);
    for (const auto& right : msg.rights)
        if (msg.bytes[right.offset + 10] == PORT_RECEIVE) destroy(right.port);
    // ipc_kmsg_clean / ipc_object_destroy(PORT_SEND_ONCE): a destroyed
    // send-once right sends MACH_NOTIFY_SEND_ONCE to its port
    // (ipc_notify_send_once), so a client waiting for the reply to a request
    // that its server never received learns that no reply will come.
    if (msg.holds_reply_once) send_name_notification(msg.header_reply, 71, 0);
    msg.holds_reply_once = false;
    for (const auto& right : msg.rights)
        if (msg.bytes[right.offset + 10] == PORT_SEND_ONCE) send_name_notification(right.port, 71, 0);
}

uint64_t Kernel::wait_send_slot(Cpu& cpu, Port& port, IpcLock& lock,
                                uint64_t options, uint32_t timeout) {
    // xnu-10002.81.5 ipc/ipc_mqueue.c ipc_mqueue_send_locked and
    // mach/message.h. Caller has already copied in the message.
    constexpr uint32_t timed = 0x10, timed_out = 0x10000004, interrupted = 0x10000007, no_buffer = 0x1000000d;
    if ((options & timed) && !timeout) return timed_out;
    if (port.queue.size() + port.reserved_slots >= Port::kernel_limit) return no_buffer;
    Port::Sender sender{cpu.thread};
    auto queued = port.send_waiters.insert(port.send_waiters.end(), &sender);
    WaitCleanup cleanup{[&] {
        if (sender.granted) --port.reserved_slots;
        else port.send_waiters.erase(queued);
    }};
    if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[mach-port] waiting for send slot qlimit=%u timeout=%u\n",
                                                port.queue_limit, timeout);
    // ipc_mqueue.c ipc_mqueue_send_locked: THREAD_ABORTSAFE.
    auto ready = [&] { return sender.granted || !port.active || cpu.proc.exiting || cpu.thread.safe_abort_pending(); };
    if (options & timed) cv_.wait_for(lock, std::chrono::milliseconds(timeout), ready);
    else cv_.wait(lock, ready);
    if (!port.active) return MACH_SEND_INVALID_DEST;
    // xnu-10002.81.5 ipc_mqueue_send_locked: THREAD_AWAKENED inherits
    // msgcount and posts. A later exit cannot revoke that grant: dropping
    // it without a post would leave the next sender asleep on an empty port.
    if (sender.granted) return KERN_SUCCESS;
    return cpu.proc.exiting || cpu.thread.safe_abort_pending() ? interrupted : timed_out;
}

uint32_t Kernel::copyout_send_right(const std::shared_ptr<Port>& port, uint32_t type, const std::shared_ptr<HostLoan>& loan) {
    // xnu-10002.81.5 ipc/ipc_object.c ipc_object_copyout and
    // ipc/ipc_right.c ipc_right_copyout: send rights coalesce, send-once
    // rights always acquire a separate name.
    if (!port->active) return UINT32_MAX;
    if (type == PORT_SEND_ONCE) {
        auto name = insert_port(port, false, 0);
        entry(name)->send_once = 1;
        entry(name)->reply_loan = loan;
        return name;
    }
    for (auto& [name, e] : space_) {
        if (e.port == port && (e.receive || e.send_refs)) { set_named_sends(e, e.send_refs + 1); return name; }
    }
    return insert_port(port, false, 1);
}

uint32_t Kernel::work_interval_port(const std::shared_ptr<WorkInterval>& interval) {
    // kern_work_interval_create: ipc_kobject_alloc_port(IKOT_WORK_INTERVAL,
    // MAKE_SEND | NSREQUEST) and ipc_port_copyout_send to the creator.
    std::lock_guard lock(mutex_);
    auto port = std::make_shared<Port>();
    port->kind = PortKind::WorkInterval;
    port->work_interval = interval;
    const uint32_t name = copyout_send_right(port, PORT_SEND);
    return name == UINT32_MAX ? 0 : name;
}

uint32_t Kernel::fileport_port(std::shared_ptr<void> file, std::shared_ptr<void> space) {
    // osfmk/kern/ipc_misc.c fileport_alloc: ipc_kobject_alloc_port(
    // IKOT_FILEPORT, MAKE_SEND | NSREQUEST); sys_fileport_makeport copies the
    // send right out to the caller.
    std::lock_guard lock(mutex_);
    auto port = std::make_shared<Port>();
    port->kind = PortKind::FilePort;
    port->fileport_file = std::move(file);
    port->fileport_space = std::move(space);
    const uint32_t name = copyout_send_right(port, PORT_SEND);
    return name == UINT32_MAX ? 0 : name;
}

bool Kernel::fileport_from_port(uint32_t name, std::shared_ptr<void>& file, std::shared_ptr<void>& space) {
    // sys_fileport_makefd: ipc_object_copyin(COPY_SEND), then
    // fileport_port_to_fileglob; anything else is EINVAL.
    if (!name || name == UINT32_MAX) return false;
    std::lock_guard lock(mutex_);
    const auto* e = entry(name);
    if (!e || e->is_pset || !e->send_refs || !e->port || !e->port->active ||
        e->port->kind != PortKind::FilePort || !e->port->fileport_file) return false;
    file = e->port->fileport_file;
    space = e->port->fileport_space;
    return true;
}

int Kernel::work_interval_from_port(uint32_t name, std::shared_ptr<WorkInterval>& interval) {
    // kern/work_interval.c port_name_to_work_interval over
    // ipc_port_translate_send.
    if (!name || name == UINT32_MAX) return KERN_INVALID_NAME;
    std::lock_guard lock(mutex_);
    const auto* e = entry(name);
    if (!e || e->is_pset) return KERN_INVALID_NAME;
    if (!e->send_refs || !e->port) return KERN_INVALID_RIGHT;
    if (!e->port->active || e->port->kind != PortKind::WorkInterval || !e->port->work_interval)
        return 20; // KERN_INVALID_CAPABILITY
    interval = e->port->work_interval;
    return KERN_SUCCESS;
}

uint32_t Kernel::copyout_receive_right(const std::shared_ptr<Port>& port) {
    // xnu-10002.81.5 ipc_right_copyout, MACH_MSG_TYPE_PORT_RECEIVE.
    // Coalesce with an existing send name without adding a send uref.
    port->in_transit_to.reset();
    port->receiver = this;
    for (auto& [name, e] : space_) {
        if (e.port == port && e.send_refs) {
            e.receive = true;
            e.receive_id = next_receive_id_++;
            port->receiver_name = name;
            return name;
        }
    }
    return insert_port(port, true, 0);
}

uint64_t Kernel::msg_send(Cpu& cpu, const SendHeader& h, uint64_t msg_addr, uint32_t desc_count,
                          IpcLock& lock, uint64_t options, uint32_t timeout,
                          uint64_t aux_addr, uint32_t aux_size) {
    GuestMemory& mem = cpu.proc.mem;
    if (IpcMutex::tracing) mutex_.message(int32_t(h.id));
    if (h.size < 24 || (h.size & 3)) return MACH_SEND_MSG_TOO_SMALL;
    if (h.size > kMaxBody) return 0x1000000e; // mach_msg_trap_send: MACH_SEND_TOO_LARGE
    const uint32_t rdisp = h.bits & 0x1f, ldisp = (h.bits >> 8) & 0x1f;
    PortEntry* dest = entry(h.remote);
    if (!dest || !dest->port || !dest->port->active) return MACH_SEND_INVALID_DEST;
    switch (rdisp) {
    case COPY_SEND: case MOVE_SEND: if (!dest->send_refs) return MACH_SEND_INVALID_DEST; break;
    case MAKE_SEND: case MAKE_SEND_ONCE: if (!dest->receive) return MACH_SEND_INVALID_DEST; break;
    case MOVE_SEND_ONCE: if (!dest->send_once) return MACH_SEND_INVALID_DEST; break;
    default: return MACH_SEND_INVALID_HEADER;
    }
    std::shared_ptr<Port> dest_port = dest->port;
    if ((options & MACH64_MSG_VECTOR) && (!(options & kMqCall) ||
        (dest_port->kind != PortKind::Receive && dest_port->kind != PortKind::Reply &&
         dest_port->kind != PortKind::Bootstrap && dest_port->kind != PortKind::BackBoardDisplay &&
         dest_port->kind != PortKind::PowerSources)))
        return port_violation(cpu, 0, 0, GuardReason::InvalidOptions, MACH_SEND_INVALID_OPTIONS);
    std::shared_ptr<Port> reply_port;
    if (h.local) {
        PortEntry* r = entry(h.local);
        if (!r || !r->port) return MACH_SEND_INVALID_REPLY;
        switch (ldisp) {
        case MAKE_SEND: case MAKE_SEND_ONCE: if (!r->receive) return MACH_SEND_INVALID_REPLY; break;
        case COPY_SEND: case MOVE_SEND: if (!r->send_refs) return MACH_SEND_INVALID_REPLY; break;
        case MOVE_SEND_ONCE: if (!r->send_once) return MACH_SEND_INVALID_REPLY; break;
        default: return MACH_SEND_INVALID_HEADER;
        }
        reply_port = r->port;
    }

    MachMessage msg;
    // ipc_kmsg.c ipc_kmsg_copyin_from_user initializes the trailer from
    // current_task at send time, before the destination dequeues the message.
    msg.audit = cpu.proc.audit_token;
    msg.security = {msg.audit[1], msg.audit[2]};
    msg.bytes.resize(h.size);
    if (h.size > 24 && !mem.read(msg_addr + 24, msg.bytes.data() + 24, h.size - 24)) return MACH_SEND_INVALID_DATA;
    if (aux_size) {
        // ipc_kmsg_get_from_user: kernel supplies both header words. Only
        // the opaque bytes following mach_msg_aux_header_t are copied in.
        msg.aux.resize(aux_size);
        put<uint32_t>(msg.aux, 0, aux_size);
        if (aux_size > 8 && !mem.read(aux_addr + 8, msg.aux.data() + 8, aux_size - 8))
            return MACH_SEND_INVALID_DATA;
    }
    const bool complex = (h.bits & MACH_MSGH_BITS_COMPLEX) != 0;
    // xnu-10002.81.5 ipc_kmsg.c ikm_check_descriptors, during
    // ipc_kmsg_get_from_user, before ipc_kmsg_copyin_header consumes rights.
    if (complex) {
        if (h.size < 28) return MACH_SEND_MSG_TOO_SMALL;
        size_t end = 28;
        for (uint32_t i = 0; i < desc_count; ++i) {
            if (end + 12 > msg.bytes.size()) return MACH_SEND_MSG_TOO_SMALL;
            const auto type = msg.bytes[end + 11];
            if (type > 4) return 0x1000000f; // mach/message.h MACH_SEND_INVALID_TYPE
            end += type == 0 ? 12 : 16;
            if (end > msg.bytes.size()) return MACH_SEND_MSG_TOO_SMALL;
        }
    }
    const bool user_queue = dest_port->kind == PortKind::Receive || dest_port->kind == PortKind::Reply;
    // xnu-10002.81.5 ipc_kmsg_copyin_header validates the voucher send
    // right first. ipc_kmsg_send preprocesses its bank attribute for transit.
    const auto vdisp = (h.bits >> 16) & 0x1fu;
    if (vdisp) {
        const auto* v = entry(h.voucher);
        if ((vdisp != MOVE_SEND && vdisp != COPY_SEND) ||
            (h.voucher && (!v || !v->send_refs || !v->port || v->port->kind != PortKind::Voucher)))
            return port_violation(cpu, h.voucher, 0, GuardReason::SendInvalidVoucher, 0x10000005);
        if (h.voucher) {
            // xnu-10002.81.5 ipc/ipc_kmsg.c: the additional strict-reply
            // checks in ipc_kmsg_copyin_header are gated by ipc_strict_reply
            // (TUNABLE default false). Our kern.bootargs is empty. The
            // ordinary header-right checks above and bank processing apply.
            // Empty tables need no preprocessing (ipc_voucher.c
            // ipc_voucher_prepare_processing_recipe skips default indices).
            msg.voucher = v->port->bank ? send_bank_voucher(cpu, *v->port->bank) : v->port;
            if (!msg.voucher) return MACH_SEND_INVALID_DATA;
            if (cpu.proc.opts.trace_kernel && msg.voucher->bank) std::fprintf(stderr, "[bank] preprocess pid=%u holder=%d origin=%d proximate=%d\n",
                process_.pid, msg.voucher->bank->holder->pid, msg.voucher->bank->originator->pid, msg.voucher->bank->proximate->pid);
        }
    }
    const auto fill = dest_port->queue.size() + dest_port->reserved_slots;
    const bool full = user_queue && (fill >= Port::kernel_limit ||
        (fill >= dest_port->queue_limit && received_type(rdisp) != PORT_SEND_ONCE));
    // ipc_kmsg.c ipc_kmsg_copyin_header arms a delayed request on a full
    // user queue for MACH_SEND_NOTIFY when copying a regular send right.
    if (full && (options & 0x80) && received_type(rdisp) != PORT_SEND_ONCE && dest->send_possible &&
        !dest->send_possible->dead_name_only)
        dest->send_possible->armed = true;
    std::map<uint32_t, uint32_t> moved_send, moved_once;
    if (rdisp == MOVE_SEND) ++moved_send[h.remote];
    if (rdisp == MOVE_SEND_ONCE) ++moved_once[h.remote];
    if (reply_port && ldisp == MOVE_SEND) ++moved_send[h.local];
    if (reply_port && ldisp == MOVE_SEND_ONCE) ++moved_once[h.local];
    if (msg.voucher && vdisp == MOVE_SEND && ++moved_send[h.voucher] > entry(h.voucher)->send_refs)
        return MACH_SEND_INVALID_RIGHT;
    if (reply_port == dest_port && (moved_send[h.remote] > dest->send_refs ||
                                    moved_once[h.remote] > dest->send_once)) return MACH_SEND_INVALID_REPLY;
    auto release_name = [&](uint32_t name) {
        auto* e = entry(name);
        if (e && !e->receive && !e->send_refs && !e->send_once && !e->is_pset &&
            (e->port->counts_send_rights() || e->port->kind == PortKind::Voucher ||
             e->port->kind == PortKind::Thread)) {
            delete_name_request(*e);
            space_.erase(name);
        }
    };
    // ipc_kmsg_copyin_from_user: copy in header rights before the body.
    std::shared_ptr<HostLoan> destination_loan;
    if (user_queue) {
        // ipc_kmsg_copyin_header takes references before consuming the name.
        // A sender blocked by a full queue still holds those references.
        msg.header_reply = reply_port;
        msg.holds_destination_send = received_type(rdisp) == PORT_SEND;
        msg.holds_reply_send = reply_port && received_type(ldisp) == PORT_SEND && reply_port->counts_send_rights();
        msg.holds_reply_once = reply_port && received_type(ldisp) == PORT_SEND_ONCE;
        if (rdisp == MOVE_SEND_ONCE) destination_loan = dest->take_reply_loan();
        if (reply_port && ldisp == MOVE_SEND_ONCE) msg.loan = entry(h.local)->take_reply_loan();
        if (msg.holds_destination_send) ++dest_port->send_rights;
        if (msg.holds_reply_send) ++reply_port->send_rights;
        if (rdisp == MAKE_SEND) ++dest_port->make_send_count;
        if (reply_port && ldisp == MAKE_SEND) ++reply_port->make_send_count;
        for (auto [name, count] : moved_send) {
            auto* e = entry(name);
            set_named_sends(*e, e->send_refs - count);
        }
        for (auto [name, count] : moved_once) entry(name)->send_once -= count;
        for (auto [name, count] : moved_send) release_name(name);
        for (auto [name, count] : moved_once) release_name(name);
    }
    bool circular = false;
    std::vector<std::pair<uint32_t, uint8_t>> copied_kernel_rights;
    auto copy_body = [&]() -> uint64_t {
        put<uint32_t>(msg.bytes, 24, desc_count);
        size_t at = 28;
        for (uint32_t i = 0; i < desc_count; ++i) {
            if (at + 12 > msg.bytes.size()) return MACH_SEND_MSG_TOO_SMALL;
            const uint8_t type = msg.bytes[at + 11];
            if (type == 0) {  // port descriptor (12 bytes): name, pad, word{pad:16, disposition:8, type:8}
                const uint32_t pname = get<uint32_t>(msg.bytes, at);
                const uint8_t disp = msg.bytes[at + 10];
                if (pname && pname != ~0u) {
                    PortEntry* pe = entry(pname);
                    // xnu-10002.81.5 osfmk/ipc/ipc_right.c ipc_right_copyin:
                    // a copied/moved send right must exist, a made right
                    // requires the receive right.
                    if (!pe || !pe->port || !received_type(disp) ||
                        ((disp == COPY_SEND || disp == MOVE_SEND) && !pe->send_refs) ||
                        ((disp == MAKE_SEND || disp == MAKE_SEND_ONCE || disp == MOVE_RECEIVE) && !pe->receive) ||
                        (disp == MOVE_SEND_ONCE && !pe->send_once)) return MACH_SEND_INVALID_RIGHT;
                    if (disp == MOVE_RECEIVE && !check_receive_move(cpu, pname, user_queue)) return MACH_SEND_INVALID_RIGHT;
                    if (user_queue) {
                        // ipc_kmsg_copyin_port_descriptor holds the object in
                        // transit until ipc_kmsg_copyout_port_descriptor.
                        if (!pe->port->counts_send_rights()) {
                            cpu.fault(std::string("Mach descriptor transfer of ") + port_kind_name(pe->port->kind) +
                                " port is not implemented (pid=" + std::to_string(process_.pid) +
                                ", message=" + std::to_string(h.id) + ", descriptor=" + std::to_string(i) +
                                ", name=" + std::to_string(pname) + ", disposition=" + std::to_string(disp) + ")",
                                cpu.pc() - 4, pname);
                            return MACH_SEND_INVALID_RIGHT;
                        }
                        msg.rights.push_back({at, pe->port, {}});
                        if (disp == MOVE_SEND_ONCE) msg.rights.back().loan = pe->take_reply_loan();
                        if (received_type(disp) == PORT_SEND) ++pe->port->send_rights;
                        if (disp == MAKE_SEND) ++pe->port->make_send_count;
                        if (disp == MOVE_RECEIVE) {
                            clear_receiver(pname, *pe);
                            // ipc_port_check_circularity tests the destination chain before linking.
                            auto ancestor = dest_port;
                            while (ancestor && ancestor != pe->port) ancestor = ancestor->in_transit_to.lock();
                            if (ancestor) circular = true;
                            else pe->port->in_transit_to = dest_port;
                            notify_event_queues(cpu, EventSource::Mach);
                        } else if (disp == MOVE_SEND) set_named_sends(*pe, pe->send_refs - 1);
                        else if (disp == MOVE_SEND_ONCE) --pe->send_once;
                        release_name(pname);
                    } else {
                        if (disp == MOVE_RECEIVE) {
                            cpu.fault("Mach receive-right descriptor to kernel service is not implemented", cpu.pc() - 4, pname);
                            return MACH_SEND_INVALID_RIGHT;
                        }
                        if (disp == MAKE_SEND) ++pe->port->make_send_count;
                        if (disp == COPY_SEND || disp == MAKE_SEND) set_named_sends(*pe, pe->send_refs + 1);
                        if (disp == MAKE_SEND_ONCE) ++pe->send_once;
                        copied_kernel_rights.emplace_back(pname, uint8_t(received_type(disp)));
                    }
                }
                msg.bytes[at + 10] = uint8_t(received_type(disp));
                at += 12;
            } else if (type == 1 || type == 3) {  // OOL (64-bit, 16 bytes): address, word{dealloc, copy, pad, type}, size
                if (at + 16 > msg.bytes.size()) return MACH_SEND_MSG_TOO_SMALL;
                const uint64_t addr = get<uint64_t>(msg.bytes, at);
                const uint32_t size = get<uint32_t>(msg.bytes, at + 12);
                MachMessage::Ool o{at, std::vector<uint8_t>(size)};
                if (size && !mem.read(addr, o.data.data(), size)) return MACH_SEND_INVALID_DATA;
                if (msg.bytes[at + 8] && size && !(addr & (GuestMemory::kPage - 1)))
                    mem.unmap(addr, GuestMemory::page_ceil(size));  // deallocate after copy
                msg.ool.push_back(std::move(o));
                at += 16;
            } else if (type == 2) {  // OOL ports: address, word{dealloc, copy, disposition, type}, count
                if (at + 16 > msg.bytes.size()) return MACH_SEND_MSG_TOO_SMALL;
                const uint64_t addr = get<uint64_t>(msg.bytes, at);
                const uint32_t count = get<uint32_t>(msg.bytes, at + 12);
                if (user_queue && count) {
                    cpu.fault("Mach OOL port array copyin is not implemented", cpu.pc() - 4, addr);
                    return MACH_SEND_INVALID_RIGHT;
                }
                MachMessage::Ool o{at, std::vector<uint8_t>(size_t(count) * 4)};
                if (count && !mem.read(addr, o.data.data(), o.data.size())) return MACH_SEND_INVALID_DATA;
                // ipc_kmsg_copyin_ool_ports_descriptor: the rights of the array are copied in like those of
                // port descriptors. The kernel routine consumes what it was given, never what the task keeps.
                const uint32_t disp = msg.bytes[at + 10];
                for (size_t offset = 0; offset < o.data.size(); offset += 4) {
                    const auto pname = get<uint32_t>(o.data, offset);
                    if (!pname || pname == UINT32_MAX) continue;
                    PortEntry* pe = entry(pname);
                    if (!pe || !pe->port || !received_type(disp) ||
                        ((disp == COPY_SEND || disp == MOVE_SEND) && !pe->send_refs) ||
                        ((disp == MAKE_SEND || disp == MAKE_SEND_ONCE || disp == MOVE_RECEIVE) && !pe->receive) ||
                        (disp == MOVE_SEND_ONCE && !pe->send_once)) return MACH_SEND_INVALID_RIGHT;
                    if (disp == MOVE_RECEIVE) {
                        if (!check_receive_move(cpu, pname)) return MACH_SEND_INVALID_RIGHT;
                        continue;
                    }
                    if (disp == MAKE_SEND) ++pe->port->make_send_count;
                    if (disp == COPY_SEND || disp == MAKE_SEND) set_named_sends(*pe, pe->send_refs + 1);
                    if (disp == MAKE_SEND_ONCE) ++pe->send_once;
                    copied_kernel_rights.emplace_back(pname, uint8_t(received_type(disp)));
                }
                msg.bytes[at + 10] = uint8_t(received_type(disp));
                msg.ool.push_back(std::move(o));
                at += 16;
            } else if (type == 4) {  // guarded port (16 bytes): context, word{flags:16, disposition:8, type:8}, name
                if (at + 16 > msg.bytes.size()) return MACH_SEND_MSG_TOO_SMALL;
                cpu.fault("Mach guarded port descriptor transfer is not implemented", cpu.pc() - 4, 0);
                return MACH_SEND_INVALID_DATA;
            } else {
                return MACH_SEND_INVALID_DATA;
            }
        }
        return KERN_SUCCESS;
    };
    if (complex) {
        auto result = copy_body();
        if (result || circular) {
            // ipc_kmsg_clean_partial on failed copyin; ipc_kmsg_send destroys
            // a circular message with MACH_MSG_SUCCESS, without enqueuing it.
            release_message_sends(*dest_port, msg);
            destroy_message_rights(msg);
            // ipc_kmsg_clean_partial also consumes successfully copied-in
            // kernel request descriptors preceding the invalid descriptor.
            for (auto [name, type] : copied_kernel_rights) {
                if (type == PORT_SEND) port_deallocate(task_port_, name);
                else if (type == PORT_SEND_ONCE) {
                    auto* e = entry(name);
                    auto right = e ? e->port : nullptr;
                    port_mod_refs(cpu, task_port_, name, RIGHT_SEND_ONCE, -1);
                    if (right) send_name_notification(right, 71, 0);
                }
            }
            return result;
        }
    }

    // ipc_kmsg_send holds the destination send right while a kernel-object
    // request runs. Keep it alive before consuming a MOVE_SEND name, then
    // release it on every dispatch exit (including an unsupported routine).
    const auto release_kernel_send = [this](Port* p) { if (p) release_send(*p); };
    std::unique_ptr<Port, decltype(release_kernel_send)> kernel_send(nullptr, release_kernel_send);
    if (!user_queue && received_type(rdisp) == PORT_SEND && dest_port->counts_send_rights()) {
        ++dest_port->send_rights;
        kernel_send.reset(dest_port.get());
    }
    // Consume moved rights.
    if (!user_queue) {
        if (rdisp == MOVE_SEND) set_named_sends(*dest, dest->send_refs - 1);
        if (rdisp == MOVE_SEND_ONCE) --dest->send_once;
        if (rdisp == MOVE_SEND || rdisp == MOVE_SEND_ONCE) release_name(h.remote);
        // ipc_kobject.c ipc_kobject_server consumes the input voucher.
        // The bootstrap lookup handlers authorize by sender audit token;
        // their incoming voucher reference expires with this request.
        if (msg.voucher && vdisp == MOVE_SEND) port_deallocate(task_port_, h.voucher);
    }

    if (dest_port->kind == PortKind::Bootstrap) {
        const auto result = bootstrap_request(cpu, h, msg, reply_port, lock);
        if (!result) ++process_.task_events.messages_sent;
        return result;
    }
    if (dest_port->kind == PortKind::BackBoardDisplay) {
        // 21D61 BackBoardServices _BKSDisplayGetMainScreenInfo, 0x18fe7a920,
        // and backboardd MIG routine 0x10009e350. The raw request is just the
        // header. A wrong size or complex bit gets MIG_BAD_ARGUMENTS.
        if (h.id != 0x5b9173) {
            cpu.fault("BackBoard display service request " + std::to_string(h.id) + " is not implemented", cpu.pc() - 4, 0);
            return MACH_SEND_INVALID_DEST;
        }
        ++process_.task_events.messages_sent;
        if (reply_port) {
            const auto display = cpu.proc.opts.panel_display();
            const bool valid = !complex && h.size == 24;
            MachMessage answer;
            answer.bytes.resize(valid ? 60 : 36);
            put<uint32_t>(answer.bytes, 0, received_type(ldisp) << 8);
            put<uint32_t>(answer.bytes, 4, uint32_t(answer.bytes.size()));
            put<uint32_t>(answer.bytes, 12, h.local);
            put<int32_t>(answer.bytes, 20, h.id + 100);
            answer.bytes[28] = 1; // mach/arm/ndr_def.h, little-endian NDR_record
            put<int32_t>(answer.bytes, 32, valid ? 0 : -304);
            if (valid) {
                // Server 0x1000223f0..0x100022484 reads size, scale, nativeRotation
                // and isExternal. 0x100023380 tests absence of the main display.
                // Our built-in screen has a native raster aligned to the configured
                // axes, zero panel rotation, and is connected and internal.
                put<float>(answer.bytes, 36, float(display.width_points * display.scale));
                put<float>(answer.bytes, 40, float(display.height_points * display.scale));
                put<float>(answer.bytes, 44, float(display.scale));
                put<float>(answer.bytes, 48, 0.0f);
            }
            enqueue(cpu, reply_port, std::move(answer));
        }
        return KERN_SUCCESS;
    }
    if (dest_port->kind == PortKind::PowerSources) {
        // powermanagement.defs io_ps_copy_powersources_info, 21D61 IOKit 0x19082dd0c: the list out of line, its
        // size and a return code. powerd's other routines (power assertions) answer as a powerd without them.
        ++process_.task_events.messages_sent;
        if (reply_port) {
            constexpr int32_t kCopyInfo = 73022;
            const bool valid = h.id == kCopyInfo && !complex && h.size == 36;
            if (valid) ensure_calendar_listener(); // it hears of changes
            MachMessage answer;
            answer.bytes.resize(valid ? 60 : 36);
            put<uint32_t>(answer.bytes, 0, received_type(ldisp) << 8 | (valid ? MACH_MSGH_BITS_COMPLEX : 0));
            put<uint32_t>(answer.bytes, 4, uint32_t(answer.bytes.size()));
            put<uint32_t>(answer.bytes, 12, h.local);
            put<int32_t>(answer.bytes, 20, h.id + 100);
            if (valid) {
                const auto list = power_sources_property_list();
                put<uint32_t>(answer.bytes, 24, 1);
                put<uint32_t>(answer.bytes, 36, 0x01000100); // mach_msg_ool_descriptor_t, virtual copy
                put<uint32_t>(answer.bytes, 40, uint32_t(list.size()));
                answer.ool.push_back({28, std::vector<uint8_t>(list.begin(), list.end())});
                answer.bytes[48] = 1; // NDR_record, little-endian
                put<uint32_t>(answer.bytes, 52, uint32_t(list.size()));
            } else {
                answer.bytes[28] = 1;
                put<int32_t>(answer.bytes, 32, h.id == kCopyInfo ? -304 : -303); // MIG_BAD_ARGUMENTS, MIG_BAD_ID
            }
            enqueue(cpu, reply_port, std::move(answer));
        }
        return KERN_SUCCESS;
    }
    if (dest_port->kind == PortKind::Task || dest_port->kind == PortKind::Host || dest_port->kind == PortKind::Thread ||
        dest_port->kind == PortKind::Voucher ||
        dest_port->kind == PortKind::Clock || dest_port->kind == PortKind::Semaphore ||
        dest_port->kind == PortKind::MainDevice || dest_port->kind == PortKind::IOIterator ||
        dest_port->kind == PortKind::IOSurfaceRoot || dest_port->kind == PortKind::IOSurfaceConnection ||
        dest_port->kind == PortKind::TaskName || dest_port->kind == PortKind::MemoryEntry ||
        dest_port->kind == PortKind::TaskIdentityToken || dest_port->kind == PortKind::IOSurfaceSendRight ||
        dest_port->kind == PortKind::IOSurfaceSharedEvent || dest_port->kind == PortKind::IOSurfaceMemoryPool ||
        dest_port->kind == PortKind::WorkInterval || dest_port->kind == PortKind::RegistryEntry ||
        dest_port->kind == PortKind::IOAccelerator || dest_port->kind == PortKind::VideoToolboxDriver ||
        dest_port->kind == PortKind::CaptureDriver ||
        dest_port->kind == PortKind::VideoToolboxConnection || dest_port->kind == PortKind::IOAudio2Device ||
        dest_port->kind == PortKind::IOAudio2Connection || dest_port->kind == PortKind::MobileFramebuffer ||
        dest_port->kind == PortKind::MobileFramebufferConnection || dest_port->kind == PortKind::IOMedia ||
        dest_port->kind == PortKind::KeyStore || dest_port->kind == PortKind::KeyStoreConnection) {
        // Request as the kernel object sees it.
        put<uint32_t>(msg.bytes, 0, h.bits);
        put<uint32_t>(msg.bytes, 4, h.size);
        put<uint32_t>(msg.bytes, 8, h.remote);
        put<uint32_t>(msg.bytes, 12, h.local);
        put<uint32_t>(msg.bytes, 16, 0);
        put<int32_t>(msg.bytes, 20, h.id);
        MachMessage out;
        auto& reply = out.bytes;
        // xnu-10002.81.5 ipc_kmsg.c ipc_kmsg_send counts a request
        // dispatched to a kernel object before serving it.
        ++process_.task_events.messages_sent;
        if (!kobject_call(cpu, dest_port, msg.bytes, out, lock)) return MACH_SEND_INVALID_DEST;  // cpu faulted
        const bool user_reply = reply_port && reply_port->active &&
            (reply_port->kind == PortKind::Receive || reply_port->kind == PortKind::Reply ||
             reply_port->kind == PortKind::Bootstrap || reply_port->kind == PortKind::BackBoardDisplay ||
             reply_port->kind == PortKind::PowerSources);
        if (!reply.empty() && user_reply) {
            put<uint32_t>(reply, 0, (reply[3] & 0x80 ? MACH_MSGH_BITS_COMPLEX : 0) | (PORT_SEND_ONCE << 8));
            put<uint32_t>(reply, 4, uint32_t(reply.size()));
            put<uint32_t>(reply, 8, 0);
            put<uint32_t>(reply, 12, h.local);
            put<uint32_t>(reply, 16, 0);
            put<int32_t>(reply, 20, h.id + 100);
            enqueue(cpu, reply_port, std::move(out));
        } else {
            // ipc_kobject.c ipc_kobject_server discards a response with no
            // valid reply right, including replies to another kernel object.
            release_message_sends(*dest_port, out);
            destroy_message_rights(out);
        }
        return KERN_SUCCESS;
    }

    // Receiver view of the header.
    if (full) {
        auto result = wait_send_slot(cpu, *dest_port, lock, options, timeout);
        // ipc_kmsg.c ipc_kmsg_send destroys a copied-in message and succeeds
        // if the destination died while the sender was waiting.
        if (result == MACH_SEND_INVALID_DEST) {
            release_message_sends(*dest_port, msg);
            destroy_message_rights(msg);
            return KERN_SUCCESS;
        }
        if (result) {
            // mach_msg.c mach_msg_trap_send and ipc_kmsg_copyout_pseudo:
            // return the original body with normalized right types/names.
            // The bits keep MACH_MSGH_BITS_USER of the copied-in header.
            uint32_t bits = (h.bits & MACH_MSGH_BITS_COMPLEX) | received_type(rdisp) | (received_type(ldisp) << 8);
            uint32_t voucher_name = 0;
            if (msg.voucher) {
                // A moved voucher comes back as a send right to the voucher
                // that was copied in (after bank preprocessing); a copied one
                // leaves the sender's name in the header and is discarded.
                if (vdisp == MOVE_SEND) voucher_name = copyout_send_right(msg.voucher, PORT_SEND);
                else voucher_name = h.voucher;
                bits |= vdisp << 16;
            }
            put<uint32_t>(msg.bytes, 0, bits);
            put<uint32_t>(msg.bytes, 4, h.size);
            const auto restore = [&](const std::shared_ptr<Port>& port, uint32_t type, const std::shared_ptr<HostLoan>& loan) {
                const auto name = copyout_send_right(port, type, loan);
                if (loan && name != UINT32_MAX) loan->pass(cpu.thread.host_schedule);
                return name;
            };
            put<uint32_t>(msg.bytes, 8, restore(dest_port, received_type(rdisp), destination_loan));
            put<uint32_t>(msg.bytes, 12, reply_port ? restore(reply_port, received_type(ldisp), msg.loan) : h.local);
            put<uint32_t>(msg.bytes, 16, voucher_name);
            put<uint32_t>(msg.bytes, 20, uint32_t(h.id));
            // ipc_kmsg_copyout_body with no receive options: rights get names
            // in the sender's space, out-of-line memory lands in new pages.
            for (auto& o : msg.ool) {
                uint64_t addr = 0;
                if (!o.data.empty()) {
                    const auto at = mem.map_anywhere(GuestMemory::page_ceil(o.data.size()), layout::kMmapBase, GuestMemory::kPage,
                                                     GuestMemory::kAddressLimit, kProtRead | kProtWrite, "mach-ool");
                    if (at) {
                        mem.write(*at, o.data.data(), o.data.size());
                        addr = *at;
                    } else {
                        result |= MACH_MSG_VM_SPACE;
                    }
                }
                put<uint64_t>(msg.bytes, o.descriptor_offset, addr);
            }
            for (const auto& d : msg.rights) {
                const auto type = msg.bytes[d.offset + 10];
                put<uint32_t>(msg.bytes, d.offset, type == PORT_RECEIVE ? copyout_receive_right(d.port) : restore(d.port, type, d.loan));
            }
            if (msg.aux.empty() || mem.write(aux_addr, msg.aux.data(), msg.aux.size()))
                mem.write(msg_addr, msg.bytes.data(), msg.bytes.size()); // mach_msg_trap_send ignores put_to_user's result
            release_message_sends(*dest_port, msg);
            return result;
        }
    }
    const uint32_t bits = (h.bits & MACH_MSGH_BITS_COMPLEX) | received_type(ldisp) | (received_type(rdisp) << 8)
                        | (vdisp ? MOVE_SEND << 16 : 0);
    put<uint32_t>(msg.bytes, 0, bits);
    put<uint32_t>(msg.bytes, 4, h.size);
    put<uint32_t>(msg.bytes, 8, h.local);
    put<uint32_t>(msg.bytes, 12, h.remote);
    put<uint32_t>(msg.bytes, 16, vdisp ? 0 : h.voucher);
    put<int32_t>(msg.bytes, 20, h.id);
    // ipc_mqueue.c ipc_mqueue_post counts queued user sends.
    ++process_.task_events.messages_sent;
    if (cpu.thread.lends_request && !msg.loan && ldisp != MOVE_SEND_ONCE) {
        msg.loan = cpu.thread.request_loan = std::make_shared<HostLoan>(cpu.thread.host_schedule);
        msg.loan->trace = {h.id, dest_port->receiver ? dest_port->receiver->process_.pid : 0, 0, std::chrono::steady_clock::now(), {}, {}};
    }
    enqueue(cpu, dest_port, std::move(msg));
    // 21D61 launchd 0x100048354 -> 0x1000487b0 installs a dispatch source
    // (handler 0x100048f1c) on the vended port. Model its first readiness
    // event after ipc_mqueue_post, never on lookup or on a failed send.
    // Claim it under the domain lock before other senders can enter. They
    // can queue behind this message while the new image is being mapped.
    if (dest_port->pending_instance) {
        const auto pending = std::exchange(dest_port->pending_instance, nullptr);
        // A service of the system belongs to nobody: whoever sends the message is the one that asks for it.
        const auto creator = domain_->live_tasks.find(pending->definition.system ? process_.pid : pending->creator_pid);
        if (creator == domain_->live_tasks.end() || creator->second->exiting ||
            (!pending->definition.system && creator->second->unique_id != pending->creator_id)) {
            discard_port(*dest_port);
            return KERN_SUCCESS; // the queued message dies with the receiver
        }
        // The right may have moved to a different task. The original
        // creator (retained by ApplicationServices) owns this instance.
        auto* owner = creator->second;
        const auto& definition = pending->definition;
        LaunchdBootstrapRequest::trace("demand",owner->pid,process_.pid,definition.identifier,
                                       dest_port->launchd_bootstrap.get(),0,owner->exiting);
        lock.unlock();
        std::string failure;
        try {
            failure = domain_->start_service(*owner, definition, dest_port);
        } catch (const std::exception& e) { failure = e.what(); }
        lock.lock();
        if (!failure.empty()) {
            if (dest_port->active) discard_port(*dest_port);
            if (!owner->exiting)
                cpu.fault("XPC service " + definition.identifier + " startup: " + failure, cpu.pc() - 4, 0);
        }
    }
    return KERN_SUCCESS;
}

// LaunchDaemons that run in this device. A job is added once its own system
// calls, services and entitlement checks work here and its clients have been
// checked against it; launching any other job would trade a clean "unknown
// service" for a daemon that faults midway.
//   com.apple.videocodecd: VideoToolbox decompression sessions of Apps
//   (VTDecompressionSessionRemote), decoding through the host decoder
//   behind AppleVideoToolboxParavirtualizationDriver (vt_paravirt.h).
//   com.apple.audiomxd: AudioQueue, AVAudioPlayer and AVPlayer of Apps. Its
//   HAL loads the 21D61 plug-ins. Without a device tree VirtualAudio finds
//   no audio hardware in the registry and routes to its Null_Device
//   aggregate; with one it routes to the IOAudio2Devices of mig.cpp
//   audio_devices(), and the speaker's plays on the host.
//   com.apple.notifyd: notify(3) registrations shared between the jobs.
//   com.apple.pasteboard.pasted: UIPasteboard of Apps (Pasteboard.framework
//   PBServerConnection; without it saving fails with PBErrorDomain 7).
//   com.apple.FileCoordination (filecoordinationd): NSFileCoordinator.
//   Pasteboard.framework reads through it what pasted hands to an App.
//   com.apple.geod (mobile): MapKit's map resources, tiles and geocoding.
//   It resolves names through the dnssd service of the App's shim and
//   downloads into /var/mobile/Library/Caches/GeoServices.
//   com.apple.TextInput.kbd (mobile): the input methods of the on-screen
//   keyboard: Chinese characters from Pinyin and strokes, suggestions and
//   corrections, from the dictionaries of the system. Without it UIKit
//   types the letters of the keys. It starts with the first keyboard.
//   com.apple.cache_delete (deleted): the space an App may take for a
//   download (NSURLVolumeAvailableCapacityForImportantUsageKey), which is 0
//   without it.
//   com.apple.trustd (_trustd): certificate trust of daemons without the
//   shim (geod's TLS); OCSP requests go out as sockets delegated to the
//   daemon they serve (SO_DELEGATED).
// These jobs have a substantial resident set and are only needed when
// the client asks. Suppress history and maintenance starts, including
// requests from other system jobs before the first client lookup.
static bool client_demand_only(std::string_view label) {
    if (label == "com.apple.dasd") return true;
    if (label == "com.apple.quicklook.ThumbnailsAgent") return true;
    if (label == "com.apple.searchd") return true;
    if (label == "com.apple.syncdefaultsd") return true;
    return false;
}

static bool starts_on_event(std::string_view label) {
    // Siri and NFC cost memory and time in every App, for the few that ask
    // for them. A job that has run once takes its events like any other.
    return label != "com.apple.assistantd" && label != "com.apple.nfcd" && !client_demand_only(label);
}

static bool startable_daemon(const IpcDomain& domain, std::string_view label) {
    // 21D61 Intents 0x191b1a9c8 calls the settings service via a plain
    // remoteObjectProxy (0x191c208f0). A lookup miss loses the reply.
    if (label == "com.apple.assistantd") return true;
    // Both validate the submitting bundle against the installed LS store.
    if (label == "com.apple.dasd") return domain.installed_app_store;
    if (label == "com.apple.syncdefaultsd") return domain.installed_app_store;
    if (label == "com.apple.quicklook.ThumbnailsAgent") return true;
    if (label == "com.apple.searchd") return true;
    // 21D61 launchd.plist, mobile paired device registry. Exercise the
    // real daemon on an isolated test volume before exposing its services.
    if (label == "com.apple.nanoregistryd") {
        const char* enable = std::getenv("IPA_DIAG_NANOREGISTRY");
        return enable && std::strcmp(enable, "1") == 0;
    }
    if (label == "com.apple.assetsd") return domain.photos != nullptr; // photo_library.h
    // 21D61 CoreNFC 0x202d12660 retries a missing service five times.
    // nfcd queries IOKit and reports that no reader is present.
    if (label == "com.apple.nfcd") return true;
    // 21D61 LaunchDaemons/com.apple.{lsd,containermanagerd}.plist:
    // LS mapdb/open and the container service used by lsd during startup.
    // The .system job is conditional on containermanagerd/user_system_split.
    // com.apple.mobile.usermanagerd (root, "-t 15") owns usermanagerd.xpc,
    // keybagd.UserManager.xpc and libinfo.muser; containermanagerd looks up
    // the first two while it resolves the user's containers.
    // com.apple.mobile.installd (_installd): lsd's first database build
    // enumerates the installed (non-system) Apps through it
    // ("ICL error, enumerating system (0) or other (1) content").
    // They run only while the database of a firmware is built (main.cpp
    // --build-launch-services), on a device of its own. An App's launch gets
    // that database from the scene host (LaunchServices.m).
    if (label == "com.apple.lsd" || label == "com.apple.containermanagerd" ||
        label == "com.apple.containermanagerd.system" || label == "com.apple.mobile.usermanagerd" ||
        label == "com.apple.mobile.installd")
        return domain.builds_launch_services;
    // com.apple.mediaserverd (21D61 launchd.plist): the capture source and
    // session services of AVCaptureSession (FigCaptureSessionRemoteCreate
    // gets an object from capturesession; capture_once.m). It starts on the
    // first message, like the others; its camera plug-ins prepare Metal and
    // Core Image pipelines from their own libraries.
    return label == "com.apple.mediaserverd" || label == "com.apple.videocodecd" || label == "com.apple.audiomxd" || label == "com.apple.notifyd" ||
           label == "com.apple.mediaplaybackd" || label == "com.apple.mediaparserd" || label == "com.apple.gamed" ||
           label == "com.apple.pasteboard.pasted" || label == "com.apple.FileCoordination" || label == "com.apple.geod" || label == "com.apple.trustd" ||
           label == "com.apple.cache_delete" || label == "com.apple.TextInput.kbd" ||
           // cfprefsd runs as root: libsystem_info _fsi_get_user (0x197fb19dc)
           // reads /etc/master.passwd for euid 0, which the system layer
           // supplies from the device (cryptex-modes.tsv gives it 0600).
           // 21D61 launchd.plist has a separate System job for AnyUser.
           // Without it those sources go volatile and the whole search
           // list fails synchronize (CoreFoundation 0x187e03078).
           label == "com.apple.cfprefsd.xpc.daemon" || label == "com.apple.cfprefsd.xpc.daemon.system";
}

// launchd creates every endpoint of every job it loads, so on a device a
// lookup of one cannot fail; the job starts when a message arrives. Of the
// jobs this device does not start, these endpoints exist all the same, held
// by launchd with no receiver: what a client sees while the job is starting.
// Only endpoints whose clients send without waiting for a reply are listed.
//   com.apple.BTAudioHALPlugin.xpc (bluetoothd): the HAL plug-in of audiomxd
//   takes an invalid connection for a restart of its peer and reconnects at
//   once, thousands of times a second, on a path that races with its own
//   first message (BTAudioHALPlugin 0x3a03c..0x3a0c8 against the handler at
//   0x3a25c). Held, it sends its registration and waits for devices.
static bool held_endpoint(std::string_view name) {
    return name == "com.apple.BTAudioHALPlugin.xpc";
}

// Under the Mach lock: read launchd.plist's LaunchDaemons once per domain.
std::string Kernel::load_launchd_daemons() {
    if (domain_->daemons) return {};
    LaunchdDaemonIndex index;
    std::vector<std::shared_ptr<const LaunchdDaemon>> loaded;
    if (auto failure = read_launchd_daemons(process_, index, loaded); !failure.empty()) return failure;
    domain_->daemons = std::move(index);
    domain_->loaded_daemons = std::move(loaded);
    // 21D61 launchd 0x10003bdb4..3bf60: a PublishesEvents declaration
    // claims its stream before the publisher's first fetch. Only register
    // the jobs that this domain can actually launch.
    for (const auto& daemon : domain_->loaded_daemons) {
        if (!startable_daemon(*domain_, daemon->label)) continue;
        for (const auto& stream : daemon->publishes)
            domain_->event_publishers.try_emplace(stream, IpcDomain::EventPublisher{daemon->label, {}});
    }
    for (const auto& daemon : domain_->loaded_daemons) {
        if (!startable_daemon(*domain_, daemon->label)) continue;
        auto& events = domain_->daemon_events[daemon->label];
        events = daemon->events;
        if (process_.opts.trace_kernel)
            for (const auto& event : events)
                std::fprintf(stderr, "[launchd] %s takes %s of %s\n", daemon->label.c_str(), event.name.c_str(), event.stream.c_str());
        // The subscriptions of the jobs that only the App itself brings up
        // stay pending (token zero, as in routine 400) until register_job.
        if (!starts_on_event(daemon->label)) continue;
        for (auto& event : events)
            if (domain_->event_publishers.contains(event.stream)) event.token = domain_->allocate_event_token();
    }
    return {};
}

// 21D61 libxpc xpc_pipe_routine 0x1f1f4c48c. The eventual receiver's
// local name is copied out in copy_message, including for delayed polls.
static MachMessage launchd_reply(bool with_port, uint32_t fields, size_t payload) {
    MachMessage reply;
    reply.audit = {uint32_t(-1), 0, 0, 0, 0, 1, 0, 1};
    reply.security = {0, 0};
    const size_t start = with_port ? 40 : 24;
    auto& out = reply.bytes;
    out.resize(start + 20 + payload);
    put<uint32_t>(out, 0, (PORT_SEND_ONCE << 8) | (with_port ? MACH_MSGH_BITS_COMPLEX : 0));
    put<uint32_t>(out, 4, uint32_t(out.size()));
    put<uint32_t>(out, 20, 0x20000000);
    put<uint32_t>(out, start, 0x40585043);
    put<uint32_t>(out, start+4, 5);
    put<uint32_t>(out, start+8, 0xf000);
    put<uint32_t>(out, start+12, uint32_t(out.size() - start - 16));
    put<uint32_t>(out, start+16, fields);
    return reply;
}

uint64_t Kernel::bootstrap_request(Cpu& cpu, const SendHeader& h, const MachMessage& msg,
                                  const std::shared_ptr<Port>& reply_port, IpcLock& lock) {
    // User-space bootstrap service. 21D61 libxpc bootstrap_look_up3+0x90
    // sends operation 207 as a version-5 inline XPC dictionary. The actual
    // wire fields come from its serialized lookup request, not a MIG .defs.
    auto unsupported = [&](const std::string& reason) {
        cpu.fault("bootstrap service " + reason + " is not implemented", cpu.pc() - 4, 0);
        return MACH_SEND_INVALID_DATA;
    };
    const auto& b = msg.bytes;
    const bool complex = h.bits & MACH_MSGH_BITS_COMPLEX;
    const auto dictionary_prefix = [](const auto& data, size_t at) {
        return data.size() >= at + 12 && get<uint32_t>(data, at) == 0x40585043 &&
            get<uint32_t>(data, at + 4) == 5 && get<uint32_t>(data, at + 8) == 0xf000;
    };
    // 21D61 launchd 0x1000473c4..3fc strips the routine before decoding.
    // libxpc 0x1f1f27d74, 0x1f1f3a6b8 reject bad magic/version/root type.
    // A missing prefix word meets MACH_MSG_TRAILER_FORMAT_0 (zero); do not
    // infer failure from a missing count (libdispatch 0x18fdced1c adds the trailer).
    const auto family = uint32_t(h.id) & 0xff000000;
    const bool inline_pipe = !complex && (family == 0x40000000 || family == 0x10000000);
    auto discard_request = [&]() -> uint64_t {
        // xpc_receive_mach_msg 0x1f1f27b18 -> 0x1f1f27738 -> mach_port_deallocate.
        // ipc_right_dealloc: no service reply, only MACH_NOTIFY_SEND_ONCE.
        if (!reply_port) return KERN_SUCCESS;
        const auto disposition = (h.bits >> 8) & 0x1f;
        if (disposition == MOVE_SEND_ONCE) return port_deallocate(task_port_, h.local);
        if (disposition != MAKE_SEND_ONCE) return unsupported("discarded XPC request with non-once reply right");
        send_name_notification(reply_port, 71, 0);
        return KERN_SUCCESS;
    };
    if (inline_pipe && !dictionary_prefix(b, 24)) return discard_request();
    // 21D61 bootstrap_register2 (0x1f1f3de54) sends routine 204 with
    // one Mach send descriptor and a "port" XPC object. bootstrap_look_up3
    // consumes that same object type in its lookup reply at 0x1f1f3e08c.
    const bool registration = h.id == 0x400000cc;
    const bool sessions = h.id == 0x40000388;
    // 21D61 libxpc 0x1f1f2a4d8 builds the dictionary for connection
    // service lookup (804). launchd 0x10002e944 dispatches to 0x1000329fc.
    const bool connection_lookup = h.id == 0x40000324;
    const bool bootstrap_lookup = h.id == 0x400000cf;
    // 21D61 libxpc 0x1f1f2a7dc and launchd's 805 dispatch at 0x10002e958.
    // bootstrap_check_in3 (libxpc 0x1f1f3e1a8) sends routine 206 with
    // the system domain (type 7), name and flags, and reads the same "port"
    // receive right and optional "instance" UUID from the reply. A
    // LaunchDaemon's xpc_connection_create_mach_service listener uses it.
    const bool bootstrap_check_in = h.id == 0x400000ce;
    const bool check_in = h.id == 0x40000325 || bootstrap_check_in;
    // 21D61 libxpc _xpc_connection_copy_attrs (0x1f1f33aec) sends 712 for
    // xpc_connection_copy_bundle_id; launchd 0x100020648 dispatches it to
    // 0x100027c3c.
    const bool job_attributes = h.id == 0x400002c8;
    const bool job_instance = h.id == 0x400002d0;
    const bool bootstrap_info = h.id == 0x400002c7;
    const bool set_bootstrap = h.id == 0x400002c6;
    const bool service_configuration = h.id == 0x400002ce;
    const bool initialize_domain = h.id == 0x40000322;
    const bool bootstrap_paths = h.id == 0x40000320;
    const bool activate_domain = h.id == 0x40000323;
    const bool signal_service = h.id == 0x4000032c;
    const bool set_event = h.id == 0x40000190;
    // xpc_copy_event / xpc_copy_event_entitlements (BackgroundSystemTasks
    // asks for its activity's descriptor): launchd routine 401.
    const bool copy_event = h.id == 0x40000191;
    const bool event_name = h.id == 0x40000192;
    // 21D61 libxpc _xpc_event_publisher_fetch_subscriptions (0x1f1f3175c)
    // and _xpc_event_publisher_arm_poll (a simpleroutine, 0x1f1f31c80).
    const bool fetch_subscriptions = h.id == 0x40000193;
    const bool arm_poll = h.id == 0x10000196;
    // vproc_swap_* (21D61 libxpc 0x1f1f3d9dc), launchd routine 301.
    const bool swap = h.id == 0x4000012d;
    if (!registration && !sessions && !connection_lookup && !check_in && !bootstrap_lookup && !job_attributes && !job_instance &&
        !initialize_domain && !bootstrap_paths && !activate_domain && !service_configuration && !bootstrap_info && !set_bootstrap &&
        !signal_service && !set_event && !copy_event && !event_name && !fetch_subscriptions && !arm_poll && !swap) {
        // 21D61 launchd 0x1000470a8..4713c logs a demux failure and returns
        // without replying (AbortOnUnknownIPC absent from __TEXT,__config,
        // read at 0x100049620). Release at 0x100047420 -> libxpc 0x1f1f3a638.
        if (inline_pipe && launchd_rejects_route(h.id & 0xffffff, std::span(b).subspan(36)))
            return discard_request();
        if (cpu.proc.opts.trace_kernel) {
            // Diagnostics: the request as sent, printable bytes as text.
            std::string dump;
            for (size_t i = 0; i < msg.bytes.size() && i < 512; ++i) {
                const uint8_t v = msg.bytes[i];
                char hex[4];
                std::snprintf(hex, sizeof hex, "%02x", v);
                dump += v >= 0x20 && v < 0x7f ? std::string(1, char(v)) + " " : hex;
                if (i % 32 == 31) dump += "\n  ";
            }
            std::fprintf(stderr, "[bootstrap] message %#x (%zu bytes):\n  %s\n", unsigned(h.id), msg.bytes.size(), dump.c_str());
        }
        return unsupported("message " + std::to_string(h.id));
    }
    const size_t body = complex ? 40 : 24;
    // libxpc sends large dictionaries in a page-rounded Mach OOL buffer.
    // The serialized length excludes the unused tail of the last page.
    const bool ool_dictionary = complex && (initialize_domain || bootstrap_paths || set_bootstrap) &&
        b.size() == 44 && get<uint32_t>(b, 24) == 1 && b[39] == 1 &&
        msg.ool.size() == 1 && msg.ool.front().descriptor_offset == 28;
    const auto& wire = ool_dictionary ? msg.ool.front().data : b;
    const size_t wire_start = ool_dictionary ? 0 : body;
    if (wire.size() < wire_start + 20) return unsupported("truncated XPC envelope");
    const size_t payload_size = get<uint32_t>(wire, wire_start + 12);
    const size_t wire_end = wire_start + 16 + payload_size;
    if (!reply_port || (complex && !registration && !job_attributes && !ool_dictionary) ||
        ((h.bits >> 8) & 0xff) != MAKE_SEND_ONCE || payload_size < 4 ||
        !dictionary_prefix(wire, wire_start) || wire_end > wire.size() ||
        (wire_end != wire.size() && (!ool_dictionary || GuestMemory::page_ceil(wire_end) != wire.size())))
        return unsupported("XPC envelope");
    // xnu-10002.81.5 osfmk/mach/message.h mach_msg_header_t (and one
    // mach_msg_port_descriptor_t for a port reply). 21D61 libxpc
    // xpc_pipe_routine tests reply id 0x20000000 at 0x1f1f4c48c.
    const auto reply_message = launchd_reply;
    const auto answer_poll = [&](const std::shared_ptr<Port>& poll) {
        if (poll && poll->active) enqueue(cpu, poll, reply_message(false, 0, 0));
    };
    if (set_event) {
        // 21D61 launchd routines 400..409 dispatch at 0x10003b704; 400 runs
        // 0x10003c998 for the sender's job. No stream or name, or a
        // descriptor that is not a dictionary, is EINVAL. A matching event of
        // the job (0x10003cb3c) is removed unless the same descriptor comes
        // again; without a descriptor the reply is {token = 0}
        // (0x10003cafc..0x10003cb1c, xpc_dictionary_set_uint64).
        std::string error;
        auto request = LaunchdEventRequest::decode(std::span(wire).subspan(wire_start+12, 4+payload_size), error);
        if (!request) return unsupported(error);
        int64_t result = 0;
        uint64_t token = 0;
        const auto job = domain_->jobs.find(msg.audit[5]);
        if (job == domain_->jobs.end()) result = 113; // 0x10003ca7c
        else if (!request->has_stream || !request->has_name ||
                 (request->descriptor_type && request->descriptor_type != 0xf000)) result = 22;
        else {
            auto& events = domain_->events_for(job->second);
            const auto found = std::find_if(events.begin(), events.end(), [&](const LaunchdEvent& event) {
                return event.stream == request->stream && event.name == request->name;
            });
            if (found != events.end() && request->descriptor_type && found->descriptor == request->descriptor) {
                token = found->token;
            } else if (found != events.end() || request->descriptor_type) {
                // 0x10003c7bc..824 allocates a new domain-wide token, even
                // on replacement. Pending registrations retain token zero.
                if (auto failure = load_launchd_daemons(); !failure.empty()) return unsupported("LaunchDaemons index: " + failure);
                const auto publisher = domain_->event_publishers.find(request->stream);
                if (found != events.end()) events.erase(found);
                if (request->descriptor_type) {
                    if (publisher != domain_->event_publishers.end()) token = domain_->allocate_event_token();
                    events.push_back({request->stream, request->name, std::move(request->descriptor), token});
                }
                if (publisher != domain_->event_publishers.end()) {
                    // 0x10003c420..444 and 0x10003c92c: invalidate the
                    // snapshot and send the outstanding poll reply once.
                    publisher->second.changed = true;
                    answer_poll(std::exchange(publisher->second.poll, {}));
                }
            }
        }
        auto answer = reply_message(false, 1, 20);
        std::memcpy(answer.bytes.data()+44, result ? "error" : "token", 6);
        put<uint32_t>(answer.bytes, 52, result ? 0x3000 : 0x4000);
        put<uint64_t>(answer.bytes, 56, result ? uint64_t(result) : token);
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[bootstrap] event %s/%s %s: error=%lld token=%llu\n", request->stream.c_str(),
                         request->name.c_str(), request->descriptor_type ? "set" : "removed", (long long)result,
                         (unsigned long long)token);
        enqueue(cpu, reply_port, std::move(answer));
        return KERN_SUCCESS;
    }
    if (copy_event) {
        // 21D61 launchd routine 401 (0x10003cba0): the sender's job (none:
        // 113, 0x10003cc2c) and an expected reply (else EINVAL). With
        // "stream" and "name", the job's event of that name (0x10003cb3c;
        // none: ESRCH) is the reply's "event"; with only "stream", a
        // dictionary {name = descriptor} of the stream's events
        // (0x10003ccb8); with neither, {stream = {name = descriptor}}
        // (0x10003cc3c). Include the pending registrations from 400.
        std::string error;
        auto request = LaunchdEventRequest::decode(std::span(wire).subspan(wire_start+12, 4+payload_size), error);
        if (!request) return unsupported(error);
        if (request->descriptor_type) return unsupported("launchd event copy with a descriptor");
        const auto job = domain_->jobs.find(msg.audit[5]);
        std::vector<uint8_t> fields;
        auto word = [&](uint32_t value) {
            const auto at = fields.size();
            fields.resize(at + 4);
            put<uint32_t>(fields, at, value);
        };
        auto key = [&](const std::string& text) {
            const size_t size = text.size() + 1;
            const auto at = fields.size();
            fields.resize(at + ((size + 3) & ~size_t(3)));
            std::memcpy(fields.data() + at, text.c_str(), size);
        };
        // An XPC dictionary: type, byte length after it, entry count.
        auto open_dictionary = [&] { word(0xf000); const auto at = fields.size(); word(0); word(0); return at; };
        auto close_dictionary = [&](size_t at, uint32_t entries) {
            put<uint32_t>(fields, at, uint32_t(fields.size() - at - 4));
            put<uint32_t>(fields, at + 4, entries);
        };
        int64_t result = 0;
        if (job == domain_->jobs.end()) result = 113;
        else if (request->has_stream && request->has_name) {
            const auto& events = domain_->events_for(job->second);
            const auto found = std::find_if(events.begin(), events.end(), [&](const LaunchdEvent& event) {
                return event.stream == request->stream && event.name == request->name;
            });
            if (found == events.end()) result = 3;
            else {
                key("event");
                fields.insert(fields.end(), found->descriptor.begin(), found->descriptor.end());
            }
        } else {
            key("event");
            const auto outer = open_dictionary();
            uint32_t entries = 0;
            std::vector<std::string> streams;
            const auto& events = domain_->events_for(job->second);
            for (const auto& event : events)
                if ((!request->has_stream || event.stream == request->stream) &&
                    std::find(streams.begin(), streams.end(), event.stream) == streams.end())
                    streams.push_back(event.stream);
            for (const auto& stream : streams) {
                size_t inner = outer;
                if (!request->has_stream) { key(stream); inner = open_dictionary(); }
                uint32_t names = 0;
                for (const auto& event : events) {
                    if (event.stream != stream) continue;
                    key(event.name);
                    fields.insert(fields.end(), event.descriptor.begin(), event.descriptor.end());
                    ++names;
                }
                if (!request->has_stream) { close_dictionary(inner, names); ++entries; }
                else entries += names;
            }
            close_dictionary(outer, entries);
        }
        if (result) {
            fields.clear();
            key("error"); word(0x3000);
            fields.resize(fields.size() + 8);
            put<int64_t>(fields, fields.size() - 8, result);
        }
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[bootstrap] event copy %s/%s: error=%lld\n", request->stream.c_str(),
                         request->name.c_str(), (long long)result);
        auto answer = reply_message(false, 1, fields.size());
        std::memcpy(answer.bytes.data() + 44, fields.data(), fields.size());
        enqueue(cpu, reply_port, std::move(answer));
        return KERN_SUCCESS;
    }
    if (swap) {
        // 21D61 launchd routine 301 (0x1000208e8..0x100020d48): with an
        // expected reply (else EINVAL), "outgsk" selects a reader from the
        // table at 0x100020d50. Key 6 (VPROC_GSK_MGR_NAME, 0x1000209c8) is
        // the string "System" for a job of the system domain (0x10002f864
        // compares the domain with 0x100079460); the value is set as "out"
        // of the reply (0x100020cf8..0x100020d18), with no error. An
        // "ingsk" would write first (0x100020b6c). System XPC services
        // belong to this same domain (0x10000dd38..dd94), including jobs
        // that run as mobile. A label or uid cannot establish membership.
        std::string error;
        auto request = LaunchdSwapRequest::decode(std::span(wire).subspan(wire_start+12, 4+payload_size), error);
        if (!request) return unsupported(error);
        const auto sender = domain_->live_tasks.find(msg.audit[5]);
        const auto* task = sender == domain_->live_tasks.end() ? nullptr : sender->second;
        // A bundle's IPAMachServices list can expose test endpoints. It
        // does not turn that process into a loaded LaunchDaemon.
        const auto job = domain_->jobs.find(msg.audit[5]);
        const bool system = task && task->pid_version == msg.audit[7] &&
            ((task->kernel.service_job_ && task->kernel.service_job_->system) ||
             (!task->bundle && job != domain_->jobs.end() && job->second.system_job));
        if (request->outgsk != 6 || request->ingsk || request->has_in || !system)
            return unsupported("vproc swap outgsk " + std::to_string(request->outgsk) + " ingsk " +
                               std::to_string(request->ingsk) + (system ? "" : " outside the system domain"));
        static constexpr char out[] = "out\0System\0";
        auto answer = reply_message(false, 1, 4 + 8 + 8);
        std::memcpy(answer.bytes.data() + 44, out, 4);
        put<uint32_t>(answer.bytes, 48, 0x9000);
        put<uint32_t>(answer.bytes, 52, 7);
        std::memcpy(answer.bytes.data() + 56, out + 4, 7);
        enqueue(cpu, reply_port, std::move(answer));
        return KERN_SUCCESS;
    }
    if (event_name) {
        // 21D61 launchd 402 at 0x10003b768..7dc, 3bb70..8c, 3bbec
        // and 3bc2c. Only the stream owner may resolve a token. Missing
        // tokens with an out-of-date snapshot get 132, otherwise ESRCH.
        std::string error;
        auto request = LaunchdEventRequest::decode(std::span(wire).subspan(wire_start+12, 4+payload_size), error);
        if (!request) return unsupported(error);
        const auto owner = domain_->jobs.find(msg.audit[5]);
        const auto publisher = domain_->event_publishers.find(request->stream);
        const LaunchdEvent* match = nullptr;
        int result = 0;
        if (owner == domain_->jobs.end()) result = 1;
        else if (!request->has_stream || !request->token) result = 22;
        else if (!owner->second.system_job || publisher == domain_->event_publishers.end() ||
                 publisher->second.label != owner->second.label) result = 3;
        else {
            const auto find = [&](const auto& events) {
                for (const auto& e : events)
                    if (e.token == request->token && e.stream == request->stream) match = &e;
            };
            for (const auto& [label, events] : domain_->daemon_events) find(events);
            for (const auto& [pid, job] : domain_->jobs)
                if (!job.system_job && domain_->live_tasks.contains(pid)) find(job.events);
            if (!match) result = publisher->second.changed ? 132 : 3;
        }
        const auto size = match ? match->name.size() + 1 : 0;
        auto answer = reply_message(false, 1, match ? 16 + ((size + 3) & ~size_t(3)) : 20);
        if (match) {
            std::memcpy(answer.bytes.data()+44, "name", 5);
            put<uint32_t>(answer.bytes, 52, 0x9000);
            put<uint32_t>(answer.bytes, 56, uint32_t(size));
            std::memcpy(answer.bytes.data()+60, match->name.c_str(), size);
        } else {
            std::memcpy(answer.bytes.data()+44, "error", 6);
            put<uint32_t>(answer.bytes, 52, 0x3000);
            put<int64_t>(answer.bytes, 56, result);
        }
        enqueue(cpu, reply_port, std::move(answer));
        return KERN_SUCCESS;
    }
    if (arm_poll) {
        // 21D61 launchd routine 406 (0x10003b99c): the sender's job and its
        // publisher for "stream" (none: ESRCH, no reply). A publisher whose
        // subscriptions changed since its fetch is answered at once with an
        // empty reply; otherwise an earlier armed poll is answered and this
        // reply is kept (0x10003bb38..0x10003bb68).
        std::string error;
        auto request = LaunchdEventRequest::decode(std::span(wire).subspan(wire_start+12, 4+payload_size), error);
        if (!request) return unsupported(error);
        const auto job = domain_->jobs.find(msg.audit[5]);
        const auto publisher = request->has_stream ? domain_->event_publishers.find(request->stream)
                                                   : domain_->event_publishers.end();
        if (job == domain_->jobs.end() || !job->second.system_job || publisher == domain_->event_publishers.end() ||
            publisher->second.label != job->second.label)
            return unsupported("event publisher poll without a publisher");
        if (publisher->second.changed) answer_poll(reply_port);
        else answer_poll(std::exchange(publisher->second.poll, reply_port));
        return KERN_SUCCESS;
    }
    if (fetch_subscriptions) {
        // 21D61 launchd routine 403 (0x10003b7e4): the sender's job (none:
        // 1), a "stream" string and an expected reply (else EINVAL). A stream
        // the job already publishes is answered again; a stream claimed by
        // another job is EEXIST (0x10003bdb4). The reply lists every
        // subscription of the registered jobs as its token (uint64) followed
        // by its descriptor, and "initial-load-completed": the jobs are
        // registered here before any of them runs. A live subscriber can
        // be reached via lookup-handle in the 804 handler below.
        std::string error;
        auto request = LaunchdEventRequest::decode(std::span(wire).subspan(wire_start+12, 4+payload_size), error);
        if (!request) return unsupported(error);
        if (auto failure = load_launchd_daemons(); !failure.empty()) return unsupported("LaunchDaemons index: " + failure);
        const auto job = domain_->jobs.find(msg.audit[5]);
        int64_t result = 0;
        if (job == domain_->jobs.end()) result = 1;
        else if (!request->has_stream) result = 22;
        else {
            std::shared_ptr<const LaunchdDaemon> daemon;
            for (const auto& loaded : domain_->loaded_daemons)
                if (loaded->label == job->second.label) daemon = loaded;
            if (!job->second.system_job || !daemon ||
                std::find(daemon->publishes.begin(), daemon->publishes.end(), request->stream) == daemon->publishes.end())
                return unsupported("event publisher for stream " + request->stream + " in job " + job->second.label);
            const auto [owner, first] = domain_->event_publishers.try_emplace(request->stream,
                                                                             IpcDomain::EventPublisher{daemon->label, {}});
            if (!first && owner->second.label != daemon->label) result = 17;
        }
        std::vector<uint8_t> fields;
        auto word = [&](uint32_t value) {
            const auto at = fields.size();
            fields.resize(at + 4);
            put<uint32_t>(fields, at, value);
        };
        auto key = [&](const char* text) {
            const size_t size = std::strlen(text) + 1;
            const auto at = fields.size();
            fields.resize(at + ((size + 3) & ~size_t(3)));
            std::memcpy(fields.data() + at, text, size);
        };
        uint32_t count = 1;
        if (result) {
            key("error"); word(0x3000);
            fields.resize(fields.size() + 8);
            put<int64_t>(fields, fields.size() - 8, result);
        } else {
            key("events"); word(0xe000);
            const auto length_at = fields.size();
            word(0); word(0);
            uint32_t items = 0;
            const auto append = [&](const auto& events) {
                for (const auto& event : events) {
                    if (event.stream != request->stream || !event.token) continue;
                    word(0x4000);
                    fields.resize(fields.size() + 8);
                    put<uint64_t>(fields, fields.size() - 8, event.token);
                    fields.insert(fields.end(), event.descriptor.begin(), event.descriptor.end());
                    items += 2;
                }
            };
            for (const auto& [label, events] : domain_->daemon_events) append(events);
            for (const auto& [pid, subscriber] : domain_->jobs)
                if (!subscriber.system_job && domain_->live_tasks.contains(pid)) append(subscriber.events);
            // 0x10003b910..918 clears the flag after taking the snapshot.
            domain_->event_publishers.at(request->stream).changed = false;
            put<uint32_t>(fields, length_at, uint32_t(fields.size() - length_at - 4));
            put<uint32_t>(fields, length_at + 4, items);
            key("initial-load-completed"); word(0x2000); word(1);
            count = 2;
            if (cpu.proc.opts.trace_kernel)
                std::fprintf(stderr, "[bootstrap] event publisher %s for %s: %u subscriptions\n", request->stream.c_str(),
                             job->second.label.c_str(), items / 2);
        }
        auto answer = reply_message(false, count, fields.size());
        std::memcpy(answer.bytes.data() + 44, fields.data(), fields.size());
        enqueue(cpu, reply_port, std::move(answer));
        return KERN_SUCCESS;
    }
    if (signal_service) {
        // 21D61 launchd dispatch table at 0x10002ebf8, routine 812 ->
        // 0x10003365c. The handler requires a name and signal 1..31,
        // resolves a local job then its parent, returns 113 for no job and
        // ESRCH (3) for a job with no live PID (0x100033818..0x100033828).
        std::string error;
        auto request = LaunchdSignalRequest::decode(std::span(wire).subspan(wire_start+12,4+payload_size), error);
        if (!request) return unsupported(error);
        if (request->type != 5 || request->handle != msg.audit[5] ||
            msg.audit[5] != process_.pid || msg.audit[7] != process_.pid_version)
            return unsupported("signal target domain");
        int result = 0;
        const int32_t signal = int32_t(request->signal); // launchd validates the low 32 bits
        if (!request->has_name || signal < 1 || signal > 31) result = 22;
        else {
            auto local = bundled_services_.find(request->name);
            auto system = domain_->system_bundles.find(request->name);
            auto registered = domain_->services.find(request->name);
            bool found = local != bundled_services_.end() || system != domain_->system_bundles.end() ||
                         registered != domain_->services.end() || shim_services_.contains(request->name);
            uint32_t target_pid = 0;
            // 21D61 xpc_connection_kill (0x1f1f34830..0x1f1f348ac)
            // addresses an instance as "%s.%s": service name plus its UUID.
            // Resolve that job exactly; neither miss it nor signal siblings.
            auto instance_matches = [&](const IpcDomain::ServiceKey& key) {
                if (!key.second) return key.first == request->name;
                std::string name = key.first + ".";
                constexpr char hex[] = "0123456789abcdef";
                for (unsigned i=0; i<16; ++i) {
                    if (i==4 || i==6 || i==8 || i==10) name += '-';
                    name += hex[(*key.second)[i] >> 4];
                    name += hex[(*key.second)[i] & 15];
                }
                if (name.size() != request->name.size() || !request->name.starts_with(key.first + ".")) return false;
                for (size_t i=key.first.size()+1; i<name.size(); ++i) {
                    char ch = request->name[i];
                    if (ch >= 'A' && ch <= 'F') ch += 'a'-'A';
                    if (ch != name[i]) return false;
                }
                return true;
            };
            for (const auto* instances : {&service_instances_, &domain_->system_instances})
                for (const auto& [key, instance] : *instances) {
                    if (!instance_matches(key)) continue;
                    found = true;
                    target_pid = instance.listener->service_job_pid;
                }
            if (!found) result = 113;
            else {
                uint32_t pid = target_pid;
                if (!pid && registered != domain_->services.end()) pid = registered->second->service_job_pid;
                if (auto shim = shim_services_.find(request->name); shim != shim_services_.end())
                    pid = shim->second->service_job_pid;
                if (registered != domain_->services.end() && !pid)
                    return unsupported("signal to registered service without a job " + request->name);
                result = 3;
                if (const auto live = domain_->live_tasks.find(pid); live != domain_->live_tasks.end()) {
                    // 21D61 launchd 0x1000337ac..7c0 calls kill(2) as pid 1.
                    // Use the same psignal_internal path as kill (kern_sig.c),
                    // including NOTE_SIGNAL, masks and caught dispositions.
                    Process* target = live->second;
                    std::unique_lock signal_lock(target->kernel.bsd_mutex);
                    const auto posted = target->kernel.post_signal_locked(signal, nullptr);
                    signal_lock.unlock();
                    if (posted == HostSignal::unscheduled && !target->exiting)
                        return unsupported("service signal event notification");
                    if (posted == HostSignal::terminates) {
                        // request_exit wakes waits under this lock. The launcher
                        // retains the Process while the lock is dropped.
                        lock.unlock();
                        target->request_signal_exit(signal);
                        lock.lock();
                    }
                    std::fprintf(stderr, "[service-signal] pid=%u signal=%d name=%s\n",
                                 pid, signal, request->name.c_str());
                    result = 0;
                }
            }
        }
        auto answer = reply_message(false, 1, 20);
        std::memcpy(answer.bytes.data()+44,"error",6);
        put<uint32_t>(answer.bytes,52,0x3000);
        put<int64_t>(answer.bytes,56,result);
        enqueue(cpu,reply_port,std::move(answer));
        return KERN_SUCCESS;
    }
    if (set_bootstrap) {
        // 21D61 launchd 0x1000264e4 selects a job, then 0x100027a68
        // requires an application service domain (125 otherwise) and its
        // creator PID (EPERM otherwise). 0x100027ad4 retains "bootstrap";
        // omission clears the previous value. The template owns this value,
        // and 711 reads it through the instance's parent at 0x100027bac.
        std::string error;
        auto request = LaunchdBootstrapRequest::decode(std::span(wire).subspan(wire_start+12,4+payload_size),error);
        if (!request) return unsupported(error);
        int result = 0;
        std::shared_ptr<std::vector<uint8_t>> storage;
        if (request->self) {
            if (!service_job_ || service_job_->system) result = 125;
            else if (service_creator_[5] != msg.audit[5]) result = 1;
            else storage = service_listener_->launchd_bootstrap;
        } else {
            if (request->type != 5 || request->handle != msg.audit[5] ||
                msg.audit[5] != process_.pid || msg.audit[7] != process_.pid_version)
                return unsupported("bootstrap update target domain");
            if (!bundled_services_.contains(request->name))
                result = domain_->system_bundles.contains(request->name) ? 125 : 113;
            else {
                auto& current = service_bootstraps_[request->name];
                if (!current) current = std::make_shared<std::vector<uint8_t>>();
                storage = current;
            }
        }
        if (!result) {
            if (!storage) return unsupported("bootstrap update storage for service job");
            *storage = std::move(request->bootstrap);
        }
        LaunchdBootstrapRequest::trace("710",process_.pid,msg.audit[5],request->name,storage.get(),result,process_.exiting);
        auto answer = reply_message(false,result ? 1 : 0,result ? 20 : 0);
        if (result) {
            std::memcpy(answer.bytes.data()+44,"error",6);
            put<uint32_t>(answer.bytes,52,0x3000);
            put<int64_t>(answer.bytes,56,result);
        }
        enqueue(cpu,reply_port,std::move(answer));
        return KERN_SUCCESS;
    }
    if (service_configuration || bootstrap_info) {
        // 21D61 libxpc _xpc_main+0x92c sends type=6, self=true. launchd
        // 0x1000281ac checks the owner PID and 0x100028204..0x100028248
        // returns the stored XPCService dictionary and its bundle identifier.
        // Jobs started without a service definition get an empty dictionary.
        const unsigned field_count = bootstrap_info ? 3 : 2;
        if (complex || msg.audit[5] != process_.pid || msg.audit[7] != process_.pid_version ||
            get<uint32_t>(b, body+16) != field_count || b.size() != body+20+(bootstrap_info ? 56 : 36))
            return unsupported("service configuration for an unknown job");
        size_t pos = body+20;
        bool self = false, job = false, handle = false;
        for (unsigned i = 0; i < field_count; ++i) {
            if (pos+16 > b.size()) return unsupported("truncated service configuration request");
            if (!self && !std::memcmp(b.data()+pos,"self\0",5) && get<uint32_t>(b,pos+8)==0x2000 &&
                get<uint32_t>(b,pos+12)==1) { self = true; pos += 16; }
            else if (!job && pos+20 <= b.size() && !std::memcmp(b.data()+pos,"type\0",5) &&
                     get<uint32_t>(b,pos+8)==0x4000 && get<uint64_t>(b,pos+12)==(bootstrap_info ? 5 : 6)) { job = true; pos += 20; }
            else if (bootstrap_info && !handle && pos+20 <= b.size() && !std::memcmp(b.data()+pos,"handle\0",7) &&
                     get<uint32_t>(b,pos+8)==0x4000 && get<uint64_t>(b,pos+12)==msg.audit[5]) { handle = true; pos += 20; }
            else return unsupported("service configuration request fields");
        }
        if (bootstrap_info) {
            // libxpc 21D61 0x1f1f39038 sends {type=5, handle=getpid(), self=true}.
            // launchd 0x100027b40 returns 125 for a job outside an application
            // service domain. Otherwise it copies the domain creator's audit
            // token and includes "bootstrap" only if the job was given one.
            if (!service_job_ || service_job_->system) {
                auto answer = reply_message(false, 1, 20);
                std::memcpy(answer.bytes.data()+44, "error", 6);
                put<uint32_t>(answer.bytes,52,0x3000);
                put<int64_t>(answer.bytes,56,125);
                enqueue(cpu,reply_port,std::move(answer));
            } else {
                // _xpc_data_serialize 0x1f1f38080 encodes short data inline.
                const auto& saved = service_listener_->launchd_bootstrap;
                LaunchdBootstrapRequest::trace("711",process_.pid,service_creator_[5],service_job_->identifier,
                                               saved.get(),0,process_.exiting);
                const size_t extra = saved && !saved->empty() ? 12 + saved->size() : 0;
                auto answer = reply_message(false, extra ? 2 : 1, 16 + sizeof(service_creator_) + extra);
                std::memcpy(answer.bytes.data()+44, "creator", 8);
                put<uint32_t>(answer.bytes,52,0x8000);
                put<uint32_t>(answer.bytes,56,sizeof(service_creator_));
                std::memcpy(answer.bytes.data()+60,service_creator_.data(),sizeof(service_creator_));
                if (extra) {
                    std::memcpy(answer.bytes.data()+92,"bootstrap",10);
                    std::memcpy(answer.bytes.data()+104,saved->data(),saved->size());
                }
                enqueue(cpu,reply_port,std::move(answer));
            }
            return KERN_SUCCESS;
        }
        if (!service_job_) {
            enqueue(cpu,reply_port,reply_message(false,0,0));
            return KERN_SUCCESS;
        }
        std::vector<uint8_t> fields;
        auto word = [&](uint32_t value) {
            const auto at = fields.size();
            fields.resize(at + 4);
            put<uint32_t>(fields,at,value);
        };
        auto string = [&](const std::string& value) {
            const auto at = fields.size();
            fields.resize(at + ((value.size()+4) & ~size_t(3)));
            std::memcpy(fields.data()+at,value.c_str(),value.size()+1);
        };
        auto string_field = [&](const std::string& key, const std::string& value) {
            string(key); word(0x9000); word(uint32_t(value.size()+1)); string(value);
        };
        string_field("identifier", service_job_->identifier);
        string("xpcservice-dict"); word(0xf000);
        const auto count_at = fields.size();
        word(0); word(uint32_t(service_job_->configuration.size()) + service_job_->unmanaged_unreported +
                      service_job_->environment.has_value());
        if (service_job_->environment) {
            // 718 returns the original nested XPCService property, not
            // the environment inherited from the guest account.
            string("EnvironmentVariables"); word(0xf000);
            const auto nested = fields.size();
            word(0); word(uint32_t(service_job_->environment->size()));
            for (const auto& [name, value] : *service_job_->environment) string_field(name, value);
            put<uint32_t>(fields,nested,uint32_t(fields.size()-nested-4));
        }
        if (service_job_->unmanaged_unreported) {
            // Return the original nested XPCService property in routine 718.
            // Inline XPC v5 dictionaries count from the field-count word.
            string("_AdditionalProperties"); word(0xf000);
            const auto outer = fields.size();
            word(0); word(1);
            string("RunningBoard"); word(0xf000);
            const auto inner = fields.size();
            word(0); word(2);
            string("Managed"); word(0x2000); word(0);
            string("Reported"); word(0x2000); word(0);
            put<uint32_t>(fields,inner,uint32_t(fields.size()-inner-4));
            put<uint32_t>(fields,outer,uint32_t(fields.size()-outer-4));
        }
        for (const auto& [key, property] : service_job_->configuration) {
            if (const auto* text = std::get_if<std::string>(&property)) string_field(key,*text);
            else {
                string(key); word(0x2000); word(std::get<bool>(property) ? 1 : 0);
            }
        }
        put<uint32_t>(fields,count_at,uint32_t(fields.size()-count_at-4));
        auto answer = reply_message(false,2,fields.size());
        std::memcpy(answer.bytes.data()+44,fields.data(),fields.size());
        enqueue(cpu, reply_port, std::move(answer));
        return KERN_SUCCESS;
    }
    if (initialize_domain || bootstrap_paths || activate_domain) {
        // 21D61 libxpc 0x1f1f42a6c..0x1f1f42b04 sends domain type 5
        // and its own PID. launchd 0x1000327ac checks the creator audit PID
        // and exec generation before installing the environment and paths.
        auto request = LaunchdProcessDomain::decode(std::span(wire).subspan(wire_start + 12, 4 + payload_size), initialize_domain);
        if (!request) return unsupported("invalid or unsupported process-domain configuration");
        if (request->type != 5 || request->handle != msg.audit[5] ||
            msg.audit[5] != process_.audit_token[5] || msg.audit[7] != process_.audit_token[7])
            return unsupported("process-domain configuration for a different job");
        auto reply_error = [&](int error) {
            auto answer = reply_message(false, error ? 1 : 0, error ? 20 : 0);
            if (error) {
                std::memcpy(answer.bytes.data() + 44, "error", 6);
                put<uint32_t>(answer.bytes, 52, 0x3000);
                put<int64_t>(answer.bytes, 56, error);
            }
            enqueue(cpu, reply_port, std::move(answer));
            return KERN_SUCCESS;
        };
        if (activate_domain || (bootstrap_paths && request->has_paths)) {
            // 21D61 0x10003597c consumes the paths saved by 802 once.
            // 800 triggers this before its explicit scan, and 803 accepts
            // EALREADY on a subsequent call. Initial path errors are asynchronous.
            if (process_domain_ && process_domain_->has_paths) {
                std::map<std::string, int64_t> initial_errors;
                auto missing = discover_launchd_services(cpu.proc, process_domain_->paths,
                    domain_->library_tree, bundled_services_, domain_->system_bundles, initial_errors);
                if (!missing.empty()) return unsupported(missing);
                process_domain_->paths.clear();
                process_domain_->has_paths = false;
            }
            if (activate_domain) return reply_error(process_domain_ ? 0 : 131);
        }
        if (bootstrap_paths) {
            // 21D61 launchd 0x1000323cc returns an empty reply when the
            // caller omitted paths. A supplied dictionary runs a bundle scan.
            if (!request->has_paths) {
                enqueue(cpu, reply_port, reply_message(false, 0, 0));
                return KERN_SUCCESS;
            }
            std::map<std::string, int64_t> errors;
            auto missing = discover_launchd_services(cpu.proc, request->paths, domain_->library_tree, bundled_services_,
                                                    domain_->system_bundles, errors);
            if (!missing.empty()) return unsupported(missing);
            // launchd 0x1000175ac..75e4 replies with a signed bootstrap-error
            // and a dictionary of per-path errors, including for an empty scan.
            // 0x100018818 records one signed error per failed path for an
            // unrestricted sender; multiple failed paths produce error 133.
            // This guest has no Seatbelt credential label (bsd.cpp sandbox_query).
            size_t error_bytes = 0;
            for (const auto& [path, error] : errors) error_bytes += ((path.size()+4) & ~size_t(3)) + 12;
            auto answer = reply_message(false, 2, 48 + error_bytes);
            auto& out = answer.bytes;
            std::memcpy(out.data() + 44, "bootstrap-error", 16);
            put<uint32_t>(out, 60, 0x3000);
            put<int64_t>(out, 64, errors.empty() ? 0 : errors.size() == 1 ? errors.begin()->second : 133);
            std::memcpy(out.data() + 72, "errors", 7);
            put<uint32_t>(out, 80, 0xf000);
            put<uint32_t>(out, 84, uint32_t(4 + error_bytes));
            put<uint32_t>(out, 88, uint32_t(errors.size()));
            size_t pos = 92;
            for (const auto& [path, error] : errors) {
                std::memcpy(out.data() + pos, path.c_str(), path.size() + 1);
                pos += (path.size()+4) & ~size_t(3);
                put<uint32_t>(out, pos, 0x3000);
                put<int64_t>(out, pos + 4, error);
                pos += 12;
            }
            enqueue(cpu, reply_port, std::move(answer));
            return KERN_SUCCESS;
        }
        const bool exists = process_domain_.has_value();
        if (!exists) process_domain_ = std::move(request);
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[bootstrap] process domain pid=%u paths=%zu environment=%zu error=%d\n",
                         msg.audit[5], process_domain_->paths.size(), process_domain_->environment.size(), exists ? 37 : 0);
        return reply_error(exists ? 37 : 0);
    }
    if (sessions) {
        // 21D61 launchd (UUID 4240A0CE-AD4F-3AB9-A25A-C210C8E3E55D)
        // 0x10003cf00 dispatches 904 to 0x10003d134. The daemon sets
        // enabled=true. With no foreground user domain it retains (uid_t)-101;
        // when there is no per-pid or current session object it returns uid 0.
        if (b.size() != body + 20 || get<uint32_t>(b, body+16))
            return unsupported("user sessions query with additional fields");
        auto answer = reply_message(false, 3, 68);
        auto& out = answer.bytes;
        size_t pos = body + 20;
        auto key = [&](const char* name, uint32_t type) {
            size_t n = std::strlen(name) + 1;
            std::memcpy(out.data() + pos, name, n);
            pos += (n + 3) & ~size_t(3);
            put<uint32_t>(out, pos, type);
            pos += 4;
        };
        // 21D61 libxpc _xpc_bool_serialize 0x1f1f306bc and
        // _xpc_user_sessions_info_routine 0x1f1f39578..0x1f1f395b0.
        key("enabled", 0x2000);
        put<uint32_t>(out, pos, 1);
        pos += 4;
        key("foreground_uid", 0x4000);
        // launchd 0x10003d16c..0x10003d180 checks operation 6 on the
        // foreground domain (0x10002ffdc) and then answers its handle. The
        // domain is an iOSUser session: 0x1000403c4 matches its vtable and
        // session type, 0x1000296c8 sends it to 0x10002942c, and that table
        // permits operation 6 for every caller (0x100029518). The real-uid
        // comparison at 0x10002984c is only for other user domains.
        // 0x10003d198..1b8 looks up the job by sender pid, independently
        // of the foreground user. A System job has no user session (0).
        // 21D61 CFPrefsDaemon initWithRole:testMode: (0x187f4f51c)
        // selects the system listener on exactly that answer.
        // xnu-10002.81.5 bsd/kern/kern_prot.c: proc_calc_audit_token sets val[5] to the PID.
        const auto& sender = process_.audit_token;
        uint32_t foreground_uid = uint32_t(-101), session_uid = 0;
        if (foreground_domain_) {
            foreground_uid = foreground_domain_->handle;
            if (!process_.system_session && foreground_domain_->job_pid == sender[5])
                session_uid = foreground_domain_->session_uid;
        }
        put<uint64_t>(out, pos, foreground_uid);
        pos += 8;
        key("session_uid", 0x4000);
        put<uint64_t>(out, pos, session_uid);
        if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[bootstrap] user sessions: foreground=%u session=%u\n",
                                                    foreground_uid, session_uid);
        enqueue(cpu, reply_port, std::move(answer));
        return KERN_SUCCESS;
    }
    if (job_instance) {
        // 21D61 libxpc 0x1f1f3931c asks launchd for a job's instance by PID.
        // 720 -> 0x1000207c0 -> 0x10002826c: a normal job gets an empty
        // dictionary. Only a multiple-instance job has an "instance" UUID.
        if (complex || b.size() != body + 36 || get<uint32_t>(b, body+16) != 1 ||
            std::memcmp(b.data() + body+20, "pid\0", 4) || get<uint32_t>(b, body+24) != 0x3000)
            return unsupported("job instance request other than by pid");
        // 0x100026608..620 resolves the low word in the live pid index.
        // jobs also contains historical records after terminate_space.
        const auto pid = get<uint32_t>(b, body+28);
        const auto live = domain_->live_tasks.find(pid);
        if (!pid) return unsupported("job instance without a target pid");
        if (live == domain_->live_tasks.end() || !domain_->jobs.contains(pid)) {
            auto answer = reply_message(false, 1, 20);
            std::memcpy(answer.bytes.data() + 44, "error", 6);
            put<uint32_t>(answer.bytes, 52, 0x3000);
            put<int64_t>(answer.bytes, 56, 113); // 0x10002661c: no such job
            enqueue(cpu, reply_port, std::move(answer));
        } else if (const auto& uuid = live->second->kernel.service_instance_) {
            auto answer = reply_message(false, 1, 32);
            std::memcpy(answer.bytes.data() + 44, "instance", 9);
            put<uint32_t>(answer.bytes, 56, 0xa000); // libxpc UUID, as in 804
            std::memcpy(answer.bytes.data() + 60, uuid->data(), uuid->size());
            enqueue(cpu, reply_port, std::move(answer));
        } else enqueue(cpu, reply_port, reply_message(false, 0, 0));
        return KERN_SUCCESS;
    }
    if (job_attributes) {
        // The request names the target by "service-port", "pid" or
        // type/handle/name (0x1f1f33b20..0x1f1f33be0). A peer connection
        // carries the peer's audit PID: {"pid": int64}. A named connection
        // carries its service port: {"service-port": mach_send}, one copied
        // send right; launchd answers for the job that declared that endpoint.
        int64_t pid = 0;
        if (complex) {
            if (get<uint32_t>(b, 24) != 1 || b[39] != 0 || b[38] != PORT_SEND || b.size() != body + 20 + 20 ||
                get<uint32_t>(b, body+16) != 1 || std::memcmp(b.data() + body + 20, "service-port\0", 13) ||
                get<uint32_t>(b, body+36) != 0xd000)
                return unsupported("job attributes request descriptor");
            const uint32_t name = get<uint32_t>(b, 28);
            auto* e = entry(name);
            if (!e || !e->port) return MACH_SEND_INVALID_RIGHT;
            pid = e->port->service_job_pid;
            // The kernel copy of the send right ends with this request.
            port_deallocate(task_port_, name);
        } else {
            if (b.size() != body + 20 + 16 || get<uint32_t>(b, body+16) != 1 ||
                std::memcmp(b.data() + body + 20, "pid\0", 4) || get<uint32_t>(b, body+24) != 0x3000)
                return unsupported("job attributes request other than by pid or service port");
            pid = get<int64_t>(b, body+28);
        }
        auto job = pid > 0 ? domain_->jobs.find(uint32_t(pid)) : domain_->jobs.end();
        // xpc_object serialization (dyld/libxpc wire format used throughout
        // this function): key, 4-byte aligned; type; payload.
        std::vector<uint8_t> attrs;
        auto key = [&](const char* name, uint32_t type) {
            const size_t n = std::strlen(name) + 1, at = attrs.size();
            attrs.resize(at + ((n + 3) & ~size_t(3)) + 4);
            std::memcpy(attrs.data() + at, name, n);
            put<uint32_t>(attrs, attrs.size() - 4, type);
        };
        auto string = [&](const char* name, const std::string& value) {
            key(name, 0x9000);
            const size_t n = value.size() + 1, at = attrs.size();
            attrs.resize(at + 4 + ((n + 3) & ~size_t(3)));
            put<uint32_t>(attrs, at, uint32_t(n));
            std::memcpy(attrs.data() + at + 4, value.c_str(), n);
        };
        uint32_t count = 0;
        if (job != domain_->jobs.end()) {
            // launchd 0x1000222f0 builds the attributes. This job model
            // carries bundle-id (job+0x240, only when set), path (absolute
            // program, job+0x170), label and program; the remaining
            // attributes (launch flags, priorities, additional properties)
            // have no source in the runner and are omitted, not invented.
            if (!job->second.bundle_id.empty()) { string("bundle-id", job->second.bundle_id); ++count; }
            if (job->second.program.starts_with('/')) { string("path", job->second.program); ++count; }
            string("label", job->second.label); ++count;
            string("program", job->second.program); ++count;
        }
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[bootstrap] job attributes pid=%lld -> %s\n", (long long)pid,
                         job == domain_->jobs.end() ? "no job" : job->second.label.c_str());
        constexpr size_t rb = 24; // the reply carries no descriptor
        if (job == domain_->jobs.end()) {
            // The dispatcher finds no job for the PID: ESRCH as an int64 error.
            auto answer = reply_message(false, 1, 20);
            std::memcpy(answer.bytes.data() + rb + 20, "error", 6);
            put<uint32_t>(answer.bytes, rb+28, 0x3000);
            put<int64_t>(answer.bytes, rb+32, 3);
            enqueue(cpu, reply_port, std::move(answer));
            return KERN_SUCCESS;
        }
        // 0x100027ca8: xpc_dictionary_set_value(reply, "attrs", attributes).
        auto answer = reply_message(false, 1, 12 + 8 + attrs.size());
        auto& out = answer.bytes;
        std::memcpy(out.data() + rb + 20, "attrs", 6);
        put<uint32_t>(out, rb+28, 0xf000);
        put<uint32_t>(out, rb+32, uint32_t(4 + attrs.size()));
        put<uint32_t>(out, rb+36, count);
        std::memcpy(out.data() + rb + 40, attrs.data(), attrs.size());
        enqueue(cpu, reply_port, std::move(answer));
        return KERN_SUCCESS;
    }
    uint32_t port_name = 0;
    if (complex) {
        if (get<uint32_t>(b, 24) != 1 || b[39] != 0 || b[38] != PORT_SEND) return unsupported("register descriptor");
        port_name = get<uint32_t>(b, 28);
    }
    size_t at = body + 20;
    std::string name;
    std::set<std::string> keys;
    uint64_t flags = 0, lookup_handle = 0;
    uint64_t domain_type = 0, domain_handle = 0;
    std::optional<std::array<uint8_t, 16>> instance_id;
    const auto count = get<uint32_t>(b, body+16);
    for (uint32_t i = 0; i < count; ++i) {
        if (at >= b.size()) return unsupported("truncated lookup key");
        const auto end = std::find(b.begin() + at, b.end(), uint8_t(0));
        if (end == b.end()) return unsupported("unterminated lookup key");
        const std::string key(b.begin() + at, end);
        if (!keys.insert(key).second) return unsupported("duplicate XPC field " + key);
        at = (size_t(end - b.begin()) + 4) & ~size_t(3);
        if (at + 4 > b.size()) return unsupported("truncated lookup type");
        const auto type = get<uint32_t>(b, at);
        at += 4;
        if (key == "name" && type == 0x9000) {
            if (at + 4 > b.size()) return unsupported("truncated service name length");
            const size_t size = get<uint32_t>(b, at);
            at += 4;
            if (size < 2 || size > b.size() - at || b[at + size - 1] || !name.empty() ||
                std::memchr(b.data() + at, 0, size - 1)) return unsupported("invalid service name");
            name.assign(reinterpret_cast<const char*>(b.data() + at), size - 1);
            at += (size + 3) & ~size_t(3);
        } else if (((key == "handle" || key == "type" || key == "flags") && type == 0x4000) ||
                   (connection_lookup && key == "lookup-handle" && type == 0x4000) ||
                   (!check_in && !registration && !connection_lookup && key == "targetpid" && type == 0x3000)) {
            if (at + 8 > b.size()) return unsupported("truncated " + key);
            const auto v = get<uint64_t>(b, at);
            if (key == "flags") flags = v;
            else if (key == "type") domain_type = v;
            else if (key == "handle") domain_handle = v;
            else if (key == "lookup-handle") lookup_handle = v;
            else if (v != 0)
                return unsupported("domain field " + key + "=" + std::to_string(v));
            at += 8;
        } else if ((connection_lookup || bootstrap_lookup) && key == "instance" && type == 0xa000) {
            // launchd 804 0x100032b48 reads the 16-byte UUID and passes it to
            // lookup along with the flags. 207 supplies a zero UUID for an ordinary name.
            if (at + 16 > b.size()) return unsupported("truncated service instance");
            std::array<uint8_t, 16> id;
            std::memcpy(id.data(), b.data()+at, id.size());
            if (connection_lookup || std::any_of(id.begin(),id.end(),[](uint8_t v) { return v != 0; }))
                instance_id = id;
            at += 16;
        } else if (registration && complex && key == "port" && type == 0xd000) {
            // This object consumes the next descriptor, with no inline payload.
        } else return unsupported("lookup field " + key);
    }
    if (at != b.size() || name.empty() || !keys.contains("type") || !keys.contains("handle") ||
        !keys.contains("flags") || (connection_lookup && !keys.contains("lookup-handle")) ||
        (complex != keys.contains("port"))) return unsupported("XPC dictionary");
    const bool event_lookup = connection_lookup && (flags & 0x10);
    if (lookup_handle && !event_lookup) return unsupported("non-event lookup-handle " + std::to_string(lookup_handle));
    if (event_lookup && cpu.proc.opts.trace_kernel)
        std::fprintf(stderr, "[bootstrap] event lookup %s type=%llu handle=%llu flags=%#llx token=%llu\n", name.c_str(),
                     (unsigned long long)domain_type, (unsigned long long)domain_handle,
                     (unsigned long long)flags, (unsigned long long)lookup_handle);
    // 21D61 libxpc 0x1f1f2a538..0x1f1f2a550 sends type and handle.
    // launchd 804 (0x100032a60..0x100032a8c) checks operation 6 on an
    // explicitly selected domain. For the iOSUser session domain
    // 0x1000296c8 dispatches to 0x10002942c, which permits operation 6
    // for any caller (0x100029518); root daemons look up services there too.
    // 21D61 launchd 207 at 0x100038998 checks the same domain operation
    // 6 at 0x100038a04..0x100038a28 before invoking the common lookup.
    const bool current_user_lookup = (connection_lookup || bootstrap_lookup) && domain_type == 2 && foreground_domain_ &&
        domain_handle == foreground_domain_->handle;
    // 21D61 launchd 804 resolves the explicitly selected domain before
    // walking its parent chain (0x100032a60, 0x100035d34..0x100035d68).
    // Bind type 5 to the initialized job and its original audit generation.
    const bool own_process_lookup = connection_lookup && domain_type == 5 && process_domain_ &&
        domain_handle == process_domain_->handle && domain_handle == msg.audit[5] &&
        msg.audit[5] == process_.audit_token[5] && msg.audit[7] == process_.audit_token[7];
    // 21D61 launchd 804 (0x100032b48..b68): bit 2 selects a persistent
    // instance, bit 5 a one-shot instance. Both take the 16-byte instance key.
    const bool instance_lookup = own_process_lookup && (flags == 4 || flags == 32);
    if (instance_id && !instance_lookup)
        return unsupported("instance lookup flags " + std::to_string(flags) + " for " + name);
    if (!current_user_lookup && !own_process_lookup &&
        (domain_type != (check_in && !bootstrap_check_in ? 6 : 7) || domain_handle != 0))
        return unsupported("domain type=" + std::to_string(domain_type) + " handle=" + std::to_string(domain_handle) +
                           " for " + name + " (flags=" + std::to_string(flags) + ")");
    if (check_in) {
        // launchd 0x100036bec: bit 9 suppresses the non-launching attribute check.
        // Bit 8 requests a non-launching listener (0x100036bf8).
        // Bit 4 is a check-in of an endpoint the job did not declare (below).
        // Bit 1 is a pid-local registration (below); it takes no other bit.
        if ((flags & ~uint64_t(0x300)) && flags != 2 && flags != 0x10 && flags != 0x210)
            return unsupported("check-in flags " + std::to_string(flags) + " for " + name);
    } else if (flags && !instance_lookup && !(event_lookup && flags == 0x10) &&
               !((connection_lookup || bootstrap_lookup) && flags == 0x200) &&
               !(connection_lookup && (flags & ~uint64_t(0x380)) == 0) && (registration || flags != 8)) {
        return unsupported("flags " + std::to_string(flags) + " for " + name +
                           " (request " + std::to_string(h.id) + ")");
    }

    // Apple launchd src/core.c job_mig_register2/job_mig_look_up2 and
    // liblaunch/bootstrap{,_priv}.h, single job with no Seatbelt label.
    // 21D61 libxpc reads the reply's int64 error at 0x1f1f29ea0 and maps
    // ESRCH-domain error 124 to BOOTSTRAP_UNKNOWN_SERVICE at 0x1f1f3e0f4.
    const auto shim_service = shim_services_.find(name);
    auto service = domain_->services.find(name);
    auto bundled = bundled_services_.find(name);
    const bool local_bundle = (own_process_lookup || (connection_lookup && domain_type == 7 &&
        service == domain_->services.end() && shim_service == shim_services_.end())) && bundled != bundled_services_.end();
    auto system = domain_->system_bundles.find(name);
    const bool system_bundle = (connection_lookup || bootstrap_lookup) && system != domain_->system_bundles.end() &&
        service == domain_->services.end() && shim_service == shim_services_.end();
    // 21D61 launchd 804 0x100036488..49c, 0x10003652c..530:
    // bit 7 requests a non-launching endpoint, bit 9 skips the check.
    const auto mismatch = [&](bool non_launching) {
        return (connection_lookup || bootstrap_lookup) && !(flags & 0x200) && bool(flags & 0x80) != non_launching;
    };
    const auto lookup_error = [&](int64_t error) {
        auto answer = reply_message(false, 1, 20);
        std::memcpy(answer.bytes.data() + 44, "error", 6);
        put<uint32_t>(answer.bytes, 52, 0x3000);
        put<int64_t>(answer.bytes, 56, error);
        enqueue(cpu, reply_port, std::move(answer));
        return KERN_SUCCESS;
    };
    if (mismatch(false) && !(flags & 0x100) && (local_bundle || system_bundle))
        return lookup_error(3); // ESRCH without instantiating a bundle
    if (instance_lookup && !instance_id) return lookup_error(22); // EINVAL before resolution, 0x100032c58
    if (own_process_lookup && !local_bundle) {
        // The global registry also contains ports from peer jobs. Only
        // established ancestor (system) endpoints can be resolved here.
        if (service != domain_->services.end() && service->second->active && !service->second->system_domain)
            return unsupported("process-domain owner for registered service " + name);
    }
    // launchd 0x1000362a8..0x1000362dc searches from the selected domain.
    // This registration table predates domain-scoped names. We can resolve
    // absence across all domains. For a live name we need its owning domain.
    bool in_system_domain = service != domain_->services.end() && service->second->system_domain;
    if (current_user_lookup && service != domain_->services.end() && service->second->active && !in_system_domain)
        return unsupported("user-domain owner for registered service " + name);
    if (service != domain_->services.end() && !service->second->active) {
        if (service->second->service_job_pid) return unsupported("managed service relaunch");
        domain_->services.erase(service);
        service = domain_->services.end();
    }
    // launchd loads every LaunchDaemons job at boot with its MachServices
    // endpoints and starts the job on demand. Here a job starts at the first
    // lookup of one of its names, before the reply, which is when the client
    // would first message it. Only jobs whose needs this device has been
    // brought up for are started (startable_daemon); the others stay
    // unregistered, as before this index existed.
    if (service == domain_->services.end() && shim_service == shim_services_.end() && !local_bundle && !system_bundle &&
        !check_in && !registration && !instance_lookup && !event_lookup && (connection_lookup || bootstrap_lookup)) {
        if (auto failure = load_launchd_daemons(); !failure.empty())
            return unsupported("LaunchDaemons index: " + failure);
        const auto found = domain_->daemons->find(name);
        auto daemon = found == domain_->daemons->end() ? nullptr : found->second;
        if (daemon && !process_.foreground_application && client_demand_only(daemon->label) &&
            !daemon->non_launching.contains(name) && !domain_->daemon_jobs.contains(daemon->label)) daemon.reset();
        // Only the Intents endpoint should bring up assistantd. In particular,
        // probes for dictation should not start it on a device without Siri.
        if (daemon && daemon->label == "com.apple.assistantd" && name != "com.apple.siri.vocabularyupdates")
            daemon.reset();
        // 21D61 launchd 0x100036400..434 checks the owning job before
        // comparing attributes (0x100036488) or vending a port (0x1000364a8).
        // A declared but unstarted MachService cannot belong to the caller.
        if (daemon && connection_lookup && (flags & 0x100) && startable_daemon(*domain_, daemon->label))
            return lookup_error(1); // EPERM
        if (daemon && !startable_daemon(*domain_, daemon->label) && held_endpoint(name)) {
            auto port = std::make_shared<Port>();
            port->send_rights = port->make_send_count = 1; // the registry's
            port->system_domain = true;
            service = domain_->services.emplace(name, std::move(port)).first;
            in_system_domain = true;
            if (cpu.proc.opts.trace_kernel)
                std::fprintf(stderr, "[bootstrap] %s is held for LaunchDaemon %s, which is not started here\n",
                             name.c_str(), daemon->label.c_str());
        } else if (daemon && !startable_daemon(*domain_, daemon->label)) {
            if (cpu.proc.opts.trace_kernel)
                std::fprintf(stderr, "[bootstrap] %s belongs to LaunchDaemon %s, which is not started here\n",
                             name.c_str(), daemon->label.c_str());
        } else if (daemon) {
            const bool passive = daemon->non_launching.contains(name);
            if (mismatch(passive)) return lookup_error(connection_lookup ? 3 : 1102);
            if (!daemon->unsupported.empty())
                return unsupported("LaunchDaemon " + daemon->label + ": " + daemon->unsupported);
            if (passive) {
                // launchd 0x100048690..6b8 skips the demand watch. Keep
                // the receive right until another endpoint starts the job.
                auto port = std::make_shared<Port>();
                port->non_launching = port->system_domain = true;
                port->send_rights = port->make_send_count = 1;
                domain_->services.emplace(name, std::move(port));
            } else {
                if (!domain_->start_daemon) return unsupported("LaunchDaemon " + daemon->label + " without a launcher");
                const auto failure = start_daemon_locked(lock, daemon);
                if (process_.exiting) return MACH_SEND_INVALID_DEST;
                if (!failure.empty())
                    return unsupported("LaunchDaemon " + daemon->label + " startup: " + failure);
            }
            service = domain_->services.find(name);
            // A concurrent shutdown can remove a job while the caller
            // waits for preparation. Only a still-declared endpoint is
            // required to exist. Removed names use the 804/207 miss below.
            if (service == domain_->services.end() && !domain_->daemons->contains(name)) {
                in_system_domain = false;
            } else if (service == domain_->services.end() || !service->second->active) {
                return unsupported("LaunchDaemon " + daemon->label + " did not provide " + name);
            } else in_system_domain = service->second->system_domain;
        }
    }
    if (domain_->daemon_used && process_.foreground_application && domain_->daemons && service != domain_->services.end() &&
        !service->second->non_launching && !mismatch(false) &&
        (connection_lookup || bootstrap_lookup)) {
        if (const auto daemon = domain_->daemons->find(name);
            daemon != domain_->daemons->end() && startable_daemon(*domain_, daemon->second->label))
            domain_->daemon_used(daemon->second->label);
    }
    int64_t error = 0;
    std::shared_ptr<Port> service_right;
    if (event_lookup) {
        // 21D61 launchd 804 0x10003623c..294, 0x10003c238: resolve
        // the publisher by audit PID, stream and token, then look up the
        // endpoint in the subscribed job's private list, never globally.
        error = 3;
        const auto publisher = domain_->event_publishers.find(name);
        const auto sender = domain_->jobs.find(msg.audit[5]);
        if (lookup_handle && publisher != domain_->event_publishers.end() && sender != domain_->jobs.end() &&
            sender->second.system_job && sender->second.label == publisher->second.label) {
            const auto matches = [&](const auto& events) {
                return std::any_of(events.begin(), events.end(), [&](const auto& e) {
                    return e.stream == name && e.token == lookup_handle;
                });
            };
            for (auto& [pid, target] : domain_->jobs) {
                const auto live = domain_->live_tasks.find(pid);
                if (live == domain_->live_tasks.end() || !matches(domain_->events_for(target))) continue;
                // 0x10003c71c and 0x100036a14 use the same endpoint,
                // including when an event arrives before check-in.
                service_right = live->second->kernel.job_endpoint(name);
                error = 0;
                break;
            }
            // 21D61 launchd keeps the endpoint on the job, not on its
            // process: the event is queued there and the job is started for it.
            if (error) for (const auto& [label, events] : domain_->daemon_events) {
                if (!matches(events)) continue;
                const auto& known = domain_->loaded_daemons;
                const auto daemon = std::find_if(known.begin(), known.end(), [&](const auto& d) { return d->label == label; });
                if (daemon == known.end()) break;
                if (!(*daemon)->unsupported.empty())
                    return unsupported("event launch of LaunchDaemon " + label + ": " + (*daemon)->unsupported);
                auto& endpoint = domain_->event_endpoints[{label, name}];
                if (!endpoint || !endpoint->active) {
                    endpoint = std::make_shared<Port>();
                    endpoint->send_rights = endpoint->make_send_count = 1;
                    endpoint->system_domain = endpoint->checked_in_dynamically = true;
                }
                service_right = endpoint;
                error = 0;
                if (cpu.proc.opts.trace_kernel)
                    std::fprintf(stderr, "[launchd] an event of %s starts %s\n", name.c_str(), label.c_str());
                const auto job = domain_->daemon_jobs.find(label);
                if (job == domain_->daemon_jobs.end()) {
                    if (!domain_->start_daemon) return unsupported("LaunchDaemon " + label + " without a launcher");
                    const auto failure = start_daemon_locked(lock, *daemon);
                    if (process_.exiting) return MACH_SEND_INVALID_DEST;
                    if (!failure.empty()) return unsupported("LaunchDaemon " + label + " startup: " + failure);
                } else if (job->second.exited && !job->second.relaunch_requested && domain_->relaunch_daemon) {
                    job->second.relaunch_requested = true;
                    domain_->relaunch_daemon(job->second.daemon);
                } // else its process is on the way in, or out: daemon_exited starts it again
                break;
            }
        }
    } else if (instance_lookup && !local_bundle && (service != domain_->services.end() || shim_service != shim_services_.end())) {
        // The exact job must be resolved before vending any instance port.
        return unsupported("activation of service instance " + name + " in its owning domain");
    } else if (local_bundle || system_bundle) {
        const auto& definition = local_bundle ? bundled->second : system->second;
        // 21D61 launchd 0x100036488: bit 9 skips the attribute
        // comparison for a bundle listener just as for a MachService.
        const bool skip_attribute = flags == 0x200 || (connection_lookup && flags == 0x280);
        if (!definition.supported || (flags && !instance_lookup && !skip_attribute) || !domain_->start_service)
            return unsupported("activation of bundled service " + name + " at " + definition.executable);
        if (instance_lookup != definition.multiple_instances)
            return unsupported("lookup mode for bundled service " + name + " (flags=" + std::to_string(flags) + ")");
        // 21D61 launchd 0x1000363c0 resolves the UUID within this template;
        // 0x10002b004 creates a separate job if that instance is missing.
        auto& instances = definition.system ? domain_->system_instances : service_instances_;
        auto [it, first] = instances.try_emplace(IpcDomain::ServiceKey{name,instance_id});
        auto& instance = it->second;
        // 0x1000363c8..3cc, 0x100036594..5dc: instantiate a missing
        // UUID from its template. A terminated process-domain instance
        // lost its listener (terminate_space); never revive the old rights.
        if (!first && instance_lookup && !definition.system && !instance.preparing &&
            instance.error.empty() && !instance.listener->active && !process_.exiting) {
            instance = IpcDomain::ServiceInstance{};
            first = true;
        }
        if (first) {
            instance.listener->system_domain = definition.system;
            if (!definition.system) {
                auto& saved = service_bootstraps_[name];
                if (!saved) saved = std::make_shared<std::vector<uint8_t>>();
                instance.listener->launchd_bootstrap = saved;
                LaunchdBootstrapRequest::trace("lookup",process_.pid,msg.audit[5],name,saved.get(),0,process_.exiting);
            }
            instance.listener->send_rights = instance.listener->make_send_count = 1;
            if (!definition.system && instance_lookup) {
                // launchd 0x1000364a8 -> 0x10004812c vends the listener.
                // An application can still set the template bootstrap
                // (710) before its first connection sends the handshake.
                instance.listener->pending_instance = std::make_shared<Port::PendingInstance>(
                    definition, process_.pid, process_.unique_id);
            } else {
                lock.unlock();
                std::string failure;
                try {
                    failure = domain_->start_service(process_, definition, instance.listener);
                } catch (const std::exception& e) { failure = e.what(); }
                lock.lock();
                instance.error = std::move(failure);
            }
            instance.preparing = false;
            cv_.notify_all();
        } else {
            cv_.wait(lock,[&] { return !instance.preparing || process_.exiting.load(); });
        }
        if (process_.exiting) return MACH_SEND_INVALID_DEST;
        if (!instance.error.empty()) return unsupported(name + " startup: " + instance.error);
        if (!instance.listener->active) return unsupported("relaunch of application service " + name);
        service_right = instance.listener;
    } else if (check_in && service_job_ && service_job_->identifier == name) {
        if (!service_listener_->service_checkin.expired()) error = 37;
        else service_right = service_listener_;
    } else if (shim_service != shim_services_.end()) {
        // The service belongs to the system domain, so a privileged lookup finds it.
        if (registration) error = 1103; // BOOTSTRAP_SERVICE_ACTIVE
        else if (check_in && !shim_service->second->service_checkin.expired()) error = 37;
        else service_right = shim_service->second;
        if (registration && port_name) port_deallocate(task_port_, port_name);
    } else if (check_in && flags == 2) {
        // 21D61 launchd 0x100036978: bit 1 is a pid-local registration of a
        // name for the requesting job (0x1000369c8). The Seatbelt check for
        // "mach-register" (0x100018fb0) passes, since no process here runs
        // under a sandbox profile. A name the job already registered this way
        // ([job+0xa0], 0x1000369e4..a00) is EALREADY; otherwise launchd
        // constructs a port with a send right (0x100036aac: MPO_QLIMIT |
        // MPO_INSERT_SEND_RIGHT), keeps the send right in the job's endpoint
        // (0x100047928) and hands out the receive right.
        if (!system_job_) return unsupported("pid-local check-in outside a LaunchDaemon job for " + name);
        auto& local = pid_local_services_[name];
        if (local) error = 37;
        else {
            local = std::make_shared<Port>();
            local->service_job_pid = process_.audit_token[5];
            local->send_rights = local->make_send_count = 1; // the job endpoint's
            service_right = local;
        }
    } else if (check_in && (flags & 0x10)) {
        // 21D61 launchd 0x10003697c: bit 4 takes 0x100036a14. A job that
        // launchd made for a process it did not start (0x1000367fc stores
        // the PID at +0x120) gets ENOTSUP; a launched job looks the name up
        // among the endpoints it created this way (+0xa8, 0x100036a5c) or
        // creates one (0x10002fe80: 0x1000478b4, flag 8 on the endpoint),
        // then checks it in as for a declared one (0x10004797c; 0x100036cb0
        // hands out the receive right). 0x10002c064 with flags 0x10 only
        // links the endpoint into the job's list (0x10002c180); the domain's
        // name table is reached with flag 4 (0x10002c0b4), so these
        // endpoints are the job's own and no lookup finds them. Event
        // streams (xpc_set_event_stream_handler) use them, and several jobs
        // may each have one of the same name.
        // Launched jobs here: LaunchDaemons, XPC services and the App
        // (RunningBoard submits it to launchd in the user domain).
        if (!system_job_ && !service_job_ && !process_.foreground_application)
            return unsupported("check-in flags 16 outside a launchd job for " + name);
        const auto endpoint = job_endpoint(name);
        if (!endpoint->service_checkin.expired()) error = 37;
        else service_right = endpoint;
    } else if (check_in) {
        // 21D61 launchd 0x100036954 resolves the sender by audit PID.
        // Without a declared service and with dynamic registration disabled
        // (flags bit 0 clear), 0x100036b68..0x100036b84 returns EPERM.
        // 0x100036c04 checks the owner, 0x100047a28 returns EALREADY.
        if (service == domain_->services.end()) error = 1;
        else if (!(flags & 0x200) && bool(flags & 0x100) != service->second->non_launching) error = 1;
        else if (!service->second->service_job_pid && !service->second->non_launching)
            return unsupported("check-in of dynamically registered port");
        else if (service->second->service_job_pid != process_.audit_token[5]) error = 1;
        else if (!service->second->service_checkin.expired()) error = 37;
        else service_right = service->second;
    } else if (registration) {
        auto* e = port_name ? entry(port_name) : nullptr;
        if (port_name && (!e || !e->port || !e->port->active || !e->send_refs)) return MACH_SEND_INVALID_RIGHT;
        if (service != domain_->services.end()) error = 1103; // BOOTSTRAP_SERVICE_ACTIVE
        else if (e) {
            domain_->services.emplace(name, e->port);
            ++e->port->send_rights; // bootstrap register retains a send right
        }
        // The descriptor held a send right in transit. The registry retains
        // the port object outside the application's name space.
        if (e) port_deallocate(task_port_, port_name);
    } else if (service == domain_->services.end()) {
        if (!current_user_lookup && (connection_lookup || bootstrap_lookup)) {
            auto bundled = bundled_services_.find(name);
            if (bundled != bundled_services_.end())
                return unsupported("activation of bundled service " + name + " at " + bundled->second.executable);
        }
        // 804: launchd 0x100035ddc returns ESRCH (3) after exhausting the
        // domain chain; 0x100035e84 serializes the error as int64.
        // 207: 0x100038b20 calls 0x100038d1c; ESRCH becomes 1102 at
        // 0x100038d50..0x100038d74, then goes into the signed "error" field.
        error = connection_lookup ? 3 : 1102;
    } else if (connection_lookup && (flags & 0x100) &&
               (!service->second->service_job_pid || service->second->service_job_pid != process_.audit_token[5])) {
        // 21D61 launchd 804 bit 8: 0x100036400..0x100036434 resolves the
        // requester's job by audit PID (0x100020e54) and the endpoint's owning
        // job (0x1000483c0); a missing or different job takes 0x10003645c,
        // which reports the denial and returns 1 (EPERM). BoardServices uses
        // this to look up the Mach name its own job vends.
        error = 1;
    } else if ((flags & 8) && !in_system_domain) {
        // 21D61 launchd 0x1000363fc exits on lookup failure before checking
        // bit 3 at 0x100036438. A hit requires its domain's class and policy
        // (0x1000403c4 and 0x100036448), which the global table lacks.
        return unsupported("privileged lookup of a registered service in its owning domain: " + name);
    }
    // 21D61 launchd 0x100036488: 804 bit 9 skips the comparison between
    // bit 7 and the endpoint attribute after successful name lookup.
    // It never creates a service. Bit 3 at 0x100036438 is the privilege check.
    else service_right = service->second;
    if (service_right && mismatch(service_right->non_launching)) {
        service_right.reset();
        error = connection_lookup ? 3 : 1102; // the owner check above precedes the comparison
    }
    const bool with_port = bool(service_right);
    const bool receive_right = check_in && with_port;
    const bool passive = with_port && service_right->non_launching;
    const size_t payload = with_port ? (receive_right ? 12 : 56) : error ? 20 : 0;
    auto answer = reply_message(with_port, (with_port ? (receive_right ? 1 : 3) : error ? 1 : 0) + passive,
                                payload + (passive ? 24 : 0));
    answer.service_right = std::move(service_right);
    if (with_port && !receive_right && answer.service_right->kind == PortKind::Receive)
        ++answer.service_right->send_rights;
    const size_t start = with_port ? 40 : 24;
    auto& out = answer.bytes;
    if (passive) {
        // launchd 0x100032f38, 0x100035ef0 and 0x100038c24.
        const size_t at = start + 20 + payload;
        std::memcpy(out.data() + at, "non-launching", 14);
        put<uint32_t>(out, at + 16, 0x2000);
        put<uint32_t>(out, at + 20, 1);
    }
    if (with_port) {
        put<uint32_t>(out, 24, 1);
        out[38] = receive_right ? PORT_RECEIVE : PORT_SEND;
        std::memcpy(out.data() + start+20, "port", 5);
        // 21D61 _xpc_mach_recv_serialize 0x1f1f4fa28..0x1f1f4fa44
        // emits type 0x15000 and a MOVE_RECEIVE descriptor.
        put<uint32_t>(out, start+28, receive_right ? 0x15000 : 0xd000);
    }
    if (receive_right) {
        answer.service_checkin = std::make_shared<ServiceCheckin>();
        answer.service_right->service_checkin = answer.service_checkin;
        answer.service_right->was_checked_in = true;
    } else if (with_port) {
        // Both lookups: libxpc stops the client over a reply to 207 without them, too.
        // 21D61 libxpc 0x1f1f29f0c..0x1f1f29f64 authenticates the lookup
        // reply's uint64 req_pid/rec_execcnt against the requesting task.
        std::memcpy(out.data() + start+32, "req_pid", 8);
        put<uint32_t>(out, start+40, 0x4000);
        put<uint64_t>(out, start+44, process_.audit_token[5]);
        std::memcpy(out.data() + start+52, "rec_execcnt", 12);
        put<uint32_t>(out, start+64, 0x4000);
        put<uint64_t>(out, start+68, process_.audit_token[7]);
    } else if (error) {
        std::memcpy(out.data() + start+20, "error", 6);
        put<uint32_t>(out, start+28, 0x3000);
        put<int64_t>(out, start+32, error);
    }
    if (cpu.proc.opts.trace_kernel) {
        if (check_in) std::fprintf(stderr, "[bootstrap] check-in %s flags=%#llx error=%lld receive=%d\n",
            name.c_str(), (unsigned long long)flags, (long long)error, int(receive_right));
        else std::fprintf(stderr, "[bootstrap] %s %s -> %s (error=%lld) pid=%d\n",
            registration ? "register" : connection_lookup ? "connection lookup" : "lookup", name.c_str(),
            error == 3 || error == 124 || error == 1102 ? "unknown service" :
            error == 1103 ? "active service" : error ? "error" : "ok", (long long)error, int(cpu.proc.pid));
    }
    enqueue(cpu, reply_port, std::move(answer));
    return KERN_SUCCESS;
}

PortEntry* Kernel::ready_receiver(uint32_t name, uint32_t& member, bool rotate) {
    PortEntry* e = entry(name);
    if (!e) return nullptr;
    if (e->is_pset) {
        // XNU 10002.81.5 ipc_mqueue_receive_on_thread_and_unlock and
        // waitq_set_first_prepost: receive rotates the ready list, a readiness
        // probe only peeks. Busy timer ports cannot monopolize a port set.
        auto& ready = e->ready_members;
        if (ready.empty()) return nullptr;
        member = ready.front();
        if (rotate) std::rotate(ready.begin(), ready.begin() + 1, ready.end());
        return entry(member);
    } else if (e->receive && e->port->active && !e->port->queue.empty()) {
        member = name;
        return e;
    }
    return nullptr;
}

uint64_t Kernel::msg_receive(Cpu& cpu, IpcLock& lock, uint32_t rcv_name, uint64_t buf,
                             uint32_t rcv_size, uint64_t options, uint32_t timeout_ms, uint64_t aux_addr, uint32_t aux_size) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::shared_ptr<Port> src;
    ReceiveWait wait{cpu.thread, options, rcv_size, aux_size};
    uint32_t member = 0;
    PortEntry* e = entry(rcv_name);
    if (!e || (!e->receive && !e->is_pset)) return MACH_RCV_INVALID_NAME;
    if (auto* receiver = ready_receiver(rcv_name, member, true)) {
        src = receiver->port;
    } else {
        // ipc_mqueue_receive_on_thread_and_unlock checks a zero timeout
        // before registering a wait, after checking for a preposted kmsg.
        if ((options & MACH_RCV_TIMEOUT) && !timeout_ms) return MACH_RCV_TIMED_OUT;
        if (cpu.proc.exiting || cpu.thread.safe_abort_pending()) return MACH_RCV_INTERRUPTED;
        const auto wait_id = e->receive_id;
        wait.link(*e, rcv_name);
        // xnu-10002.81.5 ipc_mqueue_receive_results. Both ipc_mqueue_post
        // and ipc_mqueue_add_locked identify receivers under the lock.
        // A handoff or THREAD_RESTART unlinks us and clears the wait name.
        const auto changed = [&] {
            return !cpu.thread.receive_wait_name || cpu.proc.exiting || cpu.thread.safe_abort_pending();
        };
        bool expired = false;
        if (options & MACH_RCV_TIMEOUT) expired = !cv_.wait_until(lock, deadline, changed);
        else while (!cv_.wait_for(lock, std::chrono::milliseconds(500), changed)) {}
        if (!wait.source) {
            // ipc_pset_destroy / ipc_port_clear_receiver detached the whole list.
            if (cpu.thread.receive_wait_interrupted) return MACH_RCV_INTERRUPTED;
            const auto* now = entry(rcv_name);
            if (!now || now->receive_id != wait_id) return MACH_RCV_PORT_CHANGED;
            return expired ? MACH_RCV_TIMED_OUT : MACH_RCV_INTERRUPTED;
        }
        src = wait.source;
        if (cpu.proc.exiting) {
            if (wait.message) remove_message(*src, false, &wait);
            return MACH_RCV_INTERRUPTED;
        }
        // ipc_kmsg_copyout_header / ipc_object_copyout_dest use the
        // current receiver for an acquired message, not the old name.
        member = !wait.message ? wait.member : !src->active ? UINT32_MAX :
                 src->receiver == this ? src->receiver_name : 0;
    }
    auto* selected = wait.source ? &wait : nullptr;
    const size_t size = selected ? wait.size : src->queue.front().bytes.size();
    const size_t aux = selected ? wait.aux_size : src->queue.front().aux.size();
    const uint32_t tsize = trailer_size(options);
    const uint64_t needed = size + tsize;
    GuestMemory& mem = cpu.proc.mem;
    if (needed > rcv_size || ((options & MACH64_MSG_VECTOR) && aux > aux_size)) {
        if (options & MACH_RCV_LARGE) {
            // mach_msg_receive_results_kevent reports body and auxiliary sizes
            // separately; the requested trailer isn't part of msgh_size.
            bool copied = true;
            if (rcv_size >= 16) {
                if (options & 8) copied = mem.store<uint32_t>(buf + 12, member);
                copied &= mem.store<uint32_t>(buf + 4, uint32_t(size));
            }
            if (aux_addr) copied &= mem.store<uint32_t>(aux_addr, uint32_t(aux));
            if (!copied) return MACH_RCV_INVALID_DATA;
            return MACH_RCV_TOO_LARGE;
        }
        return receive_error(*src, member, buf, rcv_size, options, aux_addr, selected);
    }
    return copy_message(*src, member, buf, options, aux_addr, selected);
}

// xnu-10002.81.5 mach_msg.c msg_receive_error, ipc_kmsg_copyout_dest_to_user
// and ipc_kmsg_put_vector_to_user: consume the message, report only its
// destination, minimal kernel trailer and any minimal auxiliary header.
uint64_t Kernel::receive_error(Port& port, uint32_t member, uint64_t buf, uint32_t capacity,
                               uint64_t options, uint64_t aux_addr, ReceiveWait* selected, bool linear) {
    const auto& msg = selected ? *selected->message : port.queue.front();
    const uint32_t tsize = trailer_size(options);
    std::vector<uint8_t> out(24 + 68);
    put<uint32_t>(out, 0, get<uint32_t>(msg.bytes, 0));
    put<uint32_t>(out, 4, 24);
    put<uint32_t>(out, 12, member);
    put<uint32_t>(out, 20, get<uint32_t>(msg.bytes, 20));
    put<uint32_t>(out, 28, tsize);
    put<uint32_t>(out, 32, selected ? selected->seqno : port.seqno++);
    put<uint32_t>(out, 40, 1); // mach/message.h KERNEL_SECURITY_TOKEN_VALUE
    put<uint64_t>(out, 76, port.context);
    const uint64_t aux_header = msg.aux.empty() ? 0 : 8;
    ++process_.task_events.messages_received;
    remove_message(port, false, selected);
    // xnu-10002.81.5 ipc_kmsg.c ipc_kmsg_put_vector_to_user:
    // a linear kevent vector must fit even the minimal reply in full.
    if (linear) {
        if (24 + tsize + aux_header > capacity) return MACH_RCV_INVALID_DATA;
        if (aux_header) aux_addr = buf + 24 + tsize;
    }
    const auto size = std::min(capacity, 24 + tsize);
    auto& mem = process_.mem;
    if (aux_addr && size == 24 + tsize && !mem.store(aux_addr, aux_header)) return MACH_RCV_INVALID_DATA;
    if (size && !mem.write(buf, out.data(), size)) return MACH_RCV_INVALID_DATA;
    return MACH_RCV_TOO_LARGE;
}

// xnu-10002.81.5 ipc/mach_msg.c mach_msg_receive_results_kevent is shared
// by mach_msg and ipc_pset.c filt_machportprocess. Caller holds mutex_.
uint64_t Kernel::copy_message(Port& src, uint32_t receive_name, uint64_t buf, uint64_t options, uint64_t aux_addr,
                              ReceiveWait* selected) {
    // ipc_kmsg.c ipc_kmsg_copyout_header fires armed requests on reception.
    if (!src.send_possible_requests.empty()) fire_name_requests(src, false);
    auto& mem = process_.mem;
    auto& msg = selected ? *selected->message : src.queue.front();
    const uint32_t tsize = trailer_size(options);
    const size_t needed = msg.bytes.size() + tsize;
    // Keep the queued bytes intact for failed copyout and right disposal.
    // Reserve the trailer in the same scratch buffer, under the IPC lock.
    std::array<uint8_t, 256> small;
    std::unique_ptr<uint8_t[]> large;
    if (needed > small.size()) large = std::make_unique_for_overwrite<uint8_t[]>(needed);
    std::span<uint8_t> out(large ? large.get() : small.data(), needed);
    std::memcpy(out.data(), msg.bytes.data(), msg.bytes.size());
    // xnu-10002.81.5 ipc_kmsg_copyout_header: the local port is the
    // receiver's name, including when the sender used a send-once name.
    put<uint32_t>(out, 12, receive_name);
    // ipc_kmsg_copyout_header clears the voucher disposition if the
    // receiver did not request MACH_RCV_VOUCHER. A null voucher has no
    // persona to link even when MACH_MSG_STRICT_REPLY is requested.
    if (!(options & 0x800)) put<uint32_t>(out, 0, get<uint32_t>(out, 0) & ~0x001f0000u);
    // ipc_kmsg_put_vector_to_user writes the auxiliary region first. An
    // empty auxiliary header signals EOF when a second receive vector exists.
    if (aux_addr && !(msg.aux.empty() ? mem.store<uint64_t>(aux_addr, 0) :
                                         mem.write(aux_addr, msg.aux.data(), msg.aux.size()))) {
        if (!selected) ++src.seqno;
        ++process_.task_events.messages_received;
        remove_message(src, false, selected);
        return MACH_RCV_INVALID_DATA;
    }
    if (!mem.check(buf, needed, kProtWrite)) {
        if (!selected) ++src.seqno;
        ++process_.task_events.messages_received;
        remove_message(src, false, selected);
        return MACH_RCV_INVALID_DATA;
    }
    if (msg.voucher && (options & 0x800 /* MACH_RCV_VOUCHER */)) {
        // With no attached persona, bank.c returns PERSONA_ID_NONE for
        // this task and its accounts. ipc_kmsg_link_reply_context_locked
        // leaves the strict reply port unlinked in this case.
        put<uint32_t>(out, 16, msg.voucher->bank ? receive_bank_voucher(*msg.voucher->bank) :
            copyout_send_right(msg.voucher, PORT_SEND));
    }
    for (auto& o : msg.ool) {  // OOL data lands in fresh pages of the receiver
        uint64_t addr = 0;
        if (!o.data.empty()) {
            const auto at = mem.map_anywhere(GuestMemory::page_ceil(o.data.size()), layout::kMmapBase, GuestMemory::kPage,
                                             GuestMemory::kAddressLimit, kProtRead | kProtWrite, "mach-ool");
            if (!at) {
                // An identified receiver already owns this kmsg. Drop
                // undisposed rights on failure, not the next queued kmsg.
                if (selected) {
                    ++process_.task_events.messages_received;
                    remove_message(src, false, selected);
                }
                return MACH_RCV_INVALID_DATA;
            }
            mem.write(*at, o.data.data(), o.data.size());
            addr = *at;
        }
        put<uint64_t>(out, o.descriptor_offset, addr);
    }
    if (auto right = msg.service_right) {
        // xnu-10002.81.5 osfmk/ipc/ipc_right.c ipc_right_copyout: a
        // same-task send right coalesces with an existing receive/send name.
        uint32_t name = UINT32_MAX; // dead between reply and receive
        if (right->active) {
            auto e = std::find_if(space_.begin(), space_.end(), [&](const auto& item) {
                return item.second.port == right && (item.second.receive || item.second.send_refs);
            });
            const bool receive = out[38] == PORT_RECEIVE;
            // ipc_right_copyout(PORT_RECEIVE) adds the receive bit to an existing
            // send name without changing its urefs, or creates a receive-only name.
            if (e == space_.end()) name = insert_port(right, receive, receive ? 0 : 1);
            else {
                name = e->first;
                if (receive) {
                    e->second.receive = true;
                    e->second.receive_id = next_receive_id_++;
                }
                else set_named_sends(e->second, e->second.send_refs + 1);
            }
            if (receive) {
                entry(name)->service_checkin = msg.service_checkin;
                right->receiver = this;
                right->receiver_name = name;
                right->in_transit_to.reset();
            }
        }
        put<uint32_t>(out, 28, name);
    }
    // mach_msg_mac_trailer_t, truncated to the requested elements.
    if (msg.header_reply)
        put<uint32_t>(out, 8, copyout_send_right(msg.header_reply, get<uint32_t>(out, 0) & 0x1f, msg.loan));
    for (const auto& d : msg.rights) {
        const auto type = out[d.offset + 10];
        const auto name = type == PORT_RECEIVE ? copyout_receive_right(d.port) : copyout_send_right(d.port, type, d.loan);
        put<uint32_t>(out, d.offset, name);
        if (type == PORT_RECEIVE && process_.opts.trace_kernel)
            std::fprintf(stderr, "[receive-right] copyout pid=%u name=%#x queued=%zu\n",
                         process_.pid, name, d.port->queue.size());
    }
    // xnu-10002.81.5 osfmk/ipc/ipc_kmsg.c ipc_kmsg_add_trailer (arm64):
    // fill the maximum trailer, then copy only the requested prefix.
    std::array<uint8_t, 68> trailer{};
    put<uint32_t>(trailer, 0, 0);                  // MACH_MSG_TRAILER_FORMAT_0
    put<uint32_t>(trailer, 4, tsize);
    put<uint32_t>(trailer, 8, selected ? selected->seqno : src.seqno++); // msgh_seqno
    std::memcpy(trailer.data() + 12, msg.security.data(), sizeof msg.security);
    std::memcpy(trailer.data() + 20, msg.audit.data(), sizeof msg.audit);
    put<uint64_t>(trailer, 52, src.context);       // msgh_context
    std::memcpy(out.data() + msg.bytes.size(), trailer.data(), tsize);
    // ipc_mqueue.c ipc_mqueue_select_on_thread counts dequeued receives,
    // including those whose later copyout fails.
    ++process_.task_events.messages_received;
    const bool copied = mem.write(buf, out.data(), out.size());
    const auto accept = [&](const std::shared_ptr<HostLoan>& loan) {
        if (!loan) return;
        if (!copied) { loan->end(); return; }
        if (GuestThread::current) loan->pass(GuestThread::current->host_schedule);
        loan->trace.server = process_.pid;
        loan->trace.taken = std::chrono::steady_clock::now();
    };
    accept(msg.loan);
    for (const auto& d : msg.rights) accept(d.loan);
    remove_message(src, true, selected);
    if (!copied) return MACH_RCV_INVALID_DATA;
    return KERN_SUCCESS;
}

// xnu-10002.81.5 osfmk/ipc/ipc_pset.c filt_machportprocess. Without
// MACH_RCV_MSG only the receiver name is copied out. ext[0..1] supply a
// buffer or select the syscall's residual buffer (stack allocation in workers).
bool Kernel::deliver_port_event(Kevent& ev, EventData& data) {
    uint32_t member = 0;
    auto* receiver = ready_receiver(uint32_t(ev.ident), member, true);
    if (!receiver) return false; // another note may already have drained the port
    const uint32_t options = ev.fflags;
    ev.fflags = 0;
    ev.data = member;
    ev.ext[3] = 0;
    if (!(options & MACH_RCV_MSG)) return true;
    const bool implicit = uint32_t(ev.ext[1]) == 0;
    const auto capacity = implicit ? data.remaining : uint32_t(ev.ext[1]);
    const size_t message_size = receiver->port->queue.front().bytes.size();
    const size_t msg_and_trailer = message_size + trailer_size(options);
    const size_t aux_size = receiver->port->queue.front().aux.size();
    const size_t total = msg_and_trailer + aux_size;
    uint64_t address = implicit ? data.address : ev.ext[0];
    if (implicit && data.stack) address += data.remaining - std::min<uint64_t>(total, data.remaining);
    ev.ext[0] = address;
    ev.data = 0;
    if (total > capacity) {
        // xnu-10002.81.5 ipc_mqueue_select_on_thread_locked and
        // mach_msg_receive_results_kevent: without LARGE this is a
        // destructive receive, including sequence and error copyout.
        if (!implicit && !(options & MACH_RCV_LARGE)) {
            ev.fflags = uint32_t(receive_error(*receiver->port, member, address, uint32_t(capacity),
                                               options, 0, nullptr, true));
            // filt_machportprocess starts with zero ith_msize/asize and
            // receiver name. Only the LARGE peek above the dequeue sets them.
            ev.ext[1] = 0;
            return true;
        }
        ev.fflags = MACH_RCV_TOO_LARGE;
        ev.ext[1] = message_size;
        ev.ext[3] = aux_size;
        if (implicit || (options & 8 /* MACH_RCV_LARGE_IDENTITY */)) ev.data = member;
        // mach_msg.c mach_msg_receive_results_kevent: report size and
        // optional identity in a sufficiently large non-stack header.
        if (!(implicit && data.stack) && capacity >= 16) {
            if (((implicit || (options & 8)) && !process_.mem.store<uint32_t>(address + 12, member)) ||
                !process_.mem.store<uint32_t>(address + 4, uint32_t(message_size)))
                ev.fflags = MACH_RCV_INVALID_DATA;
        }
        return true;
    }
    ev.fflags = uint32_t(copy_message(*receiver->port, member, address, options, aux_size ? address + msg_and_trailer : 0));
    ev.ext[1] = ev.fflags ? 0 : msg_and_trailer;
    ev.ext[3] = ev.fflags ? 0 : aux_size;
    // Messages sent without a QoS override have unspecified priority.
    ev.ext[2] = 0;
    if (implicit && !ev.fflags) {
        data.remaining -= total;
        if (!data.stack) data.address += total;
    }
    return true;
}

// ipc_port.c ipc_port_send_update_inheritor and ipc_port_link_special_reply_port: a thread in a synchronous request
// pushes on the thread that receives it, and then on the one that owes the reply.
struct RequestLoan {
    // Which synchronous requests take that many milliseconds; "all 5": of every thread, not only of the urgent ones.
    static inline const char* const traced = std::getenv("IPA_TRACE_REQUESTS");
    static inline const bool every = traced && !std::strncmp(traced, "all ", 4);
    static inline const double slow = traced ? std::atof(traced + (every ? 4 : 0)) : 0;
    GuestThread& thread;
    RequestLoan(GuestThread& t, uint64_t options, uint32_t reply, uint32_t receive) : thread(t) {
        constexpr uint64_t both = MACH_SEND_MSG | MACH_RCV_MSG;
        thread.lends_request = (options & both) == both && reply && reply == receive;
    }
    ~RequestLoan() {
        thread.lends_request = false;
        if (!thread.request_loan) return;
        const auto loan = std::exchange(thread.request_loan, nullptr);
        loan->end();
        if (!traced || (!every && !thread.host_schedule->urgent())) return;
        const auto& t = loan->trace;
        const auto now = std::chrono::steady_clock::now();
        const auto ms = [&](std::chrono::steady_clock::time_point at) {
            return at.time_since_epoch().count() ? std::chrono::duration<double, std::milli>(at - t.sent).count() : -1.0;
        };
        if (ms(now) >= slow)
            std::fprintf(stderr, "[request] pid=%u thread=%lu urgent=%d id=%d to=%u server=%u taken=%.1f answered=%.1f all=%.1f end_us=%lld\n",
                         thread.proc.pid, GetCurrentThreadId(), thread.host_schedule->urgent(), t.id, t.pid, t.server, ms(t.taken), ms(t.answered),
                         ms(now), (long long)std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count());
    }
};

// IPA_TRACE_STALLS=100: each time that the main thread of the App took longer than that from one look of its run loop
// at its ports to the next, so did not answer a touch or show a picture. Unlike a profile this does not slow it down.
struct MainStall {
    static inline const char* const least = std::getenv("IPA_TRACE_STALLS");
    using Calls = MainStallCalls;
    static inline thread_local std::chrono::steady_clock::time_point since;
    static inline thread_local uint64_t runtime = 0;
    GuestThread* thread = nullptr;
    MainStall(GuestThread& t, uint64_t options) {
        if (!least || (options & (MACH_SEND_MSG | MACH_RCV_MSG)) != MACH_RCV_MSG || !t.exec_main_thread || !t.proc.foreground_application) return;
        thread = &t;
        const auto now = std::chrono::steady_clock::now();
        const double busy = std::chrono::duration<double, std::milli>(now - since).count();
        if (since.time_since_epoch().count() && busy >= std::atof(least)) {
            // number:count:ms of the four kinds of calls that took longest together
            std::sort(Calls::kinds.begin(), Calls::kinds.begin() + Calls::kinds_used, [](const auto& a, const auto& b) { return a.ns > b.ns; });
            std::string most;
            for (size_t i = 0; i < std::min<size_t>(4, Calls::kinds_used); ++i) {
                const auto& kind = Calls::kinds[i];
                most += (i ? "," : "") + std::to_string(kind.number) + ":" + std::to_string(kind.count) + ":" + std::to_string(kind.ns / 1'000'000);
            }
            std::fprintf(stderr, "[stall] pid=%u ms=%.0f cpu=%.0f end_us=%lld calls=%llu in_calls=%.0f calls_cpu=%.0f longest=%lld:%.0f most=%s\n",
                         t.proc.pid, busy, double(t.runtime() - runtime) / 24e3,
                         (long long)std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count(),
                         (unsigned long long)Calls::count, double(Calls::ns) / 1e6, double(Calls::ticks) / 24e3, (long long)Calls::longest,
                         double(Calls::longest_ns) / 1e6, most.c_str());
        }
    }
    ~MainStall() {
        if (!thread) return;
        since = std::chrono::steady_clock::now();
        runtime = thread->runtime();
        Calls::reset();
    }
};

MainStallCalls::MainStallCalls(GuestThread& t, int64_t n) {
    if (!on || !t.exec_main_thread || !t.proc.foreground_application) return;
    thread = &t;
    number = n;
    began = std::chrono::steady_clock::now();
    ran = t.runtime();
}
MainStallCalls::~MainStallCalls() {
    if (!thread) return;
    if (std::exchange(idle, false)) return;
    const uint64_t took = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count());
    ++count;
    ns += took;
    ticks += thread->runtime() - ran;
    if (took > longest_ns) { longest_ns = took; longest = number; }
    const auto end = kinds.begin() + kinds_used;
    auto kind = std::find_if(kinds.begin(), end, [&](const Kind& k) { return k.number == number; });
    if (kind == end) {
        if (kinds_used == kinds.size()) return;
        *kind = {number, 0, 0};
        ++kinds_used;
    }
    ++kind->count;
    kind->ns += took;
}

uint64_t Kernel::mach_msg2(Cpu& cpu, IpcLock& lock) {
    const MainStall stall(cpu.thread, cpu.x(1));
    const uint64_t data = cpu.x(0), options = cpu.x(1);
    const uint64_t mb_ss = cpu.x(2), mr_lp = cpu.x(3), mv_id = cpu.x(4), dc_rn = cpu.x(5), rs_pr = cpu.x(6);
    const uint32_t timeout = uint32_t(cpu.x(7));
    // xnu-10002.81.5 ipc/mach_msg.c mach_msg2_trap: copy both vectors once,
    // then validate each half immediately before its operation. A bad receive
    // buffer cannot undo a successful send in a combined trap.
    const bool vector = options & MACH64_MSG_VECTOR;
    const uint32_t send_count = uint32_t(mb_ss >> 32), rcv_count = uint32_t(rs_pr);
    MsgVector vec[2]{};
    if (vector) {
        if (options & kKobjectCall) return port_violation(cpu, 0, 0, GuardReason::InvalidOptions, MACH_SEND_INVALID_OPTIONS);
        const auto count = std::max(send_count, rcv_count);
        if (!count) return options & MACH_SEND_MSG ? MACH_SEND_MSG_TOO_SMALL : MACH_RCV_INVALID_ARGUMENTS;
        if (count > 2 || !cpu.proc.mem.read(data, vec, count * sizeof(MsgVector)))
            return options & MACH_SEND_MSG ? MACH_SEND_INVALID_DATA : MACH_RCV_INVALID_ARGUMENTS;
    }
    const RequestLoan loan(cpu.thread, options, uint32_t(mr_lp >> 32), uint32_t(dc_rn >> 32));
    if (options & MACH_SEND_MSG) {
        const auto size = vector ? vec[0].send_size : send_count;
        const auto aux_size = vector && send_count == 2 ? vec[1].send_size : 0;
        if (vector) {
            // mach_msg_validate_data_vectors and mach_msg2_cfi_option_valid.
            if (!send_count) return MACH_SEND_MSG_TOO_SMALL;
            if (!vec[0].data) return MACH_SEND_INVALID_DATA;
            if (size < 24 || (size & 3)) return MACH_SEND_MSG_TOO_SMALL;
            if (size > kMaxBody) return 0x1000000e;
            if (aux_size && !vec[1].data) return MACH_SEND_INVALID_DATA;
            if (aux_size && aux_size < 8) return 0x10000018; // MACH_SEND_AUX_TOO_SMALL
            if (aux_size > kMaxAux) return 0x10000019; // MACH_SEND_AUX_TOO_LARGE
            const auto cfi = options & kCfiOptions;
            if (!cfi || (cfi & (cfi - 1)) || (aux_size && !(options & kMqCall)))
                return port_violation(cpu, 0, 0, GuardReason::InvalidOptions, MACH_SEND_INVALID_OPTIONS);
            if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[mach-vector] pid=%u send id=%d bytes=%u aux=%u descriptors=%u\n",
                process_.pid, int32_t(mv_id >> 32), size, aux_size, uint32_t(dc_rn));
        }
        SendHeader h{uint32_t(mb_ss), size, uint32_t(mr_lp), uint32_t(mr_lp >> 32), uint32_t(mv_id),
                     int32_t(mv_id >> 32)};
        if (h.bits & MACH_MSGH_BITS_COMPLEX) {
            if (size < 28 || uint32_t(dc_rn) > (size - 28) / 12) return MACH_SEND_MSG_TOO_SMALL;
        } else if (uint32_t(dc_rn)) return 0x1000000e;
        const uint64_t r = msg_send(cpu, h, vector ? vec[0].data : data, uint32_t(dc_rn), lock, options, timeout,
                                    vec[1].data, aux_size);
        if (r != KERN_SUCCESS) return r;
    }
    if (options & MACH_RCV_MSG) {
        if (!vector) return msg_receive(cpu, lock, uint32_t(dc_rn >> 32), data, rcv_count, options, timeout);
        const auto address = vec[0].receive ? vec[0].receive : vec[0].data;
        const auto aux = rcv_count == 2 ? (vec[1].receive ? vec[1].receive : vec[1].data) : 0;
        if (!rcv_count || (rcv_count == 2 && (!aux || vec[1].receive_size < 8))) return MACH_RCV_INVALID_ARGUMENTS;
        return msg_receive(cpu, lock, uint32_t(dc_rn >> 32), address, vec[0].receive_size, options, timeout,
                           aux, aux ? vec[1].receive_size : 0);
    }
    return KERN_SUCCESS;
}

// mach_msg_trap / mach_msg_overwrite_trap: header read from memory.
uint64_t Kernel::mach_msg(Cpu& cpu, IpcLock& lock, bool overwrite) {
    const uint64_t msg = cpu.x(0), options = cpu.x(1);
    const uint32_t send_size = uint32_t(cpu.x(2)), rcv_size = uint32_t(cpu.x(3)), rcv_name = uint32_t(cpu.x(4));
    const uint32_t timeout = uint32_t(cpu.x(5));
    // mach_msg_trap(msg, option, send_size, rcv_size, rcv_name, timeout, notify);
    // mach_msg_overwrite_trap adds rcv_msg in x7.
    const uint64_t rcv_msg = overwrite && cpu.x(7) ? cpu.x(7) : msg;
    std::optional<RequestLoan> loan;
    if (options & MACH_SEND_MSG) {
        uint32_t hdr[6];
        if (!cpu.proc.mem.read(msg, hdr, sizeof hdr)) return MACH_SEND_INVALID_DATA;
        uint32_t desc = 0;
        if (hdr[0] & MACH_MSGH_BITS_COMPLEX) desc = cpu.proc.mem.load<uint32_t>(msg + 24).value_or(0);
        SendHeader h{hdr[0], send_size, hdr[2], hdr[3], hdr[4], int32_t(hdr[5])};
        loan.emplace(cpu.thread, options, hdr[3], rcv_name);
        const uint64_t r = msg_send(cpu, h, msg, desc, lock, options, timeout);
        if (r != KERN_SUCCESS) return r;
    }
    if (options & MACH_RCV_MSG) return msg_receive(cpu, lock, rcv_name, rcv_msg, rcv_size, options, timeout);
    return KERN_SUCCESS;
}

// --- dispatch ------------------------------------------------------------------------

std::shared_ptr<Port> Kernel::job_endpoint(const std::string& name) {
    auto& endpoint = job_endpoints_[name];
    if (system_job_ && !endpoint)
        if (const auto job = domain_->jobs.find(process_.audit_token[5]); job != domain_->jobs.end())
            if (auto waiting = domain_->event_endpoints.extract({job->second.label, name})) {
                endpoint = std::move(waiting.mapped());
                endpoint->service_job_pid = process_.audit_token[5];
            }
    if (!endpoint || !endpoint->active) {
        endpoint = std::make_shared<Port>();
        endpoint->service_job_pid = process_.audit_token[5];
        endpoint->send_rights = endpoint->make_send_count = 1;
        endpoint->system_domain = system_job_;
        endpoint->checked_in_dynamically = true;
    }
    return endpoint;
}

void Kernel::register_job(const std::string& program) {
    // The runner is this domain's launchd: each exec'd App or job is one
    // launchd job. Its label is the bundle identifier (the runner's own job
    // naming), or the program path for a bundle-less executable.
    std::lock_guard lock(mutex_);
    const auto& bundle = process_.bundle_identifier;
    std::array<uint32_t, 8> token{};
    std::copy_n(std::begin(process_.audit_token), 8, token.begin());
    auto& job = domain_->jobs[process_.audit_token[5]];
    job = {bundle.empty() ? program : bundle, bundle, program, token};
    job.system_job = system_job_ && domain_->daemon_events.contains(job.label);
    if (!job.system_job) return;
    // starts_on_event: the pending subscriptions count from here on.
    for (auto& event : domain_->daemon_events.at(job.label)) {
        const auto publisher = domain_->event_publishers.find(event.stream);
        if (event.token || publisher == domain_->event_publishers.end()) continue;
        event.token = domain_->allocate_event_token();
        publisher->second.changed = true;
        const auto poll = std::exchange(publisher->second.poll, {});
        if (!poll || !poll->active) continue;
        queue_message(*poll, launchd_reply(false, 0, 0));
        if (poll->receiver && !poll->receiver->process_.exiting) poll->receiver->notify_event_queues(EventSource::Mach);
    }
}

void Kernel::attach_service(const LaunchdServiceBundle& service, const std::shared_ptr<Port>& listener,
                            const std::array<uint32_t, 8>& creator, uint64_t creator_id) {
    std::lock_guard lock(mutex_);
    service_job_ = service;
    service_creator_ = creator;
    service_creator_id_ = creator_id;
    service_listener_ = listener;
    if (service.multiple_instances) {
        // The key belongs to the creator's process domain even when a
        // different process sent the first message on the listener.
        const auto owner = domain_->live_tasks.find(creator[5]);
        if (service.system || (owner != domain_->live_tasks.end() && owner->second->unique_id == creator_id)) {
            const auto& instances = service.system ? domain_->system_instances : owner->second->kernel.service_instances_;
            for (const auto& [key, instance] : instances)
                if (instance.listener == listener) { service_instance_ = key.second; break; }
        }
    }
    listener->service_job_pid = process_.pid;
}

void Kernel::declare_shim_service(const std::string& name) {
    std::lock_guard lock(mutex_);
    auto& port = shim_services_[name];
    if (port) return;
    port = std::make_shared<Port>();
    port->service_job_pid = process_.audit_token[5];
    port->send_rights = port->make_send_count = 1; // the registry's, as below
    // These are system daemons' endpoints (mDNSResponder's
    // com.apple.dnssd.service, configd's network information), one for the
    // whole device. The App's shim serves them; daemons started here look
    // them up in the system domain and reach the same listener. The first
    // declaring task keeps the name.
    port->system_domain = true;
    domain_->services.try_emplace(name, port);
}

// The render server's slot table (QuartzCore CA::Render::Context::_slot_table,
// keyed by the arc4random numbers of CA::Render::Context::new_slot at
// 0x1894df124) is one for all of its clients. A slot published here holds the
// memory entry of a CAImageQueue's shared memory; the publisher's reference
// to the send right moves to the registry.
uint64_t Kernel::publish_render_slot(uint32_t slot, uint32_t name, uint64_t size) {
    std::lock_guard lock(mutex_);
    auto* e = entry(name);
    if (!slot || !e || !e->send_refs || !e->port || !e->port->active || e->port->kind != PortKind::MemoryEntry ||
        !size || size > e->port->memory_size)
        return KERN_INVALID_ARGUMENT;
    auto memory = e->port;
    if (memory->counts_send_rights()) ++memory->send_rights;
    port_deallocate(task_port_, name);
    auto& registered = domain_->render_slots[slot];
    if (registered.memory) release_send(*registered.memory);
    registered = {std::move(memory), size, process_.pid};
    return KERN_SUCCESS;
}

uint32_t Kernel::copy_render_slot(uint32_t slot, uint64_t& size) {
    std::lock_guard lock(mutex_);
    const auto found = domain_->render_slots.find(slot);
    if (found == domain_->render_slots.end() || !found->second.memory->active) return 0;
    const uint32_t name = copyout_send_right(found->second.memory, PORT_SEND);
    if (name == UINT32_MAX) return 0;
    size = found->second.size;
    return name;
}

// A surface of an image in a published slot's queue. The render server gets
// the producer's surfaces as send rights (CAImageQueue registered buffers);
// here the app's compositor asks for one by the ID the queue's image carries,
// and gets an IOSurfaceCreateMachPort-style right only to a surface that the
// slot's publisher holds through one of its own IOSurface connections.
uint32_t Kernel::copy_render_slot_surface(uint32_t slot, uint32_t surface_id) {
    std::lock_guard lock(mutex_);
    const auto found = domain_->render_slots.find(slot);
    if (found == domain_->render_slots.end() || !surface_id) return 0;
    std::shared_ptr<SurfaceObject> object;
    for (const auto& weak : domain_->surface_connections) {
        const auto connection = weak.lock();
        if (!connection || !connection->active || connection->io_connection_closed ||
            connection->io_owner_pid != found->second.pid) continue;
        const auto surface = connection->surfaces.find(surface_id);
        if (surface != connection->surfaces.end() && !surface->second.released && surface->second.object) {
            object = surface->second.object;
            break;
        }
    }
    if (!object) return 0;
    auto exported = std::make_shared<Port>();
    exported->kind = PortKind::IOSurfaceSendRight;
    exported->surface_send_right = std::make_shared<SurfaceSendRight>();
    exported->surface_send_right->surface = object;
    exported->surface_send_right->holds_use = true;
    change_surface_use(*object, 0, true);
    const uint32_t name = copyout_send_right(exported, PORT_SEND);
    return name == UINT32_MAX ? 0 : name;
}

bool Kernel::publish_remote_plane(uint32_t context, const IPARemotePlane& plane) {
    std::lock_guard lock(mutex_);
    auto& planes = domain_->remote_planes;
    auto it = planes.find(context);
    if (!context || (it != planes.end() && it->second.owner != process_.pid)) return false;
    if (plane.slot || plane.queue) planes[context] = {process_.pid, plane};
    else if (it != planes.end()) planes.erase(it);
    return true;
}

IPARemotePlane Kernel::copy_remote_plane(uint32_t context) {
    std::lock_guard lock(mutex_);
    auto it = domain_->remote_planes.find(context);
    if (it == domain_->remote_planes.end()) return {};
    const auto slot = domain_->render_slots.find(it->second.plane.slot);
    if (slot == domain_->render_slots.end() || !slot->second.memory->active) {
        IPARemotePlane empty{};
        empty.queue = it->second.plane.queue;
        return empty;
    }
    return it->second.plane;
}

void Kernel::remove_render_slot(uint32_t slot) {
    std::lock_guard lock(mutex_);
    const auto found = domain_->render_slots.find(slot);
    if (found == domain_->render_slots.end() || found->second.pid != process_.pid) return;
    release_send(*found->second.memory);
    domain_->render_slots.erase(found);
}

void Kernel::install_bootstrap_endpoint(const std::vector<std::string>& mach_services, const std::vector<std::string>& system_services) {
    // xnu-10002.81.5 osfmk/kern/ipc_tt.c: task_set_special_port_internal
    // installs a send right; ipc_task_init copies it into a child task.
    // The host owns the bootstrap receive endpoint for an exec launch.
    std::lock_guard lock(mutex_);
    if (!bootstrap_endpoint_) {
        if (!domain_->bootstrap) {
            domain_->bootstrap = std::make_shared<Port>();
            domain_->bootstrap->kind = PortKind::Bootstrap;
        }
        bootstrap_endpoint_ = domain_->bootstrap;
        // 21D61 launchd prepares MachServices endpoints before job check-in.
        // The job declaration is supplied by the host at exec, independent
        // of the guest's environment and the name in its later XPC requests.
        const auto declare = [&](const std::string& name, bool system) {
            // A job launchd starts again takes back the endpoints it kept
            // while the job was not running, with the requests queued there
            // (Kernel::daemon_exited).
            if (const auto kept = domain_->services.find(name); kept != domain_->services.end() && kept->second &&
                kept->second->active && (kept->second->service_job_pid || kept->second->non_launching) &&
                kept->second->system_domain == system &&
                !domain_->live_tasks.contains(kept->second->service_job_pid) && kept->second->service_checkin.expired()) {
                kept->second->service_job_pid = process_.audit_token[5];
                return;
            }
            auto port = std::make_shared<Port>();
            port->service_job_pid = process_.audit_token[5];
            if (system && domain_->daemons) {
                const auto it = domain_->daemons->find(name);
                port->non_launching = it != domain_->daemons->end() && it->second->non_launching.contains(name);
            }
            // The host registry holds a send right to its declared endpoint
            // for bootstrap lookups, independently of the job's check-in.
            port->send_rights = port->make_send_count = 1;
            port->system_domain = system;
            domain_->services.emplace(name, std::move(port));
        };
        for (const auto& name : system_services) declare(name, true);
        for (const auto& name : mach_services) declare(name, false);
        system_job_ = !system_services.empty();
        if (process_.opts.display.width_points && !domain_->services.contains("com.apple.backboard.display.services")) {
            auto display = std::make_shared<Port>();
            display->kind = PortKind::BackBoardDisplay;
            domain_->services.emplace("com.apple.backboard.display.services", std::move(display));
            auto power = std::make_shared<Port>();
            power->kind = PortKind::PowerSources;
            power->system_domain = true; // com.apple.powerd.plist is a LaunchDaemon
            domain_->services.emplace("com.apple.PowerManagement.control", std::move(power));
        }
        // 21D61 launchctl print user/501: launchd's iOSUser domain has
        // handle and session uid 501 and owns ordinary mobile App jobs.
        if (process_.opts.user_session) {
            constexpr uint32_t mobile_uid = 501;
            foreground_domain_ = UserDomain{mobile_uid, mobile_uid, process_.audit_token[5]};
        }
    }
}

void Kernel::interrupt_waits() {
    std::lock_guard lock(mutex_);
    interrupt_ulocks();
    cv_.notify_all();
}

Kernel::Kernel(Process& process, std::shared_ptr<IpcDomain> domain, std::optional<LaunchdMemoryLimits> limits)
    : memory_limits(limits), process_(process), domain_(std::move(domain)), mutex_(domain_->mutex), cv_(domain_->changed) {
    // xnu-10002.81.5 kern_proc.c proc_find / proc_pidversion. Register the
    // identity for the lifetime of this task inside its simulated kernel.
    std::lock_guard lock(mutex_);
    domain_->live_tasks.emplace(process_.pid, &process_);
    if (domain_->live_tasks.size() == IpcDomain::kManyTasks) { // from here on count_vm answers from a sample
        std::lock_guard sample(domain_->vm_sample_mutex);
        domain_->renew_vm_sample(nullptr);
    }
}

Kernel::~Kernel() {
    {
        std::lock_guard lock(mutex_);
        if (domain_->live_tasks.erase(process_.pid))
            process_.mem.add_vm_events(domain_->retired_zero_fills, domain_->retired_purges);
    }
    wait_for_vm_samples();
}

void Kernel::wait_for_vm_samples() {
    // No future snapshot can see this task. Drain an earlier scan before
    // its pages are unmapped, even if terminate_space removed it.
    std::scoped_lock drain(domain_->vm_sampling, domain_->vm_wire_sampling);
}

std::optional<uint32_t> Kernel::resident_pid_version(uint64_t pid) {
    if (pid > INT32_MAX) return {};
    std::lock_guard lock(mutex_);
    auto it = domain_->live_tasks.find(uint32_t(pid));
    if (it == domain_->live_tasks.end()) return {};
    return it->second->pid_version;
}

void Kernel::remove_job_services(uint32_t pid) {
    // launchd keeps the receive right of a job's MachServices while the job
    // is not running, so requests wait for a relaunch. A job removed while
    // launchd stops does not come back: its ports are destroyed, the queued
    // requests with them, and each request's send-once reply right notifies
    // its client (destroy_message_rights).
    std::lock_guard lock(mutex_);
    for (auto it = domain_->services.begin(); it != domain_->services.end();) {
        const uint32_t job = it->second ? it->second->service_job_pid : 0;
        if ((job && (job == pid || (!pid && !domain_->live_tasks.contains(job)))) ||
            (!pid && !job && it->second && it->second->non_launching)) {
            if (process_.opts.trace_kernel)
                std::fprintf(stderr, "[launchd] remove %s of pid %u: %zu queued\n", it->first.c_str(), job,
                             it->second->queue.size());
            // This index is the system domain's on-demand registry. Once
            // launchd removes a job, a later lookup cannot start it again.
            // 21D61 launchd 0x100035ddc (804 ESRCH), 0x100038d50 (207
            // BOOTSTRAP_UNKNOWN_SERVICE). Keep the plist and job records
            // alive for in-flight users. Ordinary exits use daemon_exited
            // and never withdraw their names here.
            if (it->second->system_domain && domain_->daemons) {
                const auto declared = domain_->daemons->find(it->first);
                const auto owner = domain_->jobs.find(job);
                if (declared != domain_->daemons->end() && owner != domain_->jobs.end() &&
                    owner->second.system_job && owner->second.label == declared->second->label)
                    domain_->daemons->erase(declared);
            }
            if (it->second->active) discard_port(*it->second);
            it = domain_->services.erase(it);
        } else ++it;
    }
}

// launchd keeps a job's MachServices while it is not running and starts it
// again when a request arrives on one of them (launchd.plist(5) MachServices;
// 21D61 launchd logs "Service only ran for %llu seconds. Pushing respawn out
// by %llu seconds." at 0x1000618fb for the ThrottleInterval wait). A KeepAlive
// job starts again right away. So does one that was killed or that crashed:
// SpringBoard and others on a phone notice at once that audiomxd is gone and
// ask for it again. They do not run here, and the next one to ask may have
// only seconds itself (WebKit gives its GPU process 3 s to answer, and the
// GPU process waits for audiomxd). On a device a crashed daemon is simply
// respawned; here a job that crashes a second time in one run stops its
// requester with the fault instead, so a crash that repeats (most likely a
// gap in this runtime) is not hidden behind relaunches.
bool Kernel::daemon_exited(const LaunchdDaemon& daemon, uint32_t pid, bool crashed, bool killed) {
    constexpr unsigned kRelaunchedCrashes = 1;
    std::lock_guard lock(mutex_);
    auto& job = domain_->daemon_jobs[daemon.label];
    job.exited = true;
    job.relaunch_requested = false;
    // launchd.plist(5) ResetAtClose: "clients receive port death
    // notifications when the job lets go of the receive right. The port will
    // be recreated atomically with respect to bootstrap_look_up() calls".
    // 21D61 launchd 0x1000479ec..0x100047a10 arms MACH_NOTIFY_PORT_DESTROYED
    // at check-in. Its callback (0x100048a58) tests ResetAtClose (bit 4).
    // Until then launchd still owns the receive right: the exiting task
    // cannot return it (xnu-10002.81.5 osfmk/ipc/ipc_port.c ipc_port_destroy).
    // Keep that endpoint and its pending requests for the next launch.
    for (const auto& name : daemon.reset_at_close) {
        const auto found = domain_->services.find(name);
        if (found == domain_->services.end() || !found->second || !found->second->active ||
            found->second->service_job_pid != pid || !found->second->was_checked_in ||
            !found->second->service_checkin.expired())
            continue;
        const auto old = found->second;
        auto fresh = std::make_shared<Port>();
        fresh->service_job_pid = pid;
        fresh->send_rights = fresh->make_send_count = 1; // the registry's
        fresh->system_domain = old->system_domain;
        fresh->non_launching = old->non_launching;
        found->second = std::move(fresh);
        if (process_.opts.trace_kernel)
            std::fprintf(stderr, "[launchd] reset %s of pid %u: %zu queued\n", name.c_str(), pid, old->queue.size());
        discard_port(*old);
    }
    if (crashed && ++job.crashes > kRelaunchedCrashes) return false;
    bool demanded = daemon.keep_alive || killed;
    for (const auto& [name, port] : domain_->services)
        if (port && port->active && !port->non_launching && port->service_job_pid == pid && !port->queue.empty()) demanded = true;
    for (const auto& [endpoint, port] : domain_->event_endpoints)
        if (endpoint.first == daemon.label && port->active) demanded = true; // an event came between its last breath and now
    if (demanded && domain_->relaunch_daemon) {
        job.relaunch_requested = true;
        domain_->relaunch_daemon(job.daemon);
    }
    return true;
}

// The first request starts the job; the others wait until its endpoints exist. Entries of daemon_jobs are never erased,
// so the iterator survives the unlock.
std::string Kernel::start_daemon_locked(std::unique_lock<IpcMutex>& lock, std::shared_ptr<const LaunchdDaemon> daemon) {
    const auto [job, first] = domain_->daemon_jobs.try_emplace(daemon->label);
    if (!first) {
        cv_.wait(lock, [&] { return !job->second.preparing || process_.exiting.load(); });
        return job->second.error;
    }
    job->second.daemon = daemon;
    lock.unlock();
    std::string failure;
    try {
        failure = domain_->start_daemon(process_, *daemon);
    } catch (const std::exception& e) { failure = e.what(); }
    lock.lock();
    job->second.error = std::move(failure);
    job->second.preparing = false;
    cv_.notify_all();
    return job->second.error;
}

// Before anyone asks for it (service_history.h). What goes wrong is told to the one that does.
bool Kernel::start_daemon_ahead(const std::string& label) {
    std::unique_lock lock(mutex_);
    if (process_.exiting || !domain_->start_daemon || !load_launchd_daemons().empty()) return false;
    const auto& known = domain_->loaded_daemons;
    const auto found = std::find_if(known.begin(), known.end(), [&](const auto& daemon) { return daemon->label == label; });
    // assetsd brings the pictures of the user along (photo_library.h): it starts when the App asks for them.
    if (found == known.end() || !(*found)->unsupported.empty() || !startable_daemon(*domain_, label) ||
        label == "com.apple.assetsd" || client_demand_only(label) || domain_->daemon_jobs.contains(label)) return false;
    return start_daemon_locked(lock, *found).empty();
}

bool Kernel::daemon_checked_in(const std::string& label) {
    std::lock_guard lock(mutex_);
    const auto job = domain_->daemon_jobs.find(label);
    if (job == domain_->daemon_jobs.end() || job->second.exited || !job->second.error.empty() || !job->second.daemon) return true;
    const auto& names = job->second.daemon->mach_services;
    return names.empty() || std::any_of(names.begin(), names.end(), [&](const std::string& name) {
        const auto service = domain_->services.find(name);
        return service != domain_->services.end() && service->second->was_checked_in;
    });
}

void Kernel::daemon_running(const std::string& label) {
    std::lock_guard lock(mutex_);
    auto& job = domain_->daemon_jobs[label];
    job.exited = job.relaunch_requested = false;
    job.preparing = false;
    job.error.clear();
}

void Kernel::demand_job(uint32_t pid) {
    if (!domain_->relaunch_daemon || domain_->live_tasks.contains(pid)) return;
    const auto job = domain_->jobs.find(pid);
    if (job == domain_->jobs.end()) return;
    const auto daemon = domain_->daemon_jobs.find(job->second.label);
    if (daemon == domain_->daemon_jobs.end() || !daemon->second.exited || daemon->second.relaunch_requested ||
        !daemon->second.daemon)
        return;
    daemon->second.relaunch_requested = true;
    domain_->relaunch_daemon(daemon->second.daemon);
}

std::shared_ptr<const Port::PendingInstance> Kernel::take_service_demand() {
    std::lock_guard lock(mutex_);
    if (!service_listener_ || !service_listener_->active || service_listener_->queue.empty()) return {};
    return std::exchange(service_listener_->pending_instance, nullptr);
}

void Kernel::discard_service_listener() {
    std::lock_guard lock(mutex_);
    if (service_listener_ && service_listener_->active) discard_port(*service_listener_);
    cv_.notify_all();
}

bool Kernel::terminate_space(bool service_stays) {
    // xnu-10002.81.5 ipc_space.c ipc_space_terminate, ipc_right.c
    // ipc_right_terminate: destroy the receiver or hand it to its backup.
    std::lock_guard lock(mutex_);
    bool delivered = true;
    std::erase_if(domain_->remote_planes, [&](const auto& entry) { return entry.second.owner == process_.pid; });
    for (auto it = domain_->render_slots.begin(); it != domain_->render_slots.end();) {
        if (it->second.pid != process_.pid) { ++it; continue; }
        release_send(*it->second.memory);
        it = domain_->render_slots.erase(it);
    }
    // sync_sema.c semaphore_destroy_all runs for the owning task even when
    // another task still has send rights or a blocked wait object ref.
    for (const auto& reference : owned_semaphores_)
        if (auto s = reference.lock(); s && s->sem_owner && s->sem_owner->unique_id == process_.unique_id)
            deactivate_semaphore(*s);
    owned_semaphores_.clear();
#ifdef _WIN32
    // What the user has allowed was for this App, also while the audio service goes on.
    if (process_.foreground_application && domain_->camera) domain_->camera->end();
    if (process_.foreground_application && domain_->microphone) domain_->microphone->end();
#endif
    for (const auto& reference : domain_->surface_connections) {
        if (const auto port = reference.lock(); port && port->io_owner_pid == process_.pid &&
            !port->io_connection_closed && !close_surface_connection(process_.mem, *port))
            delivered = false;
    }
    if (domain_->live_tasks.erase(process_.pid))
        process_.mem.add_vm_events(domain_->retired_zero_fills, domain_->retired_purges);
    // 21D61 launchd 0x10003c3e4..444: unlinking a subscription
    // invalidates the publisher's snapshot. Non-daemon jobs end with
    // their process. Daemon subscriptions belong to the persistent job.
    if (auto it = domain_->jobs.find(process_.pid); it != domain_->jobs.end()) {
        auto& job = it->second;
        if (job.system_job) {
            for (auto& [stream, pub] : domain_->event_publishers)
                if (pub.label == job.label && pub.poll && pub.poll->receiver == this) pub.poll.reset();
        } else {
            for (const auto& event : job.events) {
                if (!event.token) continue;
                const auto publisher = domain_->event_publishers.find(event.stream);
                if (publisher == domain_->event_publishers.end()) continue;
                publisher->second.changed = true;
                auto poll = std::exchange(publisher->second.poll, {});
                if (!poll || !poll->active) continue;
                queue_message(*poll, launchd_reply(false, 0, 0));
                if (poll->receiver && !poll->receiver->process_.exiting &&
                    !poll->receiver->notify_event_queues(EventSource::Mach)) delivered = false;
            }
            job.events.clear();
        }
    }
    // xnu-10002.81.5 kern_exit.c proc_exit -> proc_knote(p, NOTE_EXIT |
    // (p->p_xstat & 0xffff)). Publish before waking attached knotes.
    // Launchd can retain the Process long after the IPC space dies.
    if (proc_exit_status_ && !proc_exit_status_->has_value())
        *proc_exit_status_ = process_.wait_status.load();
    for (const auto& [pid, task] : domain_->live_tasks)
        if (task->kernel.proc_notes_ && !task->kernel.notify_event_queues() && !task->exiting) delivered = false;
    for (auto& [name, e] : space_) {
        if (!e.receive) continue;
        delete_name_request(e);
        if (!release_receive(name, e)) delivered = false;
    }
    for (auto& [name, e] : space_) {
        delete_name_request(e);
        if (e.send_once && e.port) send_name_notification(e.port, 71, 0);
        e.send_once = 0;
        set_named_sends(e, 0);
    }
    // Empty semaphore entries must not retain object refs after this IPC
    // space exits (sync_sema.c semaphore_no_senders / semaphore_free).
    std::erase_if(space_, [](const auto& item) {
        return item.second.port && item.second.port->kind == PortKind::Semaphore;
    });
    for (auto& port : registered_)
        if (const auto old = std::exchange(port, nullptr); old && old->active && old->counts_send_rights()) release_send(*old);
    for (auto& action : exception_actions_)
        if (const auto port = std::exchange(action.port, nullptr)) release_send(*port);
    if (service_listener_ && service_listener_->active) {
        // The listener of an XPC service is launchd's, as a daemon's endpoints are (daemon_exited). A service that has
        // ended, most of them do so by themselves when they have nothing to do, runs again for the next message.
        if (service_stays) service_listener_->pending_instance = std::make_shared<Port::PendingInstance>(
            *service_job_, service_creator_[5], service_creator_id_);
        else discard_port(*service_listener_);
    }
    // The process domain owns the receive rights of unstarted instances.
    for (auto& [key, instance] : service_instances_) {
        if (instance.listener->pending_instance && instance.listener->active) {
            instance.listener->pending_instance.reset();
            discard_port(*instance.listener);
        }
    }
    if (debug_control_port_) {
        release_send(*debug_control_port_);
        debug_control_port_.reset();
    }
    cv_.notify_all();
    return delivered;
}

void Kernel::trace_senders(IpcDomain& domain) {
    std::lock_guard lock(domain.mutex);
    std::map<const Port*, std::string> held;
    const auto hold = [&](const std::shared_ptr<Port>& port, const std::string& where) {
        if (port && port->active && port->no_senders_notify) held[port.get()] += " " + where;
    };
    std::set<const Port*> visited;
    const std::function<void(const Port&, const std::string&)> queued = [&](const Port& port, const std::string& at) {
        if (!visited.insert(&port).second) return;
        for (const auto& message : port.queue) {
            const std::string where = at + "/queued";
            const auto inside = [&](const std::shared_ptr<Port>& right) {
                hold(right, where);
                if (right) queued(*right, where);
            };
            inside(message.header_reply);
            inside(message.service_right);
            for (const auto& right : message.rights) inside(right.port);
        }
    };
    char text[64];
    for (const auto& [pid, task] : domain.live_tasks)
        for (const auto& [name, e] : task->kernel.space_) {
            if (!e.port) continue;
            std::snprintf(text, sizeof text, "%u:%x", pid, name);
            if (e.send_refs) hold(e.port, text);
            if (e.receive) queued(*e.port, text);
        }
    for (const auto& [pid, task] : domain.live_tasks)
        for (const auto& [name, e] : task->kernel.space_) {
            if (!e.receive || !e.port || !e.port->no_senders_notify) continue;
            std::fprintf(stderr, "[no-senders] pid=%u port=%x rights=%u queued=%zu held by%s\n", pid, name,
                         e.port->send_rights, e.port->queue.size(), held[e.port.get()].c_str());
        }
}

void Kernel::ensure_task() {
    if (task_port_) return;
    auto t = std::make_shared<Port>();
    t->kind = PortKind::Task;
    t->object = process_.pid;
    task_port_ = insert_port(t, false, 1);
    host_port_ = insert_port(host_port_for(host_port_object() == kHostPrivObject), false, 1);
}

// xnu-10002.81.5 bsd/kern/kern_prot.c set_security_token: a task whose
// effective uid is 0 gets host_priv as its TASK_HOST_PORT
// (osfmk/kern/task.c task_set_security_tokens), any other the host port;
// each credential change sets it again. mac_system_check_host_priv (the
// Sandbox operation "mach-priv-host-port" in the 21D61 kernel) can still
// refuse it. These tasks carry no Seatbelt profile at exec, and 21D61
// usermanagerd's --init boot task needs host_priv for
// host_set_multiuser_config_flags at every boot. How the platform profile
// rules on the operation has not been decoded.
const std::shared_ptr<Port>& Kernel::task_name_port(uint32_t pid) {
    auto& port = domain_->task_names[pid];
    if (!port) {
        port = std::make_shared<Port>();
        port->kind = PortKind::TaskName;
        port->object = pid;
    }
    return port;
}

uint64_t Kernel::host_port_object() const { return process_.euid() == 0 ? kHostPrivObject : 0; }

std::shared_ptr<Port> Kernel::host_port_for(bool privileged) {
    auto& port = domain_->host_ports[privileged ? 1 : 0];
    if (!port) {
        port = std::make_shared<Port>();
        port->kind = PortKind::Host;
        port->object = privileged ? kHostPrivObject : 0;
    }
    return port;
}

bool Kernel::handle(Cpu& cpu, int64_t number) {
    number = arm64_svc_number(uint64_t(number));
    const MainStallCalls counted(cpu.thread, number);
    if (number == -3 || number == -4) {
        // XNU arm64/sleh.c handle_mach_{absolute,continuous}_time_trap:
        // replace only saved x0, leaving x1..x30 and CPSR/NZCV untouched.
        // libsyscall/wrappers/mach_{absolute_time.s,continuous_time.c} use
        // CNTVCT plus commpage offsets. map_commpage sets both offsets to 0
        // (no guest sleep), so both traps use the very same counter read.
        cpu.set_x(0, cpu.GetCNTPCT());
        return true;
    }
    if (cpu.thread.time_constraint) cpu.thread.host_schedule->realtime_calls.fetch_add(1, std::memory_order_relaxed);
    if (number == kTimebaseInfoTrap) {
        // xnu-10002.81.5 kern/clock.c mach_timebase_info_trap() calls
        // arm/rtclock.c clock_timebase_info(), ignores copyout's error, and
        // returns KERN_SUCCESS. Our virtual CNTVCT is 24 MHz (Cpu::GetCNTPCT),
        // hence nanoseconds = ticks * 125 / 3.
        const uint32_t info[2] = {125, 3};
        cpu.proc.mem.write(cpu.x(0), info, sizeof info);
        cpu.set_x(0, KERN_SUCCESS);
        return true;
    }
    // xnu-10002.81.5 osfmk/arm64/sleh.c handle_svc() dispatches this
    // before BSD/Mach; machine_routines.c platform_syscall() uses x3.
    if (uint32_t(number) == 0x80000000u) {
        switch (uint32_t(cpu.x(3))) {
        case 2: // platform_syscall: thread_set_cthread_self(x0), no x0 return value
            // machdep_call.c -> pcb.c machine_thread_set_tsd_base(): an
            // out-of-map pointer clears the TSD base; it is not dereferenced.
            cpu.thread.tpidrro_el0 = cpu.x(0) >= GuestMemory::kAddressLimit ? 0 : cpu.x(0);
            return true;
        case 3: // platform_syscall: thread_get_cthread_self()
            cpu.set_x(0, cpu.thread.tpidrro_el0);
            return true;
        default:
            cpu.fault("unimplemented ARM platform syscall #" + std::to_string(cpu.x(3)), cpu.pc() - 4, 0);
            return true;
        }
    }
    // Zero is BSD's indirect syscall entry, not a Mach trap.
    if (number >= 0) return bsd(cpu, number);
    // XNU kern/syscall_sw.c mach_trap_table (128 slots), and arm64/bsd_arm64.c
    // mach_syscall bad: reserved/out-of-range entries raise EXC_SYSCALL with
    // the positive trap number. They must not fall through to BSD/ENOSYS.
    const auto trap = -number;
    const bool exists = (trap >= 10 && trap <= 16) || (trap >= 18 && trap <= 29) ||
        (trap >= 31 && trap <= 53) || (trap >= 58 && trap <= 62) || trap == 70 || trap == 72 ||
        trap == 76 || trap == 77 || (trap >= 88 && trap <= 96) || trap == 100;
    if (!exists) {
        cpu.fault("EXC_SYSCALL (7) code=" + std::to_string(trap) +
                  ": exception delivery is not implemented", cpu.pc() - 4, 0);
        return true;
    }
    if (number == -59 || number == -60) return scheduler_yield(cpu, number == -59);
    if (number == -61) return thread_switch(cpu);
    // ipc/mach_kernelrpc.c: these traps use the current task's map
    // directly. GuestMemory serializes map changes, including address
    // selection for ANYWHERE. Never hold IPC while waiting on that lock.
    if (number == kVmMapTrap || number == kVmAllocateTrap || number == kVmDeallocateTrap ||
        number == kVmProtectTrap || number == kVmPurgableControlTrap) {
        if (!current_vm_target(uint32_t(cpu.x(0)))) {
            cpu.set_x(0, MACH_SEND_INVALID_DEST);
        } else if (number == kVmProtectTrap) {
            cpu.set_x(0, vm_protect_address(cpu, cpu.x(1), cpu.x(2), uint32_t(cpu.x(3)) != 0, uint32_t(cpu.x(4))));
        } else if (number == kVmPurgableControlTrap) {
            // GET would also admit a task-read send. Only control and
            // name ports are currently issued, and name ports do not qualify.
            // xnu-10002.81.5 ipc/mach_kernelrpc.c::_kernelrpc_mach_vm_purgable_control_trap
            // and bsd/libkern/copyio.h. Copyin is required even for GET. A failed
            // copyout is reported after the successful object state change.
            auto state = cpu.proc.mem.load<int32_t>(cpu.x(3));
            if (!state) { cpu.set_x(0, 10 /* KERN_MEMORY_ERROR */); return true; }
            std::string unsupported;
            int kr = cpu.proc.mem.purgable_control(cpu.x(1), int32_t(cpu.x(2)), *state, unsupported);
            if (!unsupported.empty()) {
                cpu.fault("mach_vm_purgable_control: " + unsupported, cpu.pc() - 4, cpu.x(1));
                return true;
            }
            if (kr == KERN_SUCCESS && !cpu.proc.mem.store<int32_t>(cpu.x(3), *state)) kr = 10;
            cpu.set_x(0, kr);
        } else if (number == kVmMapTrap) {
            cpu.set_x(0, vm_map(cpu, cpu.x(1), cpu.x(2), cpu.x(3), uint32_t(cpu.x(4)), uint32_t(cpu.x(5))));
        } else if (number == kVmAllocateTrap) {
            cpu.set_x(0, vm_allocate(cpu, cpu.x(1), cpu.x(2), uint32_t(cpu.x(3))));
        } else {
            cpu.set_x(0, vm_deallocate_address(cpu.x(1), cpu.x(2)));
        }
        return true;
    }
    std::unique_lock lock(mutex_, std::defer_lock);
    acquire_ipc(lock);
    ensure_task();
    switch (number) {
    case -100: { // xnu-10002.81.5 iokit/Kernel/IOUserClient.cpp::iokit_user_client_trap
        const auto* e = entry(uint32_t(cpu.x(0)));
        if (e && e->send_refs && e->port && e->port->kind == PortKind::IOSurfaceConnection) {
            std::string missing;
            auto port = e->port; // IOSurfaceLock may drop the IPC lock for a GPU fence.
            // 21D61 IOSurfaceSharedEvent 0x1a9c01d44 / 0x1a9c01cdc: traps 6
            // (port, value, milliseconds) and 7 (port, value).
            if ((cpu.x(1) == 6 || cpu.x(1) == 7) && !port->io_connection_closed && port->io_owner_pid == cpu.proc.pid) {
                cpu.set_x(0, cpu.x(1) == 6 ? wait_shared_event(cpu, lock, uint32_t(cpu.x(2)), cpu.x(3), uint32_t(cpu.x(4)))
                                           : set_shared_event(cpu, uint32_t(cpu.x(2)), cpu.x(3)));
                return true;
            }
            auto kr = surface_trap(cpu, *port, lock, missing);
            if (!missing.empty()) cpu.fault(missing, cpu.pc()-4, 0);
            else cpu.set_x(0, kr);
        } else if (e && e->send_refs && e->port && e->port->kind == PortKind::IOAudio2Connection) {
            // IOUserClient.cpp iokit_user_client_trap: index in x1, then six
            // arguments. HALS_IOA2UCDevice::DoIO (21D61 CoreAudio 0x1b8d30d34)
            // is trap 0: is input, frame count, and the sample time and host
            // time of the cycle as a high and a low word each.
            auto& client = *e->port;
            if (cpu.x(1) != 0) cpu.fault("IOAudio2Device trap " + std::to_string(cpu.x(1)), cpu.pc()-4, 0);
            else if (!client.io_audio || client.io_connection_closed) cpu.set_x(0, 0xe00002cdu); // kIOReturnNotOpen
            else {
                std::string missing;
                const auto kr = client.io_audio->do_io(cpu.x(2), uint32_t(cpu.x(3)), cpu.x(4) << 32 | uint32_t(cpu.x(5)),
                                                       cpu.x(6) << 32 | uint32_t(cpu.x(7)), missing);
                if (!missing.empty()) cpu.fault(missing, cpu.pc()-4, 0);
                else cpu.set_x(0, uint32_t(kr));
            }
        } else if (!e || !e->send_refs) cpu.set_x(0, 0xe00002c2u);
        else cpu.fault("IOKit trap on unsupported user client", cpu.pc()-4, 0);
        return true;
    }
    case -43: {
        // xnu-10002.81.5 kern/syscall_sw.c #43, ipc/ipc_voucher.c
        // mach_generate_activity_id. target is unused. OSAddAtomic64
        // returns the old value (libkern/gen/OSAtomicOperations.c).
        const int32_t count = int32_t(cpu.x(1));
        if (count <= 0 || count > 16) { // mach/mach_voucher_types.h MACH_ACTIVITY_ID_COUNT_MAX
            cpu.set_x(0, KERN_INVALID_ARGUMENT);
            return true;
        }
        const auto first = domain_->next_activity_id;
        domain_->next_activity_id += count;
        // The trap returns copyout's errno, including EFAULT (bsd/sys/errno.h).
        cpu.set_x(0, cpu.proc.mem.store<uint64_t>(cpu.x(2), first) ? KERN_SUCCESS : 14);
        return true;
    }
    // xnu task_self_trap / host_self_trap hand out one more send right each
    // call (ipc_port_copy_send); callers balance them with mach_port_deallocate.
    case kTaskSelfTrap: ++space_[task_port_].send_refs; cpu.set_x(0, task_port_); return true;
    case -70: cpu.set_x(0, create_voucher(cpu)); return true; // kern/syscall_sw.c trap 70
    case -44: {
        // xnu-10002.81.5 bsd/vm/vm_unix.c task_name_for_pid: the caller's task
        // port, then a live process that is the caller or has the same
        // uid or ruid as the caller's, or any process for the superuser,
        // yields a send right to its task name port; otherwise MACH_PORT_NULL
        // and KERN_FAILURE. These tasks carry no Seatbelt policy for
        // mac_proc_check_get_task.
        const auto* target = entry(uint32_t(cpu.x(0)));
        const auto pid = uint32_t(cpu.x(1));
        uint32_t name = 0;
        const bool task_ok = target && target->send_refs && target->port && target->port->kind == PortKind::Task;
        const auto job = domain_->jobs.find(pid);
        const bool same_user = job != domain_->jobs.end() &&
            (cpu.proc.euid() == 0 || job->second.audit_token[1] == cpu.proc.euid() ||
             job->second.audit_token[3] == cpu.proc.audit_token[3]);
        if (task_ok && same_user) {
            name = copyout_send_right(task_name_port(pid), PORT_SEND);
        }
        if (!cpu.proc.mem.store<uint32_t>(cpu.x(2), name == UINT32_MAX ? 0 : name)) {}
        cpu.set_x(0, name && name != UINT32_MAX ? KERN_SUCCESS : 5 /* KERN_FAILURE */);
        return true;
    }
    case -45: {
        // vm_unix.c task_for_pid: a process gets its own port. For any other
        // process, AMFI refuses a caller that is not a debugger.
        const auto* target = entry(uint32_t(cpu.x(0)));
        const bool own = uint32_t(cpu.x(1)) == cpu.proc.pid && target && target->send_refs && target->port &&
                         target->port->kind == PortKind::Task;
        if (own) ++space_[task_port_].send_refs;
        cpu.proc.mem.store<uint32_t>(cpu.x(2), own ? task_port_ : 0);
        cpu.set_x(0, own ? KERN_SUCCESS : 5 /* KERN_FAILURE */);
        return true;
    }
    case -46: {
        // vm_unix.c pid_for_task: a task port or a task name port.
        const auto* target = entry(uint32_t(cpu.x(0)));
        int32_t pid = -1;
        if (target && target->send_refs && target->port) {
            if (target->port == entry(task_port_)->port) pid = int32_t(cpu.proc.pid);
            else if (target->port->kind == PortKind::TaskName && domain_->jobs.contains(uint32_t(target->port->object))) pid = int32_t(target->port->object);
            else if (target->port->kind == PortKind::Task) return false;
        }
        cpu.proc.mem.store<int32_t>(cpu.x(1), pid);
        cpu.set_x(0, pid > 0 ? KERN_SUCCESS : 5 /* KERN_FAILURE */);
        return true;
    }
    case kHostSelfTrap: {
        // The TASK_HOST_PORT follows the current credential (set_security_token).
        if (space_[host_port_].port->object != host_port_object())
            host_port_ = copyout_send_right(host_port_for(host_port_object() == kHostPrivObject), PORT_SEND);
        ++space_[host_port_].send_refs;
        cpu.set_x(0, host_port_);
        return true;
    }
    case kThreadSelfTrap: cpu.set_x(0, thread_port_for(process_.find_thread(cpu.thread.pthread_self()))); return true;
    case kMachReplyPort: {
        auto p = std::make_shared<Port>();
        p->kind = PortKind::Reply;
        cpu.set_x(0, insert_port(p, true, 0));
        return true;
    }
    case kThreadGetSpecialReplyPort: {
        // xnu-10002.81.5 osfmk/kern/ipc_tt.c thread_get_special_reply_port:
        // unbind the old thread reference, preserving user rights. Bind a
        // new message queue with receive and one send right to this thread.
        auto p = std::make_shared<Port>();
        p->kind = PortKind::Reply;
        const auto name = insert_port(p, true, 1);
        p->special_reply = true;
        cpu.thread.special_reply_port = std::move(p);
        cpu.set_x(0, name);
        return true;
    }
    case kPortTypeTrap: {
        // xnu-10002.81.5 ipc/mach_kernelrpc.c _kernelrpc_mach_port_type_trap:
        // only current task takes the trap fast path. ipc/mach_port.c
        // mach_port_type handles NULL/DEAD, then ipc/ipc_right.c ipc_right_info
        // collects the live right types. mach/port.h shifts right number by 16.
        if (uint32_t(cpu.x(0)) != task_port_) { cpu.set_x(0, MACH_SEND_INVALID_DEST); return true; }
        const uint32_t name = uint32_t(cpu.x(1));
        auto* e = entry(name);
        const uint32_t type = name == UINT32_MAX ? 1u << 20 : (e ? e->right_types() : 0);
        if (!type) cpu.set_x(0, KERN_INVALID_NAME);
        else cpu.set_x(0, cpu.proc.mem.store<uint32_t>(cpu.x(2), type) ? KERN_SUCCESS : 10 /* KERN_MEMORY_ERROR */);
        return true;
    }
    case kPortGetAttributesTrap: {
        // xnu-10002.81.5 ipc/mach_kernelrpc.c _kernelrpc_mach_port_get_attributes_trap,
        // bsd/libkern/copyio.h: mach_copyin/out faults become KERN_MEMORY_ERROR.
        if (uint32_t(cpu.x(0)) != task_port_) { cpu.set_x(0, MACH_SEND_INVALID_DEST); return true; }
        auto count = cpu.proc.mem.load<uint32_t>(cpu.x(4));
        if (!count) { cpu.set_x(0, 10); return true; }
        if (const auto flavor = uint32_t(cpu.x(2)); flavor == 2 || flavor == 7) {
            std::array<uint32_t, 11> status{};
            std::array<uint32_t, 17> words{};
            uint32_t n = std::min(*count, 17u);
            auto result = get_port_status(uint32_t(cpu.x(1)), flavor, n, status);
            std::copy(status.begin(), status.end(), words.begin());
            if (!result && (!cpu.proc.mem.write(cpu.x(3), words.data(), n * 4) || !cpu.proc.mem.store<uint32_t>(cpu.x(4), n))) result = 10;
            cpu.set_x(0, result);
            return true;
        } else if (!flavor || flavor > 9) {
            cpu.set_x(0, KERN_INVALID_ARGUMENT);
            return true;
        }
        if (uint32_t(cpu.x(2)) != 1) {
            cpu.fault("mach_port_get_attributes flavor " + std::to_string(uint32_t(cpu.x(2))) +
                      " is not implemented", cpu.pc() - 4, 0);
            return true;
        }
        uint32_t n = std::min(*count, 17u), limit = 0;
        auto result = get_queue_limit(uint32_t(cpu.x(1)), n, limit);
        if (!result && (!cpu.proc.mem.store<uint32_t>(cpu.x(4), n) ||
            (n && !cpu.proc.mem.store<uint32_t>(cpu.x(3), limit)))) result = 10;
        cpu.set_x(0, result);
        return true;
    }
    case kPortAllocateTrap: cpu.set_x(0, port_allocate(cpu, uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), cpu.x(2))); return true;
    case kPortRequestNotificationTrap: cpu.set_x(0, request_notification(cpu)); return true;
    case kPortConstructTrap: cpu.set_x(0, port_construct(cpu, uint32_t(cpu.x(0)), cpu.x(1), cpu.x(2), cpu.x(3))); return true;
    case kPortDestructTrap: cpu.set_x(0, port_destruct(cpu, uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), int32_t(cpu.x(2)), cpu.x(3))); notify_event_queues(cpu, EventSource::Mach); return true;
    case kPortGuardTrap: case kPortUnguardTrap:
        cpu.set_x(0, port_guard(cpu, uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), cpu.x(2),
                                uint32_t(cpu.x(3)) != 0, number == kPortUnguardTrap));
        return true;
    case kPortDeallocateTrap: cpu.set_x(0, port_deallocate(uint32_t(cpu.x(0)), uint32_t(cpu.x(1)))); return true;
    case kPortModRefsTrap:
        cpu.set_x(0, port_mod_refs(cpu, uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), uint32_t(cpu.x(2)), int32_t(cpu.x(3))));
        notify_event_queues(cpu, EventSource::Mach);
        return true;
    case kPortInsertRightTrap:
        cpu.set_x(0, port_insert_right(cpu, uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), uint32_t(cpu.x(2)), uint32_t(cpu.x(3))));
        return true;
    case kPortInsertMemberTrap: case kPortExtractMemberTrap: case kPortMoveMemberTrap: {
        int operation = number == kPortInsertMemberTrap ? 0 : number == kPortExtractMemberTrap ? 1 : 2;
        const auto name = uint32_t(cpu.x(1));
        bool had_messages = false;
        const auto result = port_member(uint32_t(cpu.x(0)), name, uint32_t(cpu.x(2)), operation, had_messages);
        cpu.set_x(0, result);
        // xnu-10002.81.5 ipc/ipc_mqueue.c ipc_mqueue_add_locked only
        // preposts queued messages. kern/waitq.c waitq_unlink_locked
        // removes the link, leaving an empty port's sets just as ready.
        // Refresh nonempty moves/removals too (a knote can lose readiness).
        // notify_event_queues already checks receivers under this same lock.
        if (result == KERN_SUCCESS && had_messages)
            notify_event_queues(cpu, EventSource::Mach);
        return true;
    }
    case kMachMsg2Trap: cpu.set_x(0, mach_msg2(cpu, lock)); return true;
    case kClockSleepTrap: {
        // xnu-10002.81.5 kern/clock_oldops.c clock_sleep_trap,
        // clock_sleep_internal and check_time; mach/clock_types.h:
        // TIME_ABSOLUTE 0, TIME_RELATIVE 1. No name at all is SYSTEM_CLOCK.
        const uint32_t name = uint32_t(cpu.x(0));
        const auto* clock = name ? entry(name) : nullptr;
        if (name && (!clock || !clock->send_refs || !clock->port || clock->port->kind != PortKind::Clock)) {
            cpu.set_x(0, KERN_INVALID_ARGUMENT);
            return true;
        }
        if (clock && clock->port->object != 0) { // only SYSTEM_CLOCK
            cpu.set_x(0, 5 /* KERN_FAILURE */);
            return true;
        }
        const uint32_t type = uint32_t(cpu.x(1));
        std::array<uint32_t, 2> time{uint32_t(cpu.x(2)), uint32_t(cpu.x(3))};
        const auto now = [] { return Cpu::counter_ticks(); };
        const auto put = [&](uint64_t ticks) { // 24 MHz: 3 ticks are 125 ns
            time = {uint32_t(ticks / 24000000), uint32_t(ticks % 24000000 * 125 / 3)};
        };
        uint64_t result = KERN_SUCCESS;
        if ((type & ~1u) || time[1] >= 1000000000) result = KERN_INVALID_VALUE;
        else {
            const uint64_t span = uint64_t(time[0]) * 24000000 + (uint64_t(time[1]) * 3 + 124) / 125;
            const uint64_t deadline = type ? now() + span : span;
            const auto interrupted = [&] { return cpu.proc.exiting.load() || cpu.thread.safe_abort_pending(); };
            for (uint64_t at = now(); at < deadline && !interrupted(); at = now()) {
                const auto ticks = std::min<uint64_t>(deadline - at, 86400ull * 24000000);
                cv_.wait_for(lock, std::chrono::nanoseconds((ticks * 125 + 2) / 3), interrupted);
            }
            if (now() < deadline) result = 14; // KERN_ABORTED
            put(result ? deadline : now());
        }
        cpu.proc.mem.write(cpu.x(4), time.data(), sizeof time); // a failure says nothing
        cpu.set_x(0, result);
        return true;
    }
    case kMachWaitUntilTrap: {
        // xnu-10002.81.5 kern/syscall_sw.c slot 90, kern/clock.c
        // mach_wait_until_trap: one absolute 64-bit deadline, THREAD_ABORTSAFE.
        // sched_prim.c assert_wait_deadline_with_leeway -> waitq.c
        // waitq_assert_wait64_locked arms a timer only for a nonzero deadline.
        // Task exit interrupts this wait. No pthread cancellation point here.
        const auto deadline = cpu.x(0);
        const auto interrupted = [&] { return cpu.proc.exiting.load() || cpu.thread.safe_abort_pending(); };
        if (!deadline) cv_.wait(lock, interrupted);
        while (deadline && !interrupted()) {
            const uint64_t now = Cpu::counter_ticks();
            if (now >= deadline) break;
            // Same 24 MHz timebase as trap 89. Bound conversion and the host
            // time point even for UINT64_MAX. Recheck the counter after waking.
            const auto ticks = std::min<uint64_t>(deadline - now, 86400ull * 24000000);
            cv_.wait_for(lock, std::chrono::nanoseconds((ticks * 125 + 2) / 3), interrupted);
        }
        cpu.set_x(0, interrupted() ? 14 /* KERN_ABORTED */ : KERN_SUCCESS);
        return true;
    }
    case -91: case -92: case -93: case -94: case -95: cpu.set_x(0, mk_timer_call(cpu, number)); return true;
    case kSemaphoreSignalTrap: cpu.set_x(0, semaphore_signal(uint32_t(cpu.x(0)), false)); return true;
    case kSemaphoreSignalAllTrap: cpu.set_x(0, semaphore_signal(uint32_t(cpu.x(0)), true)); return true;
    case kSemaphoreWaitTrap: cpu.set_x(0, semaphore_wait(cpu, lock, uint32_t(cpu.x(0)), {}, false, 0, 0)); return true;
    case kSemaphoreWaitSignalTrap:
        cpu.set_x(0, semaphore_wait(cpu, lock, uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), false, 0, 0));
        return true;
    case kSemaphoreTimedwaitTrap:
        cpu.set_x(0, semaphore_wait(cpu, lock, uint32_t(cpu.x(0)), {}, true, uint32_t(cpu.x(1)), uint32_t(cpu.x(2))));
        return true;
    case kSemaphoreTimedwaitSignalTrap:
        cpu.set_x(0, semaphore_wait(cpu, lock, uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), true, uint32_t(cpu.x(2)), uint32_t(cpu.x(3))));
        return true;
    case kMachMsgTrap: cpu.set_x(0, mach_msg(cpu, lock, false)); return true;
    case kMachMsgOverwriteTrap: cpu.set_x(0, mach_msg(cpu, lock, true)); return true;
    default: return false;
    }
}

}  // namespace ipa
