#include "key_overlay.h"
#define BOOST_ALL_NO_LIB
#include <boost/json.hpp>
#include <objidl.h>
#include <gdiplus.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <deque>
#include <fstream>
#include <optional>
#include <utility>

namespace ipa {
namespace {
namespace json = boost::json;
namespace fs = std::filesystem;
using Binding = KeyMap::Binding;
using Point = KeyMap::Point;
using List = std::vector<Binding>;
using Gdiplus::Color;
using Gdiplus::RectF;
using Gdiplus::PointF;
constexpr UINT_PTR blink_timer = 0x4b42, notice_timer = 0x4b43;

json::object selection(const fs::path& path) {
    if (!fs::exists(path)) return {};
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const std::streamoff n = in.tellg();
    if (!in || n <= 0 || n > 1024 * 1024) throw std::runtime_error("selection");
    std::string text(size_t(n), '\0');
    if (!in.seekg(0).read(text.data(), n)) throw std::runtime_error("selection");
    if (text.starts_with("\xef\xbb\xbf")) text.erase(0, 3);
    return json::parse(text).as_object();
}

// Stage both files before replacing either. In particular, a full disk
// must never leave a truncated active map or a dangling selection.
struct PendingFile {
    fs::path dest, temp;
    PendingFile(const fs::path& path, const std::string& bytes) : dest(path) {
        const auto attr = GetFileAttributesW(path.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY)))
            throw L"无法写入，请检查文件是否只读";
        auto file = path;
        file += L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64()) + L".tmp";
        HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) throw L"无法创建临时文件，请检查权限和磁盘空间";
        DWORD n = 0;
        const bool ok = WriteFile(h, bytes.data(), DWORD(bytes.size()), &n, nullptr) && n == bytes.size() && FlushFileBuffers(h);
        CloseHandle(h);
        if (!ok) {
            DeleteFileW(file.c_str());
            throw L"写入失败，请检查磁盘空间";
        }
        temp = std::move(file);
    }
    void commit() {
        if (!MoveFileExW(temp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            throw L"无法替换文件，请检查占用、权限或磁盘空间";
        temp.clear();
    }
    ~PendingFile() { if (!temp.empty()) DeleteFileW(temp.c_str()); }
};

std::wstring scheme_name(const KeyMap* map, const fs::path& folder) {
    auto stem = map ? map->source.stem().wstring() : std::wstring();
    if (!stem.starts_with(L"map-")) {
        // A new scheme never replaces one that is only switched off.
        std::wstring name = L"我的方案";
        for (int i = 2; fs::exists(folder / (L"map-" + name + L".json")); ++i) name = L"我的方案 " + std::to_wstring(i);
        return name;
    }
    stem.erase(0, 4);
    // Library::keyMapPath uses the length in UTF-16 code units.
    if (stem.size() > 40 || stem.find_first_of(L"<>:\"/\\|?*") != stem.npos ||
        std::any_of(stem.begin(), stem.end(), [](wchar_t c) { return c < 32; }) ||
        stem.find_first_not_of(L" \x85\xa0\u1680\u2000\u2001\u2002\u2003\u2004\u2005\u2006\u2007"
                               L"\u2008\u2009\u200a\u2028\u2029\u202f\u205f\u3000") == stem.npos)
        throw L"方案名无效，请在启动器中改名";
    return stem;
}

std::wstring label(unsigned key) {
    switch (key) {
    case 0: return L"?";
    case VK_LBUTTON: return L"左键";
    case VK_RBUTTON: return L"右键";
    case VK_MBUTTON: return L"中键";
    case VK_XBUTTON1: return L"侧键1";
    case VK_XBUTTON2: return L"侧键2";
    case KeyMap::wheel_up: return L"轮↑";
    case KeyMap::wheel_down: return L"轮↓";
    case VK_SPACE: return L"空格";
    case VK_BACK: return L"退格";
    case VK_ESCAPE: return L"Esc";
    case VK_PRIOR: return L"PgUp";
    case VK_NEXT: return L"PgDn";
    case VK_DELETE: return L"Del";
    case VK_INSERT: return L"Ins";
    case VK_OEM_MINUS: return L"-";
    case VK_OEM_PLUS: return L"=";
    case VK_OEM_4: return L"[";
    case VK_OEM_6: return L"]";
    case VK_OEM_5: return L"\\";
    case VK_OEM_1: return L";";
    case VK_OEM_7: return L"'";
    case VK_OEM_COMMA: return L",";
    case VK_OEM_PERIOD: return L".";
    case VK_OEM_2: return L"/";
    case VK_OEM_3: return L"\x60";
    case VK_ADD: return L"Num+";
    case VK_SUBTRACT: return L"Num-";
    case VK_MULTIPLY: return L"Num*";
    case VK_DIVIDE: return L"Num/";
    case VK_DECIMAL: return L"Num.";
    }
    auto name = KeyMap::name(key);
    if (name.starts_with("Pad")) name.replace(0, 3, "P:");
    return std::wstring(name.begin(), name.end());
}

float distance(PointF a, PointF b) { return std::hypot(a.X - b.X, a.Y - b.Y); }
double unit(double x) { return std::clamp(x, 0., 1.); }
Point mid(const Binding& b) { return {(b.start.x + b.end.x) / 2, (b.start.y + b.end.y) / 2}; }
bool uses(const Binding& b, unsigned key) {
    return b.kind == KeyMap::Stick ? std::find(b.directions.begin(), b.directions.end(), key) != b.directions.end() : b.key == key;
}
} // namespace

