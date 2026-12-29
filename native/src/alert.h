#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ipa {
struct Process;

std::wstring permission_text(const std::wstring& text, size_t limit);

// An alert of iOS as a dialog of Windows over the window of the App. It has a thread of its own: neither the window nor
// the guest waits for it.
class Alert {
public:
    struct Page {
        std::wstring heading, message;
        std::vector<std::wstring> buttons;
        int preferred = 0;                 // the button that Enter stands for
        int escape = -1;                   // the button that Esc and the close box stand for
        bool progress = false;
        std::wstring title;                // optional host title in place of the App's display name
    };
    // Runs on the thread of the alert with a button, or with -1 when it goes away without one. With another page the alert
    // stays open.
    using Answer = std::function<std::optional<Page>(int button)>;

    static std::shared_ptr<Alert> show(void* owner, std::wstring title, Page page, Answer answer);
    void progress(int percent);
    void close();

private:
    struct Window;
    void run(void* owner);
    std::mutex mutex_;
    std::wstring title_;
    Page page_;
    Answer answer_;
    void* window_ = nullptr; // while it is on the screen
    int percent_ = -1;
    bool closing_ = false;
};

// The alerts over the window of one App.
class SystemAlerts {
public:
    explicit SystemAlerts(Process& app) : app_(app) {}
    bool asks_user() const; // else the tests answer (--alert-answers), or nobody
    // Null when nobody is asked; then the answer has been given already.
    std::shared_ptr<Alert> show(Alert::Page page, Alert::Answer answer);
    void dismiss(); // the window of the App is closing

    // CFUserNotification (Alerts.m): heading, message and buttons.
    uint32_t begin(const std::vector<std::string>& text, std::function<void()> answered);
    std::optional<int> answer(uint32_t number, bool close); // none while it is open

private:
    Process& app_;
    std::mutex mutex_;
    std::vector<std::weak_ptr<Alert>> open_;
    struct Notification {
        std::shared_ptr<Alert> alert;
        std::optional<int> button;
    };
    std::map<uint32_t, Notification> notifications_;
    uint32_t number_ = 0;
    size_t scripted_ = 0; // answers of the tests that were used
    bool closed_ = false;
};
}
