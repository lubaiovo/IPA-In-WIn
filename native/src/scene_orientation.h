#pragma once

#include "bundle.h"

#include <algorithm>
#include <iterator>

namespace ipa {
// These are the same top-level keys the runner already interprets. A present
// device-specific array takes precedence, even when it has no valid choice.
inline constexpr std::string_view scene_orientation_keys[]{
    "UISupportedInterfaceOrientations","UISupportedInterfaceOrientations~iphone","UISupportedInterfaceOrientations~ipad",
    "UIDeviceFamily"
};

// Whether the App is made for the iPhone only (UIDeviceFamily: 1 is iPhone, 2 is iPad). An iPad gives such an App the
// screen of an iPhone, not its own.
inline bool phone_only(const PlistStringArrays& arrays) {
    const auto it=arrays.find("UIDeviceFamily");
    return it!=arrays.end() && !it->second.empty() && std::find(it->second.begin(),it->second.end(),"2")==it->second.end();
}

inline int choose_scene_orientation(const PlistStringArrays& arrays,bool tablet,bool landscape) {
    // UIApplication.h maps landscape right to 3 and landscape left to 4.
    // Prefer the configured axis when supported, then the app's first valid choice.
    const auto fallback=landscape ? 3 : 1;
    auto it=arrays.find(std::string(scene_orientation_keys[tablet?2:1]));
    if (it==arrays.end()) it=arrays.find(std::string(scene_orientation_keys[0]));
    if (it==arrays.end()) return fallback;
    int first=0;
    for (const auto& value:it->second) {
        const std::string_view names[]{"UIInterfaceOrientationPortrait","UIInterfaceOrientationPortraitUpsideDown",
                                       "UIInterfaceOrientationLandscapeRight","UIInterfaceOrientationLandscapeLeft"};
        const auto found=std::find(std::begin(names),std::end(names),value);
        if (found==std::end(names)) continue;
        const int candidate=int(found-std::begin(names))+1;
        if (!first) first=candidate;
        if ((candidate>=3)==landscape) return candidate;
    }
    return first ? first : fallback;
}
} // namespace ipa