unsigned keyboard_key(WPARAM wp, LPARAM lp) {
    if (wp != VK_PROCESSKEY) return wp < 256 ? unsigned(wp) : 0;
    const UINT scan = ((lp >> 16) & 255) | (HIWORD(lp) & KF_EXTENDED ? 0xe000 : 0);
    return MapVirtualKeyW(scan, MAPVK_VSC_TO_VK);
}

unsigned mouse_key(UINT message, WPARAM wp) {
    switch (message) {
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: return VK_LBUTTON;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: return VK_RBUTTON;
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: return VK_MBUTTON;
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: return GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2;
    case WM_MOUSEWHEEL: return GET_WHEEL_DELTA_WPARAM(wp) > 0 ? KeyMap::wheel_up : KeyMap::wheel_down;
    default: return 0;
    }
}

struct KeyOverlay::Editor {
    HWND picture, popup = nullptr;
    bool hidden, ready = false, hints = true, edit = false, bright = true, top = true, ctrl = false;
    bool ctrl_used = false;
    fs::path folder;
    std::shared_ptr<const KeyMap> map;
    ULONG_PTR token = 0;
    HDC dc = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ previous = nullptr;
    BYTE* pixels = nullptr;
    int width = 0, height = 0, tip = -1;
    UINT dpi = 0;
    float scale = 1;
    List list;
    struct Snapshot { List list; int chosen; };
    std::deque<Snapshot> history;
    int chosen = -1, waiting = -1;
    std::optional<Snapshot> before_bind;
    std::wstring notice;
    bool error = false;
    enum Action { Tap, Stick, Swipe, Look, Drag, Undo, Clear, Done, Less, More, Toggle };
    struct Tool { Action action; RectF box; };
    std::vector<Tool> tools;
    RectF bar;
    enum Part { None, Body, Start, End, Resize, Corner };
    Part part = None;
    Binding original;
    PointF down;
    bool moved = false;

    Editor(HWND p, bool hide, fs::path f, std::shared_ptr<const KeyMap> m)
        : picture(p), hidden(hide), folder(std::move(f)), map(std::move(m)) {
        if (map) read_hints();
    }
    void read_hints() {
        try {
            const auto record = selection(folder / L"selection.json");
            if (auto* v = record.if_contains("hints"); v && v->is_bool()) hints = v->as_bool();
        } catch (...) {} // report a bad file on write, without overwriting it
    }
    void clear_bitmap() {
        if (dib) {
            SelectObject(dc, previous);
            DeleteObject(dib);
            dib = nullptr;
        }
    }
    ~Editor() {
        if (popup) DestroyWindow(popup);
        clear_bitmap();
        if (dc) DeleteDC(dc);
        if (token) Gdiplus::GdiplusShutdown(token);
    }
    static LRESULT CALLBACK proc(HWND window, UINT msg, WPARAM wp, LPARAM lp);
    bool create();
    void refresh(bool dirty = true);
    void paint();
    PointF pixel(Point p) const { return {float(p.x * width), float(p.y * height)}; }
    Point normalized(PointF p) const { return {unit(double(p.X) / width), unit(double(p.Y) / height)}; }
    float radius(const Binding& b) const { return float(b.radius * std::min(width, height)); }
    PointF anchor(const Binding& b) const { return pixel(b.kind == KeyMap::Look ? mid(b) : b.start); }
    PointF grip(const Binding& b) const {
        if (b.kind == KeyMap::Look) return pixel(b.end);
        const auto c = pixel(b.start);
        const float r = radius(b) * .707107f;
        return {c.X + r, c.Y + r};
    }
    Binding* selected() { return chosen < 0 ? nullptr : &list[chosen]; }
    void tell(std::wstring text, bool failure = false) {
        notice = std::move(text);
        error = failure;
        if (!failure) SetTimer(picture, notice_timer, 2200, nullptr);
        else KillTimer(picture, notice_timer);
    }
    void remember(Snapshot snapshot) {
        if (history.size() == 80) history.pop_front();
        history.push_back(std::move(snapshot));
    }
    void remember() { remember({list, chosen}); }
    void restore(Snapshot s) { list = std::move(s.list); chosen = s.chosen; }
    void wait(int step) {
        waiting = step;
        bright = true;
        if (step >= 0) SetTimer(picture, blink_timer, 460, nullptr);
        else {
            KillTimer(picture, blink_timer);
            before_bind.reset();
        }
    }
    void cancel_wait() {
        if (before_bind) restore(std::move(*before_bind));
        wait(-1);
    }
    void release() {
        part = None;
        if (GetCapture() == picture) ReleaseCapture();
    }
    void save(bool only_hints);
    void close();
    void press(unsigned key);
    void press_delete();
    void add(Action, Point);
    void action(Action);
    void pointer(UINT message, PointF p, int wheel);
    Part hit(int index, PointF p);
};

