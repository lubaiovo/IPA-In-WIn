#pragma once
#include "../guest/shim/display_config.h"
#include "bundle.h"
#include "device_settings.h"
#include <filesystem>

namespace ipa {
std::filesystem::path library_directory(const std::filesystem::path& runner);
IPADisplayConfig load_display_settings(const std::filesystem::path& runner, const std::filesystem::path& override_path,
                                       const PlistStringArrays& arrays, int& scene_orientation, double& window_scale);
// What SpringBoard tells an App about the edges of this screen, for SceneHost.m: the height of the status bar, the safe
// area above and below, the cut-out and the bar at the bottom, in points and with the device upright.
std::string scene_edges(const IPADisplayConfig& display);
// The other settings of the same file. The library writes what is to follow the computer as fixed values.
DeviceSettings load_device_settings(const std::filesystem::path& runner, const std::filesystem::path& override_path);
}
