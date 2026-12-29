#include "render_window.h"
#include "pointer_motion_queue.h"
#include "pointer_viewport.h"
#include "picture_layout.h"
#include "window_aspect_resize.h"
#include "window_input.h"
#include "key_overlay.h"
#include "guest_process.h"
#include "layout.h"
#include "file_picker.h"
#include "alert.h"
#include "host_names.h"
#include "microphone.h"
#include "camera.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <stdexcept>
#include <dwmapi.h>
#include <windowsx.h>
#include <xinput.h>
#include <dbt.h>
#include <string>
#include <utility>
#include <vector>
#include <array>
#include <memory>
#pragma comment(lib, "dwmapi.lib")

namespace ipa {
namespace {
// Diagnostic mode only. Export the whole retained window, including input
// near startup. The summary still reports overflow to the strict verifier.
constexpr size_t pointer_stage_capacity = 32768, pointer_stage_window = pointer_stage_capacity;
struct PointerStageRecord {
    uint64_t seq, tick, packet, pthread, depth;
    uint32_t pid, version, stage, phase;
};
struct PointerStageRing {
    std::mutex mutex;
    std::array<PointerStageRecord, pointer_stage_capacity> rows{};
    uint64_t written = 0;
};
PointerStageRing& pointer_stage_ring() { static PointerStageRing ring; return ring; }
}
bool pointer_stage_trace_enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("IPA_TRACE_POINTER_STAGES");
        return value && value[0] == '1' && value[1] == '\0';
    }();
    return enabled;
}
void record_pointer_stage(Process& proc, unsigned stage, unsigned long long packet,
                          unsigned phase, unsigned long long pthread, unsigned long long depth) {
    if (!pointer_stage_trace_enabled()) return;
    const auto tick = Cpu::counter_ticks();
    auto& ring = pointer_stage_ring();
    std::lock_guard lock(ring.mutex);
    ring.rows[ring.written % pointer_stage_capacity] = {
        ring.written, tick, packet, pthread, depth, proc.pid, proc.pid_version, stage, phase};
    ++ring.written;
}
void dump_pointer_stage_trace() {
    if (!pointer_stage_trace_enabled()) return;
    auto rows = std::make_unique<std::array<PointerStageRecord, pointer_stage_window>>();
    uint64_t written;
    size_t count;
    {
        auto& ring = pointer_stage_ring();
        std::lock_guard lock(ring.mutex);
        written = ring.written;
        count = size_t(std::min<uint64_t>(written, pointer_stage_window));
        for (size_t i = 0; i < count; ++i)
            (*rows)[i] = ring.rows[(written - count + i) % pointer_stage_capacity];
    }
    const auto retained = std::min<uint64_t>(written, pointer_stage_capacity);
    std::fprintf(stderr, "[pointer-stages] written=%llu capacity=%zu retained=%llu overwritten=%llu window=%zu omitted_retained=%llu ticks_per_second=24000000\n",
        (unsigned long long)written, pointer_stage_capacity, (unsigned long long)retained,
        (unsigned long long)(written-retained), count, (unsigned long long)(retained-count));
    for (size_t i = 0; i < count; ++i) {
        const auto& r = (*rows)[i];
        std::fprintf(stderr, "[pointer-stage] seq=%llu tick=%llu pid=%u version=%u pthread=%#llx stage=%u packet=%llu phase=%u depth=%llu\n",
            (unsigned long long)r.seq, (unsigned long long)r.tick, r.pid, r.version,
            (unsigned long long)r.pthread, r.stage, (unsigned long long)r.packet,
            r.phase, (unsigned long long)r.depth);
    }
}
// One Mach wakeup per pending batch. CFRunLoop drains the host queue on the
// guest main thread; input delivery has no polling or per-frame dependencies.
bool Kernel::subscribe_pointer(uint32_t name) {
    std::lock_guard lock(mutex_);
    auto* e = entry(name);
    if (!e || !e->receive || !e->port || e->port->receiver != this) return false;
    pointer_port_ = e->port;
    pointer_events_.clear();
    return true;
}

void Kernel::post_pointer(const IPAPointerEvent& event) {
    record_pointer_stage(process_, 100, event.timestamp, event.phase);
    std::lock_guard lock(mutex_);
    auto port = pointer_port_.lock();
    if (!port || !port->active || port->receiver != this || process_.exiting) return;
    const bool wake = pointer_events_.empty();
    // Leave existing gestures unchanged unless the diagnostic is explicitly
    // enabled. The queue helper never changes contact boundaries or wakeups.
    static const auto backlog_policy = [] {
        const char* terminal=std::getenv("IPA_POINTER_COMPACT_TERMINAL");
        if (terminal && std::strcmp(terminal,"1")==0) return PointerBacklog::CompactBeforeEnd;
        const char* enabled = std::getenv("IPA_POINTER_COMPACT_BACKLOG");
        return enabled && enabled[0] == '1' && enabled[1] == '\0'
            ? PointerBacklog::CompactOldMotion : PointerBacklog::PreserveTail;
    }();
    enqueue_pointer_sample(pointer_events_,event,backlog_policy);
    record_pointer_stage(process_, 101, event.timestamp, event.phase, 0, pointer_events_.size());
    if (!wake) return;
    wake_input_port(*port, "pointer");
    record_pointer_stage(process_, 102, event.timestamp, event.phase, 0, pointer_events_.size());
}

// Header-only private bridge message. copy_message supplies the receiver
// port name and trailer, as for a host calendar notification.
bool Kernel::wake_input_port(Port& port, const char* what) {
    const uint32_t header[]{17u << 8, 24, 0, 0, 0, 1};
    MachMessage msg;
    msg.bytes.resize(sizeof(header));
    std::memcpy(msg.bytes.data(), header, sizeof(header));
    queue_message(port, std::move(msg));
    if (notify_event_queues(EventSource::Mach)) return true;
    process_.record_fault(Fault{std::string(what) + " notification could not schedule receiver"});
    return false;
}

bool Kernel::next_pointer(IPAPointerEvent& event) {
    std::lock_guard lock(mutex_);
    if (pointer_events_.empty()) return false;
    event = pointer_events_.front();
    pointer_events_.pop_front();
    record_pointer_stage(process_, 103, event.timestamp, event.phase, 0, pointer_events_.size());
    return true;
}

namespace {
using Gamepads = std::array<IPAGamepadEvent, IPAGamepadCount>;
static_assert(IPAGamepadCount == XUSER_MAX_COUNT && sizeof(IPAGamepadEvent) == 32);

struct XInputApi {
    HMODULE dll = LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    decltype(&XInputGetState) state = dll ?
        reinterpret_cast<decltype(state)>(GetProcAddress(dll, "XInputGetState")) : nullptr;
    decltype(&XInputGetBatteryInformation) battery = dll ?
        reinterpret_cast<decltype(battery)>(GetProcAddress(dll, "XInputGetBatteryInformation")) : nullptr;
    decltype(&XInputSetState) motors = dll ?
        reinterpret_cast<decltype(motors)>(GetProcAddress(dll, "XInputSetState")) : nullptr;
    ~XInputApi() { if (dll) FreeLibrary(dll); }
};
const XInputApi& xinput() {
    static const XInputApi api;
    return api;
}

// The motors as the driver was last told. Lock-free, because stop() also runs after a host fault.
struct GamepadMotors {
    std::array<std::atomic<uint32_t>, IPAGamepadCount> running{};
    std::atomic<bool> stopped{false}, simulated{false};

