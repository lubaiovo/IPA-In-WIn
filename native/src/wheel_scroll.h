#pragma once
#include "../guest/shim/pointer_bridge.h"
#include <algorithm>
#include <cmath>

namespace ipa {
// The mouse wheel as a finger: it goes down under the pointer, follows the wheel like a damped spring, and is
// lifted while it still moves a little, as a finger is. Every App understands that, whatever it draws with.
// Lengths are points of the screen, times are milliseconds of any clock.
struct WheelScroll {
    // A scroll view starts to follow after 10 points, which are lost to it.
    // The speed of a spring has no jumps. With a plain ease a list ran at twice its speed after each notch, and a
    // wheel that turns steadily moved it in jerks. The finger also stays down for notches up to 0.2 s apart; one
    // that goes down again stops the list first.
    // Nobody turns a wheel steadily: a hand turns it by some notches, moves back, and turns it again. With 45 ms
    // instead of 120 the list went at 420 to 2300 points in a second within each such turn, 0.4 s long.
    static constexpr double slop = 10, ease = 120, notch_points = 100;
    // The speed at which the finger leaves, in points per millisecond, and the way that it goes with this speed, so
    // that the speed of the last samples is the same. Measured with UIScrollView of 21D61: it takes less than 0.25
    // for a finger at rest, a paging view turns its page from about 0.35, and a list rolls on by some 200 points
    // at 0.42: one notch is one page. The way of a notch at this speed takes long
    // enough for the finger to stay down until the next notch of a slow turn, up to 0.24 s.
    static constexpr double leaving_speed = 0.42, tail = 60;
    static constexpr double longest_travel = 2400;

    double x = 0, y = 0;     // of the finger
    bool down = false;

    // `right` and `below`: how far the content has to move, in points. Emits the finger that goes down.
    template<class Emit> void turn(double at_x, double at_y, double right, double below, double now, Emit emit) {
        if (!right && !below) return;
        if (!down) {
            start_x_ = at_x; start_y_ = at_y; left_x_ = left_y_ = 0; last_ = now;
            touch(emit);
        }
        // The other way: what was still to come does not matter any more.
        if (right * left_x_ < 0) { left_x_ = 0; speed_ = 0; }
        if (below * left_y_ < 0) { left_y_ = 0; speed_ = 0; }
        left_x_ += right; left_y_ += below;
        if (!moved_ && !slop_added_) add_slop();
        if (!moved_) speed_ = std::max(leaving_speed, (std::hypot(left_x_, left_y_) - (slop_added_ ? slop : 0) - tail) / ease); // starts at once
    }

    // Called every few milliseconds while `down`.
    template<class Emit> void step(double now, Emit emit) {
        if (!down) return;
        const double dt = std::clamp(now - last_, 0.0, 50.0);
        if (dt <= 0) return;
        last_ = now;
        const double left = std::hypot(left_x_, left_y_);
        // The points that are lost go in one sample, as with a finger that is already on its way: at the speed of a
        // slow turn they took 24 ms, in which the list stood still after each notch.
        double lost = 0;
        if (slop_added_ && !moved_) lost = std::min(slop, left);
        // Slows down with what is left, but never below the speed at which it leaves.
        // Critically damped, solved for the whole step, so that the way does not depend on the length of the steps.
        const double ahead = std::max(0.0, left - lost - tail), rate = 1 / ease, slope = ahead * rate - speed_, fade = std::exp(-dt * rate);
        double way = ahead - (ahead + slope * dt) * fade;
        speed_ = ((ahead + slope * dt) * rate - slope) * fade;
        if (way <= leaving_speed * dt || speed_ < leaving_speed) { way = std::max(way, leaving_speed * dt); speed_ = leaving_speed; }
        way += lost;
        const double part = left > 0 ? std::min(1.0, way / left) : 1;
        const double dx = left_x_ * part, dy = left_y_ * part;
        if (dx || dy) {
            x += dx; y += dy; left_x_ -= dx; left_y_ -= dy;
            travel_ += std::hypot(dx, dy);
            moved_ = true;
            emit(IPAPointerMove);
        }
        if (part >= 1) lift(emit);
        else if (travel_ > longest_travel) { // far outside the screen: take hold under the pointer again
            const double speed = speed_;
            lift(emit);
            touch(emit);
            add_slop();
            speed_ = speed;
        }
    }

    template<class Emit> void lift(Emit emit) {
        if (!down) return;
        down = false;
        emit(IPAPointerUp);
    }

private:
    template<class Emit> void touch(Emit emit) {
        x = start_x_; y = start_y_; travel_ = 0;
        moved_ = slop_added_ = false;
        speed_ = 0;
        down = true;
        emit(IPAPointerDown);
    }
    void add_slop() {
        const double length = std::hypot(left_x_, left_y_);
        if (length <= 0) return;
        left_x_ += slop * left_x_ / length; left_y_ += slop * left_y_ / length;
        slop_added_ = true;
    }

    double start_x_ = 0, start_y_ = 0, left_x_ = 0, left_y_ = 0, travel_ = 0, last_ = 0, speed_ = 0;
    bool moved_ = false, slop_added_ = false;
};
} // namespace ipa
