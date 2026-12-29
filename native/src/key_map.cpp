#include "key_map.h"
#define BOOST_ALL_NO_LIB // its source is in display_settings.cpp
#include <boost/json.hpp>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace ipa {
namespace {
namespace json = boost::json;

unsigned key_of(const json::value& v) {
    const auto& s = v.as_string();
    if (s.size() == 1) {
        const char c = s[0];
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return c;
        if (c >= 'a' && c <= 'z') return c - 'a' + 'A';
    }
    static constexpr struct { const char* name; unsigned vk; } names[] = {
        {"Space", VK_SPACE}, {"Enter", VK_RETURN}, {"Tab", VK_TAB}, {"Backspace", VK_BACK},
        {"Up", VK_UP}, {"Left", VK_LEFT}, {"Down", VK_DOWN}, {"Right", VK_RIGHT},
        {"Shift", VK_SHIFT}, {"Ctrl", VK_CONTROL}, {"Escape", VK_ESCAPE},
        {"PadUp", KeyMap::pad}, {"PadDown", KeyMap::pad + 1}, {"PadLeft", KeyMap::pad + 2}, {"PadRight", KeyMap::pad + 3},
        {"PadStart", KeyMap::pad + 4}, {"PadBack", KeyMap::pad + 5}, {"PadLS", KeyMap::pad + 6}, {"PadRS", KeyMap::pad + 7},
        {"PadLB", KeyMap::pad + 8}, {"PadRB", KeyMap::pad + 9},
        {"PadLT", KeyMap::pad + KeyMap::pad_lt}, {"PadRT", KeyMap::pad + KeyMap::pad_rt},
        {"PadA", KeyMap::pad + 12}, {"PadB", KeyMap::pad + 13}, {"PadX", KeyMap::pad + 14}, {"PadY", KeyMap::pad + 15},
    };
    for (const auto& entry : names) if (s == entry.name) return entry.vk;
    throw std::runtime_error("unknown key");
}

double number(const json::value& v, double low, double high) {
    double n = v.to_number<double>();
    if (!(low <= n && n <= high)) throw std::runtime_error("number out of range");
    return n;
}

KeyMap::Point point(const json::value& v) {
    const auto& a = v.as_array();
    if (a.size() != 2) throw std::runtime_error("expected [x,y]");
    return {number(a[0], 0, 1), number(a[1], 0, 1)};
}

KeyMap::Point center(const KeyMap::Binding& b) {
    return {(b.start.x + b.end.x) / 2, (b.start.y + b.end.y) / 2};
}
} // namespace

std::shared_ptr<const KeyMap> KeyMap::load(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = in.tellg();
    if (!in || size <= 0 || size > 65536) throw std::runtime_error("--key-map: expected a file of 1..65536 bytes");
    std::string text(size_t(size), '\0');
    if (!in.seekg(0).read(text.data(), size)) throw std::runtime_error("--key-map: read failed");
    if (text.starts_with("\xef\xbb\xbf")) text.erase(0, 3);
    auto map = std::make_shared<KeyMap>();
    bool look = false;
    size_t members = 0;
    try {
        json::parse_options options;
        options.max_depth = 3; // bindings, binding, coordinates or direction keys
        const auto root = json::parse(text, json::storage_ptr{}, options);
        const auto& bindings = root.as_array();
        if (bindings.empty()) throw std::runtime_error("empty key map");
        for (const auto& item : bindings) {
            const auto& obj = item.as_object();
            members += obj.size();
            const auto& type = obj.at("type").as_string();
            auto bind = [&](const json::value& v) {
                const unsigned key = key_of(v);
                if (map->ids[key]) throw std::runtime_error("key bound twice");
                map->ids[key] = unsigned(map->bindings.size()) + 1;
                return key;
            };
            Binding b;
            size_t fields = 0;
            if (type == "stick") {
                b.kind = Stick;
                b.start = point(obj.at("center"));
                b.radius = number(obj.at("radius"), .001, .5);
                const auto& keys = obj.at("keys").as_array();
                if (keys.size() != 4) throw std::runtime_error("expected four direction keys");
                for (unsigned i = 0; i < 4; ++i) b.directions[i] = bind(keys[i]);
                fields = 4;
            } else {
                bind(obj.at("key"));
                if (type == "tap") {
                    b.kind = Tap;
                    b.start = point(obj.at("at"));
                    fields = 3;
                } else if (type == "swipe") {
                    b.kind = Swipe;
                    b.start = point(obj.at("from"));
                    b.end = point(obj.at("to"));
                    if (b.start.x == b.end.x && b.start.y == b.end.y) throw std::runtime_error("empty swipe");
                    const auto* duration = obj.if_contains("ms");
                    if (duration) b.duration = number(*duration, 30, 2000);
                    fields = duration ? 5 : 4;
                } else if (type == "look") {
                    if (look) throw std::runtime_error("only one look binding is allowed");
                    look = true;
                    b.kind = Look;
                    b.start = point(obj.at("min"));
                    b.end = point(obj.at("max"));
                    if (b.end.x - b.start.x < .01 || b.end.y - b.start.y < .01)
                        throw std::runtime_error("look rectangle too small");
                    const auto* gain = obj.if_contains("sensitivity");
                    if (gain) b.sensitivity = number(*gain, .01, 20);
                    fields = gain ? 5 : 4;
                } else throw std::runtime_error("unknown type");
            }
            if (obj.size() != fields) throw std::runtime_error("unknown field");
            map->bindings.push_back(b);
        }
    } catch (const std::exception& e) {
        throw std::runtime_error("--key-map: binding " + std::to_string(map->bindings.size() + 1) + ": " + e.what());
    }
    // Boost.JSON keeps the last occurrence of a member. After schema
    // validation all strings are field names, types or keys, none of
    // which can contain a colon. Each extra colon is a discarded member.
    if (size_t(std::count(text.begin(), text.end(), ':')) != members)
        throw std::runtime_error("--key-map: duplicate field");
    return map;
}

