#include "window_input.h"
#include "guest_process.h"
#include "key_usage.h"
#include "layout.h"
#include <imm.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>
#pragma comment(lib, "imm32.lib")

namespace ipa {
// --- Kernel: from the thread of the window to the main run loop of the App ------------------------------------
bool Kernel::subscribe_text(uint32_t name) {
    std::lock_guard lock(mutex_);
    auto* e = entry(name);
    if (!e || !e->receive || !e->port || e->port->receiver != this) return false;
    text_port_ = e->port;
    text_events_.clear();
    return true;
}

void Kernel::post_text(uint32_t kind, uint32_t usage, uint32_t flags, std::u16string text) {
    std::lock_guard lock(mutex_);
    auto port = text_port_.lock();
    if (!port || !port->active || port->receiver != this || process_.exiting) return;
    const bool wake = text_events_.empty();
    TextEvent event;
    event.head = {kind, usage, flags, uint32_t(text.size()), Cpu::counter_ticks()};
    event.text = std::move(text);
    text_events_.push_back(std::move(event));
    if (wake) wake_input_port(*port, "keyboard");
}

size_t Kernel::next_text(size_t room, TextEvent& event) {
    std::lock_guard lock(mutex_);
    if (text_events_.empty()) return 0;
    const size_t size = sizeof(IPATextEvent) + text_events_.front().text.size() * sizeof(char16_t);
    if (size <= room) {
        event = std::move(text_events_.front());
        text_events_.pop_front();
    }
    return size;
}

void Kernel::set_text_focus(const TextFocus& focus) {
    {
        std::lock_guard lock(mutex_);
        text_focus_ = focus;
    }
    if (void* window = text_window.load()) PostMessageW(static_cast<HWND>(window), text_focus_message, 0, 0);
}

Kernel::TextFocus Kernel::text_focus() {
    std::lock_guard lock(mutex_);
    return text_focus_;
}

void Kernel::set_copied(std::u16string text, CopiedPicture picture) {
    {
        std::lock_guard lock(mutex_);
        copied_text_ = std::move(text);
        copied_picture_ = std::move(picture);
    }
    if (void* window = text_window.load()) PostMessageW(static_cast<HWND>(window), text_copied_message, 0, 0);
}

std::pair<std::u16string, Kernel::CopiedPicture> Kernel::copied() {
    std::lock_guard lock(mutex_);
    return {std::exchange(copied_text_, {}), std::exchange(copied_picture_, {})};
}

// --- The window -----------------------------------------------------------------------------------------------
namespace {
// Another program can have the clipboard open for a moment, as clipboard managers do after each change.
bool open_clipboard(HWND window) {
    for (int tries = 0; !OpenClipboard(window); ++tries) {
        if (tries == 20) return false;
        Sleep(10);
    }
    return true;
}

std::wstring read_clipboard(HWND window) {
    std::wstring text;
    if (!open_clipboard(window)) return text;
    if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* units = static_cast<const wchar_t*>(GlobalLock(data))) {
            text.assign(units, wcsnlen(units, GlobalSize(data) / sizeof(wchar_t)));
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    // Windows ends a line with two characters.
    std::erase(text, L'\r');
    return text;
}

std::vector<uint8_t> clipboard_bytes(UINT format) {
    std::vector<uint8_t> bytes;
    if (HANDLE data = GetClipboardData(format)) {
        if (const auto* from = static_cast<const uint8_t*>(GlobalLock(data))) {
            bytes.assign(from, from + GlobalSize(data));
            GlobalUnlock(data);
        }
    }
    return bytes;
}

UINT png_format() {
    static const UINT format = RegisterClipboardFormatW(L"PNG");
    return format;
}

// A picture as Windows keeps it on the clipboard: a header, the rows with the lowest one first.
std::vector<uint8_t> packed_dib(const Kernel::CopiedPicture& picture) {
    BITMAPINFOHEADER head{sizeof head, LONG(picture.width), LONG(picture.height), 1, 32, BI_RGB, DWORD(picture.pixels.size()), 0, 0, 0, 0};
    std::vector<uint8_t> dib(sizeof head + picture.pixels.size());
    std::memcpy(dib.data(), &head, sizeof head);
    const size_t row = size_t(picture.width) * 4;
    for (size_t y = 0; y < picture.height; ++y)
        std::memcpy(dib.data() + sizeof head + (picture.height - 1 - y) * row, picture.pixels.data() + y * row, row);
    return dib;
}

}
// The rows of any CF_DIB, the top one first, 32 bits for a pixel. GDI knows all its formats.
bool unpack_dib(const std::vector<uint8_t>& dib, Kernel::CopiedPicture& picture) {
    BITMAPINFOHEADER head;
    if (dib.size() < sizeof head) return false;
    std::memcpy(&head, dib.data(), sizeof head);
    if (head.biSize < sizeof head || head.biWidth <= 0 || !head.biHeight || head.biHeight == LONG_MIN) return false;
    const LONG width = head.biWidth, height = std::abs(head.biHeight);
    if (uint64_t(width) * uint64_t(height) > 1u << 26) return false;
    // wingdi.h: the masks follow the oldest header only, then the colors.
    uint64_t bits = head.biSize;
    if (head.biSize == sizeof head && head.biCompression == BI_BITFIELDS) bits += 3 * sizeof(DWORD);
    if (head.biClrUsed) bits += uint64_t(head.biClrUsed) * sizeof(RGBQUAD);
    else if (head.biBitCount && head.biBitCount <= 8) bits += (uint64_t(1) << head.biBitCount) * sizeof(RGBQUAD);
    const bool plain = head.biCompression == BI_RGB || head.biCompression == BI_BITFIELDS;
    const uint64_t stored = plain ? ((uint64_t(width) * head.biBitCount + 31) / 32 * 4) * uint64_t(height) : head.biSizeImage;
    if (bits > dib.size() || !stored || stored > dib.size() - bits) return false;
    BITMAPINFO to{};
    to.bmiHeader = {sizeof(BITMAPINFOHEADER), width, -height, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
    void* rows = nullptr;
    HDC context = CreateCompatibleDC(nullptr);
    HBITMAP section = context ? CreateDIBSection(context, &to, DIB_RGB_COLORS, &rows, nullptr, 0) : nullptr;
    bool drawn = false;
    if (section) {
        const HGDIOBJ before = SelectObject(context, section);
        drawn = StretchDIBits(context, 0, 0, width, height, 0, 0, width, height, dib.data() + bits,
                              reinterpret_cast<const BITMAPINFO*>(dib.data()), DIB_RGB_COLORS, SRCCOPY) > 0;
        GdiFlush();
        if (drawn) {
            picture.width = uint32_t(width);
            picture.height = uint32_t(height);
            const auto* from = static_cast<const uint8_t*>(rows);
            picture.pixels.assign(from, from + size_t(width) * size_t(height) * 4);
        }
        SelectObject(context, before);
        DeleteObject(section);
    }
    if (context) DeleteDC(context);
    return drawn;
}

namespace {
HGLOBAL global_copy(const std::vector<uint8_t>& bytes) {
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
    if (!data) return nullptr;
    if (void* to = GlobalLock(data)) {
        std::memcpy(to, bytes.data(), bytes.size());
        GlobalUnlock(data);
        return data;
    }
    GlobalFree(data);
    return nullptr;
}

void write_clipboard(HWND window, const Kernel::CopiedPicture& picture) {
    if (!open_clipboard(window)) return;
    EmptyClipboard();
    // The file keeps what is transparent; programs take the first format that they know.
    if (!picture.png.empty())
        if (HGLOBAL data = global_copy(picture.png); data && !SetClipboardData(png_format(), data)) GlobalFree(data);
    if (HGLOBAL data = global_copy(packed_dib(picture)); data && !SetClipboardData(CF_DIB, data)) GlobalFree(data);
    CloseClipboard();
}

void write_clipboard(HWND window, const std::wstring& text) {
    std::wstring lines;
    for (const wchar_t unit : text) {
        if (unit == L'\n' && (lines.empty() || lines.back() != L'\r')) lines += L'\r';
        lines += unit;
    }
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, (lines.size() + 1) * sizeof(wchar_t));
    if (!data) return;
    if (void* units = GlobalLock(data)) {
        std::copy(lines.c_str(), lines.c_str() + lines.size() + 1, static_cast<wchar_t*>(units));
        GlobalUnlock(data);
        if (open_clipboard(window)) {
            EmptyClipboard();
            if (SetClipboardData(CF_UNICODETEXT, data)) data = nullptr; // it belongs to Windows now
            CloseClipboard();
        }
    }
    if (data) GlobalFree(data);
}

constexpr uint32_t command_usage = 0xe3, c_usage = 6, x_usage = 0x1b; // HID page 7
constexpr uint32_t paste_event = 0;                                    // of WindowInput::Event only
// An App may also fill its pasteboard in the background. Only what follows a key or a click of the user
// replaces the clipboard of the PC.
constexpr ULONGLONG copy_window_ms = 3000;
// What a key copied comes through pasted and filecoordinationd. The first time they have to start, which takes 1 to
// 2.4 s; later copies take 0.05 s. A Ctrl+V waits this long, and then finds what the clipboard had before.
constexpr UINT_PTR copy_timer = 0x495041;
constexpr UINT copy_wait_ms = 4000;
}

WindowInput::~WindowInput() {
    if (timer_) CloseHandle(timer_);
}

void WindowInput::start(Process& process, HWND window, HWND picture) {
    process.kernel.text_window = window;
    refresh_ = process.opts.display.refresh_hz;
    focus_changed(process, window, picture);
}

double WindowInput::milliseconds() const {
    return double(Cpu::counter_ticks()) / (double(layout::kTimebaseHz) / 1000);
}

double WindowInput::notch_points() const {
    // Three lines is what Windows starts with; "one screen at a time" is WHEEL_PAGESCROLL.
    UINT lines = 3;
    SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
    return lines == WHEEL_PAGESCROLL ? 4 * WheelScroll::notch_points : WheelScroll::notch_points * std::min(lines, 30u) / 3;
}

void WindowInput::wait_step(double milliseconds) {
    // The usual timers of Windows tick every 15.6 ms, too seldom for a display of 120 Hz.
    if (!timer_) timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due;
    due.QuadPart = -std::max<long long>(1, std::llround(milliseconds * 10000));
    if (timer_ && SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE))
        MsgWaitForMultipleObjectsEx(1, &timer_, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    else MsgWaitForMultipleObjectsEx(0, nullptr, DWORD(std::ceil(milliseconds)), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
}

// Control with Alt is AltGr, which types characters.
bool WindowInput::command() const { return keys_[command_usage] && GetKeyState(VK_MENU) >= 0; }

void WindowInput::send(Process& process, Event event) {
    const HWND window = static_cast<HWND>(process.kernel.text_window.load());
    if (!held_.empty() || (event.kind == paste_event && copying_)) {
        held_.push_back(std::move(event));
        return;
    }
    if (event.kind == paste_event) {
        paste(process, window);
        return;
    }
    // In a text field these two are keys only with Ctrl.
    if (event.kind == IPATextKey && event.flags && (event.usage == c_usage || event.usage == x_usage) && editing_ && !secure_)
        copying_ = SetTimer(window, copy_timer, copy_wait_ms, nullptr) != 0;
    process.kernel.post_text(event.kind, event.usage, event.flags, std::move(event.text));
}

void WindowInput::copy_done(Process& process) {
    KillTimer(static_cast<HWND>(process.kernel.text_window.load()), copy_timer);
    copying_ = false;
    for (Event& event : std::exchange(held_, {})) send(process, std::move(event)); // another Ctrl+C holds the rest again
}

void WindowInput::paste(Process& process, HWND window) {
    const std::wstring text = process.opts.hide_window ? private_clipboard_ : read_clipboard(window);
    if (!text.empty()) type(process, text);
    else if (!secure_ && paste_picture(process, window)) {
        const uint32_t v = key_usage('V', false);
        key(process, v, true);
        key(process, v, false); // the key itself may be up long since
    }
}

void WindowInput::key(Process& process, uint32_t usage, bool down) {
    keys_[usage] = down;
    send(process, {IPATextKey, usage, down ? uint32_t(IPAKeyDown) : 0, {}});
}

void WindowInput::release_keys(Process& process) {
    for (uint32_t usage = 0; usage < keys_.size(); ++usage)
        if (keys_[usage]) key(process, usage, false);
}

void WindowInput::type(Process& process, std::wstring_view units) {
    std::u16string text;
    for (const wchar_t unit : units) {
        if (IS_HIGH_SURROGATE(unit)) { half_.assign(1, unit); continue; }
        if (IS_LOW_SURROGATE(unit)) {
            if (half_.empty()) continue;
            text += char16_t(half_[0]);
        }
        half_.clear();
        text += char16_t(unit);
    }
    if (!text.empty()) send(process, {IPATextInsert, 0, 0, std::move(text)});
}

// Hands the picture on the clipboard to the pasteboard of the App. The key that pastes follows it.
bool WindowInput::paste_picture(Process& process, HWND window) {
    std::vector<uint8_t> png, dib;
    if (process.opts.hide_window) dib = private_picture_;
    else if (open_clipboard(window)) {
        if (IsClipboardFormatAvailable(png_format())) png = clipboard_bytes(png_format());
        else if (IsClipboardFormatAvailable(CF_DIB)) dib = clipboard_bytes(CF_DIB);
        CloseClipboard();
    }
    std::u16string units;
    if (!png.empty() && png.size() <= 1u << 28) {
        units.resize((png.size() + 1) / 2 + 1);
        std::memcpy(units.data(), png.data(), png.size());
        units.back() = png.size() % 2 ? 1 : 2;
        process.kernel.post_text(IPATextPicture, 0, 0, std::move(units));
        return true;
    }
    Kernel::CopiedPicture picture;
    if (dib.empty() || !unpack_dib(dib, picture)) return false;
    units.resize(picture.pixels.size() / 2);
    std::memcpy(units.data(), picture.pixels.data(), picture.pixels.size());
    process.kernel.post_text(IPATextPicture, picture.width, picture.height, std::move(units));
    return true;
}

bool WindowInput::editing(Process& process, HWND window, HWND picture) {
    // A posted key can be ahead of text_focus_message in the queue.
    if (editing_ != bool(process.kernel.text_focus().flags & IPATextFocusEditing))
        focus_changed(process, window, picture);
    return editing_;
}

void WindowInput::mapping(Process& process, HWND window, HWND picture, bool editing) {
    mapping_ = editing;
    release_keys(process);
    half_.clear();
    focus_changed(process, window, picture);
}

void WindowInput::focus_changed(Process& process, HWND window, HWND picture) {
    const auto focus = process.kernel.text_focus();
    const bool editing = focus.flags & IPATextFocusEditing, secure = focus.flags & IPATextFocusSecure;
    if (editing && mapped) mapped->cancel(false);
    if (editing != editing_) release_keys(process);
    editing_ = editing;
    secure_ = secure;
    // Without a text field the input method would keep the letters for itself, and with a password it would show them.
    ImmAssociateContextEx(window, nullptr, editing && !secure && !mapping_ ? IACE_DEFAULT : 0);
    if (editing && !secure && !mapping_) place_composition(process, window, picture);
}

// The input method shows what is being composed, and the candidates, at the caret of the text field.
void WindowInput::place_composition(Process& process, HWND window, HWND picture) {
    const auto caret = process.kernel.text_focus().caret;
    RECT area{};
    if (!GetClientRect(picture, &area) || !area.right || !area.bottom) return;
    POINT at{LONG(std::lround(std::clamp(caret.x, 0., 1.) * area.right)), LONG(std::lround(std::clamp(caret.y, 0., 1.) * area.bottom))};
    const LONG height = std::max<LONG>(LONG(std::lround(caret.height * area.bottom)), 1);
    MapWindowPoints(picture, window, &at, 1);
    if (HIMC context = ImmGetContext(window)) {
        COMPOSITIONFORM composition{CFS_POINT, at, {}};
        ImmSetCompositionWindow(context, &composition);
        CANDIDATEFORM candidates{0, CFS_EXCLUDE, at, {at.x, at.y, at.x + 1, at.y + height}};
        ImmSetCandidateWindow(context, &candidates);
        LOGFONTW font{};
        font.lfHeight = -height * 4 / 5;
        wcscpy_s(font.lfFaceName, L"Microsoft YaHei UI");
        ImmSetCompositionFontW(context, &font);
        ImmReleaseContext(window, context);
    }
}

bool WindowInput::keyboard(Process& process, HWND window, HWND picture, UINT message, WPARAM wparam, LPARAM lparam, LRESULT& result) {
    result = 0;
    switch (message) {
    case text_focus_message:
        focus_changed(process, window, picture);
        return true;
    case text_copied_message: {
        const auto [text, picture] = process.kernel.copied();
        if (text.empty() && picture.pixels.empty()) {
            if (copying_) copy_done(process); // nothing was selected
            return true;
        }
        if (!copying_ && GetTickCount64() - last_input_ > copy_window_ms) return true;
        const std::wstring units(text.begin(), text.end());
        if (process.opts.hide_window) {
            private_clipboard_ = units;
            private_picture_ = units.empty() ? packed_dib(picture) : std::vector<uint8_t>{};
        } else if (units.empty()) write_clipboard(window, picture);
        else write_clipboard(window, units);
        if (copying_) copy_done(process);
        return true;
    }
    case WM_TIMER:
        if (wparam != copy_timer) return false;
        copy_done(process); // it takes too long, or the App copied nothing
        return true;
    case WM_KILLFOCUS:
        release_keys(process);
        half_.clear();
        return false;
    case WM_PARENTNOTIFY:
        if (LOWORD(wparam) == WM_LBUTTONDOWN) last_input_ = GetTickCount64();
        return false;
    case WM_KEYDOWN:
    case WM_KEYUP: {
        if (wparam == VK_PROCESSKEY) return false; // the input method has it
        const uint32_t usage = key_usage(wparam, HIWORD(lparam) & KF_EXTENDED);
        if (!usage) return false;
        const bool down = message == WM_KEYDOWN, again = down && (HIWORD(lparam) & KF_REPEAT);
        last_input_ = GetTickCount64();
        if (!down) {
            if (keys_[usage]) key(process, usage, false);
            return true;
        }
        if (editing_ && command() && wparam == 'V') {
            if (!again) send(process, {paste_event, 0, 0, {}});
            return true;
        }
        if (editing_ && key_types_text(usage) && !command()) return true; // WM_CHAR follows
        if (again && !editing_) return true;
        // Held in a text field: once more, as long as Windows repeats it.
        if (keys_[usage]) key(process, usage, false);
        key(process, usage, true);
        return true;
    }
    case WM_CHAR:
        // The keys above have dealt with the control characters.
        if (editing_ && !command() && wparam >= 0x20 && wparam != 0x7f) {
            const wchar_t unit = wchar_t(wparam);
            type(process, {&unit, 1});
        }
        return true;
    case WM_IME_STARTCOMPOSITION:
        place_composition(process, window, picture);
        process.kernel.post_text(IPATextAskCaret, 0, 0); // the answer comes as text_focus_message
        return false;
    case WM_IME_COMPOSITION:
        if (!(lparam & GCS_RESULTSTR)) return false;
        last_input_ = GetTickCount64();
        if (HIMC context = ImmGetContext(window)) {
            std::wstring text(size_t(std::max<LONG>(ImmGetCompositionStringW(context, GCS_RESULTSTR, nullptr, 0), 0)) / sizeof(wchar_t), 0);
            ImmGetCompositionStringW(context, GCS_RESULTSTR, text.data(), DWORD(text.size() * sizeof(wchar_t)));
            ImmReleaseContext(window, context);
            type(process, text);
        }
        // Not the result: DefWindowProc would send it again as characters.
        if (const LPARAM rest = lparam & ~LPARAM(GCS_RESULTSTR | GCS_RESULTREADSTR | GCS_RESULTCLAUSE | GCS_RESULTREADCLAUSE))
            result = DefWindowProcW(window, message, wparam, rest);
        return true;
    default:
        return false;
    }
}
} // namespace ipa
