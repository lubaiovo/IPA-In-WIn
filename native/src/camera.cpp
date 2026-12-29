#include "camera.h"
#include "camera_mf.h"
#include "render_window.h"
#include <utility>

namespace ipa {
Camera::~Camera() {
    if (reader_) reader_->close();
}

Camera::State Camera::state() {
    std::lock_guard lock(mutex_);
    return state_;
}

Camera::State Camera::ask(std::function<void()> answered) {
    {
        std::lock_guard lock(mutex_);
        if (state_ != State::Unknown || asking_) return state_;
        asking_ = true;
        answered_ = std::move(answered); // one wake for all subscribers to the same event
    }
    prompt_([self = shared_from_this()](int button, bool interactive) {
        std::function<void()> wake;
        {
            std::lock_guard lock(self->mutex_);
            if (self->state_ == State::Unknown)
                self->state_ = button == 0 && (interactive || self->pattern_) ? State::Allowed : State::Denied;
            wake = std::exchange(self->answered_, {});
        }
        if (wake) wake();
    });
    return State::Unknown;
}

bool Camera::supports_hd() const { return pattern_ || CameraReader::advertises_hd(); }

bool Camera::start(int64_t now, uint64_t owner, uint64_t stream, bool hd) {
    std::lock_guard lock(mutex_);
    if (owner_ || stream_ || bars_ || state_ != State::Allowed || suspended_ || (hd && !supports_hd())) return false;
    hd_ = hd;
    if (reader_ && !owner_ && !stream_ && owner && stream && window_ &&
        state_ == State::Allowed && !suspended_) {
        // Stop closed the mailbox, but the previous worker still owns the
        // device. Queue this start without overlapping two hardware readers.
        owner_ = owner;
        stream_ = stream;
        resume_ = true;
        return true;
    }
    return start_locked(now, owner, stream);
}

bool Camera::start_locked(int64_t now, uint64_t owner, uint64_t stream) {
    if (state_ != State::Allowed || suspended_ || bars_ || reader_) return false;
    if (pattern_) {
        bars_.emplace(now, hd_);
    } else {
        if (!window_) return false;
        reader_ = CameraReader::open(now, hd_, [weak = weak_from_this()] {
            if (auto self = weak.lock()) {
                std::lock_guard guard(self->mutex_);
                self->reader_.reset();
                self->notify();
            }
        });
        if (!reader_) return false;
    }
    owner_ = owner;
    stream_ = stream;
    resume_ = false;
    notify();
    return true;
}

bool Camera::read(int64_t now, CameraFrame& frame, uint64_t owner, uint64_t stream) {
    return deliver(now, owner, stream, [&](CameraFrame& sample) {
        frame = std::move(sample);
        return true;
    }) == 1;
}

int Camera::deliver(int64_t now, uint64_t owner, uint64_t stream, const std::function<bool(CameraFrame&)>& sink) {
    std::lock_guard lock(mutex_);
    if (state_ != State::Allowed || owner != owner_ || stream != stream_) return -1;
    if (suspended_ || (resume_ && !start_locked(now, owner, stream))) return 0;
    if (!reader_ && !bars_) return -1;
    CameraFrame frame;
    if (!(reader_ ? reader_->read(frame) : bars_->read(now, frame))) return 0;
    return sink(frame) ? 1 : -1;
}

void Camera::stop_locked() {
    resume_ = false;
    owner_ = stream_ = 0;
    if (reader_) reader_->close();
    if (!bars_) return;
    bars_.reset();
    notify();
}

void Camera::stop(uint64_t owner, uint64_t stream) {
    std::lock_guard lock(mutex_);
    if (owner == owner_ && stream == stream_) stop_locked();
}

void Camera::disconnect(uint64_t owner) {
    std::lock_guard lock(mutex_);
    if (owner == owner_) stop_locked();
}

void Camera::suspend(bool asleep) {
    std::lock_guard lock(mutex_);
    if (suspended_ == asleep) return;
    suspended_ = asleep;
    if (!asleep) return;
    // A power transition need not cause a new guest Start. Resume only
    // on a read from the still-active driver stream. Stop cancels this.
    const auto owner = owner_, stream = stream_;
    stop_locked();
    if (owner && stream) {
        owner_ = owner;
        stream_ = stream;
        resume_ = true;
    }
}

void Camera::end(bool closing_window) {
    std::lock_guard lock(mutex_);
    state_ = State::Denied;
    if (!closing_window) answered_ = {};
    stop_locked();
}

void Camera::watch(void* window) {
    std::lock_guard lock(mutex_);
    window_ = window;
    if (!window_ && reader_) reader_->close();
}

bool Camera::active() {
    std::lock_guard lock(mutex_);
    return bars_.has_value() || reader_;
}

void Camera::notify() {
    if (window_) PostMessageW(static_cast<HWND>(window_), recording_message, 0, 0);
}
} // namespace ipa
