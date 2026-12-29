#include "display_settings.h"
#include "display_profiles.h"
#include "scene_orientation.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#define BOOST_ALL_NO_LIB
#include <boost/json/src.hpp>
#include <boost/uuid/name_generator_sha1.hpp>
#include <boost/uuid/namespaces.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace ipa {
namespace json = boost::json;

std::filesystem::path library_directory(const std::filesystem::path& runner) {
    auto directory = std::filesystem::absolute(runner).parent_path();
    // On other computers that drive letter may belong to an empty or a locked drive, which is no reason to stop.
    std::error_code elsewhere;
    if (std::filesystem::equivalent(directory, std::filesystem::u8path(dev_build_dir), elsewhere))
        directory = std::filesystem::u8path(dev_library_dir);
    return directory;
}

static json::object read_settings(const std::filesystem::path& runner, const std::filesystem::path& override_path) {
    const auto path = override_path.empty() ? library_directory(runner) / "settings.json" : override_path;
    if (override_path.empty() && !std::filesystem::exists(path)) return {};
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open library display settings: " + path.string());
    const std::string bytes{std::istreambuf_iterator<char>(in), {}};
    return json::parse(bytes).as_object();
}

DeviceSettings load_device_settings(const std::filesystem::path& runner, const std::filesystem::path& override_path) {
    const auto settings = read_settings(runner, override_path);
    // These end up in property lists and in paths of the guest.
    const auto plain = [](const json::value& value, const char* name) {
        const std::string text(value.as_string());
        const bool path = !std::strcmp(name, "time_zone"); // "America/Argentina/Buenos_Aires", "Etc/GMT+8"
        if (text.empty() || text.size() > 64 || text.front() == '/' || text.back() == '/' || !std::all_of(text.begin(), text.end(), [&](unsigned char c) {
                return (c < 128 && std::isalnum(c)) || c == '-' || (path && (c == '/' || c == '_' || c == '+')); }))
            throw std::runtime_error(std::string("invalid device setting: ") + name);
        return text;
    };
    const auto text = [&](const char* name) {
        const auto* value = settings.if_contains(name);
        return value ? plain(*value, name) : std::string();
    };
    const auto choice = [&](const char* name, std::initializer_list<const char*> known) {
        const auto value = text(name);
        if (!value.empty() && std::find(known.begin(), known.end(), value) == known.end())
            throw std::runtime_error(std::string("invalid device setting: ") + name);
        return value;
    };
    const auto flag = [&](const char* name) {
        const auto* value = settings.if_contains(name);
        return value && value->as_bool();
    };
    DeviceSettings device;
    if (const auto* languages = settings.if_contains("languages"))
        for (const auto& language : languages->as_array()) device.languages.push_back(plain(language, "languages"));
    device.region = text("region");
    device.calendar = choice("calendar", {"gregorian", "japanese", "buddhist"});
    device.time_zone = text("time_zone");
    if (const auto clock = choice("clock", {"12", "24"}); !clock.empty()) device.clock_24_hours = clock == "24";
    device.temperature = choice("temperature", {"celsius", "fahrenheit"});
    device.measurement = choice("measurement", {"metric", "us", "uk"});
    if (const auto* day = settings.if_contains("first_weekday")) {
        device.first_weekday = int(day->as_int64());
        if (device.first_weekday < 1 || device.first_weekday > 7) throw std::runtime_error("invalid device setting: first_weekday");
    }
    device.text_size = choice("text_size", {"XS", "S", "M", "L", "XL", "XXL", "XXXL", "AccessibilityM", "AccessibilityL",
                                            "AccessibilityXL", "AccessibilityXXL", "AccessibilityXXXL"});
    device.bold_text = flag("bold_text");
    device.increase_contrast = flag("increase_contrast");
    device.reduce_motion = flag("reduce_motion");
    device.dark = choice("interface_style", {"light", "dark"}) == "dark";
    if (const auto* place = settings.if_contains("location")) {
        const auto& at = place->as_object();
        device.location = {at.at("latitude").to_number<double>(), at.at("longitude").to_number<double>()};
        if (!(std::abs(device.location->latitude) <= 90 && std::abs(device.location->longitude) <= 180))
            throw std::runtime_error("invalid device setting: location");
    }
    return device;
}

