#include "alert.h"
#include "guest_process.h"
#include "host_names.h"
#include "../guest/shim/photo_bridge.h"
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <cstdio>
#include <thread>
#include <utility>
#pragma comment(lib, "user32.lib")
// TaskDialogIndirect is only in version 6 of the common controls, which a program has to ask for.
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' " \
                        "processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace ipa {
// Keep the App's own words on one logical line below the host's question.
std::wstring permission_text(const std::wstring& text, size_t limit) {
    std::wstring out;
    for (wchar_t c : text) {
        if (out.size() == limit) {
            if (IS_HIGH_SURROGATE(out.back())) out.pop_back();
            out += L'\u2026';
            break;
        }
        if (c < 0x20 || (c >= 0x7f && c <= 0x9f) || c == 0x061c ||
            (c >= 0x200b && c <= 0x200f) || (c >= 0x2028 && c <= 0x202e) ||
            (c >= 0x2066 && c <= 0x206f) || c == 0xfeff) c = L' ';
        if (c == L' ' && (out.empty() || out.back() == L' ')) continue;
        out += c;
    }
    return out;
}

namespace {
constexpr int kFirstButton = 100;
}

// What one page of the dialog points at, for as long as Windows reads it.
struct Alert::Window {
    std::shared_ptr<Alert> alert;
    HWND owner = nullptr;
    struct Shown {
        Page page;
        std::vector<TASKDIALOG_BUTTON> buttons;
        TASKDIALOGCONFIG config{};
    };
    std::vector<std::unique_ptr<Shown>> pages;
    bool answered = false;
    ULONGLONG shown_at = 0;

    TASKDIALOGCONFIG* add(Page page) {
        auto& shown = *pages.emplace_back(std::make_unique<Shown>());
        shown.page = std::move(page);
        for (size_t i = 0; i < shown.page.buttons.size(); ++i)
            shown.buttons.push_back({kFirstButton + int(i), shown.page.buttons[i].c_str()});
        auto& config = shown.config;
        config.cbSize = sizeof config;
        config.hwndParent = owner;
        config.dwFlags = TDF_POSITION_RELATIVE_TO_WINDOW | TDF_SIZE_TO_CONTENT;
        if (shown.page.escape >= 0) config.dwFlags |= TDF_ALLOW_DIALOG_CANCELLATION;
        if (shown.page.progress) config.dwFlags |= TDF_SHOW_MARQUEE_PROGRESS_BAR;
        config.pszWindowTitle = alert->title_.c_str();
        config.pszMainInstruction = shown.page.heading.c_str();
        config.pszContent = shown.page.message.c_str();
        config.cButtons = UINT(shown.buttons.size());
        config.pButtons = shown.buttons.data();
        config.nDefaultButton = kFirstButton + shown.page.preferred;
        config.pfCallback = callback;
        config.lpCallbackData = reinterpret_cast<LONG_PTR>(this);
        return &config;
    }

    static void show_percent(HWND window, int percent) {
        if (percent < 0) {
            SendMessageW(window, TDM_SET_PROGRESS_BAR_MARQUEE, TRUE, 0);
            return;
        }
        SendMessageW(window, TDM_SET_MARQUEE_PROGRESS_BAR, FALSE, 0);
        SendMessageW(window, TDM_SET_PROGRESS_BAR_POS, WPARAM(percent), 0);
    }

    static HRESULT CALLBACK callback(HWND window, UINT message, WPARAM w, LPARAM, LONG_PTR data) {
        auto& self = *reinterpret_cast<Window*>(data);
        auto& alert = *self.alert;
        const Page& page = self.pages.back()->page;
        if (message == TDN_CREATED || message == TDN_NAVIGATED) {
            int percent;
            self.shown_at = GetTickCount64();
            {
                std::lock_guard lock(alert.mutex_);
                alert.window_ = window;
                percent = alert.percent_;
                if (alert.closing_) PostMessageW(window, TDM_CLICK_BUTTON, kFirstButton, 0);
            }
            if (page.progress) show_percent(window, percent);
        } else if (message == TDN_DESTROYED) {
            std::lock_guard lock(alert.mutex_);
            alert.window_ = nullptr;
        } else if (message == TDN_BUTTON_CLICKED) {
            bool closing;
            { std::lock_guard lock(alert.mutex_); closing = alert.closing_; }
            // A key or a click that was meant for what was there before.
            if (!closing && GetTickCount64() - self.shown_at < 600) return S_FALSE;
            const int button = closing ? -1 : int(w) >= kFirstButton ? int(w) - kFirstButton : page.escape;
            if (auto next = alert.answer_(button); next && !closing) {
                SendMessageW(window, TDM_NAVIGATE_PAGE, 0, reinterpret_cast<LPARAM>(self.add(std::move(*next))));
                return S_FALSE; // the dialog stays
            }
            self.answered = true;
        }
        return S_OK;
    }
};

