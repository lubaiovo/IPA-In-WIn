#pragma once
#include "../guest/shim/pointer_bridge.h"
#include <algorithm>
#include <cmath>

namespace ipa {
// Two fingers about a fixed point, in scene points. Move in log distance:
// the same turn multiplies the zoom by the same factor at any scale.
struct WheelPinch {
    bool pending() const { return down_ || remaining_ != 0; }

    void turn(double x, double y, double width, double height, double notches, double now) {
        if (!notches) return;
        if (!pending()) {
            const double across = std::min(x, width - x), along = std::min(y, height - y);
            vertical_ = along > across;
            // Along an edge there is still room parallel to it. Only in
            // corners move the anchor inward enough for a useful stroke.
            const double length = vertical_ ? height : width;
            const double room = std::min(128., length / 2);
            if (room < 80) return;
            double& center = vertical_ ? y : x;
            center = std::clamp(center, room, length - room);
            limit_ = std::min({center, length - center, 320.}) - 4;
            x_ = x / width;
            y_ = y / height;
            unit_ = 1 / length;
            last_ = now;
        }
        if (remaining_ * notches < 0) remaining_ = velocity_ = 0;
        remaining_ = std::clamp(remaining_ + notches * .18, -3., 3.);
        turned_ = now;
    }

    template<class Emit> void step(double now, Emit emit) {
        if (now <= last_) return;
        const double dt = std::min(50., now - last_);
        last_ = now;
        if (!down_) {
            // Accumulate very small precision-wheel reports before touching
            // the screen. A stray report must not turn into a two-finger tap.
            if (std::abs(remaining_) < .012) {
                if (now - turned_ >= idle) remaining_ = 0;
                return;
            }
            radius_ = std::min(92., limit_ * .55);
            // Take up gesture recognition slop once per stroke, even for a
            // small turn, with the same spring as the rest of the motion.
            remaining_ += std::log1p(std::copysign(13., remaining_) / radius_);
            turned_ = std::max(turned_, now - 20.);
            velocity_ = 0;
            down_ = true;
            report(IPAPointerDown, emit);
            return;
        }
        if (!remaining_) {
            if (now - turned_ >= idle) finish(IPAPointerUp, emit);
            return;
        }
        // Exact critically damped step (milliseconds). Preserve velocity
        // between notches, including the fractional reports of a trackpad.
        constexpr double tau = 40;
        const double slope = remaining_ / tau - velocity_, fade = std::exp(-dt / tau);
        double rest = (remaining_ + slope * dt) * fade;
        velocity_ = rest / tau - slope * fade;
        if (std::abs(rest) < .0005 || now - turned_ >= idle) rest = velocity_ = 0;
        const double next = radius_ * std::exp(remaining_ - rest);
        radius_ = std::clamp(next, 22., limit_);
        remaining_ = rest + std::log(next / radius_);
        report(IPAPointerMove, emit);
        if (radius_ != next) {
            // Pick up again at the same anchor for a long turn.
            report(IPAPointerUp, emit);
            down_ = false;
            if (std::abs(remaining_) < .012) remaining_ = 0;
        }
    }

    template<class Emit> void finish(uint32_t phase, Emit emit) {
        if (down_) report(phase, emit);
        down_ = false;
        remaining_ = velocity_ = 0;
    }

private:
    template<class Emit> void report(uint32_t phase, Emit emit) const {
        IPAPointerEvent event{x_, y_, 0, phase, 3};
        const double dx = vertical_ ? 0 : radius_ * unit_, dy = vertical_ ? radius_ * unit_ : 0;
        event.fingers[0] = {x_ - dx, y_ - dy, 0, 0, 0, phase};
        event.fingers[1] = {x_ + dx, y_ + dy, 0, 0, 0, phase};
        emit(event);
    }
    static constexpr double idle = 225;
    bool down_ = false, vertical_ = false;
    double x_ = 0, y_ = 0, limit_ = 0, unit_ = 0, radius_ = 0;
    double last_ = 0, turned_ = 0, remaining_ = 0, velocity_ = 0;
};
} // namespace ipa