KeyTouches::KeyTouches(const KeyMap& map, HWND picture, bool hidden, double period, Emit emit)
    : map_(map), picture_(picture), hidden_(hidden), period_(period), emit_(std::move(emit)),
      fingers_(map.bindings.size() + 1) {}

KeyTouches::~KeyTouches() { unlock_mouse(); }

void KeyTouches::update(unsigned id, uint32_t phase, Point at) {
    auto& finger = fingers_[id];
    if (phase == IPAPointerDown) {
        if (finger.down || full()) return;
        finger.down = true;
        ++count_;
    } else if (!finger.down) return;
    finger.at = at;
    hand_.update(id, {at.x, at.y, 0, 0, 0, phase}, std::ref(emit_));
    if (phase == IPAPointerUp || phase == IPAPointerCancel) {
        finger = {};
        --count_;
    }
}

void KeyTouches::button(uint32_t phase, double x, double y) {
    // The warp on entering look mode must not drag an existing button.
    // A button pressed at the lock point should remain there on unlock.
    if (phase == IPAPointerDown) pressed_at_lock_ = looking();
    update(0, phase, looking() && fingers_[0].down ? fingers_[0].at : Point{x, y});
    // A move waits for those of the other fingers: two reports in one slot
    // of the digitizer would be two samples of one hand (Pointer.m).
    if (phase != IPAPointerMove) hand_.sample(std::ref(emit_));
}

void KeyTouches::key(unsigned key, bool down, double width, double height) {
    if (!bound(key) || held_[key] == down) return;
    held_[key] = down;
    const auto id = map_.ids[key];
    const auto& b = map_.bindings[id - 1];
    auto& f = fingers_[id];
    if (b.kind == KeyMap::Stick) {
        const auto& k = b.directions;
        if (held_[k[0]] || held_[k[1]] || held_[k[2]] || held_[k[3]]) {
            if (!f.down && down) update(id, IPAPointerDown, b.start);
            if (!f.down) return;
            const int x = int(held_[k[3]]) - int(held_[k[1]]);
            const int y = int(held_[k[2]]) - int(held_[k[0]]);
            // Use a circle in scene points, also in landscape.
            const double r = b.radius * std::min(width, height) / (x && y ? std::sqrt(2.) : 1.);
            f.target = {std::clamp(b.start.x + x * r / width, 0., 1.),
                        std::clamp(b.start.y + y * r / height, 0., 1.)};
            f.steps = unsigned(std::ceil(50 / period_));
        } else update(id, IPAPointerUp, f.at);
    } else if (down) {
        if (f.down || full()) return;
        if (b.kind == KeyMap::Look) {
            if (!lock_mouse()) return;
            look_ = id;
            update(id, IPAPointerDown, center(b));
        } else {
            update(id, IPAPointerDown, b.start);
            if (b.kind == KeyMap::Swipe) {
                f.target = b.end;
                f.steps = unsigned(std::ceil(b.duration / period_));
            }
        }
    } else if (b.kind != KeyMap::Swipe && f.down) {
        if (id == look_) {
            pan();
            unlock_mouse();
        }
        update(id, IPAPointerUp, f.at);
    }
    hand_.sample(std::ref(emit_));
}

bool KeyTouches::pending() const {
    if (delta_.x || delta_.y || hand_.pending()) return true;
    for (unsigned id = 1; id < fingers_.size(); ++id)
        if (fingers_[id].down && (fingers_[id].steps || map_.bindings[id - 1].kind == KeyMap::Swipe)) return true;
    return false;
}

