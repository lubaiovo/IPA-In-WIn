#include "microphone.h"
#include "alert.h"
#include "audio_input.h"
#include "guest_process.h"
#include "host_names.h"
#include "photo_library.h"
#include "render_window.h"
#include <cstdio>
#include <utility>

namespace ipa {
Microphone::State Microphone::state() {
    std::lock_guard lock(mutex_);
    return state_;
}

Microphone::State Microphone::ask(std::function<void()> answered) {
    {
        std::lock_guard lock(mutex_);
        if (state_ != State::Unknown) return state_;
        answered_ = std::move(answered);
        if (std::exchange(asking_, true)) return State::Unknown;
    }
    const bool zh = chinese();
    Alert::Page page;
    page.title = zh ? L"麦克风权限" : L"Microphone permission";
    page.heading = zh ? L"允许此应用使用这台电脑的麦克风吗？" : L"Allow this app to use this PC’s microphone?";
    page.message = zh ? L"这次的选择只在应用关闭前有效。麦克风开着的时候，窗口标题栏会显示“正在录音”。"
                      : L"Permission lasts until the app closes. The title bar shows “Recording” while the microphone is on.";
    const auto name = permission_text(wide(app_.display_name.empty() ? app_.bundle_identifier : app_.display_name), 60);
    page.message += (zh ? L"\n\n应用名称　" : L"\n\nApp name  ") + name;
    if (auto reason = permission_text(usage_description(app_, "NSMicrophoneUsageDescription"), 180); !reason.empty())
        page.message += (zh ? L"\n应用说明的用途　" : L"\nReason supplied by the app  ") + reason;
    page.buttons = zh ? std::vector<std::wstring>{L"允许", L"不允许"} : std::vector<std::wstring>{L"Allow", L"Don’t allow"};
    page.escape = page.preferred = 1; // whoever is typing when it comes up has not allowed anything
    // Of the tests an answer is enough for the tone, and never for the PC.
    alerts_.show(std::move(page), [self = shared_from_this(), counts = tone_ || alerts_.asks_user()](int button) -> std::optional<Alert::Page> {
        std::function<void()> told;
        bool allowed;
        {
            std::lock_guard lock(self->mutex_);
            allowed = button == 0 && counts && self->state_ == State::Unknown;
            self->state_ = allowed ? State::Allowed : State::Denied;
            told = std::exchange(self->answered_, nullptr);
        }
        std::fprintf(stderr, "[microphone] %s\n", allowed ? "allowed" : button == 1 ? "not allowed" : "no answer that allows it");
        if (told) told();
        return {};
    });
    return State::Unknown; // also when the answer has come at once: `answered` tells of it
}

std::shared_ptr<AudioInput> Microphone::open() {
    std::lock_guard lock(mutex_);
    if (state_ != State::Allowed || suspended_) return {};
    const auto self = shared_from_this();
    AudioInput::Events events{[self] { self->show(1); }, [self] { self->show(-1); }, [self](long error) { self->failed(error); }};
    auto input = AudioInput::open(tone_ ? tone_source : default_microphone, std::move(events));
    input_ = input;
    return input;
}

void Microphone::end(bool closing_window) {
    std::shared_ptr<AudioInput> input;
    {
        std::lock_guard lock(mutex_);
        state_ = State::Denied;
        // Dismissing an open dialog still owes the live scene a denial.
        // Once the task exits, no callback may look for it any more.
        if (!closing_window) answered_ = nullptr;
        input = input_.lock();
    }
    if (input) input->close();
}

void Microphone::suspend(bool asleep) {
    std::lock_guard lock(mutex_);
    suspended_ = asleep;
    // A resume can be the first notification we see. Retire the old
    // endpoint and its samples. Only a later HAL cycle can open another.
    if (auto input = input_.lock()) input->close();
}

void Microphone::watch(void* window) {
    std::lock_guard lock(mutex_);
    window_ = window;
}

bool Microphone::recording() {
    std::lock_guard lock(mutex_);
    return open_ > 0;
}

void Microphone::show(int change) {
    std::lock_guard lock(mutex_);
    const bool before = open_ > 0;
    open_ += change;
    const bool on = open_ > 0;
    if (on == before) return;
    std::fprintf(stderr, "[microphone] %s%s\n", on ? "on" : "off", tone_ ? " (a tone, not the one of the PC)" : "");
    if (window_) PostMessageW(static_cast<HWND>(window_), recording_message, 0, 0);
}

// The App hears silence, as from a covered microphone. Why, is for the user.
void Microphone::failed(long error) {
    std::fprintf(stderr, "[microphone] Windows does not open it: 0x%08lx\n", static_cast<unsigned long>(error));
    std::lock_guard lock(mutex_); // to the end: no dialog of an App that is gone. Its answer comes without the lock
    if (std::exchange(told_, true) || state_ != State::Allowed || !alerts_.asks_user()) return;
    const bool zh = chinese();
    Alert::Page page;
    page.heading = zh ? L"无法使用麦克风" : L"The microphone is not on";
    if (error == E_ACCESSDENIED)
        page.message = zh ? L"Windows 不允许桌面应用使用麦克风。请在 Windows 的“设置 > 隐私和安全性 > 麦克风”（Windows 10 为“隐私 > 麦克风”）里打开“允许桌面应用访问你的麦克风”。"
                          : L"Windows does not let desktop apps use the microphone. You can change that in Settings > Privacy > Microphone.";
    else if (error == HRESULT_FROM_WIN32(ERROR_NOT_FOUND))
        page.message = zh ? L"这台电脑上没有能用的麦克风。接上麦克风即可，不用重新打开应用。"
                          : L"This PC has no microphone that can be used. Once one is plugged in, the App hears it.";
    else {
        wchar_t words[512]{};
        FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, DWORD(error), 0, words, 512, nullptr);
        page.message = words;
        if (zh) page.message += L"\n\n请重新打开应用后再试。";
    }
    page.buttons = {zh ? L"好" : L"OK"};
    page.escape = 0;
    alerts_.show(std::move(page), [](int) -> std::optional<Alert::Page> { return {}; });
}
} // namespace ipa