std::shared_ptr<Alert> Alert::show(void* owner, std::wstring title, Page page, Answer answer) {
    auto alert = std::make_shared<Alert>();
    alert->title_ = std::move(title);
    alert->page_ = std::move(page);
    alert->answer_ = std::move(answer);
    std::thread([alert, owner] {
        Window shown{alert, static_cast<HWND>(owner)};
        using Function = HRESULT(WINAPI*)(const TASKDIALOGCONFIG*, int*, int*, BOOL*);
        const HMODULE controls = LoadLibraryW(L"comctl32.dll");
        const auto dialog = controls ? reinterpret_cast<Function>(GetProcAddress(controls, "TaskDialogIndirect")) : nullptr;
        const HRESULT result = dialog ? dialog(shown.add(alert->page_), nullptr, nullptr, nullptr) : E_NOTIMPL;
        if (FAILED(result)) std::fprintf(stderr, "[alert] Windows did not show its dialog: 0x%08lx\n", static_cast<unsigned long>(result));
        if (!shown.answered) alert->answer_(-1);
        alert->answer_ = nullptr; // it may hold the alert
    }).detach();
    return alert;
}

void Alert::progress(int percent) {
    void* window;
    {
        std::lock_guard lock(mutex_);
        percent_ = percent;
        window = window_;
    }
    if (window) { // not SendMessage: its thread may be waiting for this one
        PostMessageW(static_cast<HWND>(window), TDM_SET_MARQUEE_PROGRESS_BAR, FALSE, 0);
        PostMessageW(static_cast<HWND>(window), TDM_SET_PROGRESS_BAR_POS, WPARAM(percent), 0);
    }
}

void Alert::close() {
    std::lock_guard lock(mutex_);
    closing_ = true;
    if (window_) PostMessageW(static_cast<HWND>(window_), TDM_CLICK_BUTTON, kFirstButton, 0);
}

bool SystemAlerts::asks_user() const {
    return app_.opts.show_window && !app_.opts.hide_window && app_.opts.alert_answers.empty();
}

std::shared_ptr<Alert> SystemAlerts::show(Alert::Page page, Alert::Answer answer) {
    std::fprintf(stderr, "[alert] %s\n", utf8(page.heading).c_str());
    std::unique_lock lock(mutex_);
    if (!closed_ && asks_user()) {
        auto title = page.title.empty() ? wide(app_.display_name) : std::move(page.title);
        auto alert = Alert::show(app_.kernel.text_window.load(), std::move(title), std::move(page), std::move(answer));
        std::erase_if(open_, [](const auto& each) { return each.expired(); });
        open_.push_back(alert);
        return alert;
    }
    const auto& given = app_.opts.alert_answers;
    const int button = !closed_ && scripted_ < given.size() ? given[scripted_++] : -1;
    lock.unlock();
    std::fprintf(stderr, "[alert] nobody is asked, answered with %d\n", button);
    answer(button < int(page.buttons.size()) ? button : -1);
    return nullptr;
}

void SystemAlerts::dismiss() {
    std::vector<std::weak_ptr<Alert>> open;
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
        open.swap(open_);
    }
    for (const auto& each : open)
        if (const auto alert = each.lock()) alert->close();
}

uint32_t SystemAlerts::begin(const std::vector<std::string>& text, std::function<void()> answered) {
    Alert::Page page;
    page.heading = wide(text.at(0));
    page.message = wide(text.at(1));
    for (size_t i = 2; i < text.size(); ++i) page.buttons.push_back(wide(text[i]));
    uint32_t number;
    {
        std::lock_guard lock(mutex_);
        number = ++number_;
        notifications_[number];
    }
    auto alert = show(std::move(page), [this, number, answered = std::move(answered)](int button) -> std::optional<Alert::Page> {
        {
            std::lock_guard lock(mutex_);
            const auto it = notifications_.find(number);
            if (it == notifications_.end()) return {};
            it->second.button = button < 0 ? IPAAlertClosed : button;
        }
        answered();
        return {};
    });
    std::lock_guard lock(mutex_);
    if (const auto it = notifications_.find(number); it != notifications_.end()) it->second.alert = std::move(alert);
    return number;
}

std::optional<int> SystemAlerts::answer(uint32_t number, bool close) {
    std::shared_ptr<Alert> alert;
    std::optional<int> button;
    {
        std::lock_guard lock(mutex_);
        const auto it = notifications_.find(number);
        if (it == notifications_.end()) return IPAAlertClosed;
        button = it->second.button;
        if (!button && !close) return {};
        alert = std::move(it->second.alert);
        notifications_.erase(it);
    }
    if (alert && !button) alert->close();
    return button.value_or(IPAAlertClosed);
}
}
