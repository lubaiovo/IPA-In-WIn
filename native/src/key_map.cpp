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

static constexpr struct { const char* name; unsigned vk; } names[] = {
    {"Space", VK_SPACE}, {"Enter", VK_RETURN}, {"Tab", VK_TAB}, {"Backspace", VK_BACK},
    {"Up", VK_UP}, {"Left", VK_LEFT}, {"Down", VK_DOWN}, {"Right", VK_RIGHT},
    {"Shift", VK_SHIFT}, {"Ctrl", VK_CONTROL}, {"Escape", VK_ESCAPE},
    {"PadUp", KeyMap::pad}, {"PadDown", KeyMap::pad + 1}, {"PadLeft", KeyMap::pad + 2}, {"PadRight", KeyMap::pad + 3},
    {"PadStart", KeyMap::pad + 4}, {"PadBack", KeyMap::pad + 5}, {"PadLS", KeyMap::pad + 6}, {"PadRS", KeyMap::pad + 7},
    {"PadLB", KeyMap::pad + 8}, {"PadRB", KeyMap::pad + 9},
    {"PadLT", KeyMap::pad + KeyMap::pad_lt}, {"PadRT", KeyMap::pad + KeyMap::pad_rt},
    {"PadA", KeyMap::pad + 12}, {"PadB", KeyMap::pad + 13}, {"PadX", KeyMap::pad + 14}, {"PadY", KeyMap::pad + 15},
    {"WheelUp", KeyMap::wheel_up}, {"WheelDown", KeyMap::wheel_down},
    {"MouseLeft", VK_LBUTTON}, {"MouseRight", VK_RBUTTON}, {"MouseMiddle", VK_MBUTTON}, {"MouseX1", VK_XBUTTON1},
    {"MouseX2", VK_XBUTTON2}, {"Alt", VK_MENU}, {"Insert", VK_INSERT}, {"Delete", VK_DELETE},
    {"Home", VK_HOME}, {"End", VK_END}, {"PageUp", VK_PRIOR}, {"PageDown", VK_NEXT},
    {"F3", VK_F3}, {"F4", VK_F4}, {"F5", VK_F5}, {"F6", VK_F6},
    {"F7", VK_F7}, {"F8", VK_F8}, {"F9", VK_F9}, {"F10", VK_F10},
    {"F11", VK_F11}, {"F12", VK_F12}, {"Minus", VK_OEM_MINUS}, {"Equal", VK_OEM_PLUS},
    {"BracketLeft", VK_OEM_4}, {"BracketRight", VK_OEM_6}, {"Backslash", VK_OEM_5}, {"Semicolon", VK_OEM_1},
    {"Quote", VK_OEM_7}, {"Comma", VK_OEM_COMMA}, {"Period", VK_OEM_PERIOD}, {"Slash", VK_OEM_2},
    {"Backquote", VK_OEM_3}, {"Num0", VK_NUMPAD0}, {"Num1", VK_NUMPAD1}, {"Num2", VK_NUMPAD2},
    {"Num3", VK_NUMPAD3}, {"Num4", VK_NUMPAD4}, {"Num5", VK_NUMPAD5}, {"Num6", VK_NUMPAD6},
    {"Num7", VK_NUMPAD7}, {"Num8", VK_NUMPAD8}, {"Num9", VK_NUMPAD9}, {"NumAdd", VK_ADD},
    {"NumSubtract", VK_SUBTRACT}, {"NumMultiply", VK_MULTIPLY}, {"NumDivide", VK_DIVIDE}, {"NumDecimal", VK_DECIMAL},
};

unsigned key_of(const json::value& v) {
    const auto& s = v.as_string();
    if (s.size() == 1) {
        const char c = s[0];
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return c;
        if (c >= 'a' && c <= 'z') return c - 'a' + 'A';
    }
    for (const auto& entry : names) if (s == entry.name) return entry.vk;
    if (s == "F1" || s == "F2") throw std::runtime_error("F1 and F2 are reserved");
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
    auto map = parse(std::move(text));
    // Keep the file name so a later selection change cannot redirect a save.
    map->source = path;
    return map;
}