void KeyOverlay::Editor::close() {
    release();
    edit = ctrl = false;
    top = true;
    wait(-1);
    history.clear();
    list.clear();
    chosen = -1;
    notice.clear();
}

void KeyOverlay::Editor::save(bool only_hints) {
    notice.clear();
    try {
        auto record_path = folder / L"selection.json";
        fs::create_directories(folder);
        auto record = selection(record_path);
        if (only_hints) {
            record["hints"] = !hints;
            if (!record.contains("name")) record["name"] = "";
            PendingFile(record_path, json::serialize(record)).commit();
            hints = !hints;
        } else {
            if (waiting >= 0) throw L"请先按键，或按 Esc 取消绑定";
            std::shared_ptr<KeyMap> next;
            std::optional<PendingFile> scheme;
            if (!list.empty()) {
                const auto name = scheme_name(map.get(), folder);
                KeyMap draft;
                draft.bindings = list;
                const auto data = draft.serialize();
                if (data.size() > 65536) throw L"方案超过 64 KiB，请减少键位";
                try {
                    next = KeyMap::parse(data); // including the rounding of the coordinates
                } catch (...) { throw L"键位组合无效，请检查重复键和滑动距离"; }
                next->source = folder / (L"map-" + name + L".json");
                scheme.emplace(next->source, data);
                const auto bytes = fs::path(name).u8string();
                record["name"] = std::string(bytes.begin(), bytes.end());
            } else record["name"] = "";
            if (!record.contains("hints")) record["hints"] = hints;
            PendingFile selection_file(record_path, json::serialize(record));
            if (scheme) scheme->commit();
            selection_file.commit();
            map = std::move(next);
            close();
        }
    } catch (const wchar_t* why) {
        tell(why, edit);
    } catch (const fs::filesystem_error&) {
        tell(L"无法访问方案文件夹，请检查权限", edit);
    } catch (...) {
        tell(L"无法读写 selection.json，请检查文件", edit);
    }
}

void KeyOverlay::Editor::press(unsigned key) {
    if (waiting < 0 || !selected()) return;
    if (KeyMap::name(key).empty()) return tell(L"此键暂不支持，请换一个键");
    if (key >= KeyMap::wheel_up && selected()->kind != KeyMap::Tap) return tell(L"滚轮只能用于点按");
    if (selected()->kind == KeyMap::Stick) {
        auto& keys = selected()->directions;
        if (std::find(keys.begin(), keys.begin() + waiting, key) != keys.begin() + waiting)
            return tell(L"四个方向需要不同的键");
        keys[waiting] = key;
        if (waiting < 3) return wait(waiting + 1);
    } else selected()->key = key;

    // A stick cannot be saved with three directions. Move the whole
    // conflicting gesture out of the draft and make this one undo step.
    bool conflict = false;
    for (int i = int(list.size()) - 1; i >= 0; --i) {
        if (i == chosen) continue;
        auto& b = *selected();
        if (b.kind == KeyMap::Stick ? std::any_of(b.directions.begin(), b.directions.end(),
                [&](unsigned k) { return uses(list[i], k); }) : uses(list[i], b.key)) {
            list.erase(list.begin() + i);
            if (i < chosen) --chosen;
            conflict = true;
        }
    }
    remember(std::move(*before_bind));
    wait(-1);
    notice.clear();
    if (conflict) tell(L"已移除占用该键的手势，可撤销");
}

void KeyOverlay::Editor::add(Action a, Point at) {
    if (a == Look) {
        for (int i = 0; i < int(list.size()); ++i) if (list[i].kind == KeyMap::Look) {
            chosen = i;
            return tell(L"已有视角，拖动圆牌调整位置");
        }
    }
    Binding b;
    b.start = at;
    auto free = [&](unsigned k) {
        return std::none_of(list.begin(), list.end(), [k](const Binding& other) { return uses(other, k); });
    };
    if (a == Stick) {
        b.kind = KeyMap::Stick;
        b.start = {.22, .74};
        b.radius = .145;
        b.directions = {'W', 'A', 'S', 'D'};
        if (!std::all_of(b.directions.begin(), b.directions.end(), free)) b.directions = {};
    } else if (a == Look) {
        b.kind = KeyMap::Look;
        b.start = {.52, .17};
        b.end = {.95, .83};
        b.toggle = true;
        if (free(VK_RBUTTON)) b.key = VK_RBUTTON;
    } else if (a == Swipe) {
        b.kind = KeyMap::Swipe;
        b.start = {.4, .58};
        b.end = {.6, .36};
    } else if (a == Drag) b.kind = KeyMap::Drag;
    before_bind = Snapshot{list, chosen};
    chosen = int(list.size());
    list.push_back(b);
    if (!b.key && !b.directions[0]) wait(0);
    else {
        remember(std::move(*before_bind));
        wait(-1);
    }
}

