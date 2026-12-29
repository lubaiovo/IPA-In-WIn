#pragma once

#include "pointer_viewport.h"

#include <algorithm>
#include <cmath>

namespace ipa {

// Fit the emulated screen in the usable client area, then fit the actual
// drawable inside that screen. No HWND state or input is read here.
inline PointerViewport fit_picture_viewport(int client_width, int client_height, int bar,
                                            double screen_aspect, double drawable_aspect = 0) noexcept {
    const auto valid_aspect = [](double aspect) { return std::isfinite(aspect) && aspect > 0; };
    if (bar < 0 || !usable_picture_client(true, client_width, client_height, bar) ||
        !valid_aspect(screen_aspect) || (drawable_aspect != 0 && !valid_aspect(drawable_aspect)))
        return {};

    const int usable_height = client_height - bar;
    const auto extent = [](double value, int max) {
        // The integer bounds commute with rounding. Clamp before lround
        // so even a very large finite aspect cannot overflow a Windows long.
        return static_cast<int>(std::lround(std::clamp(value, 1.0, double(max))));
    };
    const int screen_width = extent(usable_height * screen_aspect, client_width);
    const int screen_height = extent(client_width / screen_aspect, usable_height);
    const double source_aspect = drawable_aspect ? drawable_aspect : screen_aspect;
    const int width = extent(screen_height * source_aspect, screen_width);
    const int height = extent(screen_width / source_aspect, screen_height);
    const int x = (client_width - width) / 2;
    const int y = bar + (usable_height - height) / 2;
    return {x, y, x + width, y + height};
}

// A placement API may synchronously invoke callbacks. Leave the previous
// published geometry alone until placement returns; reject and clear stale
// geometry on invalid dimensions or a failed placement.
template<class Place, class Publish>
bool place_picture_viewport(PointerViewport candidate, Place place, Publish publish) {
    if (!candidate.valid() || !place(candidate)) {
        publish(PointerViewport{});
        return false;
    }
    publish(candidate);
    return true;
}

} // namespace ipa