    void set(DWORD index, uint32_t speeds) { // on the thread of the window
        if (stopped || running[index].exchange(speeds) == speeds) return;
        write(index, speeds);
        if (stopped && speeds) write(index, 0); // stop() has come in between
    }
    void stop() {
        stopped = true;
        for (DWORD i = 0; i < running.size(); ++i)
            if (running[i].exchange(0)) write(i, 0);
    }
    void write(DWORD index, uint32_t speeds) {
        if (simulated) {
            std::fprintf(stderr, "[gamepad] motors slot=%lu low=%u high=%u at=%llu\n", index + 1, speeds >> 16,
                         speeds & 0xffff, GetTickCount64());
            std::fflush(stderr);
            return;
        }
        // XInput.h: the left motor is the low-frequency one, the right the high-frequency one.
        XINPUT_VIBRATION vibration{WORD(speeds >> 16), WORD(speeds)};
        if (xinput().motors) xinput().motors(index, &vibration);
    }
} motors;

int battery_level(DWORD index) {
    XINPUT_BATTERY_INFORMATION b{};
    const auto query = xinput().battery;
    if (!query || query(index, BATTERY_DEVTYPE_GAMEPAD, &b) != ERROR_SUCCESS ||
        b.BatteryType == BATTERY_TYPE_WIRED || b.BatteryType == BATTERY_TYPE_DISCONNECTED ||
        b.BatteryType == BATTERY_TYPE_UNKNOWN || b.BatteryLevel > BATTERY_LEVEL_FULL) return -1;
    return b.BatteryLevel;
}

Gamepads initial_gamepads(bool hidden) {
    Gamepads pads{};
    const char* simulated = hidden ? std::getenv("IPA_TEST_GAMEPADS") : nullptr;
    for (DWORD i = 0; i < pads.size(); ++i) {
        XINPUT_STATE state{};
        bool present = hidden ? simulated && std::strchr(simulated, '1' + i)
                              : xinput().state && xinput().state(i, &state) == ERROR_SUCCESS;
        auto& p = pads[i];
        p.slot = i + 1;
        p.connected = present;
        p.battery = !present ? -1 : hidden ? int(i) : battery_level(i);
    }
    return pads;
}

void normalize(XINPUT_GAMEPAD pad, IPAGamepadEvent& event) {
    auto dead_zone = [](SHORT& x, SHORT& y, int radius) {
        if (double(x)*x + double(y)*y <= radius*radius) x = y = 0;
    };
    dead_zone(pad.sThumbLX, pad.sThumbLY, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
    dead_zone(pad.sThumbRX, pad.sThumbRY, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE);
    event.buttons = pad.wButtons;
    event.lt = pad.bLeftTrigger <= XINPUT_GAMEPAD_TRIGGER_THRESHOLD ? 0 : pad.bLeftTrigger;
    event.rt = pad.bRightTrigger <= XINPUT_GAMEPAD_TRIGGER_THRESHOLD ? 0 : pad.bRightTrigger;
    event.lx = pad.sThumbLX;
    event.ly = pad.sThumbLY;
    event.rx = pad.sThumbRX;
    event.ry = pad.sThumbRY;
}
}

// A pre-main enumeration only reports presence. Input belongs to the
// foreground window. Never hold the Mach lock across a driver call.
bool Kernel::prepare_gamepads() {
    if (!process_.opts.hide_window && !xinput().state) return false;
    {
        std::lock_guard lock(mutex_);
        if (gamepads_ready_) return true;
    }
    auto pads = initial_gamepads(process_.opts.hide_window);
    std::lock_guard lock(mutex_);
    if (!gamepads_ready_) {
        gamepad_state_ = pads;
        gamepads_ready_ = true;
    }
    return true;
}

bool Kernel::subscribe_gamepad(uint32_t name) {
    std::lock_guard lock(mutex_);
    auto* e = entry(name);
    if (!e || !e->receive || !e->port || e->port->receiver != this) return false;
    gamepad_port_ = e->port;
    gamepad_events_.clear();
    for (auto pad : gamepad_state_) {
        if (!pad.connected) continue;
        pad.timestamp = Cpu::counter_ticks();
        gamepad_events_.push_back(pad);
    }
    return gamepad_events_.empty() || wake_input_port(*e->port, "gamepad");
}

void Kernel::post_gamepads(const Gamepads& pads, bool reset) {
    std::lock_guard lock(mutex_);
    gamepads_ready_ = true;
    auto port = gamepad_port_.lock();
    if (!port || !port->active || port->receiver != this || process_.exiting) {
        gamepad_state_ = pads;
        return;
    }
    const bool wake = gamepad_events_.empty();
    // Discard stale motion on focus loss. If the guest fell behind, resync
    // all four slots so a quiet slot cannot lose its only release.
    reset |= gamepad_events_.size() > 256 - pads.size();
    if (reset) gamepad_events_.clear();
    for (size_t i = 0; i < pads.size(); ++i) {
        auto event = pads[i];
        if (!reset && !std::memcmp(&event, &gamepad_state_[i], sizeof(event))) continue;
        event.timestamp = Cpu::counter_ticks();
        gamepad_events_.push_back(event);
    }
    gamepad_state_ = pads;
    if (wake && !gamepad_events_.empty()) wake_input_port(*port, "gamepad");
}

bool Kernel::next_gamepad(IPAGamepadEvent& event) {
    std::lock_guard lock(mutex_);
    if (gamepad_events_.empty()) return false;
    event = gamepad_events_.front();
    gamepad_events_.pop_front();
    return true;
}

void Kernel::set_gamepad_motors(uint32_t slot, uint32_t speeds) {
    if (!slot || slot > gamepad_motors.size() || gamepad_motors[slot - 1].exchange(speeds) == speeds) return;
    if (void* window = gamepad_window.load())
        PostMessageW(static_cast<HWND>(window), gamepad_motors_message, 0, 0);
}

void stop_gamepad_motors() noexcept { motors.stop(); }

namespace {
struct WindowGamepad {
    // `presence` finds what no notification tells: a controller switched off while the window is behind
    // others, and the state while Windows runs a loop of its own (moving the window). None without one.
    static constexpr UINT_PTR presence = 0x4743, settle = 0x4744;
    static constexpr UINT simulate = WM_APP + 0x321, control = WM_APP + 0x322;
    HWND picture = nullptr;
    Kernel* kernel = nullptr;
    HDEVNOTIFY notification = nullptr;
    ~WindowGamepad() {
        if (!picture) return;
        kernel->gamepad_window = nullptr;
        motors.stop();
        if (notification) UnregisterDeviceNotification(notification);
    }
    Gamepads pads{};
    XINPUT_GAMEPAD simulated[IPAGamepadCount]{};
    bool hidden = false, focused = false, running = false;
    bool polling = false; // WindowInput::next_message calls poll() for each picture
    std::function<void()> changed;
    bool editing = false;
    void set_editing(bool value) {
        editing = value;
        if (!picture) return;
        auto report = pads;
        if (editing) for (auto& p : report) normalize({}, p);
        kernel->post_gamepads(report, true);
    }
    ULONGLONG next_battery = 0;
    uint64_t ticks = 0, cost = 0, start_time = 0, start_cycles = 0, start_clock = 0;
    bool measure = false;

    void start(HWND child, Process& process) {
        hidden = process.opts.hide_window;
        if (!process.opts.gamepads || (!hidden && !xinput().state)) return;
        picture = child;
        kernel = &process.kernel;
        motors.simulated = hidden;
        kernel->gamepad_window = child;
        if (!hidden) {
            // WinUser.h / dbt.h: ask for interface arrival as well as
            // DBT_DEVNODES_CHANGED (including wireless HID devices).
            DEV_BROADCAST_DEVICEINTERFACE_W filter{};
            filter.dbcc_size = sizeof(filter);
            filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
            notification = RegisterDeviceNotificationW(GetParent(child), &filter,
                DEVICE_NOTIFY_WINDOW_HANDLE | DEVICE_NOTIFY_ALL_INTERFACE_CLASSES);
        }
        pads = initial_gamepads(hidden);
        focused = hidden;
        sample(true);
        kernel->post_gamepads(pads, false); // the App may have been told of others before main
    }

    // GetThreadTimes only counts whole ticks of 15.6 ms.
    static uint64_t thread_cycles() {
        ULONG64 cycles = 0;
        QueryThreadCycleTime(GetCurrentThread(), &cycles);
        return cycles;
    }

    bool in_front() const {
        const auto frame = GetParent(picture);
        return hidden ? focused : GetForegroundWindow() == frame && !IsIconic(frame);
    }
    void poll() { sample(false, in_front()); }
    void sample(bool scan) { sample(scan, in_front()); }
    void sample(bool scan, bool active) {
        LARGE_INTEGER begin{};
        if (measure) QueryPerformanceCounter(&begin);
        const bool reset = focused && !active;
        focused = active;
        const auto before = pads;
        const auto now = GetTickCount64();
        const bool battery_due = now >= next_battery;
        if (battery_due) next_battery = now + 30000;
        bool any = false;
        for (DWORD i = 0; i < pads.size(); ++i) {
            auto& p = pads[i];
            if (!scan && !p.connected) continue;
            XINPUT_STATE state{};
            if (hidden) state.Gamepad = simulated[i];
            else {
                const bool present = xinput().state(i, &state) == ERROR_SUCCESS;
                if (present && (!p.connected || battery_due)) p.battery = battery_level(i);
                p.connected = present;
                if (!present) p.battery = -1;
            }
            any |= p.connected != 0;
            normalize(active && p.connected ? state.Gamepad : XINPUT_GAMEPAD{}, p);
            // The next controller in this slot starts at rest.
            if (!p.connected && before[i].connected) kernel->gamepad_motors[i] = 0;
        }
        polling = any && active;
        if (running && !any) {
            KillTimer(picture, presence);
            running = false;
        } else if (!running && any) {
            running = SetTimer(picture, presence, 500, nullptr) != 0;
        }
        drive_motors();
        if (reset || std::memcmp(before.data(), pads.data(), sizeof(pads))) {
            if (!editing) kernel->post_gamepads(pads, reset);
            if (changed) changed();
        }
        if (measure) {
            LARGE_INTEGER end{};
            QueryPerformanceCounter(&end);
            cost += end.QuadPart - begin.QuadPart;
            ++ticks;
        }
    }
    // As the input, for the window in front only. What the App wants meanwhile is kept.
    void drive_motors() {
        for (DWORD i = 0; i < pads.size(); ++i)
            motors.set(i, focused && pads[i].connected ? kernel->gamepad_motors[i].load() : 0);
    }