std::string KeyMap::name(unsigned key) {
    if ((key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9')) return std::string(1, char(key));
    for (const auto& entry : names) if (key == entry.vk) return entry.name;
    return {};
}

std::shared_ptr<KeyMap> KeyMap::parse(std::string text) {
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
                if (key >= wheel_up && type != "tap") throw std::runtime_error("wheel requires tap");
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
                b.key = bind(obj.at("key"));
                if (type == "tap" || type == "drag") {
                    b.kind = type == "tap" ? Tap : Drag;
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
                    if (b.end.x - b.start.x < .01 - 1e-15 || b.end.y - b.start.y < .01 - 1e-15)
                        throw std::runtime_error("look rectangle too small");
                    fields = 4;
                    if (const auto* toggle = obj.if_contains("toggle")) {
                        b.toggle = toggle->as_bool();
                        ++fields;
                    }
                } else throw std::runtime_error("unknown type");
                if (b.kind == Look || b.kind == Drag) {
                    if (const auto* gain = obj.if_contains("sensitivity")) {
                        b.sensitivity = number(*gain, .01, 20);
                        ++fields;
                    }
                }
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

std::string KeyMap::serialize() const {
    json::array items;
    auto xy = [](Point p) { return json::array{std::round(p.x * 10000) / 10000, std::round(p.y * 10000) / 10000}; };
    for (const auto& b : bindings) {
        json::object o;
        if (b.kind == Stick) {
            o["type"] = "stick";
            o["center"] = xy(b.start);
            o["radius"] = std::round(b.radius * 10000) / 10000;
            json::array keys;
            for (auto key : b.directions) keys.emplace_back(name(key));
            o["keys"] = std::move(keys);
        } else {
            o["key"] = name(b.key);
            if (b.kind == Look) {
                o["type"] = "look";
                o["min"] = xy(b.start);
                o["max"] = xy(b.end);
                o["toggle"] = b.toggle;
            } else if (b.kind == Swipe) {
                o["type"] = "swipe";
                o["from"] = xy(b.start);
                o["to"] = xy(b.end);
                o["ms"] = b.duration;
            } else {
                o["type"] = b.kind == Tap ? "tap" : "drag";
                o["at"] = xy(b.start);
            }
            if (b.kind == Drag || b.kind == Look) o["sensitivity"] = b.sensitivity;
        }
        items.emplace_back(std::move(o));
    }
    return json::serialize(items);
}

KeyTouches::KeyTouches(std::shared_ptr<const KeyMap> map, HWND picture, bool hidden, double period, Emit emit)
    : storage_(std::move(map)), map_(*storage_), picture_(picture), hidden_(hidden), period_(period), emit_(std::move(emit)),
      fingers_(map_.bindings.size() + 1) {}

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
    } else if (b.kind == KeyMap::Look || b.kind == KeyMap::Drag) {
        const bool drag = b.kind == KeyMap::Drag;
        auto& owner = drag ? drag_ : look_;
        if (b.toggle && !down) return;
        if (down && !f.down) {
            if (owner || full() || (!looking() && !lock_mouse())) return;
            // Consume the old owner's accumulated motion before handing over.
            pan();
            owner = id;
            update(id, IPAPointerDown, drag ? b.start : center(b));
        } else if (f.down && (!down || b.toggle)) {
            pan();
            owner = 0;
            if (!looking()) unlock_mouse();
            update(id, IPAPointerUp, f.at);
        }
    } else if (down) {
        if (f.down || full()) return;
        update(id, IPAPointerDown, b.start);
        if (b.kind == KeyMap::Swipe) {
            f.target = b.end;
            f.steps = unsigned(std::ceil(b.duration / period_));
        }
    } else if (b.kind != KeyMap::Swipe && f.down) {
        update(id, IPAPointerUp, f.at);
    }
    hand_.sample(std::ref(emit_));
}

void KeyTouches::wheel(unsigned key, unsigned amount) {
    auto& rest = wheel_remainder_[key - KeyMap::wheel_up];
    rest += amount;
    unsigned n = rest / WHEEL_DELTA;
    rest %= WHEEL_DELTA;
    if (!n) return;
    const auto id = map_.ids[key];
    auto& f = fingers_[id];
    if (!f.down) {
        if (full()) return;
        update(id, IPAPointerDown, map_.bindings[id - 1].start);
        hand_.sample(std::ref(emit_));
        f.steps = unsigned(std::ceil(60 / period_));
        --n;
    }
    f.queued += n;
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
        if (map_.bindings[id - 1].key >= KeyMap::wheel_up) {
            if (!--f.steps) lifting[count++] = id;
        } else if (f.steps) {
            const auto n = f.steps--;
            update(id, IPAPointerMove, {f.at.x + (f.target.x - f.at.x) / n, f.at.y + (f.target.y - f.at.y) / n});
        } else if (map_.bindings[id - 1].kind == KeyMap::Swipe) {
            lifting[count++] = id;
        }
    }
    pan();
    for (size_t i = 0; i < count; ++i) {
        const unsigned id = lifting[i];
        const auto queued = fingers_[id].queued;
        update(id, IPAPointerUp, fingers_[id].at);
        if (queued) {
            update(id, IPAPointerDown, map_.bindings[id - 1].start);
            fingers_[id].steps = unsigned(std::ceil(60 / period_));
            fingers_[id].queued = queued - 1;
        }
    }
    hand_.sample(std::ref(emit_));
}

void KeyTouches::cancel(bool include_mouse) {
    held_.reset();
    wheel_remainder_ = {};
    look_ = drag_ = 0;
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
    locked_ = true;
    SetCursor(nullptr);
    return true;
}

void KeyTouches::unlock_mouse() {
    if (!std::exchange(locked_, false)) return;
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
    const double gain = map_.bindings[(drag_ ? drag_ : look_) - 1].sensitivity;
    delta_.x += dx * gain / r.right;
    delta_.y += dy * gain / r.bottom;
    // A reversal after hitting the edge must move the finger immediately,
    // even if both mouse reports arrived within one digitizer sample.
    if (drag_) {
        const auto at = fingers_[drag_].at;
        delta_.x = std::clamp(delta_.x, -at.x, 1 - at.x);
        delta_.y = std::clamp(delta_.y, -at.y, 1 - at.y);
    }
}

void KeyTouches::pan() {
    if (!looking() || (!delta_.x && !delta_.y)) return;
    auto d = std::exchange(delta_, Point{});
    if (drag_) {
        const auto p = fingers_[drag_].at;
        update(drag_, IPAPointerMove, {std::clamp(p.x + d.x, 0., 1.), std::clamp(p.y + d.y, 0., 1.)});
        return;
    }
    const auto& b = map_.bindings[look_ - 1];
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
