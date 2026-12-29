#include "device_settings.h"
#include "cf_plist.h"
#include "kernel_files.h"
#include "root_volume.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string_view>

namespace ipa {
namespace {
// "/private/var/mobile" is the home of the user mobile. cfprefsd reads the domains of every application there,
// libAccessibility (21D61 _AXCPSharedResourcesDirectory 0x194a7bee4) names the same folder.
const std::string kPreferences = "/private/var/mobile/Library/Preferences/";
const std::string kTimeZone = "/private/var/db/timezone/";

using Preferences = std::vector<std::pair<std::string, std::optional<CfValue>>>; // without a value: not chosen

// Chinese is the one language here that is written in two scripts. As in the likely subtags of CLDR, the region
// alone tells which one; the script is only written when it is the other one.
bool names_script(const std::string& script, const std::string& region) {
    static constexpr std::array traditional{"TW", "HK", "MO"};
    const bool by_region = std::find(traditional.begin(), traditional.end(), region) != traditional.end();
    return script == "Hant" ? !by_region : region != "CN" && region != "SG";
}

bool store(KernelFiles& files, const std::string& domain, const Preferences& chosen, std::string& error) {
    const std::string path = kPreferences + domain + ".plist";
    CfValue plist = CfValue::dictionary();
    // An application or a daemon may have stored something in the same domain, these keys of an earlier launch too.
    const auto bytes = files.read_device_file(path);
    if (bytes) {
        CfValue before;
        std::string damaged;
        if (decode_plist(bytes->data(), bytes->size(), before, damaged) && before.type == CfValue::Type::Dictionary)
            plist = std::move(before);
    }
    std::erase_if(plist.entries, [&](const auto& entry) {
        return std::any_of(chosen.begin(), chosen.end(), [&](const auto& key) { return key.first == entry.first.string; });
    });
    for (const auto& [key, value] : chosen)
        if (value) plist.set(key, *value);
    if (plist.entries.empty() && !bytes) return true;
    if (files.set_device_file(path, encode_bplist(plist), 0644, 501)) return true;
    error = "cannot store " + path;
    return false;
}
std::optional<CfValue> enabled(bool on) { return on ? std::optional(CfValue::flag(true)) : std::nullopt; }

CfValue system_version(const RootVolume* system) {
    const auto entry = system ? system->find("/System/Library/CoreServices/SystemVersion.plist") : std::nullopt;
    CfValue version = CfValue::dictionary();
    std::string damaged;
    if (entry && entry->type == RootVolume::Type::File && !decode_plist(system->data(*entry), entry->size, version, damaged))
        version = CfValue::dictionary();
    return version;
}

// SpringBoard brings the data of a device to a new system before the first App starts, and com.apple.datamigrator writes
// down for which one (-[DMEnvironment lastBuildVersionPref], DataMigration 21D61 0x1d5cc512c). This data was made for the
// system that runs. Without the word mediaserverd asks for that migration when an App first needs it, and all the
// migrators of a phone run beside the App for a minute.
bool data_is_current(KernelFiles& files, const RootVolume* system, std::string& error) {
    const auto version = system_version(system);
    const auto* build = version.find("ProductBuildVersion");
    return !build || store(files, "com.apple.migration", {{"LastSystemVersion", *build}}, error);
}

// Features this device does not have. libsystem_featureflags 21D61 reads the definitions of the system and then those of
// /Library/Preferences/FeatureFlags (0x1d8d27f08, a link to /private/var/preferences), where an entry replaces the one
// before it (_os_feature_enabled_SLOWPATH 0x1cf57ae44..b0d4); a phone keeps what was chosen for it there.
// Sharing/remote_share_sheet: with it the share sheet is drawn by another program of the system, SharingUIService, as a
// remote view. ShareSheet draws the same sheet in the process of the App when it is off (-[SHSheetContext
// initWithActivityViewController:activityItems:] 0x1a3c10874), and that is what there is here.
std::vector<uint8_t> sharing_features() {
    CfValue off = CfValue::dictionary(), domain = CfValue::dictionary();
    off.set("Enabled", CfValue::flag(false));
    domain.set("remote_share_sheet", std::move(off));
    return encode_bplist(domain);
}
bool turn_off_features(KernelFiles& files, std::string& error) {
    const std::string path = "/private/var/preferences/FeatureFlags/Domain/Sharing.plist";
    if (files.set_device_file(path, sharing_features(), 0644, 0)) return true;
    error = "cannot store " + path;
    return false;
}
}

std::string feature_flags_file() {
    uint64_t hash = 0xcbf29ce484222325; // FNV-1a: a table goes with what turn_off_features stores
    for (const uint8_t byte : sharing_features()) hash = (hash ^ byte) * 0x100000001b3;
    char name[48];
    std::snprintf(name, sizeof name, "FeatureFlags-%016llx.table", static_cast<unsigned long long>(hash));
    return name;
}

std::vector<std::string> apple_languages(const DeviceSettings& settings) {
    auto languages = settings.languages;
    for (auto& language : languages) {
        // "en-GB" already names a region, "zh-Hans" names a script (four letters).
        const auto last = language.size() - (language.rfind('-') + 1);
        if (!settings.region.empty() && (language.find('-') == std::string::npos || last == 4)) language += "-" + settings.region;
    }
    return languages;
}

std::string apple_locale(const DeviceSettings& settings) {
    if (settings.region.empty()) return {};
    const std::string language = settings.languages.empty() ? "en" : settings.languages.front();
    const auto first = language.find('-');
    std::string locale = language.substr(0, first);
    if (first != std::string::npos) {
        const auto script = language.substr(first + 1, language.find('-', first + 1) - first - 1);
        if (script.size() == 4 && names_script(script, settings.region)) locale += "-" + script;
    }
    locale += "_" + settings.region;
    if (!settings.calendar.empty() && settings.calendar != "gregorian") locale += "@calendar=" + settings.calendar;
    return locale;
}

bool apply_device_settings(KernelFiles& files, const RootVolume* system, const DeviceSettings& settings, std::string& error) {
    if (!turn_off_features(files, error) || !data_is_current(files, system, error)) return false;
    // /usr/share/zoneinfo of the system volume points at /var/db/timezone/zoneinfo, which points back at the data that
    // came with the system until an update is downloaded (21D61 TimeZoneUpdates 0x1eec1874f). libsystem_c and
    // CoreFoundation (0x18779e700) take the zone's name from the target of `localtime`.
    if (system && system->find("/usr/share/zoneinfo.default")) {
        files.add_system_symlink(kTimeZone + "zoneinfo", "/usr/share/zoneinfo.default");
        if (!settings.time_zone.empty()) {
            if (!system->find("/usr/share/zoneinfo.default/" + settings.time_zone)) {
                error = "the system has no time zone " + settings.time_zone;
                return false;
            }
            files.add_system_symlink(kTimeZone + "localtime", "/var/db/timezone/zoneinfo/" + settings.time_zone);
        }
    }

    // CoreFoundation 21D61 0x1877a4d60..4e40 names the keys of the global domain.
    std::vector<CfValue> languages;
    for (auto& language : apple_languages(settings)) languages.push_back(CfValue::text(std::move(language)));
    const auto locale = apple_locale(settings);
    Preferences global{
        {"AppleLanguages", languages.empty() ? std::nullopt : std::optional(CfValue::array(std::move(languages)))},
        {"AppleLocale", locale.empty() ? std::nullopt : std::optional(CfValue::text(locale))},
        {"AppleICUForce24HourTime", enabled(settings.clock_24_hours.value_or(false))},
        {"AppleICUForce12HourTime", enabled(!settings.clock_24_hours.value_or(true))},
        {"AppleTemperatureUnit", {}}, {"AppleMetricUnits", {}}, {"AppleMeasurementUnits", {}}, {"AppleFirstWeekday", {}}};
    const auto global_value = [&](std::string_view key) -> std::optional<CfValue>& {
        return std::find_if(global.begin(), global.end(), [&](const auto& entry) { return entry.first == key; })->second;
    };
    if (!settings.temperature.empty())
        global_value("AppleTemperatureUnit") = CfValue::text(settings.temperature == "celsius" ? "Celsius" : "Fahrenheit");
    if (!settings.measurement.empty()) {
        global_value("AppleMetricUnits") = CfValue::flag(settings.measurement != "us");
        global_value("AppleMeasurementUnits") = CfValue::text(settings.measurement == "metric" ? "Centimeters" : "Inches");
    }
    if (settings.first_weekday) {
        auto days = CfValue::dictionary();
        days.set("gregorian", CfValue::number(settings.first_weekday)); // one entry for every calendar
        if (!settings.calendar.empty()) days.set(settings.calendar, CfValue::number(settings.first_weekday));
        global_value("AppleFirstWeekday") = std::move(days);
    }

    // libAccessibility 21D61: 0x194a7bbd8 reads the text size, 0x194a7b594 the others.
    std::optional<CfValue> size;
    if (!settings.text_size.empty()) size = CfValue::text("UICTContentSizeCategory" + settings.text_size);
    return store(files, ".GlobalPreferences", global, error) &&
           store(files, "com.apple.UIKit", {{"UIPreferredContentSizeCategoryName", size}}, error) &&
           store(files, "com.apple.Accessibility", {{"EnhancedTextLegibilityEnabled", enabled(settings.bold_text)},
                                                   {"DarkenSystemColors", enabled(settings.increase_contrast)},
                                                   {"ReduceMotionEnabled", enabled(settings.reduce_motion)}}, error) &&
           // The page about sliding over the keys covers the first keyboard of a phone until its owner has read it
           // (TIDidShowContinuousPathIntroductionPreference). Every App has a device of its own here.
           store(files, "com.apple.keyboard.preferences", {{"DidShowContinuousPathIntroduction", CfValue::flag(true)}}, error);
}

// TextInputUI 21D61 takes the keys of its keyboards from KBLayouts_<DeviceClass>.dat (0x1922faa9c). The system of an iPhone
// only has those of iPhones, so an iPad got an empty keyboard from it. The small keyboard that floats on an iPad is the one
// of an iPhone (_UIKeyboardGetKBStarName 0x18aa69758 takes the idiom of a phone for it): its keys are there, and that is
// the keyboard this device starts with, as after a pinch on a full one (KeyboardIsFloating, TextInput 0x19213bef4). Its user
// can put it at the edge of the screen, where the same keys are wider, and that stays.
bool provide_keyboard_layouts(KernelFiles& files, const RootVolume* system, const IPADisplayConfig& display, std::string& error) {
    const std::string layouts = "/System/Library/PrivateFrameworks/TextInputUI.framework/KBLayouts_";
    if (!system || display.user_interface_idiom != 1 || system->find(layouts + "iPad.dat") || !system->find(layouts + "iPhone.dat")) return true;
    if (!files.add_system_symlink(layouts + "iPad.dat", "KBLayouts_iPhone.dat")) {
        error = "cannot provide " + layouts + "iPad.dat";
        return false;
    }
    const std::string domain = "com.apple.keyboard.preferences";
    const auto saved = files.read_device_file(kPreferences + domain + ".plist");
    CfValue chosen;
    std::string damaged;
    if (saved && decode_plist(saved->data(), saved->size(), chosen, damaged) && chosen.find("KeyboardIsFloating")) return true;
    return store(files, domain, {{"KeyboardIsFloating", CfValue::flag(true)}}, error);
}

bool provide_camera_model(KernelFiles& client, KernelFiles& scene, const RootVolume* system, const IPADisplayConfig& display, bool hd) {
    // 21D61 FigCaptureGetModelSpecificName (0x1a7d44a58) and resource lookup
    // (0x1a7d44c40). A supplemental vnode also creates missing parent directories.
    if (!system) return false;
    std::string model = display.hardware_model;
    if (model.ends_with("AP")) model.resize(model.size() - 2);
    else if (model.ends_with("DEV")) model.resize(model.size() - 3);
    if (model.empty() || model.find_first_of("/\\.") != std::string::npos) return false;
    const std::string root = "/System/Library/PrivateFrameworks/CMCapture.framework";
    const std::string name = "/AVCaptureSession.plist";
    if (!system->find(root)) return false;
    const auto path = root + "/" + model + name;
    // The display profile may have no resources in this system volume.
    // The audio hardware still comes from the D84AP tree (device_tree.cpp).
    // Preserve its non-video devices and movie settings for those profiles.
    const auto original = system->find(path) ? path :
                          system->find(root + "/D84" + name) ? root + "/D84" + name :
                          system->find(root + "/iOS" + name) ? root + "/iOS" + name :
                          system->find(root + "/Default" + name) ? root + "/Default" + name : root + name;
    using V = CfValue;
    auto config = V::dictionary();
    if (auto entry = system->find(original)) {
        std::string error;
        if (entry->type != RootVolume::Type::File ||
            !decode_plist(system->data(*entry), entry->size, config, error) ||
            config.type != V::Type::Dictionary) return false;
    }
    auto camera = [hd](const char* position) {
        auto sensors = V::dictionary(), videos = V::dictionary(), presets = V::dictionary();
        auto common = V::dictionary();
        common.set("MinFrameRate", V::number(30)).set("MaxFrameRate", V::number(30));
        auto mode = [&](const char* key, int w, int h, const char* name) {
            sensors.set(key, V::dictionary().set("SensorWidth", V::number(w)).set("SensorHeight", V::number(h))
                                            .set("MaxFrameRate", V::number(30)));
            videos.set(key, V::dictionary().set("Width", V::number(w)).set("Height", V::number(h))
                      .set("CaptureStreamFormat", V::text(key)).set("PixelFormatType", V::text("420v"))
                      .set("CaptureStillsFromVideoStream", V::flag(false)));
            auto preset = common;
            preset.set("DeviceFormat", V::text(key));
            presets.set(name, preset);
            return preset;
        };
        auto high = mode("VGA", 640, 480, "AVCaptureSessionPreset640x480");
        if (hd) high = mode("720p30", 1280, 720, "AVCaptureSessionPreset1280x720");
        // D84 MultiStream uses DeviceFormat for Photo. The driver
        // provides a StillImage output at the sensor's actual size.
        presets.set("Common", common.set("VideoCodec", V::text("avc1")))
               .set("AVCaptureSessionPresetHigh", high).set("AVCaptureSessionPresetPhoto", high);
        auto modes = V::dictionary();
        modes.set("FigCaptureStreamFormats", sensors).set("AVCaptureDeviceFormats", videos).set("AVCaptureSessionPresets", presets);
        auto device = V::dictionary();
        device.set("mediaType", V::text("vide")).set("uniqueName", V::text(position)).set("MultiStream", modes);
        // Manual exposure and white balance default to true (0x1a7e4de3c, 0x1a7e4dfcc).
        for (auto key : {"hasFlash", "hasTorch", "hasAutoFocus", "manualExposureSupported", "manualWhiteBalanceSupported"})
            device.set(key, V::flag(false));
        return device;
    };
    auto devices = V::array({camera("Back Camera"), camera("Front Camera")});
    if (const auto* before = config.find("AVCaptureDevices")) {
        if (before->type != V::Type::Array) return false;
        for (const auto& item : before->items) {
            const auto* media = item.find("mediaType");
            if (!media || (media->string != "vide" && media->string != "pcld")) devices.items.push_back(item);
        }
    }
    config.set("AVCaptureDevices", std::move(devices)).set("AVCaptureDeviceCommonSettings", V::dictionary());
    auto data = encode_bplist(config);
    if (data.empty()) return false;
    client.add_file(path, data);
    scene.add_file(path, std::move(data));
    return true;
}

// libMobileGestalt 21D61 answers the six main-screen-* questions from one of 24 bytes, oBbtJ8x+s1q0OkaiocPuog. Its row of
// the question table (0x1dfc69730) has the flag "ask the helper" (0x1a), so a process never works it out: it takes it
// from this file, which MobileGestaltHelper writes, or asks com.apple.mobilegestalt.xpc again every time.
// The reader (0x1a119f34c) ignores the whole file unless CacheVersion is the ProductBuildVersion of the system
// (0x1a119f5e4), CacheUUID the constant of that library (0x1dfc42010) and CacheData 5598 bytes long (0x1a119f634): 622 slots
// of 8 bytes and 622 bytes that tell which of them hold an answer. All zero: none does, every other question is answered
// as without the file.
bool provide_screen_answers(KernelFiles& files, const RootVolume* system, const IPADisplayConfig& display, bool camera, std::string& error) {
    if (!system || !display.width_points || (display.scale != 2 && display.scale != 3)) return true;
    const auto version = system_version(system);
    const auto* build = version.find("ProductBuildVersion");
    // The constant and the length belong to the library of this build; ReleaseType would have to be repeated (0x1a119f3e0).
    if (!build || build->string != "21D61" || version.find("ReleaseType")) return true;

    // As the helper fills it in (0x1a1161bcc): the smaller side is the width (0x1a1162518), however the scene is turned.
    struct { uint32_t width, height, pitch; float scale, orientation; int32_t kind; } screen{};
    static_assert(sizeof screen == 24);
    screen.width = std::min(display.width_points, display.height_points) * display.scale;
    screen.height = std::max(display.width_points, display.height_points) * display.scale;
    screen.scale = float(display.scale);
    // Pixels per inch of the panels: iPad Pro 11-inch 264, iPhones 460 at 3x and 326 at 2x.
    const bool pad = display.user_interface_idiom == 1;
    screen.pitch = pad ? 264 : display.scale == 3 ? 460 : 326;
    // display-rotation of /chosen: 0 on iPhone16,2 (its own cache says 0.0). Not known for J617AP; -1 is "no answer".
    screen.orientation = pad ? -1.0f : 0.0f;
    // The table in the code of the library (0x1a1161d00..2510), by width, height, scale and pitch; -1 where it has none.
    // A size of the user's own gets -1 as well: with the identity of iPhone16,2 no such panel exists.
    struct Panel { uint32_t width, height, scale, pitch; int32_t kind; };
    static constexpr Panel panels[] = {{750, 1334, 2, 326, 8}, {1170, 2532, 3, 460, 24}, {1290, 2796, 3, 460, 31}, {1668, 2388, 2, 264, 20}};
    screen.kind = -1;
    for (const auto& panel : panels)
        if (panel.width == screen.width && panel.height == screen.height && panel.scale == display.scale && panel.pitch == screen.pitch)
            screen.kind = panel.kind;

    const auto data = [](const void* bytes, size_t size) {
        CfValue value;
        value.type = CfValue::Type::Data;
        value.data.resize(size);
        if (bytes) std::memcpy(value.data.data(), bytes, size);
        return value;
    };
    auto extra = CfValue::dictionary();
    extra.set("oBbtJ8x+s1q0OkaiocPuog", data(&screen, sizeof screen));
    auto cache = CfValue::dictionary();
    cache.set("CacheVersion", *build);
    cache.set("CacheUUID", CfValue::text("DECA4118-5097-4C9C-BF66-BDFAD978B596"));
    // 622 values, then for each whether it is known; the place of a question is in the library's table (0x1dfc42590,
    // entries of 0xa0 bytes, at +0x9a).
    auto answers = data(nullptr, 622 * 8 + 622);
    // TouchDelivery120Hz, 0x1a1174474. Touches of the host arrive at 120 Hz and above, and the cache of an iPhone16,2
    // says yes, but the library goes by the board, which it cannot name without a device tree. After a "no" the touch
    // thread of UIKit has no display link (0x18a165610, 0x18ae66c40): it hands every single touch to the main thread,
    // and a dragged page is laid out twice for one picture. After a "yes" the touches of one refresh go together.
    constexpr size_t touch_delivery = 573;
    answers.data[touch_delivery * 8] = 1;
    answers.data[622 * 8 + touch_delivery] = 1;
    // 21D61 still-camera, front-facing-camera and video-camera (table
    // 0x1dfc635b0, 0x1dfc7d370, 0x1dfc566d0, +0x9a). Presence only.
    // UIKit 0x18a6c3228 checks cameraRestriction separately.
    if (camera) for (size_t index : {64, 300, 588}) {
        answers.data[index * 8] = 1;
        answers.data[622 * 8 + index] = 1;
    }
    cache.set("CacheData", std::move(answers));
    cache.set("CacheExtra", std::move(extra));
    const std::string path = "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/"
                             "com.apple.MobileGestalt.plist";
    if (files.set_device_file(path, encode_bplist(cache), 0644, 501)) return true;
    error = "cannot store " + path;
    return false;
}
}
