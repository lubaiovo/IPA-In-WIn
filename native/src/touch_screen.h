#pragma once
#include "../guest/shim/pointer_bridge.h"

namespace ipa {
// WM_POINTER reports one id per message. Collect the latest state of
// every finger on the display grid, never merging a change of lifetime
// into another one. Windows can recycle an id as soon as it sends UP.
struct TouchScreen {
    bool pending() const { return dirty_; }
    bool active() const { return frame_.reserved != 0; }
    // A button or wheel can arrive before the sampling slot of the
    // last UP. Deliver that boundary first, but never split a live hand.
    template<class Emit> void finish_if_released(Emit emit) {
        if (!dirty_ || (frame_.phase != IPAPointerUp && frame_.phase != IPAPointerCancel)) return;
        for (const auto& f : frame_.fingers)
            if (f.phase && f.phase != IPAPointerUp && f.phase != IPAPointerCancel) return;
        sample(emit);
    }

    unsigned slot(unsigned id) const {
        for (unsigned i = 0; i < IPAMaxFingers; ++i)
            if (frame_.fingers[i].phase && ids_[i] == id) return i;
        return IPAMaxFingers;
    }

    template<class Emit> void sample(Emit emit) {
        if (!dirty_) return;
        emit(frame_);
        for (unsigned i = 0; i < IPAMaxFingers; ++i) {
            auto& f = frame_.fingers[i];
            if (!f.phase) continue;
            if (f.phase == IPAPointerUp || f.phase == IPAPointerCancel) {
                frame_.reserved &= ~(1u << i);
                f = {};
            } else f.phase = IPAPointerStationary;
        }
        frame_.phase = 0;
        dirty_ = false;
    }

    template<class Emit> void update(unsigned id, IPAFinger point, Emit emit) {
        const auto phase = point.phase;
        // Group simultaneous beginnings and endings. In particular, keep
        // the down position of a short tap and the last move before an up.
        if (dirty_ && phase != frame_.phase) sample(emit);
        unsigned i = slot(id);
        if (phase == IPAPointerDown) {
            if (i != IPAMaxFingers) return;
            for (i = 0; i < IPAMaxFingers && frame_.fingers[i].phase; ++i) {}
            if (i == IPAMaxFingers) return;
            ids_[i] = id;
            if (!active()) { frame_.x = point.x; frame_.y = point.y; }
            frame_.reserved |= 1u << i;
        } else if (i == IPAMaxFingers) return;
        auto& f = frame_.fingers[i];
        if (phase == IPAPointerCancel) f.phase = phase; // capture lost: no coordinates
        else f = point;
        frame_.phase = phase;
        dirty_ = true;
    }

    template<class Emit> void cancel(Emit emit) {
        sample(emit);
        if (!active()) return;
        for (auto& f : frame_.fingers)
            if (f.phase) f.phase = IPAPointerCancel;
        frame_.phase = IPAPointerCancel;
        dirty_ = true;
        sample(emit);
    }

private:
    unsigned ids_[IPAMaxFingers]{};
    IPAPointerEvent frame_{};
    bool dirty_ = false;
};
} // namespace ipa
