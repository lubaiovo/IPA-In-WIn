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
class RenderWindow {
public:
    explicit RenderWindow(Process&);
    ~RenderWindow();
    HWND handle() const { return handle_; }
    void dump_pointer_trace();
    HWND fit_drawable(UINT width, UINT height) {
        if (!width || !height || !SendMessageW(handle_, drawable_size_message, width, height))
            throw std::runtime_error("cannot fit the submitted drawable to its host window");
        return handle_;
    }
private:
    std::thread thread_;
    DWORD thread_id_ = 0;
    HWND handle_ = nullptr;
};
}