void KeyTouches::sample() {
    // A change of phase flushes the hand. Gather all ordinary moves
    // before a look can wrap or a finished swipe can lift its finger.
    std::array<unsigned, IPAMaxFingers> lifting{};
    size_t count = 0;
    for (unsigned id = 1; id < fingers_.size(); ++id) {
        auto& f = fingers_[id];
        if (!f.down) continue;
        if (f.steps) {
            const auto n = f.steps--;
            update(id, IPAPointerMove, {f.at.x + (f.target.x - f.at.x) / n, f.at.y + (f.target.y - f.at.y) / n});
        } else if (map_.bindings[id - 1].kind == KeyMap::Swipe) {
            lifting[count++] = id;
        }
    }
    pan();
    for (size_t i = 0; i < count; ++i) {
        const unsigned id = lifting[i];
        update(id, IPAPointerUp, fingers_[id].at);
    }
    hand_.sample(std::ref(emit_));
}

void KeyTouches::cancel(bool include_mouse) {
    held_.reset();
    delta_ = {};
    unlock_mouse();
    for (unsigned id = include_mouse ? 0 : 1; id < fingers_.size(); ++id)
        if (fingers_[id].down) update(id, IPAPointerCancel, fingers_[id].at);
    hand_.sample(std::ref(emit_));
}

// Only foreground raw mouse input. Keep legacy messages for the left
// button. A hidden test window must never change the desktop cursor.
bool KeyTouches::lock_mouse() {
    if (hidden_) return true;
    HWND frame = GetParent(picture_);
    RECT r{};
    if (GetForegroundWindow() != frame || GetFocus() != frame || !GetClientRect(picture_, &r) ||
        !GetCursorPos(&saved_)) return false;
    POINT p{r.right / 2, r.bottom / 2};
    if (!ClientToScreen(picture_, &p) || !MonitorFromPoint(p, MONITOR_DEFAULTTONULL)) return false;
    RAWINPUTDEVICE mouse{1, 2, 0, frame};
    if (!RegisterRawInputDevices(&mouse, 1, sizeof mouse)) return false;
    clip_ = {p.x, p.y, p.x + 1, p.y + 1};
    if (!ClipCursor(&clip_)) {
        mouse = {1, 2, RIDEV_REMOVE, nullptr};
        RegisterRawInputDevices(&mouse, 1, sizeof mouse);
        return false;
    }
    SetCursor(nullptr);
    return true;
}

void KeyTouches::unlock_mouse() {
    if (!std::exchange(look_, 0u) || hidden_) return;
    RAWINPUTDEVICE mouse{1, 2, RIDEV_REMOVE, nullptr};
    RegisterRawInputDevices(&mouse, 1, sizeof mouse);
    RECT current{};
    if (GetClipCursor(&current) && EqualRect(&clip_, &current)) {
        ClipCursor(nullptr);
        if (!(fingers_[0].down && pressed_at_lock_) && GetForegroundWindow() == GetParent(picture_))
            SetCursorPos(saved_.x, saved_.y);
    }
    SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
}

void KeyTouches::raw_input(LPARAM handle) {
    RAWINPUT input{};
    UINT size = sizeof input;
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(handle), RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) != sizeof input ||
        input.header.dwType != RIM_TYPEMOUSE || (input.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) return;
    motion(input.data.mouse.lLastX, input.data.mouse.lLastY);
}

void KeyTouches::motion(double dx, double dy) {
    RECT r{};
    if (!looking() || !GetClientRect(picture_, &r) || !r.right || !r.bottom) return;
    const double gain = map_.bindings[look_ - 1].sensitivity;
    delta_.x += dx * gain / r.right;
    delta_.y += dy * gain / r.bottom;
}

void KeyTouches::pan() {
    if (!looking() || (!delta_.x && !delta_.y)) return;
    const auto& b = map_.bindings[look_ - 1];
    auto d = std::exchange(delta_, Point{});
    // Intersect the segment with the first edge and continue the excess
    // from the centre. Bound the work even on a very large device report.
    for (int i = 0; i < 8 && (d.x || d.y); ++i) {
        const auto p = fingers_[look_].at;
        double t = 2;
        if (d.x) t = std::min(t, ((d.x > 0 ? b.end.x : b.start.x) - p.x) / d.x);
        if (d.y) t = std::min(t, ((d.y > 0 ? b.end.y : b.start.y) - p.y) / d.y);
        const auto part = std::clamp(t, 0., 1.);
        Point next{std::clamp(p.x + d.x * part, b.start.x, b.end.x),
                   std::clamp(p.y + d.y * part, b.start.y, b.end.y)};
        update(look_, IPAPointerMove, next);
        if (t > 1 && next.x > b.start.x && next.x < b.end.x && next.y > b.start.y && next.y < b.end.y) break;
        update(look_, IPAPointerUp, next);
        update(look_, IPAPointerDown, center(b));
        d.x *= 1 - part;
        d.y *= 1 - part;
    }
}
} // namespace ipa
