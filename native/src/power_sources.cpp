// The battery of the PC as the battery of the device. On a device powerd answers IOPSCopyPowerSourcesInfo, which
// UIDevice.batteryLevel and batteryState of an App read (21D61 UIKitCore __3rdParty_batteryInformationChanged
// 0x18a3764b4), and posts a notification when the values change. A PC without a battery is a full iPhone at its charger.
#include "kernel.h"
#include <algorithm>
#include <cstring>
#include <string>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace ipa {
// The property list powerd publishes, IOPSKeys.h.
std::string power_sources_property_list() {
    int percent = 100, minutes = -1;
    bool external = true, charging = false;
#ifdef _WIN32
    SYSTEM_POWER_STATUS now{};
    if (GetSystemPowerStatus(&now) && !(now.BatteryFlag & 128) && now.BatteryLifePercent <= 100) { // 128: none, 255: unknown
        percent = now.BatteryLifePercent;
        external = now.ACLineStatus == 1;
        charging = external && percent < 100 && now.BatteryFlag & 8;
        if (!external && now.BatteryLifeTime != DWORD(-1)) minutes = int(now.BatteryLifeTime / 60);
    }
#endif
    // 21D61 powerd 0x100030b3c: a client without com.apple.private.iokit.batterydataprecise gets the nearest multiple of 5.
    const int capacity = (percent + 2) / 5 * 5;
    std::string text = R"(<?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><array><dict>)";
    const auto add = [&](const char* key, const std::string& value) { text.append("<key>").append(key).append("</key>").append(value); };
    const auto string = [](const char* value) { return std::string("<string>") + value + "</string>"; };
    const auto integer = [](int value) { return "<integer>" + std::to_string(value) + "</integer>"; };
    const auto boolean = [](bool value) { return std::string(value ? "<true/>" : "<false/>"); };
    add("Type", string("InternalBattery"));
    add("Name", string("InternalBattery-0"));
    add("Transport Type", string("Internal"));
    add("Power Source ID", integer(1));
    add("Is Present", boolean(true));
    add("Current Capacity", integer(capacity));
    add("Max Capacity", integer(100));
    add("Is Charging", boolean(charging));
    if (external && percent == 100) add("Is Charged", boolean(true));
    add("Raw External Connected", boolean(external));
    add("Power Source State", string(external ? "AC Power" : "Battery Power"));
    add("Battery Provides Time Remaining", boolean(true));
    add("Time to Empty", integer(external ? 0 : minutes));
    add("Time to Full Charge", integer(charging ? -1 : 0)); // -1: still calculating
    add("LPM Active", boolean(false));
    return text += "</dict></array></plist>";
}

// notify_post of a root process, which only those may under com.apple.system. (/etc/notify.conf): the simple routine
// 1010 to notifyd (21D61 libsystem_notify 0x1b2ec0120), with the name after the header, the NDR record and its two counts.
void Kernel::post_notification(IpcDomain& domain, const char* name) {
    std::lock_guard lock(domain.mutex);
    const auto service = domain.services.find("com.apple.system.notification_center");
    if (service == domain.services.end() || !service->second || !service->second->active) return;
    auto& port = *service->second;
    const uint32_t length = uint32_t(std::strlen(name) + 1), body = 40 + (length + 3) / 4 * 4;
    const uint32_t head[]{17u << 8, body + 4, 0, 0, 0, 1010, 0, 1, 0, length};
    MachMessage message; // its trailer names the kernel, user 0
    message.bytes.resize(body + 4);
    std::memcpy(message.bytes.data(), head, sizeof head);
    std::memcpy(message.bytes.data() + sizeof head, name, length);
    queue_message(port, std::move(message));
    if (port.receiver) port.receiver->notify_event_queues(EventSource::Mach);
    domain.changed.notify_all();
}
} // namespace ipa
