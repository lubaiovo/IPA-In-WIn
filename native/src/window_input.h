#pragma once
#include "drag_motion.h"
#include "key_map.h"
#include "touch_screen.h"
#include "wheel_scroll.h"
#include "wheel_pinch.h"
#include <windows.h>
#include <bitset>
#include <cstdint>
#include <string>
#include <vector>

namespace ipa {
struct Process;

inline constexpr UINT text_focus_message = WM_APP + 4;  // the guest's text field has changed (Kernel::text_focus)
inline constexpr UINT text_copied_message = WM_APP + 5; // the App has copied something (Kernel::copied)

// The keyboard, the input method, the clipboard and the wheel of the PC for one window. Everything here runs
// on the thread of the window. While a text field is being edited, characters come from Windows, with the
// layout and the input method that the user has chosen there; the other keys and all keys at other times go to
// the App as those of a keyboard.
struct WindowInput {
    WheelScroll wheel;
    WheelPinch pinch;
    TouchScreen screen;
    std::unique_ptr<KeyTouches> mapped;
    bool editing(Process&, HWND window, HWND picture);
    void mapping(Process&, HWND window, HWND picture, bool editing);
    DragMotion drag; // of the button

    WindowInput() = default;
    WindowInput(const WindowInput&) = delete;
    ~WindowInput();
    void start(Process&, HWND window, HWND picture);
    // Returns true when the message is dealt with and `result` is its answer.
    bool keyboard(Process&, HWND window, HWND picture, UINT message, WPARAM, LPARAM, LRESULT& result);
    double notch_points() const; // for one notch of the wheel
    double milliseconds() const; // of the clock of the App
    // GetMessage, and the fingers of the wheel and of the button while they move. False at WM_QUIT.
    // The digitizer of a phone runs with its display. Each picture then has the same number of samples in it, and
    // a list that is dragged evenly moves evenly. Samples at any other times are two in one picture and one or
    // three in the next.
    // A controller has no messages. It is asked on the same grid while there is one and the window is in front.
    template<class Wheel, class Drag, class Hand, class Gamepad>
    bool next_message(MSG& message, Wheel on_wheel, Drag on_drag, Hand on_hand, Gamepad& gamepad) {
        double due = due_;
        while (wheel.down || drag.pending() || pinch.pending() || screen.pending() || (mapped && mapped->pending()) || gamepad.polling) {
            const double now = milliseconds();
            if (!due) due = sample_grid(refresh_).after(now);
            if (now >= due) {
                if (wheel.down) wheel.step(due, on_wheel);
                if (pinch.pending()) pinch.step(due, on_hand);
                screen.sample(on_hand);
                drag.sample(due, on_drag);
                if (mapped) mapped->sample(); // after the button, which is a finger of the same hand
                if (gamepad.polling) gamepad.poll();
                due = 0;
                continue;
            }
            if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                due_ = due;
                return message.message != WM_QUIT;
            }
            wait_step(due - now);
        }
        due_ = 0;
        return GetMessageW(&message, nullptr, 0, 0) > 0;
    }

private:
    struct Event { uint32_t kind, usage, flags; std::u16string text; }; // as IPATextEvent
    bool command() const;
    void send(Process&, Event);
    void copy_done(Process&);
    void paste(Process&, HWND window);
    void key(Process&, uint32_t usage, bool down);
    void release_keys(Process&);
    void type(Process&, std::wstring_view);
    bool paste_picture(Process&, HWND window);
    void focus_changed(Process&, HWND window, HWND picture);
    void place_composition(Process&, HWND window, HWND picture);
    void wait_step(double milliseconds);

    HANDLE timer_ = nullptr;
    double refresh_ = 60, due_ = 0; // when the next sample is, while messages are dealt with
    std::bitset<256> keys_;
    std::wstring half_;   // the first unit of a surrogate pair
    bool mapping_ = false;
    bool editing_ = false, secure_ = false;
    ULONGLONG last_input_ = 0;
    bool copying_ = false;    // Ctrl+C or Ctrl+X went to a text field, and what it copied is not here yet
    std::vector<Event> held_; // a Ctrl+V that waits for that, and all that came after it
    std::wstring private_clipboard_; // instead of that of Windows while the window is hidden
    std::vector<uint8_t> private_picture_; // a CF_DIB
};
} // namespace ipa
