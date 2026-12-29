#pragma once
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace ipa {
struct Process;
class SystemAlerts;
class AudioInput;

// Whether the App may hear the microphone of the PC (--microphone). Only its user decides, and only for this run: the
// answer is not stored. Every way to the endpoint goes through open(), whatever the guest believes to be allowed.
class Microphone : public std::enable_shared_from_this<Microphone> {
public:
    // Tests may let nobody be asked (--alert-answers), and then an App hears a tone and never the PC (--microphone-tone).
    // Without --microphone nobody is asked either and the answer is no: the App finds the input device of an iPhone and
    // hears nothing, like one whose user has not allowed it.
    Microphone(Process& app, SystemAlerts& alerts, bool tone, bool may_ask)
        : app_(app), alerts_(alerts), tone_(tone), state_(may_ask ? State::Unknown : State::Denied) {}

    enum class State : uint8_t { Unknown, Denied, Allowed };
    State state();
    // Asks the user unless that has happened; `answered` when there is an answer, not under a lock.
    State ask(std::function<void()> answered);
    // Never waits. None while it is not allowed.
    std::shared_ptr<AudioInput> open();
    void end(bool closing_window = false);
    void suspend(bool asleep);
    void watch(void* window);  // gets recording_message (render_window.h) at each change, until null takes its place
    bool recording();          // the endpoint is open, which the window shows for as long

private:
    void show(int change);
    void failed(long error);

    Process& app_;
    SystemAlerts& alerts_;
    const bool tone_;
    std::mutex mutex_;
    State state_;
    bool asking_ = false, told_ = false, suspended_ = false;
    int open_ = 0; // endpoints; a new one can open before the last one has closed
    void* window_ = nullptr;
    std::function<void()> answered_;
    std::weak_ptr<AudioInput> input_;
};
} // namespace ipa