void KeyOverlay::Editor::action(Action a) {
    notice.clear();
    if (a == Done) return save(false);
    if (a == Undo) {
        if (waiting >= 0) return cancel_wait();
        if (history.empty()) return tell(L"没有可撤销的操作");
        restore(std::move(history.back()));
        history.pop_back();
    } else if (a == Clear) {
        cancel_wait();
        if (!list.empty()) remember();
        list.clear();
        chosen = -1;
    } else if (a <= Drag) {
        cancel_wait();
        add(a, {.5, .5});
    } else if (auto* b = selected()) {
        if (waiting < 0) remember();
        if (a == Toggle) b->toggle = !b->toggle;
        else b->sensitivity = std::clamp(std::round(b->sensitivity * 10 + (a == More ? 1 : -1)) / 10, .01, 20.);
    }
}

KeyOverlay::Editor::Part KeyOverlay::Editor::hit(int i, PointF p) {
    auto& b = list[i];
    const auto c = anchor(b);
    if ((b.kind == KeyMap::Stick || b.kind == KeyMap::Look) && distance(grip(b), p) <= 14 * scale)
        return b.kind == KeyMap::Stick ? Resize : Corner;
    if (b.kind == KeyMap::Swipe) {
        if (distance(pixel(b.end), p) <= 15 * scale) return End;
        if (distance(pixel(b.start), p) <= 23 * scale) return Start;
        if (distance(pixel(mid(b)), p) <= 23 * scale) return Body;
    }
    if (b.kind == KeyMap::Stick && distance(c, p) <= radius(b) + 18 * scale) return Body;
    return distance(c, p) <= 24 * scale ? Body : None;
}

void KeyOverlay::Editor::pointer(UINT msg, PointF p, int wheel) {
    if (!ready || (msg == WM_MOUSEMOVE && part == None)) return;
    if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MOUSEWHEEL) {
        if (bar.Contains(p)) {
            if (msg == WM_LBUTTONDOWN) for (auto& tool : tools) if (tool.box.Contains(p)) {
                action(tool.action);
                break;
            }
            return;
        }
        if (msg == WM_MOUSEWHEEL) {
            if (waiting >= 0 && selected()->kind == KeyMap::Tap)
                return press(wheel > 0 ? KeyMap::wheel_up : KeyMap::wheel_down);
            if (auto* b = selected(); b && (b->kind == KeyMap::Stick || b->kind == KeyMap::Look)) {
                if (waiting < 0) remember();
                const double factor = wheel > 0 ? 1.1 : 1 / 1.1;
                if (b->kind == KeyMap::Stick) b->radius = std::clamp(b->radius * factor, .001, .5);
                else {
                    const auto c = mid(*b);
                    const double x = std::clamp((b->end.x - c.x) * factor, .005, std::max(.005, std::min(c.x, 1 - c.x)));
                    const double y = std::clamp((b->end.y - c.y) * factor, .005, std::max(.005, std::min(c.y, 1 - c.y)));
                    b->start = {unit(c.x - x), unit(c.y - y)};
                    b->end = {unit(c.x + x), unit(c.y + y)};
                }
            }
            return;
        }
        if (p.X < 0 || p.Y < 0 || p.X >= width || p.Y >= height) return;
        notice.clear();
        int found = -1;
        Part what = None;
        for (int i = int(list.size()) - 1; i >= 0; --i) {
            if ((what = hit(i, p)) != None) { found = i; break; }
        }
        if (msg == WM_RBUTTONDOWN) {
            if (waiting >= 0) return press(VK_RBUTTON);
            if (found >= 0) chosen = found;
            return press_delete();
        }
        if (waiting >= 0 && found != chosen) {
            cancel_wait();
            return pointer(msg, p, wheel);
        }
        if (found < 0) return add(Tap, normalized(p));
        chosen = found;
        part = what;
        down = p;
        moved = false;
        original = *selected();
        if (!hidden) SetCapture(picture);
        return;
    }
    if (part == None || !selected()) return;
    if (!moved && distance(down, p) > 3 * scale) {
        moved = true;
        if (waiting < 0) remember();
    }
    auto& b = *selected();
    if (moved) {
        double dx = (p.X - down.X) / width, dy = (p.Y - down.Y) / height;
        const auto a = original.start, z = original.end;
        if (part == Resize) b.radius = std::clamp(double(distance(p, anchor(b))) / std::min(width, height), .001, .5);
        else if (part == Corner) b.end = {std::max(std::min(1., a.x + .01), normalized(p).x),
                                           std::max(std::min(1., a.y + .01), normalized(p).y)};
        else if (part == Start) b.start = normalized(p);
        else if (part == End) b.end = normalized(p);
        else {
            if (b.kind == KeyMap::Swipe || b.kind == KeyMap::Look) {
                dx = std::clamp(dx, -std::min(a.x, z.x), 1 - std::max(a.x, z.x));
                dy = std::clamp(dy, -std::min(a.y, z.y), 1 - std::max(a.y, z.y));
                b.end = {unit(z.x + dx), unit(z.y + dy)};
            }
            b.start = {unit(a.x + dx), unit(a.y + dy)};
        }
    }
    if (msg == WM_LBUTTONUP) {
        if (!moved && waiting >= 0 && (part == Body || part == Start)) press(VK_LBUTTON);
        else if (!moved && waiting < 0 && (part == Body || part == Start)) {
            before_bind = Snapshot{list, chosen};
            wait(0);
        }
        release();
    }
}