// 21D61 SpringBoardHome +[UISApplicationSupportDisplayEdgeInfo _sbh_displayEdgeInfoForScreenType:] 0x1d2f21c50. A device
// with a home button has none; SpringBoard then makes room for the status bar (0x1d395be70).
std::string scene_edges(const IPADisplayConfig& display) {
    const auto catalog = json::parse(profile_catalog).as_object();
    std::string key = "custom";
    for (const auto& [name, value] : catalog.at("profiles").as_object()) {
        const auto& profile = value.as_array();
        const auto w = uint32_t(profile[1].as_int64()), h = uint32_t(profile[2].as_int64());
        if (name != "custom" && std::minmax(w, h) == std::minmax(display.width_points, display.height_points)) key = name;
    }
    std::string text;
    for (const auto& edge : catalog.at("edges").at(key).as_array()) {
        if (!text.empty()) text += ',';
        text += std::to_string(edge.as_int64());
    }
    return text;
}

IPADisplayConfig load_display_settings(const std::filesystem::path& runner, const std::filesystem::path& override_path,
                                       const PlistStringArrays& arrays, int& scene_orientation, double& window_scale) {
    const auto settings = read_settings(runner, override_path);
    auto string_setting = [&](const char* name, const char* fallback) -> std::string {
        const auto* v = settings.if_contains(name);
        return v ? std::string(v->as_string()) : fallback;
    };
    auto int_setting = [&](const char* name, int fallback, int min, int max) -> uint32_t {
        const auto* v = settings.if_contains(name);
        auto n = v ? v->as_int64() : fallback;
        if (n < min || n > max) throw std::runtime_error(std::string("invalid display setting: ") + name);
        return uint32_t(n);
    };
    if (const auto* scale = settings.if_contains("window_scale")) {
        window_scale = scale->to_number<double>();
        if (!(window_scale >= 0.25 && window_scale <= 2.0)) throw std::runtime_error("invalid window_scale");
    }
    const auto catalog = json::parse(profile_catalog).as_object();
    const auto& profiles = catalog.at("profiles").as_object();
    auto key = string_setting("profile", "iphone13");
    // SpringBoard shows it on an iPad as an iPhone in the middle of the screen. Here the window is that iPhone.
    if (key == "ipad" && phone_only(arrays)) key = "iphone13";
    const auto* entry = profiles.if_contains(key);
    if (!entry) throw std::runtime_error("unknown display profile: " + key);
    const auto& profile = entry->as_array();
    const auto orientation = string_setting("orientation", "portrait");
    if (orientation != "portrait" && orientation != "landscape") throw std::runtime_error("invalid display orientation");
    auto w = int_setting("width", 390, 240, 2048), h = int_setting("height", 844, 240, 2048);
    if (key != "custom") { w = uint32_t(profile[1].as_int64()); h = uint32_t(profile[2].as_int64()); }
    scene_orientation = choose_scene_orientation(arrays,key == "ipad",orientation == "landscape");
    if ((scene_orientation >= 3 && w < h) || (scene_orientation <= 2 && w > h)) std::swap(w,h);
    IPADisplayConfig config{};
    config.width_points = w;
    config.height_points = h;
    config.scale = uint32_t(profile[3].as_int64());
    config.refresh_hz = int_setting("refresh_hz", 60, 24, 240);
    if (const auto* unlock = settings.if_contains("unlock_frame_rate")) config.unlock_frame_rate = unlock->as_bool();
    // One connected primary output, first configuration of this guest process.
    // 21D61 FBSDisplayConfiguration 0x1a0274b1c recognizes display id 1 as primary.
    const auto& output = catalog.at("primary").as_object();
    config.display_id = uint32_t(output.at("display_id").as_int64());
    const auto& output_name = output.at("name").as_string();
    if (output_name.size() >= sizeof config.name) throw std::runtime_error("display output name too long");
    std::memcpy(config.name, output_name.c_str(), output_name.size() + 1);
    config.configuration_seed = 1;
    config.user_interface_idiom = key == "ipad" ? 1 : 0;
    // libirecovery data/devices.txt: iPad14,3 / j617ap (11-inch M2);
    // iPhone16,2 / d84ap remains the existing phone identity.
    std::strcpy(config.product_type, key == "ipad" ? "iPad14,3" : "iPhone16,2");
    std::strcpy(config.hardware_model, key == "ipad" ? "J617AP" : "D84AP");
    auto name = std::string(profile[0].as_string());
    if (name.size() >= sizeof config.device_name) throw std::runtime_error("display profile name too long");
    std::memcpy(config.device_name, name.c_str(), name.size() + 1);
    // A stable virtual monitor identity for each profile, independent of window zoom.
    boost::uuids::name_generator_sha1 uuid(boost::uuids::ns::dns());
    auto id = boost::uuids::to_string(uuid("display." + key + ".ipaworkbench.local"));
    std::memcpy(config.unique_id, id.c_str(), id.size() + 1);
    return config;
}
} // namespace ipa
