#pragma once
#include "camera_frame.h"
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace ipa {
struct Process;
class SystemAlerts;
class CameraReader;

// One foreground App, one permission, one source. No reader or samples are
// retained across a stop. The provider supplies host time, never a guest PTS.
class Camera : public std::enable_shared_from_this<Camera> {
public:
    using Answer = std::function<void(int button, bool interactive)>;
    using Prompt = std::function<void(Answer)>;
    Camera(Process& app, SystemAlerts& alerts, bool pattern);
    Camera(bool pattern, Prompt prompt) : pattern_(pattern), prompt_(std::move(prompt)) {}
    ~Camera();
    enum class State { Unknown, Denied, Allowed };
    State state();
    State ask(std::function<void()> answered);
    bool supports_hd() const;
    bool start(int64_t now, uint64_t owner = 0, uint64_t stream = 0, bool hd = false);
    bool read(int64_t now, CameraFrame& frame, uint64_t owner = 0, uint64_t stream = 0);
    // The sink runs before suspend/end can return. It may only write the
    // driver's buffer, never re-enter Camera or call into guest code.
    int deliver(int64_t now, uint64_t owner, uint64_t stream, const std::function<bool(CameraFrame&)>& sink);
    void stop(uint64_t owner = 0, uint64_t stream = 0);
    void disconnect(uint64_t owner);
    void suspend(bool asleep);
    void end(bool closing_window = false);
    void watch(void* window);
    bool active();

private:
    bool start_locked(int64_t now, uint64_t owner, uint64_t stream);
    void stop_locked();
    void notify();
    const bool pattern_;
    const Prompt prompt_;
    bool asking_ = false;
    std::mutex mutex_;
    void* window_ = nullptr;
    State state_ = State::Unknown;
    uint64_t owner_ = 0, stream_ = 0;
    bool suspended_ = false;
    bool resume_ = false;
    bool hd_ = false;
    std::function<void()> answered_;
    std::optional<CameraPattern> bars_;
    std::shared_ptr<CameraReader> reader_; // retained until the worker has closed the device
};
} // namespace ipa