LRESULT CALLBACK KeyOverlay::Editor::proc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<Editor*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    } else if (msg == WM_NCDESTROY && self) self->popup = nullptr;
    else if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    else if (msg == WM_PRINTCLIENT && self && self->dib) {
        return BitBlt(reinterpret_cast<HDC>(wp), 0, 0, self->width, self->height, self->dc, 0, 0, SRCCOPY);
    }
    return DefWindowProcW(window, msg, wp, lp);
}

bool KeyOverlay::Editor::create() {
    if (popup) return true;
    if (!token) {
        Gdiplus::GdiplusStartupInput options;
        if (Gdiplus::GdiplusStartup(&token, &options, nullptr) != Gdiplus::Ok) return false;
    }
    WNDCLASSW cls{};
    cls.lpfnWndProc = proc;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"IPAWorkbench.KeyOverlay";
    RegisterClassW(&cls);
    if (!dc) dc = CreateCompatibleDC(nullptr);
    if (!dc) return false;
    popup = CreateWindowExW(WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT,
        cls.lpszClassName, nullptr, WS_POPUP, 0, 0, 0, 0, GetParent(picture), nullptr, cls.hInstance, this);
    return popup != nullptr;
}

void KeyOverlay::Editor::refresh(bool dirty) {
    RECT r{};
    const HWND frame = GetParent(picture);
    if (!ready || (!edit && (!map || !hints) && tip < 0 && notice.empty()) ||
        !GetClientRect(picture, &r) || r.right < 1 || r.bottom < 1 || IsIconic(frame) ||
        (!hidden && !IsWindowVisible(frame))) {
        if (popup) {
            if (!hidden) ShowWindow(popup, SW_HIDE);
            RemovePropW(popup, L"IPAWorkbench.Drawn");
        }
        return;
    }
    if (!create()) return;
    POINT origin{};
    ClientToScreen(picture, &origin);
    const UINT next = GetDpiForWindow(frame);
    if (!dib || width != r.right || height != r.bottom) {
        clear_bitmap();
        width = r.right;
        height = r.bottom;
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), width, -height, 1, 32, BI_RGB};
        void* bits = nullptr;
        dib = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!dib) return;
        previous = SelectObject(dc, dib);
        pixels = static_cast<BYTE*>(bits);
        dirty = true;
    }
    dirty |= next != dpi || !GetPropW(popup, L"IPAWorkbench.Drawn");
    dpi = next;
    if (dirty) {
        paint();
        SIZE size{width, height};
        POINT source{};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        if (!UpdateLayeredWindow(popup, nullptr, &origin, &size, dc, &source, 0, &blend, ULW_ALPHA)) return;
        SetPropW(popup, L"IPAWorkbench.Drawn", HANDLE(1));
    } else {
        SetWindowPos(popup, nullptr, origin.x, origin.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (!hidden && !IsWindowVisible(popup)) ShowWindow(popup, SW_SHOWNOACTIVATE);
}

namespace {
// All text is rasterized at its final size, with grayscale antialiasing
// on the same premultiplied bitmap as the translucent shapes.
struct Canvas {
    Gdiplus::Bitmap image;
    Gdiplus::Graphics g;
    Gdiplus::FontFamily face{L"Microsoft YaHei UI"};
    Gdiplus::StringFormat format;
    float w, h, s;
    Canvas(BYTE* bits, int width, int height, float scale, bool edit)
        : image(width, height, 4 * width, PixelFormat32bppPARGB, bits), g(&image),
          w(float(width)), h(float(height)), s(scale) {
        g.Clear(Color(edit ? 90 : 0, 0, 0, 0));
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        format.SetAlignment(Gdiplus::StringAlignmentCenter);
        format.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    }
    void text(const std::wstring& t, RectF r, float size, Color c, bool bold = true) {
        Gdiplus::SolidBrush brush(c);
        Gdiplus::Font font(&face, std::max(1.f, std::round(size * s)),
                            bold ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        g.DrawString(t.c_str(), -1, &font, r, &format, &brush);
    }
    void pill(RectF r, float radius, Color fill, Color stroke = Color(0), float weight = 1) {
        const float d = std::min({2 * radius, r.Width, r.Height});
        Gdiplus::GraphicsPath path;
        path.AddArc(r.X, r.Y, d, d, 180.f, 90.f);
        path.AddArc(r.GetRight() - d, r.Y, d, d, 270.f, 90.f);
        path.AddArc(r.GetRight() - d, r.GetBottom() - d, d, d, 0.f, 90.f);
        path.AddArc(r.X, r.GetBottom() - d, d, d, 90.f, 90.f);
        path.CloseFigure();
        Gdiplus::SolidBrush brush(fill);
        g.FillPath(&brush, &path);
        if (stroke.GetA()) {
            Gdiplus::Pen pen(stroke, weight * s);
            g.DrawPath(&pen, &path);
        }
    }
    void line(PointF a, PointF b, Color color, float width = 2) {
        Gdiplus::Pen pen(color, width * s);
        g.DrawLine(&pen, a, b);
    }
    RectF box(PointF p, float width, float height) const {
        width = std::min(width * s, w - 4 * s);
        height = std::min(height * s, h - 4 * s);
        return {std::clamp(p.X - width / 2, 2 * s, w - width - 2 * s),
                std::clamp(p.Y - height / 2, 2 * s, h - height - 2 * s), width, height};
    }
};
} // namespace

void KeyOverlay::Editor::paint() {
    const float w = float(width), h = float(height);
    const float base = dpi / 96.f;
    scale = std::min({w / 350, h / 190, std::clamp(std::min(w, h) / 480, base, base * 1.65f)});
    const float s = scale;
    Canvas c(pixels, width, height, s, edit);
    const Color white(255, 255, 255), ink(14, 25, 43), mint(89, 239, 201);
    const Color body(edit ? 238 : 106, 15, 25, 44), fg(edit ? 255 : 128, 255, 255, 255);
    const Color rim(edit ? 196 : 85, 231, 243, 255);
    const auto* current = selected();
    const bool dragging = part != None && moved;
    const bool gain = current && (current->kind == KeyMap::Look || current->kind == KeyMap::Drag);
    const float ui = std::min(s, base * 1.35f);
    const float cell = std::min(62.f, (w / ui - 26) / 8);
    const float bh = (gain ? 90 : 50) * ui;
    const float left = (w - (cell * 8 + 10) * ui) / 2;
    // Compare actual label and handle bounds on both sides of the picture.
    // The user's current selection takes priority over all other gestures.
    int above = 0, below = 0;
    auto avoid = [&](RectF r, bool active) {
        if (!edit || r.GetRight() < left || r.X > w - left) return;
        const float margin = bh + 15 * ui + (waiting >= 0 || !notice.empty() ? 44 * s : 0);
        if (r.Y < margin) above += active ? 1000 : 1;
        if (r.GetBottom() > h - margin) below += active ? 1000 : 1;
    };
    auto badge = [&](PointF p, unsigned key, bool selected, bool pending, bool compact = false) {
        const auto t = pending ? L"?" : label(key);
        const float d = compact ? (edit ? 32.f : 26.f) : (edit ? 42.f : 32.f);
        const float size = t.size() > 4 ? 11.f : t.size() > 2 || compact ? 12.f : key >= '0' && key <= 'Z' ? 16.f : 13.f;
        const auto box = c.box(p, std::max(d, float(t.size()) * size * .79f + 12), d);
        avoid(box, selected);
        const bool lit = pending && bright;
        c.pill(box, d * s / 2, lit ? mint : body, selected ? mint : rim, selected ? 2.f : 1.f);
        c.text(t, box, size, lit ? ink : fg);
    };
    auto grip_dot = [&](PointF p, bool active) {
        const auto r = c.box(p, 15, 15);
        avoid(r, active);
        c.pill(r, 8 * s, mint, ink, 2);
    };
    auto draw = [&](const Binding& b, bool active) {
        auto p = anchor(b);
        const bool pending = active && waiting >= 0;
        auto z = pixel(b.end);
        const auto edge = active ? mint : rim;
        if (b.kind == KeyMap::Look) {
            if (!edit) {
                const auto r = c.box({w - 82 * s, 20 * s}, 148, 26);
                c.pill(r, 13 * s, body);
                c.text(label(b.key) + (b.toggle ? L"  切换视角" : L"  按住转视角"), r, 12, fg);
                return;
            }
            const auto a = pixel(b.start);
            c.pill({a.X, a.Y, z.X - a.X, z.Y - a.Y}, 13 * s, Color(24, 84, 231, 202), edge, 1.5f);
            grip_dot(z, active);
            badge(p, b.key, active, pending);
            const auto r = c.box({p.X, p.Y + (p.Y > h - 52 * s ? -37 : 37) * s}, 78, 21);
            avoid(r, active);
            c.pill(r, 10 * s, body);
            c.text(b.toggle ? L"切换视角" : L"按住视角", r, 12, mint);
        } else if (b.kind == KeyMap::Stick) {
            const float r = radius(b);
            Gdiplus::Pen pen(edge, s * 1.5f);
            if (r >= 32 * s) {
                const float gap = (edit ? 17.f : 14.f) * s / r * 57.296f;
                for (int i = 0; i < 4; ++i)
                    c.g.DrawArc(&pen, p.X - r, p.Y - r, 2 * r, 2 * r, 90.f * i + gap, 90.f - 2 * gap);
            } else c.g.DrawEllipse(&pen, p.X - r, p.Y - r, 2 * r, 2 * r);
            c.pill(c.box(p, 9, 9), 5 * s, edge);
            const float a = std::max(r, 32 * s);
            PointF positions[] = {{p.X, p.Y - a}, {p.X - a, p.Y}, {p.X, p.Y + a}, {p.X + a, p.Y}};
            for (int i = 0; i < 4; ++i) badge(positions[i], b.directions[i], active, pending && waiting == i, true);
            if (edit) grip_dot(grip(b), active);
        } else {
            if (b.kind == KeyMap::Swipe) {
                const float len = std::max(.01f, distance(p, z));
                const float x = (z.X - p.X) / len, y = (z.Y - p.Y) / len;
                const PointF head{z.X - x * s * (edit ? 10 : 0), z.Y - y * s * (edit ? 10 : 0)};
                const float inset = std::min(len, (edit ? 8 : 17) * s);
                c.line({p.X + x * inset, p.Y + y * inset}, head, edge);
                for (int side : {-1, 1})
                    c.line(head, {head.X - (x * 11 + side * y * 6) * s, head.Y - (y * 11 - side * x * 6) * s}, edge);
                if (edit) {
                    grip_dot(p, active);
                    grip_dot(z, active);
                    p = pixel(mid(b));
                }
            }
            badge(p, b.key, active, pending);
            if (b.kind == KeyMap::Drag && edit) {
                const auto r = c.box({p.X, p.Y + (p.Y > h - 52 * s ? -36 : 36) * s}, 48, 21);
                avoid(r, active);
                c.pill(r, 10 * s, body);
                c.text(L"拖放", r, 12, mint);
            }
        }
    };
    if (edit || (hints && map)) {
        const auto& items = edit ? list : map->bindings;
        for (bool look : {true, false})
            for (int i = 0; i < int(items.size()); ++i)
                if ((items[i].kind == KeyMap::Look) == look) draw(items[i], edit && i == chosen);
    }
    if (edit) {
        if (list.empty() && !map) {
            const auto r = c.box({w / 2, h / 2}, 318, 48);
            c.pill(r, 24 * s, body, rim);
            c.text(L"点一下画面上的按钮位置，再按一个键", r, 15, white);
        }
        tools.clear();
        bar = {};
    }
    // Games keep their buttons at the bottom, so the controls start at the
    // top. They change sides only for a gesture that is in the way, and
    // leave the whole picture free while one is being dragged.
    if (edit && !dragging) {
        const auto* b = current;
        if (top ? above > below : below > above) top = !top;
        bar = {left, top ? 10 * ui : h - bh - 10 * ui, w - 2 * left, bh};
        c.pill(bar, 16 * ui, Color(249, 17, 26, 44), Color(100, 143, 172, 205));
        auto tool = [&](Action action, const wchar_t* title, RectF box, bool active = false) {
            tools.push_back({action, box});
            if (action == Done || active || action >= Less)
                c.pill(box, 10 * ui, action == Done ? mint : active ? Color(30, 74, 79) : Color(44, 58, 81));
            c.text(title, box, 13 * ui / s, action == Done ? ink : active ? mint : action == Clear ? Color(255, 156, 149) :
                   action == Undo && history.empty() && waiting < 0 ? Color(127, 142, 161) : white);
        };
        const wchar_t* names[] = {L"点按", L"摇杆", L"滑动", L"视角", L"拖放", L"撤销", L"清空", L"完成"};
        const KeyMap::Kind kinds[] = {KeyMap::Tap, KeyMap::Stick, KeyMap::Swipe, KeyMap::Look, KeyMap::Drag};
        for (int i = 0; i < 8; ++i)
            tool(Action(i), names[i], {left + (6 + cell * i) * ui, bar.Y + 6 * ui, (cell - 2) * ui, 38 * ui},
                 b && i < 5 && b->kind == kinds[i]);
        if (gain) {
            const float x = w / 2 - (b->kind == KeyMap::Look ? 139 : 90) * ui, y = bar.Y + 50 * ui;
            wchar_t gain_text[48];
            swprintf_s(gain_text, L"灵敏度  %.2f", b->sensitivity);
            tool(Less, L"−", {x, y, 35 * ui, 32 * ui});
            c.text(gain_text, {x + 35 * ui, y, 110 * ui, 32 * ui}, 13 * ui / s, white);
            tool(More, L"+", {x + 145 * ui, y, 35 * ui, 32 * ui});
            if (b->kind == KeyMap::Look)
                tool(Toggle, b->toggle ? L"切换" : L"按住", {x + 202 * ui, y, 76 * ui, 32 * ui});
        }
    }
    if (!notice.empty() || waiting >= 0) {
        const wchar_t* directions[] = {L"上", L"左", L"下", L"右"};
        const auto t = !notice.empty() ? notice : selected()->kind == KeyMap::Stick ?
            std::wstring(L"请按摇杆「") + directions[waiting] + L"」的键" : std::wstring(L"请按一个键  ·  Esc 取消");
        const auto r = c.box({w / 2, !edit || dragging ? 32 * s : top ? bar.GetBottom() + 25 * s : bar.Y - 25 * s},
                              std::min(336.f, float(t.size()) * 14 + 32), 34);
        c.pill(r, 17 * s, ink);
        c.text(t, r, t.size() > 21 ? 12.f : 13.f, !notice.empty() && error ? Color(255, 160, 146) : mint);
    }
    if (tip >= 0) {
        const auto r = c.box({float(tip), 23 * s}, 100, 31);
        c.pill(r, 9 * s, ink, rim);
        c.text(L"键位 (F2)", r, 13, white);
    }
}

void KeyOverlay::Editor::press_delete() {
    if (!selected()) return;
    release();
    if (waiting >= 0) {
        if (before_bind->list.size() < list.size()) return cancel_wait();
        cancel_wait();
    }
    remember();
    list.erase(list.begin() + chosen);
    chosen = -1;
    notice.clear();
}

KeyOverlay::KeyOverlay(HWND picture, bool hidden, fs::path folder, std::shared_ptr<const KeyMap> map)
    : editor(std::make_unique<Editor>(picture, hidden, std::move(folder), std::move(map))) {}
KeyOverlay::~KeyOverlay() = default;
bool KeyOverlay::editing() const { return editor->edit; }
std::shared_ptr<const KeyMap> KeyOverlay::current() const { return editor->map; }

void KeyOverlay::layout(bool ready) {
    auto& e = *editor;
    e.ready = ready;
    if (!ready && e.edit) e.release();
    e.refresh(false);
}

void KeyOverlay::tooltip(bool show, int x) {
    auto& e = *editor;
    const int next = show ? x : -1;
    if (e.tip != next) {
        e.tip = next;
        e.refresh();
    }
}

void KeyOverlay::toggle() {
    auto& e = *editor;
    if (!e.ready) return;
    e.tip = -1;
    if (e.edit) e.save(false);
    else {
        e.edit = true;
        e.notice.clear();
        if (e.map) e.list = e.map->bindings;
        else e.read_hints();
    }
    e.refresh();
    if (e.edit && !e.dib) e.close();
}

void KeyOverlay::pad(unsigned key) {
    if (editor->waiting >= 0) {
        editor->press(key);
        editor->refresh();
    }
}

bool KeyOverlay::message(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    auto& e = *editor;
    if (msg == WM_TIMER && window == e.picture) {
        if (wp == blink_timer && e.waiting >= 0) e.bright = !e.bright;
        else if (wp == notice_timer) {
            KillTimer(window, wp);
            if (e.error) return true;
            e.notice.clear();
        } else return false;
        e.refresh();
        return true;
    }
    if (msg == WM_APP + 0x331 && e.hidden && window == e.picture) {
        // Tests only. An HDC cannot be shared with a different process.
        if (auto path = _wgetenv(L"IPA_TEST_KEY_BITMAP"); path && e.dib && GetPropW(e.popup, L"IPAWorkbench.Drawn")) {
            std::ofstream out(fs::path(path), std::ios::binary);
            out.write(reinterpret_cast<const char*>(e.pixels), size_t(e.width) * e.height * 4);
        }
        return true;
    }
    if (msg == WM_KILLFOCUS || msg == WM_CANCELMODE || msg == WM_CAPTURECHANGED || (msg == WM_ACTIVATEAPP && !wp)) {
        if (e.edit && msg != WM_CAPTURECHANGED) e.release();
        e.part = Editor::None;
        e.ctrl = false;
        return false;
    }
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP) {
        const unsigned key = keyboard_key(wp, lp);
        const bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
        if (!e.edit && key != VK_F1 && key != VK_F2) return false;
        if (down && (HIWORD(lp) & KF_REPEAT)) return true;
        if (key == VK_CONTROL) {
            if (down) {
                e.ctrl = true;
                e.ctrl_used = false;
                return true;
            }
            if (!std::exchange(e.ctrl, false) || e.ctrl_used) return true;
        } else if (!down) return true;
        if (key == VK_F2) toggle();
        else if (key == VK_F1) {
            if (!e.map && !e.edit) e.read_hints();
            e.save(true);
        } else if (key == VK_ESCAPE) {
            e.release();
            if (e.waiting >= 0) e.cancel_wait();
            else e.close();
        } else if (key == VK_DELETE) e.press_delete();
        else if (key == 'Z' && e.ctrl) {
            e.ctrl_used = true;
            e.release();
            e.action(Editor::Undo);
        } else e.press(key);
        if (key != VK_F2) e.refresh();
        return true;
    }
    if (!e.edit) return false;
    if (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) {
        POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) ScreenToClient(e.picture, &p);
        else if (window != e.picture) MapWindowPoints(window, e.picture, &p, 1);
        if (msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN) e.press(mouse_key(msg, wp));
        else if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_RBUTTONDOWN ||
                 msg == WM_MOUSEWHEEL || (msg == WM_MOUSEMOVE && e.part != Editor::None)) {
            e.pointer(msg, {float(p.x), float(p.y)}, GET_WHEEL_DELTA_WPARAM(wp));
        } else return true;
        e.refresh();
        return true;
    }
    return (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) || msg == WM_IME_STARTCOMPOSITION ||
           msg == WM_IME_COMPOSITION || msg == WM_IME_CHAR || msg == WM_CONTEXTMENU;
}
} // namespace ipa