    bool message(HWND window, UINT msg, WPARAM w, LPARAM l) {
        if (!picture) return false;
        if (window != picture) {
            if (hidden) return false;
            // Device notifications can precede XInput's slot assignment, and one
            // controller brings many. Look once, when they are over.
            if (msg == WM_DEVICECHANGE && (w == DBT_DEVNODES_CHANGED ||
                w == DBT_DEVICEARRIVAL || w == DBT_DEVICEREMOVECOMPLETE)) SetTimer(picture, settle, 500, nullptr);
            // Also between two windows of this process, such as a file dialog. The foreground
            // window may still be the old one during the message.
            if (msg == WM_ACTIVATE) sample(true, LOWORD(w) != WA_INACTIVE && !HIWORD(w));
            return false;
        }
        if (msg == WM_TIMER && (w == presence || w == settle)) {
            if (w == settle) KillTimer(picture, settle);
            sample(w == settle);
            return true;
        }
        if (msg == gamepad_motors_message) {
            drive_motors();
            return true;
        }
        if (!hidden) return false;
        if (msg == simulate) {
            const auto n = uint32_t(w >> 32);
            if (n > pads.size()) return true;
            if (!n) {
                for (DWORD i = 0; i < pads.size(); ++i) unplug(i);
            } else {
                pads[n-1].connected = 1;
                simulated[n-1] = {WORD(w), BYTE(w >> 16), BYTE(w >> 24),
                    SHORT(l), SHORT(l >> 16), SHORT(l >> 32), SHORT(l >> 48)};
            }
        } else if (msg == control) {
            if (w == 0) {
                sample(true, l != 0);
                return true;
            }
            if (w == 5) {
                if (l) {
                    ticks = cost = 0;
                    start_time = GetTickCount64();
                    start_clock = __rdtsc();
                    start_cycles = thread_cycles();
                    measure = true;
                } else if (measure) {
                    measure = false;
                    LARGE_INTEGER freq{};
                    QueryPerformanceFrequency(&freq);
                    std::fprintf(stderr, "[gamepad] ms=%llu polls=%llu cpu=%.4f%% sample_us=%.1f\n",
                        GetTickCount64()-start_time, ticks, 100.0 * (thread_cycles()-start_cycles) / (__rdtsc()-start_clock),
                        cost*1e6/freq.QuadPart);
                    std::fflush(stderr);
                }
                return true;
            }
            if (w < 1 || w > pads.size() || l < -2 || l > 3) return true;
            if (l == -2) unplug(DWORD(w - 1));
            else pads[w-1].battery = int(l);
        } else return false;
        post_simulated();
        return true;
    }
    // sample() compares with the pads of before, which a test has just changed itself.
    void unplug(DWORD i) {
        pads[i].connected = 0;
        kernel->gamepad_motors[i] = 0;
    }
    void post_simulated() {
        sample(true);
        if (!editing) kernel->post_gamepads(pads, false);
    }
};

// Optional UI-thread-only ring. Formatting is deferred until window teardown
// so tracing does not add synchronous file I/O to the mouse message path.
struct PointerTraceRecord {
    uint64_t ticks, packet_ticks, sequence;
    uintptr_t window, before_capture, after_capture;
    uint32_t message, phase;
    uint64_t wparam;
    int64_t lparam;
    RECT rect;
    double x, y;
    bool before_dragging, after_dragging, sent;
};
struct PointerTrace {
    bool enabled = [] { const char* v = std::getenv("IPA_TRACE_POINTER"); return v && *v == '1'; }();
    std::vector<PointerTraceRecord> records;
    uint64_t count = 0;
    void add(PointerTraceRecord row) {
        if (!enabled) return;
        constexpr size_t limit = 512;
        row.sequence = count++;
        if (records.size() < limit) records.push_back(row);
        else records[row.sequence % limit] = row;
    }
    void dump() const {
        if (!enabled) return;
        std::fprintf(stderr, "[pointer-trace] count=%llu retained=%zu clock=24MHz\n",
                     (unsigned long long)count, records.size());
        const uint64_t begin = count - records.size();
        for (uint64_t i = begin; i < count; ++i) {
            const auto& r = records[i % records.size()];
            std::fprintf(stderr, "[pointer-trace] seq=%llu ticks=%llu hwnd=%llx msg=%x wp=%llx lp=%llx capture=%llx/%llx drag=%d/%d rect=%ld,%ld,%ld,%ld xy=%.9g,%.9g sent=%d phase=%u packet=%llu\n",
                (unsigned long long)r.sequence, (unsigned long long)r.ticks,
                (unsigned long long)r.window, r.message, (unsigned long long)r.wparam,
                (unsigned long long)r.lparam, (unsigned long long)r.before_capture,
                (unsigned long long)r.after_capture, r.before_dragging, r.after_dragging,
                r.rect.left,r.rect.top,r.rect.right,r.rect.bottom,r.x,r.y,r.sent,r.phase,
                (unsigned long long)r.packet_ticks);
        }
    }
};
struct WindowState {
    Process& process;
    std::wstring title;
    bool active = false;
    HWND picture = nullptr;
    RECT viewport{};
    double drawable_aspect = 0;
    double width = 0, height = 0; // of the scene of the App, in points
    double kept_scale = 0;        // before a turn had to make the window smaller; until its user sizes it
    bool turned = false;          // while the window was maximized or minimized
    PointerContact contact;
    PointerLayoutLoss layout_loss;
    PointerTrace pointer_trace;
    WindowInput input;
    WindowGamepad gamepad;
    std::unique_ptr<KeyOverlay> overlay;
    unsigned mouse_buttons = 0; // capture belongs to the contact and all mapped buttons together
    void release_buttons() {
        const HWND owner = GetCapture();
        if (!contact.dragging && !mouse_buttons && owner && (owner == picture || owner == GetParent(picture)))
            ReleaseCapture();
    }
    void replace_map(std::shared_ptr<const KeyMap> map) {
        input.mapped.reset();
        if (map) input.mapped = std::make_unique<KeyTouches>(std::move(map), picture,
            process.opts.hide_window, sample_grid(process.opts.display.refresh_hz).period,
            [this](auto event) { send_hand(event); });
    }
    void layout_overlay() {
        if (overlay) overlay->layout(!launching && !IsRectEmpty(&viewport));
    }
    uint64_t trace_sends = 0, trace_packet_ticks = 0;
    uint32_t trace_phase = 0;
    COLORREF back = 0, ink = 0; // of the title bar
    HICON icon = nullptr;
    // Until the App has drawn, the window shows its icon, as the launch
    // screen of a device does, and takes no finger: nothing is there to touch.
    bool launching = true;
    bool map_focus = false;
    uint32_t map_pad = 0; // the buttons of all controllers, as KeyMap::pad has them
    bool camera_on = false;
    bool recording = false; // the App hears the microphone of the PC
    WindowDrop* drop = nullptr;
    HICON launch_icon = nullptr;
    LONG launch_icon_size = 0;
    bool launch_told = false;
    ULONGLONG launch_start = 0;
    double launch_progress = 0;
    LRESULT hover = HTNOWHERE, pressed = HTNOWHERE; // a button of the title bar
    double aspect() const { return width / height; }
    void send(uint32_t phase) { send(phase, contact.x, contact.y, Cpu::counter_ticks()); }
    void send(uint32_t phase, double x, double y, uint64_t ticks) {
        post({x, y, ticks, phase, 0});
    }
    void send_hand(IPAPointerEvent event) {
        event.timestamp = Cpu::counter_ticks();
        post(event);
    }
    void post(const IPAPointerEvent& event) {
        const auto phase = event.phase;
        if (phase == IPAPointerDown && process.opts.capture_after_press) {
            uint32_t inactive = UINT32_MAX;
            process.press_captures.compare_exchange_strong(inactive, process.opts.capture_after_press);
        }
        if (pointer_trace.enabled) {
            ++trace_sends;
            trace_packet_ticks = event.timestamp;
            trace_phase = phase;
        }
        process.kernel.post_pointer(event);
    }
    void stop_wheel() {
        input.wheel.lift([this](uint32_t phase) { send_wheel(phase); });
        input.pinch.finish(IPAPointerCancel, [this](auto event) { send_hand(event); });
    }
    // The finger of the mouse wheel. It never meets that of the button.
    void send_wheel(uint32_t phase) {
        contact.x = input.wheel.x / width;
        contact.y = input.wheel.y / height;
        send(phase);
    }
    void send_drag(const DragMotion::Point& p) {
        if (input.mapped) return input.mapped->button(IPAPointerMove, p.x, p.y);
        send(IPAPointerMove, p.x, p.y, uint64_t(p.at * (double(layout::kTimebaseHz) / 1000)));
    }
    // The finger of the button. Its moves wait for the digitizer (WindowInput::next_message).
    void send_button(uint32_t phase) {
        if (drop && phase != IPAPointerMove) drop->button(phase);
        const double now = input.milliseconds();
        if (phase == IPAPointerMove) return input.drag.move(contact.x, contact.y, now);
        if (phase == IPAPointerDown) input.drag.start(contact.x, contact.y, now);
        else if (phase == IPAPointerUp) input.drag.flush([this](const DragMotion::Point& p) { send_drag(p); });
        if (phase != IPAPointerDown) input.drag.stop();
        if (input.mapped) return input.mapped->button(phase, contact.x, contact.y);
        send(phase);
    }
};

constexpr UINT pointer_layout_lost_message = WM_APP + 3;

PointerViewport window_pointer_view(HWND window, const WindowState& state) {
    const auto view_of = [](const RECT& r) {
        return PointerViewport{int(r.left), int(r.top), int(r.right), int(r.bottom)};
    };
    // A child HWND may still have its last successful rectangle after the
    // parent has no usable picture area.
    return pointer_input_view(view_of(state.viewport), window == state.picture, [&] {
        RECT rect{};
        return GetClientRect(window, &rect) ? view_of(rect) : PointerViewport{};
    });
}

void cancel_window_pointer(HWND window, WindowState& state, bool release = true) {
    state.stop_wheel();
    state.input.screen.cancel([&](auto event) { state.send_hand(event); });
    if (state.input.mapped) state.input.mapped->cancel(true);
    if (std::exchange(state.mouse_buttons, 0u) && release) state.release_buttons();
    state.layout_loss.finish(state.contact, [&](unsigned phase) { state.send_button(phase); }, [&] {
        if (!release) return;
        const HWND frame = window == state.picture ? GetParent(window) : window;
        const HWND owner = GetCapture();
        if (owner && (owner == frame || owner == state.picture)) ReleaseCapture();
    });
}

struct PointerTraceScope {
    WindowState* state = nullptr;
    PointerTraceRecord row{};
    uint64_t sends = 0;
    PointerTraceScope(WindowState* s, HWND window, UINT message, WPARAM wp, LPARAM lp) {
        if (!s || !s->pointer_trace.enabled ||
            (message != WM_LBUTTONDOWN && message != WM_LBUTTONUP && message != WM_MOUSEMOVE &&
             message != WM_CAPTURECHANGED && message != WM_CANCELMODE && message != WM_SIZE &&
             message != pointer_layout_lost_message)) return;
        state = s;
        row.ticks = Cpu::counter_ticks();
        row.window = uintptr_t(window);
        row.message = message;
        row.wparam = wp;
        row.lparam = lp;
        row.before_capture = uintptr_t(GetCapture());
        row.before_dragging = s->contact.dragging;
        const auto view = window_pointer_view(window, *s);
        row.rect = {view.left, view.top, view.right, view.bottom};
        sends = s->trace_sends;
    }
    ~PointerTraceScope() {
        if (!state) return;
        row.after_capture = uintptr_t(GetCapture());
        row.after_dragging = state->contact.dragging;
        row.x = state->contact.x;
        row.y = state->contact.y;
        row.sent = state->trace_sends != sends;
        row.phase = state->trace_phase;
        row.packet_ticks = state->trace_packet_ticks;
        state->pointer_trace.add(row);
    }
};

std::wstring game_title(const Process& process) {
    std::string title = process.display_name.empty() ? process.bundle_identifier : process.display_name;
    if (title.empty()) title = "iOS";
    const int length = MultiByteToWideChar(CP_UTF8, 0, title.data(), int(title.size()), nullptr, 0);
    std::wstring wide(length, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, title.data(), int(title.size()), wide.data(), length);
    return wide;
}

COLORREF blend(COLORREF from, COLORREF to, double amount) {
    const auto part = [&](int a, int b) { return int(std::lround(a + (b - a) * amount)); };
    return RGB(part(GetRValue(from), GetRValue(to)), part(GetGValue(from), GetGValue(to)),
               part(GetBValue(from), GetBValue(to)));
}

void choose_colors(WindowState& state) {
    if (state.process.opts.window_tint) {
        const uint32_t rgb = *state.process.opts.window_tint;
        state.back = RGB(rgb >> 16 & 255, rgb >> 8 & 255, rgb & 255);
    } else {
        DWORD light = 1, size = sizeof light;
        RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
        state.back = light ? RGB(243, 245, 248) : RGB(22, 25, 30);
    }
    const double luminance = .299 * GetRValue(state.back) + .587 * GetGValue(state.back) + .114 * GetBValue(state.back);
    state.ink = luminance > 140 ? RGB(22, 26, 33) : RGB(242, 245, 249);
}

const wchar_t* recording_text(const WindowState& state) {
    if (!state.camera_on) return chinese() ? L"正在录音" : L"Recording";
    if (state.recording) return chinese() ? L"相机和录音开启" : L"Camera + mic";
    return chinese() ? L"相机开启" : L"Camera on";
}

// --- The title bar ------------------------------------------------------------
// It is the upper part of the client area of the window. Windows keeps the
// shadow, the resize borders, Snap, the system menu and the drag tracking.
LONG bar_height(HWND window) { return MulDiv(38, GetDpiForWindow(window), 96); }

constexpr LRESULT keyboard_button = HTHELP;
int button_count(const WindowState& state) { return state.process.opts.key_map_folder.empty() ? 3 : 4; }
LONG button_width(HWND window, LONG width, const WindowState& state) {
    return std::min<LONG>(MulDiv(46, GetDpiForWindow(window), 96), width / button_count(state));
}

LONG sizing_border(HWND window) {
    const UINT dpi = GetDpiForWindow(window);
    return GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
}

void paint_bar(HWND window, HDC target, const WindowState& state) {
    RECT client{};
    GetClientRect(window, &client);
    const UINT dpi = GetDpiForWindow(window);
    const auto scaled = [dpi](int value) { return MulDiv(value, dpi, 96); };
    const LONG width = client.right, height = std::min(bar_height(window), client.bottom);
    if (width <= 0 || height <= 0) return;
    const HDC dc = CreateCompatibleDC(target);
    const HBITMAP bitmap = CreateCompatibleBitmap(target, width, height);
    const auto old_bitmap = SelectObject(dc, bitmap);
    const auto fill = [dc](RECT rect, COLORREF color) {
        SetDCBrushColor(dc, color);
        FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    };
    const auto font = [](const wchar_t* face, int pixels, int weight) {
        return CreateFontW(-pixels, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
    };
    fill({0, 0, width, height}, state.back);
    SetBkMode(dc, TRANSPARENT);
    const LONG button = button_width(window, width, state);
    const LONG reserved = button_count(state) * button;

    const HFONT symbols = font(L"Segoe MDL2 Assets", scaled(10), FW_NORMAL);
    const HFONT keyboard = button_count(state) == 4 ? font(L"Segoe MDL2 Assets", scaled(16), FW_NORMAL) : nullptr;
    const auto old_font = SelectObject(dc, symbols);
    const struct { LRESULT hit; wchar_t symbol; } buttons[] = {
        {keyboard_button, L'\xE765'}, {HTMINBUTTON, L'\xE921'}, {HTMAXBUTTON, IsZoomed(window) ? L'\xE923' : L'\xE922'}, {HTCLOSE, L'\xE8BB'}};
    for (int i = 4 - button_count(state); i < 4; ++i) {
        RECT area{width - (4 - i) * button, 0, width - (3 - i) * button, height};
        const bool over = state.hover == buttons[i].hit, close = buttons[i].hit == HTCLOSE;
        if (over)
            fill(area, close ? RGB(224, 54, 48)
                             : blend(state.back, state.ink, state.pressed == buttons[i].hit ? .18 : .1));
        SetTextColor(dc, over && close ? RGB(255, 255, 255) : state.active || over ? state.ink : blend(state.back, state.ink, .6));
        if (keyboard) SelectObject(dc, i == 0 ? keyboard : symbols);
        DrawTextW(dc, &buttons[i].symbol, 1, &area, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }

    // Keep the title centred when it fits. A narrow phone with a fourth
    // button may need the free space to the left of the centre as well.
    LONG left = button_count(state) == 4 ? 0 : reserved;
    const HFONT words = font(L"Microsoft YaHei UI", scaled(13), FW_NORMAL);
    SelectObject(dc, words);
    if (state.recording || state.camera_on) { // white on red, whatever the color of the bar is
        const wchar_t* text = recording_text(state);
        SIZE needed{};
        GetTextExtentPoint32W(dc, text, int(std::wcslen(text)), &needed);
        RECT badge{scaled(8), (height - scaled(22)) / 2, 0, 0};
        badge.right = std::min<LONG>(badge.left + needed.cx + scaled(16), std::min(reserved, width - reserved));
        badge.bottom = badge.top + scaled(22);
        if (badge.right > badge.left) {
            left = std::max(left, badge.right);
            fill(badge, RGB(208, 40, 34));
            SetTextColor(dc, RGB(255, 255, 255));
            DrawTextW(dc, text, -1, &badge, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
    }
    SIZE size{};
    GetTextExtentPoint32W(dc, state.title.c_str(), int(state.title.size()), &size);
    const LONG picture = state.icon ? scaled(18) : 0, gap = picture ? scaled(8) : 0;
    const LONG room = width - left - reserved - 2 * scaled(10) - picture - gap;
    if (room > scaled(24)) {
        const LONG text = std::min<LONG>(size.cx + 1, room);
        LONG x = std::min((width - text - picture - gap) / 2,
                          width - reserved - scaled(10) - text - picture - gap);
        if (state.icon) {
            DrawIconEx(dc, x, (height - picture) / 2, state.icon, picture, picture, 0, nullptr, DI_NORMAL);
            x += picture + gap;
        }
        RECT area{x, 0, x + text, height};
        SetTextColor(dc, state.active ? state.ink : blend(state.back, state.ink, .62));
        DrawTextW(dc, state.title.c_str(), int(state.title.size()), &area,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    }
    BitBlt(target, 0, 0, width, height, dc, 0, 0, SRCCOPY);
    SelectObject(dc, old_font);
    SelectObject(dc, old_bitmap);
    DeleteObject(words);
    DeleteObject(symbols);
    if (keyboard) DeleteObject(keyboard);
    DeleteObject(bitmap);
    DeleteDC(dc);
}

void repaint_bar(HWND window) {
    RECT bar{};
    GetClientRect(window, &bar);
    bar.bottom = std::min(bar.bottom, bar_height(window));
    InvalidateRect(window, &bar, FALSE);
}

LRESULT hit_bar(HWND window, LPARAM where, const WindowState& state) {
    POINT at{int16_t(LOWORD(where)), int16_t(HIWORD(where))};
    RECT client{};
    ScreenToClient(window, &at);
    GetClientRect(window, &client);
    if (at.y < 0 || at.y >= bar_height(window)) return HTCLIENT;
    const LONG button = button_width(window, client.right, state), from_right = client.right - at.x;
    if (from_right <= 3 * button)
        return from_right <= button ? HTCLOSE : from_right <= 2 * button ? HTMAXBUTTON : HTMINBUTTON;
    if (button_count(state) == 4 && from_right <= 4 * button) return keyboard_button;
    const LONG edge = sizing_border(window);
    if (!IsZoomed(window) && at.y < edge) return at.x < edge ? HTTOPLEFT : HTTOP;
    return HTCAPTION;
}

// The taskbar has the words of the window as well, for one that is minimized or behind others.
void show_recording(HWND window, WindowState& state) {
    const auto& microphone = state.process.kernel.domain().microphone;
    const bool now = microphone && microphone->recording();
    const auto& camera = state.process.kernel.domain().camera;
    const bool filming = camera && camera->active();
    if (now == state.recording && filming == state.camera_on) return;
    state.camera_on = filming;
    state.recording = now;
    const std::wstring name = state.title;
    const std::wstring plain = game_title(state.process);
    SetWindowTextW(window, (now || filming ? std::wstring(L"\u25cf ") + recording_text(state) + L" - " + plain : plain).c_str());
    state.title = name; // the bar has a sign of its own
    repaint_bar(window);
}

bool is_button(LRESULT hit) { return hit == keyboard_button || hit == HTMINBUTTON || hit == HTMAXBUTTON || hit == HTCLOSE; }

// Returns false for messages that the rest of the window handles.
bool handle_frame(HWND window, WindowState& state, UINT message, WPARAM wparam, LPARAM lparam, LRESULT& result) {
    result = 0;
    switch (message) {
    case WM_CREATE: {
        // One row of the frame belongs to the client area: it draws the upper border line.
        const MARGINS line{0, 0, 1, 0};
        DwmExtendFrameIntoClientArea(window, &line);
        const BOOL dark = GetRValue(state.ink) > 128;
        DwmSetWindowAttribute(window, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
        return false;
    }
    case WM_NCCALCSIZE: {
        auto& area = *reinterpret_cast<RECT*>(lparam); // also the first member of NCCALCSIZE_PARAMS
        const LONG top = area.top;
        DefWindowProcW(window, message, wparam, lparam);
        // Windows puts the borders of a maximized window outside the screen.
        area.top = top + (IsZoomed(window) ? sizing_border(window) : 0);
        return true;
    }
    case WM_NCHITTEST:
        result = DefWindowProcW(window, message, wparam, lparam);
        if (result == HTCLIENT) result = hit_bar(window, lparam, state);
        return true;
    case WM_NCACTIVATE:
        state.active = wparam != 0;
        repaint_bar(window);
        result = DefWindowProcW(window, message, wparam, -1); // the borders are drawn by DWM
        return true;
    case WM_SETTEXT:
        result = DefWindowProcW(window, message, wparam, lparam);
        if (result) state.title = lparam ? reinterpret_cast<const wchar_t*>(lparam) : L"";
        repaint_bar(window);
        return true;
    case WM_ERASEBKGND: {
        RECT rest{};
        GetClientRect(window, &rest);
        rest.top = std::min(rest.bottom, bar_height(window));
        FillRect(reinterpret_cast<HDC>(wparam), &rest, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        result = 1;
        return true;
    }
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        paint_bar(window, BeginPaint(window, &paint), state);
        EndPaint(window, &paint);
        return true;
    }
    case WM_PRINTCLIENT:
        paint_bar(window, reinterpret_cast<HDC>(wparam), state);
        return true;
    case WM_NCMOUSEMOVE: {
        const LRESULT over = is_button(LRESULT(wparam)) ? LRESULT(wparam) : HTNOWHERE;
        if (over != state.hover) {
            state.hover = over;
            if (state.overlay) {
                POINT p{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                ScreenToClient(state.picture, &p);
                state.overlay->tooltip(over == keyboard_button, p.x);
            }
            repaint_bar(window);
            TRACKMOUSEEVENT track{sizeof track, TME_LEAVE | TME_NONCLIENT, window, 0};
            TrackMouseEvent(&track);
        }
        return over != HTNOWHERE;
    }
    case WM_NCMOUSELEAVE:
        if (state.overlay) state.overlay->tooltip(false, 0);
        state.hover = state.pressed = HTNOWHERE;
        repaint_bar(window);
        return false;
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK:
        // DefWindowProc would draw the buttons of the classic frame while it tracks them.
        if (!is_button(LRESULT(wparam))) return false;
        state.hover = state.pressed = LRESULT(wparam);
        repaint_bar(window);
        return true;
    case WM_NCLBUTTONUP: {
        const LRESULT pressed = std::exchange(state.pressed, HTNOWHERE);
        if (!is_button(LRESULT(wparam))) return false;
        if (pressed == keyboard_button && pressed == LRESULT(wparam) && state.overlay)
            PostMessageW(window, WM_KEYDOWN, VK_F2, 1);
        else if (pressed == LRESULT(wparam) && pressed != keyboard_button)
            PostMessageW(window, WM_SYSCOMMAND, pressed == HTCLOSE ? SC_CLOSE : pressed == HTMINBUTTON ? SC_MINIMIZE
                                                : IsZoomed(window) ? SC_RESTORE : SC_MAXIMIZE, lparam);
        repaint_bar(window);
        return true;
    }
    }
    return false;
}

void load_icons(HWND window, WindowState& state) {
    const auto& file = state.process.opts.window_icon;
    if (file.empty()) return;
    const UINT dpi = GetDpiForWindow(window);
    const auto load = [&](int size) {
        return static_cast<HICON>(LoadImageW(nullptr, file.c_str(), IMAGE_ICON, size, size, LR_LOADFROMFILE));
    };
    // A missing picture must not keep an application from opening.
    state.icon = load(MulDiv(18, dpi, 96));
    if (const HICON title = load(GetSystemMetricsForDpi(SM_CXSMICON, dpi)))
        SendMessageW(window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(title));
    if (const HICON taskbar = load(MulDiv(32, dpi, 96) * 2))
        SendMessageW(window, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(taskbar));
}

constexpr wchar_t launching_property[] = L"IPAWorkbench.Launching";
constexpr UINT_PTR launch_timer = 1;

struct LaunchLayout {
    RECT area{}, hint{};
    LONG size, em;
    explicit LaunchLayout(HWND picture) {
        GetClientRect(picture, &area);
        const LONG side = std::min(area.right, area.bottom);
        size = std::min(side, std::clamp<LONG>(side / 4, 32, 256));
        const LONG below = (area.bottom + size) / 2;
        // Keep the icon in place when the caption appears. Fit the gap, one
        // line and the track even in a short landscape window.
        const LONG room = area.bottom - below;
        em = std::min<LONG>({MulDiv(14, GetDpiForWindow(picture), 96), area.right / 9, room / 3});
        const LONG half = std::min(6 * em, area.right / 2 - em / 2);
        const LONG top = below + std::min(em, room - em * 5 / 2);
        hint = {area.right / 2 - half, top, area.right / 2 + half, top + em * 5 / 2};
    }
};

void advance_launch(WindowState& state) {
    if (GetTickCount64() - state.launch_start < 750) return;
    const auto work = state.process.translations.activity();
    if (!work.compiled) return;
    if (!state.launch_progress) {
        // A scene may open after the bulk of startup, even while the App
        // sleeps. Measure from process creation. Count only verified hits,
        // not all the blocks of a seed file shared with other Apps.
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - state.process.frame_epoch).count();
        if (work.compiled < 16000 || work.compiled < 5000 * seconds || work.reused > 4 * work.compiled) return;
        if (state.process.opts.frame_summary)
            std::fprintf(stderr, "[window] preparing after %.2f s, %zu compiled, %zu reused\n", seconds, work.compiled, work.reused);
    }
    // No known total. Approach the work already done over several ticks,
    // never claim completion or take the hint back before the first frame.
    const double target = work.compiled / (work.compiled + 100000.0);
    state.launch_progress += (target - state.launch_progress) * .22;
    const LaunchLayout layout(state.picture);
    InvalidateRect(state.picture, &layout.hint, FALSE);
}

void paint_preparation(HDC dc, const LaunchLayout& layout, const WindowState& state) {
    const LONG em = layout.em;
    if (em < 4) return;
    RECT line = layout.hint;
    line.bottom = line.top + em * 3 / 2;
    if (em >= 10) {
        bool chinese = false;
        for (const auto& language : state.process.opts.languages) {
            if (language.size() > 2 && language[2] != '-') continue;
            if (!_strnicmp(language.c_str(), "en", 2)) break;
            if (!_strnicmp(language.c_str(), "zh", 2)) { chinese = true; break; }
        }
        const HFONT font = CreateFontW(-em, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH,
                                       chinese ? L"Microsoft YaHei UI" : L"Segoe UI");
        const auto old = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(212, 214, 218));
        DrawTextW(dc, chinese ? L"正在准备应用…" : L"Preparing app…", -1, &line, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, old);
        DeleteObject(font);
    }
    const LONG top = line.bottom + em / 2, thickness = std::max(2L, em / 4);
    SelectObject(dc, GetStockObject(NULL_PEN));
    SelectObject(dc, GetStockObject(DC_BRUSH));
    SetDCBrushColor(dc, RGB(60, 62, 66));
    RoundRect(dc, line.left, top, line.right, top + thickness, thickness, thickness);
    SetDCBrushColor(dc, RGB(232, 234, 238));
    const LONG fill = std::lround((line.right - line.left) * state.launch_progress);
    RoundRect(dc, line.left, top, line.left + std::clamp(fill, thickness, line.right - line.left - 1),
              top + thickness, thickness, thickness);
}

void paint_launch(HWND picture, HDC target, WindowState& state, const RECT* dirty = nullptr) {
    const LaunchLayout layout(picture);
    const auto& area = layout.area;
    const RECT part = dirty ? *dirty : area;
    if (IsRectEmpty(&part)) return;
    const LONG width = part.right - part.left, height = part.bottom - part.top;
    const HDC buffer = CreateCompatibleDC(target);
    const HBITMAP bitmap = CreateCompatibleBitmap(target, width, height);
    const auto old = buffer && bitmap ? SelectObject(buffer, bitmap) : nullptr;
    const HDC dc = old ? buffer : target;
    if (old) SetViewportOrgEx(dc, -part.left, -part.top, nullptr);
    else SaveDC(target);
    FillRect(dc, &part, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
    const LONG size = layout.size;
    const auto& file = state.process.opts.window_icon;
    if (!file.empty() && size != state.launch_icon_size) {
        if (state.launch_icon) DestroyIcon(state.launch_icon);
        state.launch_icon = static_cast<HICON>(LoadImageW(nullptr, file.c_str(), IMAGE_ICON, size, size, LR_LOADFROMFILE));
        state.launch_icon_size = size;
    }
    if (state.launch_icon && part.top < (area.bottom + size) / 2)
        DrawIconEx(dc, (area.right - size) / 2, (area.bottom - size) / 2, state.launch_icon, size, size, 0, nullptr, DI_NORMAL);
    if (state.launch_progress) paint_preparation(dc, layout, state);
    if (old) {
        BitBlt(target, part.left, part.top, width, height, dc, part.left, part.top, SRCCOPY);
        SelectObject(dc, old);
    } else RestoreDC(target, -1);
    if (bitmap) DeleteObject(bitmap);
    if (buffer) DeleteDC(buffer);
    if (!state.launch_told) {
        state.launch_told = true;
        std::fprintf(stderr, "[window] launch screen %ld x %ld, icon %s\n", area.right, area.bottom,
                     state.launch_icon ? "shown" : file.empty() ? "not given" : "unreadable");
    }
}

bool fit_picture(HWND window, WindowState& state) {
    RECT client{};
    const bool queried = state.picture && !IsIconic(window) && GetClientRect(window, &client);
    const LONG bar = queried ? bar_height(window) : 0;
    if (!usable_picture_client(queried, client.right, client.bottom, bar)) {
        state.viewport = {};
        return false;
    }
    // DXGI stretches into the picture child. Keep that child's bounds
    // in the same coordinate space used by host pointer mapping.
    const auto fit = fit_picture_viewport(int(client.right), int(client.bottom), int(bar),
                                          state.aspect(), state.drawable_aspect);
    return place_picture_viewport(fit, [&](PointerViewport next) {
        return SetWindowPos(state.picture, nullptr, next.left, next.top, next.right - next.left,
                            next.bottom - next.top, SWP_NOACTIVATE | SWP_NOZORDER) != FALSE;
    }, [&](PointerViewport result) {
        state.viewport = {result.left, result.top, result.right, result.bottom};
    });
}

bool size_to_aspect(HWND window, const WindowState& state, WPARAM edge, RECT& proposed) {
    using window_aspect::Edge;
    static_assert(unsigned(Edge::Left)==WMSZ_LEFT && unsigned(Edge::Right)==WMSZ_RIGHT &&
                  unsigned(Edge::Top)==WMSZ_TOP && unsigned(Edge::TopLeft)==WMSZ_TOPLEFT &&
                  unsigned(Edge::TopRight)==WMSZ_TOPRIGHT && unsigned(Edge::Bottom)==WMSZ_BOTTOM &&
                  unsigned(Edge::BottomLeft)==WMSZ_BOTTOMLEFT && unsigned(Edge::BottomRight)==WMSZ_BOTTOMRIGHT);
    if (!window_aspect::edge_code_valid(uint64_t(edge))) return false;
    RECT outer{}, client{};
    if (!GetWindowRect(window, &outer) || !GetClientRect(window, &client)) return false;
    const UINT dpi=GetDpiForWindow(window);
    const auto rect=[](RECT r) {return window_aspect::Rect{int32_t(r.left),int32_t(r.top),int32_t(r.right),int32_t(r.bottom)};};
    const window_aspect::Metrics metrics{rect(outer),int32_t(client.right),int32_t(client.bottom),int32_t(bar_height(window)),
        int32_t(GetSystemMetricsForDpi(SM_CXMINTRACK,dpi)),int32_t(GetSystemMetricsForDpi(SM_CYMINTRACK,dpi)),state.aspect()};
    auto candidate=rect(proposed);
    if (!window_aspect::adjust(Edge(edge),metrics,candidate)) return false;
    proposed={candidate.left,candidate.top,candidate.right,candidate.bottom};
    return true;
}

// The size of the borders of the window and of its title bar.
SIZE window_borders(HWND window) {
    RECT frame{};
    AdjustWindowRect(&frame, DWORD(GetWindowLongPtrW(window, GWL_STYLE)) & ~WS_VISIBLE, FALSE);
    return {frame.right - frame.left, frame.bottom + bar_height(window)};
}

// The scale at which the scene fits into the work area of a monitor.
double largest_scale(HWND window, const RECT& desk, double width, double height) {
    const SIZE borders = window_borders(window);
    return std::min((desk.right - desk.left - borders.cx) / width, (desk.bottom - desk.top - borders.cy) / height);
}

// Turns the window with the scene, about its middle and in its size, as far as the monitor has room for it.
void turn_window(HWND window, WindowState& state, double width, double height) {
    RECT client{}, outer{};
    if (IsZoomed(window) || IsIconic(window) || !GetClientRect(window, &client) || !GetWindowRect(window, &outer)) {
        state.width = width;
        state.height = height;
        state.turned = true; // its shape follows once it is restored
        fit_picture(window, state);
        return;
    }
    const auto screen = fit_picture_viewport(int(client.right), int(client.bottom), int(bar_height(window)), state.aspect());
    double scale = screen.valid() ? (screen.right - screen.left) / state.width : 1;
    if (state.kept_scale > scale) scale = state.kept_scale;
    state.width = width;
    state.height = height;
    state.turned = false;
    MONITORINFO monitor{sizeof monitor};
    GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);
    const RECT& desk = monitor.rcWork;
    state.kept_scale = scale;
    if (!state.process.opts.hide_window) scale = std::min(scale, largest_scale(window, desk, width, height));
    const SIZE borders = window_borders(window);
    const LONG outer_width = std::lround(width * scale) + borders.cx, outer_height = std::lround(height * scale) + borders.cy;
    const auto place = [&](LONG first, LONG last, LONG size, LONG low, LONG high) {
        const LONG at = (first + last - size) / 2;
        return state.process.opts.hide_window ? at : std::max(low, std::min(at, high - size));
    };
    SetWindowPos(window, nullptr, place(outer.left, outer.right, outer_width, desk.left, desk.right),
                 place(outer.top, outer.bottom, outer_height, desk.top, desk.bottom), outer_width, outer_height,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    fit_picture(window, state);
}

// WM_POINTER coordinates are on the desktop. Capture for a touch is
// implicit and belongs to that pointer alone, not to the mouse.
bool touch_pointer(WindowState& state, UINT message, WPARAM wparam, LPARAM lparam, bool simulated) {
    const unsigned id = GET_POINTERID_WPARAM(wparam);
    auto emit = [&](auto event) { state.send_hand(event); };
    auto& screen = state.input.screen;
    if (message == WM_POINTERCAPTURECHANGED) {
        if (screen.slot(id) == IPAMaxFingers) return false;
        screen.update(id, {0, 0, 0, 0, 0, IPAPointerCancel}, emit);
        return true;
    }
    POINTER_TOUCH_INFO info{};
    const bool have_info = !simulated && GetPointerTouchInfo(id, &info) != FALSE;
    if (!simulated && !have_info && screen.slot(id) == IPAMaxFingers) {
        POINTER_INPUT_TYPE type{};
        if (!GetPointerType(id, &type) || type != PT_TOUCH) return false;
    }
    if (state.launching || state.contact.dragging || (state.input.mapped && state.input.mapped->active())) return true;
    if (message != WM_POINTERDOWN && screen.slot(id) == IPAMaxFingers) return true;
    if (IS_POINTER_CANCELED_WPARAM(wparam) || (info.pointerInfo.pointerFlags & POINTER_FLAG_CANCELED)) {
        screen.update(id, {0, 0, 0, 0, 0, IPAPointerCancel}, emit);
        return true;
    }
    const auto view = window_pointer_view(state.picture, state);
    POINT at = have_info ? info.pointerInfo.ptPixelLocation : POINT{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    if (!view.valid() || !ScreenToClient(state.picture, &at)) {
        screen.cancel(emit);
        return true;
    }
    const uint32_t phase = message == WM_POINTERDOWN ? IPAPointerDown :
                           message == WM_POINTERUP ? IPAPointerUp : IPAPointerMove;
    if (phase == IPAPointerDown) {
        if (!view.contains(at.x, at.y)) return true;
        state.stop_wheel();
    }
    const double width = view.right - view.left, height = view.bottom - view.top;
    IPAFinger point{(at.x - view.left) / width, (at.y - view.top) / height, 0, 0, 0, phase};
    // WinUser.h POINTER_TOUCH_INFO: normalized pressure (0..1024)
    // and the contact bounding rectangle in screen pixels.
    if (info.touchMask & TOUCH_MASK_PRESSURE) point.pressure = std::min(info.pressure, 1024u) / 1024.f;
    if (info.touchMask & TOUCH_MASK_CONTACTAREA) {
        const RECT& r = info.rcContact;
        const double rx = (double(r.right) - r.left) * state.width / (2 * width);
        const double ry = (double(r.bottom) - r.top) * state.height / (2 * height);
        if (rx > 0 && ry > 0) {
            point.majorRadius = float(std::max(rx, ry));
            point.minorRadius = float(std::min(rx, ry));
        }
    }
    screen.update(id, point, emit);
    return true;
}

// Windows gives the wheel in screen coordinates to the window with the keyboard or to the one under the pointer.
void turn_wheel(WindowState& state, UINT message, WPARAM wparam, LPARAM lparam) {
    if (state.contact.dragging || state.input.screen.active() || (state.input.mapped && state.input.mapped->active())) return;
    POINT at{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    ScreenToClient(state.picture, &at);
    const auto view = window_pointer_view(state.picture, state);
    const bool pinch = message == WM_MOUSEWHEEL && (GET_KEYSTATE_WPARAM(wparam) & MK_CONTROL);
    if (!view.valid() || (!(pinch ? state.input.pinch.pending() : state.input.wheel.down) &&
                          !view.contains(at.x, at.y))) return;
    const double x = double(at.x - view.left) / (view.right - view.left) * state.width;
    const double y = double(at.y - view.top) / (view.bottom - view.top) * state.height;
    const double notches = double(GET_WHEEL_DELTA_WPARAM(wparam)) / WHEEL_DELTA;
    if (pinch) {
        state.input.wheel.lift([&](uint32_t phase) { state.send_wheel(phase); });
        state.input.pinch.turn(x, y, state.width, state.height, notches, state.input.milliseconds());
        return;
    }
    if (state.input.pinch.pending()) state.stop_wheel();
    // Away from the user: the content moves down. Tilted to the right, or with Shift: it moves to the left.
    double amount = notches * state.input.notch_points();
    const bool across = message == WM_MOUSEHWHEEL || (GET_KEYSTATE_WPARAM(wparam) & MK_SHIFT);
    if (message == WM_MOUSEHWHEEL) amount = -amount;
    state.input.wheel.turn(x, y, across ? amount : 0, across ? 0 : amount, state.input.milliseconds(),
                           [&](uint32_t phase) { state.send_wheel(phase); });
}

// A key or a button that the map has. False when it is one for the text field.
bool mapped_key(WindowState& state, HWND window, unsigned key, bool down, bool repeat, unsigned wheel = 0) {
    if (state.input.editing(state.process, window, state.picture)) return false;
    if (state.layout_loss.pending) cancel_window_pointer(window, state);
    if (down) {
        state.input.screen.finish_if_released([&](auto event) { state.send_hand(event); });
        if (repeat || state.launching || !state.map_focus ||
            state.input.screen.active() || !window_pointer_view(state.picture, state).valid()) return true;
        state.stop_wheel();
    }
    if (wheel) state.input.mapped->wheel(key, wheel);
    else state.input.mapped->key(key, down, state.width, state.height);
    return true;
}

void mapped_pads(WindowState& state, HWND window) {
    uint32_t now = 0;
    for (const auto& pad : state.gamepad.pads)
        now |= pad.buttons | uint32_t(pad.lt != 0) << KeyMap::pad_lt | uint32_t(pad.rt != 0) << KeyMap::pad_rt;
    const uint32_t before = std::exchange(state.map_pad, now);
    if (state.overlay && state.overlay->editing()) {
        for (unsigned i = 0; i < 16; ++i)
            if ((now & ~before) & (1u << i)) state.overlay->pad(KeyMap::pad + i);
        return;
    }
    if (!state.input.mapped) return;
    // One controller report can replace several buttons at once. Keep a
    // stick down across a change of direction, then free slots before
    // starting new contacts, irrespective of XInput bit order.
    auto changes = before ^ now;
    for (unsigned pass = 0; changes && pass < 3; ++pass) {
        for (unsigned i = 0; i < 16; ++i) {
            const auto key = KeyMap::pad + i;
            if (!(changes & (1u << i)) || !state.input.mapped->bound(key)) continue;
            const bool down = (now & (1u << i)) != 0;
            if (pass == 0 && (!down || !state.input.mapped->continuing_stick(key))) continue;
            if (pass == 1 && down) continue;
            changes &= ~(1u << i);
            mapped_key(state, window, key, down, false);
        }
    }
}

bool mapped_message(WindowState& state, HWND window, UINT message, WPARAM wp, LPARAM lp) {
    const bool frame = window != state.picture;
    if (message == WM_SETFOCUS && frame) state.map_focus = true;
    if (message == WM_KILLFOCUS || (message == WM_ACTIVATEAPP && !wp) ||
        (message == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE) || (message == WM_SHOWWINDOW && !wp && frame)) {
        state.map_focus = false;
        cancel_window_pointer(window, state);
    } else if (message == WM_ENTERSIZEMOVE || message == WM_CANCELMODE || message == WM_ENTERMENULOOP) {
        cancel_window_pointer(window, state);
    } else if (message == WM_CAPTURECHANGED && state.mouse_buttons) {
        cancel_window_pointer(window, state, false);
    }
    if (!state.input.mapped) return false;
    auto& map = *state.input.mapped;
    if (frame && (message == WM_KEYDOWN || message == WM_KEYUP || message == WM_SYSKEYDOWN || message == WM_SYSKEYUP)) {
        const auto key = keyboard_key(wp, lp);
        if (map.bound(key))
            return mapped_key(state, window, key, message == WM_KEYDOWN || message == WM_SYSKEYDOWN, HIWORD(lp) & KF_REPEAT);
    }
    if ((message == WM_SYSCHAR || (message == WM_SYSCOMMAND && (wp & 0xfff0) == SC_KEYMENU && !lp)) &&
        map.bound(VK_MENU) && !state.input.editing(state.process, GetParent(state.picture), state.picture)) return true;

    // The wheel goes to the frame or the child. All button messages can
    // go to either one during capture. Decide the left button's owner at
    // DOWN, even when the cursor lock changes before the matching UP.
    const auto key = mouse_key(message, wp);
    if (key && map.bound(key)) {
        const HWND owner = GetParent(state.picture);
        if (message == WM_MOUSEWHEEL) {
            const auto amount = std::abs(int(GET_WHEEL_DELTA_WPARAM(wp)));
            return amount && mapped_key(state, owner, key, true, false, amount);
        }
        const bool down = message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN ||
                          message == WM_MBUTTONDOWN || message == WM_XBUTTONDOWN;
        const unsigned mask = 1u << key;
        if (!down && (state.mouse_buttons & mask)) {
            state.mouse_buttons &= ~mask;
            mapped_key(state, owner, key, false, false);
            state.release_buttons();
            return true;
        }
        if (down && (key != VK_LBUTTON || (map.looking() && !state.contact.dragging))) {
            if (state.input.editing(state.process, owner, state.picture)) return false;
            if (!state.map_focus || state.launching) return true;
            if (!state.process.opts.hide_window && !GetCapture()) {
                SetCapture(window);
                if (GetCapture() != window) return true;
            }
            state.mouse_buttons |= mask;
            return mapped_key(state, owner, key, true, false);
        }
    }
    if (message == WM_LBUTTONDOWN && map.full()) return true;
    if (!map.looking()) return false;
    if (message == WM_SETCURSOR && !state.process.opts.hide_window) {
        SetCursor(nullptr);
        return true;
    }
    if (message == WM_INPUT && frame && GET_RAWINPUT_CODE_WPARAM(wp) == RIM_INPUT)
        map.raw_input(lp); // DefWindowProc must still clean up RIM_INPUT
    if (message == WM_MOUSEMOVE) {
        // PostMessage cannot supply an HRAWINPUT. In a hidden picture
        // report a displacement from its centre without moving the cursor.
        if (state.process.opts.hide_window && !frame) {
            RECT r{};
            if (GetClientRect(window, &r)) map.motion(GET_X_LPARAM(lp) - r.right / 2, GET_Y_LPARAM(lp) - r.bottom / 2);
        }
        return true;
    }
    return false;
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* state = reinterpret_cast<WindowState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    // Windows' MI_WP_SIGNATURE with the touch bit. Leave pen promotion alone.
    if ((message == WM_LBUTTONDOWN || message == WM_LBUTTONUP || message == WM_MOUSEMOVE ||
         message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL) &&
        (GetMessageExtraInfo() & 0xffffff80u) == 0xff515780u) return 0;
    PointerTraceScope pointer_trace(state, window, message, wparam, lparam);
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    } else if (state && !(GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD)) {
        LRESULT result = 0;
        if (handle_frame(window, *state, message, wparam, lparam, result)) return result;
    }
    // Tests: what a drag of another program would do (tests/verify_window_drop.py).
    if (message == WM_COPYDATA && state && window == state->picture && state->drop &&
        !state->launching && state->process.opts.hide_window)
        return state->drop->simulate(uintptr_t(lparam));
    // A wheel can go to the frame with keyboard focus even over the picture.
    // Both HWNDs feed the same finger below.
    if (state && state->launching &&
        (message == WM_LBUTTONDOWN || message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL)) return 0;
    // Stop painting with GDI before DXGI takes the picture. Fitting the
    // drawable can precede the first successful present by a long time.
    if (state && state->launching && !state->drawable_aspect && window == state->picture) {
        if (message == WM_TIMER && wparam == launch_timer) {
            advance_launch(*state);
            return 0;
        }
        if (message == WM_ERASEBKGND) return 1;
        if (message == WM_PAINT) {
            PAINTSTRUCT paint{};
            const HDC dc = BeginPaint(window, &paint);
            paint_launch(window, dc, *state, &paint.rcPaint);
            EndPaint(window, &paint);
            return 0;
        }
        if (message == WM_PRINTCLIENT) {
            paint_launch(window, reinterpret_cast<HDC>(wparam), *state);
            return 0;
        }
        if (message == WM_SIZE || message == WM_DPICHANGED_AFTERPARENT) InvalidateRect(window, nullptr, FALSE);
        if (message == drawable_size_message || message == first_frame_message || message == WM_DESTROY)
            KillTimer(window, launch_timer);
    }
    if (state && window == state->picture && message == first_frame_message) {
        state->launching = false;
        state->layout_overlay();
        RemovePropW(window, launching_property);
        return 1;
    }
    if (state && window == state->picture && message == drawable_size_message) {
        state->drawable_aspect = double(wparam) / double(lparam);
        if (!fit_picture(GetParent(window), *state) && !state->layout_loss.pending &&
            (state->contact.dragging || state->input.wheel.down || state->input.pinch.pending() ||
             state->input.screen.active() || (state->input.mapped && state->input.mapped->active()))) {
            // fit_drawable sends this message synchronously under the render
            // lock. Do not post a guest event on that call stack.
            state->layout_loss.pending = true;
            PostMessageW(window, pointer_layout_lost_message, 0, 0);
        }
        state->layout_overlay();
        return 1;
    }
    if (state && window == state->picture && message == scene_size_message) {
        if (double(wparam) != state->width || double(lparam) != state->height) {
            cancel_window_pointer(window, *state); // the finger was on the picture of before
            turn_window(GetParent(window), *state, double(wparam), double(lparam));
            state->layout_overlay();
        }
        return 1;
    }
    if (state && window == state->picture && message == pointer_layout_lost_message) {
        if (state->layout_loss.pending) cancel_window_pointer(window, *state);
        return 0;
    }
    if (state && window == state->picture && message == pointer_trace_message) {
        state->pointer_trace.dump();
        return 1;
    }
    if (state && state->picture) {
        if (state->gamepad.message(window, message, wparam, lparam)) return 0;
        // Alt and F4 can both be bindings. Honour the Alt context of the
        // message even if the physical modifier has already been released.
        if (message == WM_SYSKEYDOWN && (state->overlay || state->input.mapped) &&
            (HIWORD(lparam) & KF_ALTDOWN) && keyboard_key(wparam, lparam) == VK_F4) {
            if (!(HIWORD(lparam) & KF_REPEAT)) PostMessageW(GetParent(state->picture), WM_SYSCOMMAND, SC_CLOSE, 0);
            return 0;
        }
        const bool xbutton = message == WM_XBUTTONDOWN || message == WM_XBUTTONUP;
        if (auto* ui = state->overlay.get()) {
            const bool editing = ui->editing();
            if (ui->message(window, message, wparam, lparam)) {
                if (editing != ui->editing()) {
                    const auto frame = GetParent(state->picture);
                    cancel_window_pointer(frame, *state);
                    if (editing) {
                        RemovePropW(state->picture, L"IPAWorkbench.KeyEditing");
                        state->replace_map(ui->current());
                    } else if (state->process.opts.hide_window) {
                        SetPropW(state->picture, L"IPAWorkbench.KeyEditing", HANDLE(1));
                    }
                    state->input.mapping(state->process, frame, state->picture, ui->editing());
                    state->gamepad.set_editing(ui->editing());
                }
                return xbutton ? TRUE : 0;
            }
            if (message == WM_MOVE || message == WM_DPICHANGED_AFTERPARENT || message == WM_DPICHANGED)
                state->layout_overlay();
            if (message == WM_SHOWWINDOW && window != state->picture) {
                if (!wparam) ui->layout(false);
                else state->layout_overlay();
            }
        }
        if ((state->input.mapped || state->overlay) && mapped_message(*state, window, message, wparam, lparam))
            return message == WM_SETCURSOR || xbutton ? TRUE : 0;
        // Windows rejects PostMessage(WM_POINTERDOWN, ...) with
        // ERROR_INVALID_MESSAGE. Tests can send the same pointer messages
        // in the private range to the hidden picture, without injecting
        // desktop input. No system pointer record exists for these ids.
        const bool simulated = state->process.opts.hide_window && window == state->picture &&
            (message == WM_APP + WM_POINTERDOWN || message == WM_APP + WM_POINTERUPDATE ||
             message == WM_APP + WM_POINTERUP || message == WM_APP + WM_POINTERCAPTURECHANGED);
        if (simulated) message -= WM_APP;
        if (message == WM_POINTERDOWN || message == WM_POINTERUPDATE || message == WM_POINTERUP ||
            message == WM_POINTERCAPTURECHANGED) {
            if (state->layout_loss.pending) cancel_window_pointer(window, *state);
            if (state->overlay && state->overlay->editing()) return 0;
            if (touch_pointer(*state, message, wparam, lparam, simulated) || simulated) return 0;
        }
        // Focus can leave both HWNDs without deactivating the process.
        // Capture loss, if also reported, must not end the same hand twice.
        const auto focus = reinterpret_cast<HWND>(wparam);
        if ((message == WM_KILLFOCUS && focus != state->picture &&
             focus != (window == state->picture ? GetParent(window) : window)) ||
            (message == WM_ACTIVATEAPP && !wparam))
            cancel_window_pointer(window, *state);
        else if (message == WM_CANCELMODE || message == WM_ENTERSIZEMOVE)
            state->input.screen.cancel([&](auto event) { state->send_hand(event); });
        if (message == WM_LBUTTONDOWN || message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL)
            state->input.screen.finish_if_released([&](auto event) { state->send_hand(event); });
        if (message == WM_LBUTTONDOWN && state->input.screen.active()) return 0;
        LRESULT result = 0;
        if (window != state->picture && state->input.keyboard(state->process, window, state->picture, message, wparam, lparam, result))
            return result;
        if (message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL) {
            if (state->layout_loss.pending) cancel_window_pointer(window, *state);
            turn_wheel(*state, message, wparam, lparam);
            return 0;
        }
        if (message == WM_LBUTTONDOWN || message == WM_CLOSE || message == WM_ENTERSIZEMOVE || message == WM_CANCELMODE ||
            (message == WM_SIZE && wparam == SIZE_MINIMIZED))
            state->stop_wheel();
    }
    if (state && state->picture && window != state->picture && message == WM_SIZING) {
        state->kept_scale = 0;
        return size_to_aspect(window, *state, wparam, *reinterpret_cast<RECT*>(lparam));
    } else if (state && state->picture && window != state->picture && message == WM_SIZE) {
        if (wparam == SIZE_MINIMIZED) {
            state->viewport = {};
            cancel_window_pointer(window, *state);
        } else {
            const bool fitted = fit_picture(window, *state);
            if (!fitted || state->layout_loss.pending) cancel_window_pointer(window, *state);
            repaint_bar(window);
            if (state->turned && wparam == SIZE_RESTORED) turn_window(window, *state, state->width, state->height);
        }
        state->layout_overlay();
    } else if (state && window != state->picture && message == WM_POWERBROADCAST) {
        if (const auto& camera = state->process.kernel.domain().camera) {
            if (wparam == PBT_APMSUSPEND) camera->suspend(true);
            if (wparam == PBT_APMRESUMEAUTOMATIC) camera->suspend(false);
        }
        if (const auto& mic = state->process.kernel.domain().microphone) {
            if (wparam == PBT_APMSUSPEND) mic->suspend(true);
            if (wparam == PBT_APMRESUMEAUTOMATIC) mic->suspend(false);
        }
        return DefWindowProcW(window, message, wparam, lparam);
    } else if (state && message == recording_message) {
        if (window != state->picture) show_recording(window, *state);
        return 0;
    } else if (state && message == drag_ready_message) {
        if (state->drop && state->contact.dragging && (state->contact.x < 0 || state->contact.x >= 1 ||
            state->contact.y < 0 || state->contact.y >= 1)) {
            auto owner = GetCapture();
            if (owner == window || owner == state->picture)
                state->drop->outside(owner, [&] { cancel_window_pointer(window, *state); });
        }
        return 0;
    } else if (state && (message == WM_LBUTTONDOWN || message == WM_LBUTTONUP || message == WM_MOUSEMOVE)) {
        // Also drains a pending cancellation if posting failed or if another
        // resize ran before the posted message was delivered.
        if (state->layout_loss.pending) cancel_window_pointer(window, *state);
        if (message != WM_LBUTTONDOWN && !state->contact.dragging) return 0;
        const auto view = window_pointer_view(window, *state);
        if (!view.valid()) {
            cancel_window_pointer(window, *state);
            return 0;
        }
        const auto action=message==WM_LBUTTONDOWN ? MouseContact::Down :
            message==WM_LBUTTONUP ? MouseContact::Up : MouseContact::Move;
        const auto phase=state->contact.apply(action,view,GET_X_LPARAM(lparam),GET_Y_LPARAM(lparam),[window]() noexcept {
            SetCapture(window); // return value is the previous capture HWND
            return GetCapture()==window;
        });
        if (!phase) return 0;
        state->send_button(phase);
        if (phase == IPAPointerMove && state->drop && !view.contains(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)))
            state->drop->outside(window, [&] { cancel_window_pointer(window, *state); });
        if (phase==IPAPointerUp || phase==IPAPointerCancel) state->release_buttons();
        return 0;
    } else if (state && (message == WM_CAPTURECHANGED || message == WM_CANCELMODE) && state->contact.dragging) {
        cancel_window_pointer(window, *state, message == WM_CANCELMODE);
        return 0;
    } else if (message == WM_CLOSE && !(GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD)) {
        if (state) {
            if (const auto& camera = state->process.kernel.domain().camera) camera->end(true);
            if (const auto& mic = state->process.kernel.domain().microphone) mic->end(true);
            state->viewport = {};
            cancel_window_pointer(window, *state);
            state->process.file_picker->dismiss();
            if (const auto& alerts = state->process.kernel.domain().alerts) alerts->dismiss();
            state->process.window_closed();
        }
        // The render thread may still be creating or presenting a swap chain.
        // Keep its HWND valid until the process tears down RenderWindow.
        ShowWindow(window, SW_HIDE);
        return 0;
    } else if (message == WM_DESTROY && state && window == state->picture) {
        if (state->launch_icon) DestroyIcon(state->launch_icon);
        RemovePropW(window, L"IPAWorkbench.KeyEditing");
        RemovePropW(window, launching_property); // an entry is removed before its window goes
    } else if (message == WM_DESTROY && !(GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD)) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
}

RenderWindow::RenderWindow(Process& process) {
    std::promise<HWND> started;
    auto ready = started.get_future();
    thread_ = std::thread([this, &process, started=std::move(started)]() mutable {
        thread_id_ = GetCurrentThreadId();
        constexpr wchar_t class_name[] = L"IPAWorkbench.NativeFrame";
        WNDCLASSW cls{};
        cls.lpfnWndProc = window_proc;
        cls.hInstance = GetModuleHandleW(nullptr);
        cls.lpszClassName = class_name;
        cls.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        cls.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) { started.set_value(nullptr); return; }
        const DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
        // Under present_mutex of the thread that waits for this one.
        const double width = process.scene_width ? process.scene_width : process.opts.display.width_points;
        const double height = process.scene_height ? process.scene_height : process.opts.display.height_points;
        WindowState state{process, game_title(process)};
        state.width = width;
        state.height = height;
        choose_colors(state);
        auto window = CreateWindowExW(0, class_name, state.title.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT,
                                      0, 0, nullptr, nullptr, cls.hInstance, &state);
        if (!window) { started.set_value(nullptr); return; }
        // DXGI scales into this child only. Maximize, Snap and programmatic
        // sizing may give the parent a differently shaped client area.
        state.picture = CreateWindowExW(0, class_name, nullptr, WS_CHILD | WS_VISIBLE, 0, 0, 0, 0,
                                       window, nullptr, cls.hInstance, &state);
        if (!state.picture) { DestroyWindow(window); started.set_value(nullptr); return; }
        // What follows the window from outside (the tests) reads here whether the App has drawn.
        SetPropW(state.picture, launching_property, HANDLE(1));
        state.launch_start = GetTickCount64();
        SetTimer(state.picture, launch_timer, 250, nullptr);
        load_icons(window, state);
        const SIZE borders = window_borders(window);
        POINT pointer{};
        GetCursorPos(&pointer);
        MONITORINFO monitor{sizeof monitor};
        GetMonitorInfoW(MonitorFromPoint(pointer, MONITOR_DEFAULTTOPRIMARY), &monitor);
        const RECT& desk = monitor.rcWork;
        double scale = process.opts.window_scale;
        if (!process.opts.hide_window) // the whole window has to fit on the screen
            scale = std::min(scale, largest_scale(window, desk, width, height));
        const LONG outer_width = std::lround(width * scale) + borders.cx;
        const LONG outer_height = std::lround(height * scale) + borders.cy;
        SetWindowPos(window, nullptr, (desk.left + desk.right - outer_width) / 2,
                     std::max(desk.top, (desk.top + desk.bottom - outer_height) / 2), outer_width, outer_height,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        fit_picture(window, state);
        if (!process.opts.key_map_folder.empty())
            state.overlay = std::make_unique<KeyOverlay>(state.picture, process.opts.hide_window,
                                                         process.opts.key_map_folder, process.opts.key_map);
        if (process.opts.key_map || state.overlay) {
            state.map_focus = process.opts.hide_window || GetFocus() == window;
            state.replace_map(process.opts.key_map);
            state.gamepad.changed = [&state, window] { mapped_pads(state, window); };
        }
        state.input.start(process, window, state.picture);
        if (!process.opts.hide_window) ShowWindow(window, SW_SHOWNOACTIVATE);
        started.set_value(state.picture);
        std::unique_ptr<WindowDrop> drop;
        if (process.drops) {
            drop = std::make_unique<WindowDrop>(process, state.picture);
            state.drop = drop.get();
        }
        state.gamepad.start(state.picture, process);
        const auto microphone = process.kernel.domain().microphone;
        const auto camera = process.kernel.domain().camera;
        if (camera) camera->watch(window);
        if (microphone) microphone->watch(window);
        if (microphone || camera) show_recording(window, state); // it may be on already
        MSG message;
        while (state.input.next_message(message, [&](uint32_t phase) { state.send_wheel(phase); },
                                        [&](const DragMotion::Point& p) { state.send_drag(p); },
                                        [&](auto event) { state.send_hand(event); }, state.gamepad)) {
            if (!state.overlay || !state.overlay->editing()) TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        process.kernel.text_window = nullptr;
        if (camera) camera->watch(nullptr);
        if (microphone) microphone->watch(nullptr);
        state.drop = nullptr;
        drop.reset();
        if (IsWindow(window)) DestroyWindow(window);
    });
    handle_ = ready.get();
    if (!handle_) {
        thread_.join();
        throw std::runtime_error("cannot create ipa-runner Win32 window");
    }
}
RenderWindow::~RenderWindow() {
    if (thread_.joinable()) {
        PostThreadMessageW(thread_id_, WM_QUIT, 0, 0);
        thread_.join();
    }
}
void RenderWindow::dump_pointer_trace() {
    const char* trace = std::getenv("IPA_TRACE_POINTER");
    if (!trace || *trace != '1') return;
    DWORD_PTR result = 0;
    if (!SendMessageTimeoutW(handle_, pointer_trace_message, 0, 0,
                             SMTO_ABORTIFHUNG | SMTO_BLOCK, 1000, &result))
        std::fprintf(stderr, "[pointer-trace] UI snapshot unavailable error=%lu\n", GetLastError());
}
}
