#pragma once
#include "../guest/shim/display_config.h"
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace ipa {
class KernelFiles;
class RootVolume;

// What the user chooses in the Settings app of an iPhone. An empty value was not chosen: the guest keeps the
// default of the system.
struct DeviceSettings {
    std::vector<std::string> languages; // BCP 47, the preferred one first
    std::string region;                 // ISO 3166, "CN"
    std::string calendar;               // of the region format, "gregorian"
    std::string time_zone;              // IANA name, "Asia/Shanghai"
    std::optional<bool> clock_24_hours;
    std::string temperature;            // "celsius" or "fahrenheit"
    std::string measurement;            // "metric", "us" or "uk"
    int first_weekday = 0;              // 1 is Sunday
    std::string text_size;              // "L", as in UICTContentSizeCategoryL
    bool bold_text = false, increase_contrast = false, reduce_motion = false;
    bool dark = false;
    struct Place { double latitude, longitude; }; // WGS84, in degrees
    std::optional<Place> location; // where Apps find the device; without it they are told that the user denied them that
};

// AppleLanguages and AppleLocale for these settings, for example "zh-Hans-CN" and "zh_CN".
std::vector<std::string> apple_languages(const DeviceSettings& settings);
std::string apple_locale(const DeviceSettings& settings);

// Puts the settings where 21D61 keeps them: the preferences of the user mobile and /var/db/timezone. The data
// volume of `files` has to be open. They belong to this launch and are not written to that volume.
bool apply_device_settings(KernelFiles& files, const RootVolume* system, const DeviceSettings& settings, std::string& error);

// The table of the features that are on (feature_flags.cpp): the file that keeps it, beside the LaunchServices database.
struct IpcDomain;
std::string feature_flags_file();
bool keep_feature_flags(IpcDomain& domain, const std::filesystem::path& directory);
void provide_feature_flags(IpcDomain& domain, const std::filesystem::path& directory);

// The answers about the main screen that MobileGestaltHelper stores on a phone, where libMobileGestalt of every process
// reads them. This launch only, like the settings. The data volume of `files` has to be open.
bool provide_screen_answers(KernelFiles& files, const RootVolume* system, const IPADisplayConfig& display, bool camera, std::string& error);

// The keys of the keyboard of an iPad, from the system of an iPhone. The data volume of `files` has to be open as well.
bool provide_keyboard_layouts(KernelFiles& files, const RootVolume* system, const IPADisplayConfig& display, std::string& error);

// Mount the selected board's capture description in the two launch namespaces.
bool provide_camera_model(KernelFiles& client, KernelFiles& scene, const RootVolume* system, const IPADisplayConfig& display, bool hd);
}
