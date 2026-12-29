#pragma once
#include <windows.h>
#include <thread>
#include <stdexcept>

namespace ipa {
struct Process;
bool pointer_stage_trace_enabled();
void record_pointer_stage(Process&, unsigned stage, unsigned long long packet,
                          unsigned phase, unsigned long long pthread = 0,
                          unsigned long long depth = ~0ull);
void dump_pointer_stage_trace();
inline constexpr UINT drawable_size_message = WM_APP + 1;
inline constexpr UINT pointer_trace_message = WM_APP + 2;
inline constexpr UINT scene_size_message = WM_APP + 4;
inline constexpr UINT first_frame_message = WM_APP + 6;
inline constexpr UINT gamepad_motors_message = WM_APP + 7;
inline constexpr UINT recording_message = WM_APP + 9;  // to the frame: camera or microphone activity changed
inline constexpr UINT drag_ready_message = WM_APP + 8; // to the frame: the App has given what it drags (window_drag.inc)
// Every motor of every controller, now and for good: the runner leaves with _Exit, and a motor that was
// told to run keeps running after the process is gone. Any thread, also after a host fault.
void stop_gamepad_motors() noexcept;
class RenderWindow {
public:
    explicit RenderWindow(Process&);
    ~RenderWindow();
    HWND handle() const { return handle_; }
    void dump_pointer_trace();
    void first_frame() { SendMessageW(handle_, first_frame_message, 0, 0); }
    HWND fit_drawable(UINT width, UINT height) {
        if (!width || !height || !SendMessageW(handle_, drawable_size_message, width, height))
            throw std::runtime_error("cannot fit the submitted drawable to its host window");
        return handle_;
    }
    // The scene of the App has turned: the window takes the shape of its new size, in points.
    void turn(uint32_t width, uint32_t height) { SendMessageW(handle_, scene_size_message, width, height); }
private:
    std::thread thread_;
    DWORD thread_id_ = 0;
    HWND handle_ = nullptr;
};
}
