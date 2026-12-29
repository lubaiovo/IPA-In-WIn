#pragma once
#include "touch_screen.h"
#include <windows.h>
#include <array>
#include <bitset>
#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

namespace ipa {
// Published maps are immutable. Only the editor works with incomplete bindings.
struct KeyMap {
    struct Point { double x = 0, y = 0; };
    enum Kind { Tap, Stick, Look, Swipe, Drag };
    struct Binding {
        Kind kind{};
        Point start{}, end{};
        std::array<unsigned, 4> directions{}; // up, left, down, right
        bool toggle = false;
        unsigned key = 0;
        double radius = 0, sensitivity = 1, duration = 150;
    };
    std::vector<Binding> bindings;
    // The keys: Windows virtual keys, then the bits of XINPUT_GAMEPAD::wButtons of any controller, with the triggers in
    // the two that XInput.h leaves free.
    static constexpr unsigned pad = 256, pad_lt = 10, pad_rt = 11, wheel_up = pad + 16, wheel_down = wheel_up + 1, keys = wheel_down + 1;
    static std::string name(unsigned);
    static std::shared_ptr<KeyMap> parse(std::string text);
    std::string serialize() const;
    std::filesystem::path source;
    std::array<unsigned, keys> ids{}; // one-based index of the binding, zero for the mouse
    static std::shared_ptr<const KeyMap> load(const std::filesystem::path&);
};

// One hand for the button and all bindings. Like TouchScreen, owned by
// the window thread. No timer runs for a held button or a stick at rest.
class KeyTouches {
    using Point = KeyMap::Point;
    using Emit = std::function<void(IPAPointerEvent)>;
public:
    KeyTouches(std::shared_ptr<const KeyMap>, HWND picture, bool hidden, double period, Emit);
    ~KeyTouches();
    bool bound(WPARAM key) const { return key < map_.ids.size() && map_.ids[key]; }
    bool continuing_stick(unsigned key) const {
        const auto id = map_.ids[key];
        return id && fingers_[id].down && map_.bindings[id - 1].kind == KeyMap::Stick;
    }
    bool active() const { return hand_.active(); }
    bool pending() const;
    bool full() const { return count_ == IPAMaxFingers; }
    bool looking() const { return look_ || drag_; }
    void button(uint32_t phase, double x, double y);
    void key(unsigned key, bool down, double width, double height);
    void wheel(unsigned key, unsigned amount);
    void motion(double dx, double dy);
    void raw_input(LPARAM);
    void sample();
    void cancel(bool include_mouse);

private:
    struct Finger {
        Point at{}, target{};
        unsigned steps = 0, queued = 0;
        bool down = false;
    };
    void update(unsigned id, uint32_t phase, Point);
    void pan();
    bool lock_mouse();
    void unlock_mouse();

    std::shared_ptr<const KeyMap> storage_;
    const KeyMap& map_;
    HWND picture_;
    bool hidden_;
    double period_;
    Emit emit_;
    TouchScreen hand_;
    std::vector<Finger> fingers_;
    std::bitset<KeyMap::keys> held_;
    unsigned count_ = 0, look_ = 0, drag_ = 0;
    std::array<unsigned, 2> wheel_remainder_{};
    bool locked_ = false;
    Point delta_{};
    bool pressed_at_lock_ = false;
    RECT clip_{};
    POINT saved_{};
};
} // namespace ipa
