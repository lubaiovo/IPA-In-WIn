#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <deque>

namespace ipa {
// When the digitizer takes its samples, in milliseconds of mach_absolute_time: about 120 times in a second, as on a
// phone, and always a little before a refresh of the display (DisplayLink.m), so that the sample is in its picture.
struct SampleGrid {
    double period, lead;
    // The next one. A sample is not after itself, whatever its last digit is.
    double after(double now) const { return (std::floor((now + lead) / period + 1e-6) + 1) * period - lead; }
};
inline SampleGrid sample_grid(double refresh) {
    // 21D61 UIEventFetcher (0x18ae66ef0..0x18ae66ff0) compares the time left
    // to targetTimestamp with a fraction of the interval, e.g. 1/2. Sampling
    // right at half a refresh leaves no time to get there. At 240 Hz give
    // the fetch loop another 1.25 ms, still clear of the previous refresh.
    return {1000 / (refresh * std::max(1.0, std::round(120 / refresh))), std::min(4.0, 800 / refresh)};
}

// The way of a dragging mouse. A mouse reports 125 to 8000 times in a second, at times of its own, and the
// samples of the digitizer lie between its reports.
struct DragMotion {
    struct Point { double x, y, at; };

    void start(double x, double y, double at) {
        points_.assign(1, {x, y, at});
        pending_ = false;
    }
    void move(double x, double y, double at) {
        if (points_.empty()) return start(x, y, at);
        const double since = std::max(0.0, at - points_.back().at);
        if (since < 20) spacing_ += (since - spacing_) / 8;
        else points_.clear(); // the hand was at rest: nobody knows its way from there, and none is made up
        points_.push_back({x, y, at});
        if (points_.size() > 64) points_.pop_front();
        pending_ = true;
    }
    bool pending() const { return pending_; }

    // Emits where the mouse was one of its reports before `at`.
    template<class Emit> void sample(double at, Emit emit) {
        if (!pending_) return;
        // After a pause there is no segment to interpolate. The first report
        // already fixes the position, so don't hold it for another report.
        if (points_.size() == 1 && at >= points_.back().at) return flush(emit);
        const double when = at - std::min(spacing_, 8.0);
        if (when >= points_.back().at) return flush(emit);
        while (points_.size() > 1 && points_[1].at <= when) points_.pop_front();
        if (when <= points_.front().at) return; // of the last sample or older
        const Point &a = points_[0], &b = points_[1];
        const double part = (when - a.at) / (b.at - a.at);
        const Point p{a.x + (b.x - a.x) * part, a.y + (b.y - a.y) * part, when};
        points_.front() = p;
        emit(p);
    }
    // The newest point, before the button goes up there.
    template<class Emit> void flush(Emit emit) {
        if (!pending_) return;
        points_.erase(points_.begin(), points_.end() - 1);
        pending_ = false;
        emit(points_.back());
    }
    void stop() { points_.clear(); pending_ = false; }

private:
    std::deque<Point> points_;
    double spacing_ = 8;
    bool pending_ = false;
};
} // namespace ipa
