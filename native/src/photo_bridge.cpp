// The calls of photo_bridge.h.
#include "alert.h"
#include "bridge.h"
#include "camera.h"
#include "cpu.h"
#include "guest_process.h"
#include "microphone.h"
#include "photo_library.h"
#include "../guest/shim/photo_bridge.h"
#include <algorithm>
#include <cstring>

namespace ipa {
namespace {
constexpr int64_t kInvalid = -22; // EINVAL

template <class T> bool argument(Cpu& c, T& out) { return c.x(1) == sizeof out && c.proc.mem.read(c.x(0), &out, sizeof out); }

bool text(Cpu& c, uint64_t address, uint32_t size, std::string& out) {
    if (size > 1u << 16) return false;
    out.resize(size);
    return c.proc.mem.read(address, out.data(), size);
}

// On a device containermanagerd makes the containers of the Apps on the volume that all of them use. The scene host
// answers for it, and its own file system is another one.
void device_files(Cpu& c, Process& device) {
    const auto bad = [&](const char* what) { c.fault(what, c.pc() - 4, 0); };
    const auto give = [&](const IPADeviceFile& to, std::span<const uint8_t> bytes) {
        if (bytes.size() <= to.count && !bytes.empty() && !c.proc.mem.write(to.bytes, bytes.data(), bytes.size()))
            return bad("invalid buffer for a file of the device");
        c.set_x(0, bytes.size());
    };
    constexpr int64_t kMissing = -2; // ENOENT
    IPADeviceFile from;
    std::string path;
    if (!argument(c, from) || !text(c, from.path, from.path_bytes, path) || !path.starts_with("/private/var/"))
        return bad("invalid file of the device");
    switch (from.step) {
    case IPADeviceRead: {
        const auto bytes = device.files.read_device_file(path);
        return bytes ? give(from, *bytes) : c.set_x(0, uint64_t(kMissing));
    }
    case IPADeviceList: {
        const auto names = device.files.list_device_directory(device, path);
        if (!names) return c.set_x(0, uint64_t(kMissing));
        std::vector<uint8_t> all;
        for (const auto& name : *names) all.insert(all.end(), name.c_str(), name.c_str() + name.size() + 1);
        return give(from, all);
    }
    case IPADeviceWrite: {
        std::vector<uint8_t> bytes(static_cast<size_t>(std::min<uint64_t>(from.count, 16u << 20)));
        if (bytes.size() != from.count || (from.count && !c.proc.mem.read(from.bytes, bytes.data(), bytes.size())))
            return bad("invalid file of the device");
        return c.set_x(0, uint64_t(-int64_t(device.files.save_device_file(path, std::move(bytes), from.mode, from.owner))));
    }
    case IPADeviceMake:
        return c.set_x(0, uint64_t(-int64_t(device.files.make_device_directory(device, path, from.mode, from.owner))));
    }
    bad("invalid step for a file of the device");
}
}

void photo_bridge_call(Cpu& c, uint64_t op) {
    auto& kernel = c.proc.kernel;
    const auto bad = [&](const char* what) { c.fault(what, c.pc() - 4, 0); };
    if (op == IPAAlertShow) {
        IPAAlert from;
        std::string all;
        if (!argument(c, from) || !text(c, from.text, from.text_size, all) || all.empty() || all.back()) return bad("invalid alert");
        std::vector<std::string> parts;
        for (size_t at = 0; at < all.size(); at += parts.back().size() + 1) parts.emplace_back(all.c_str() + at);
        if (parts.size() < 3 || parts.size() > 5) return bad("invalid alert");
        if (!kernel.subscribe_host_event(HostEvent::Alert, uint32_t(c.x(2)))) return bad("invalid port for the answer of an alert");
        const auto& alerts = kernel.domain().alerts;
        c.set_x(0, alerts ? alerts->begin(parts, [&kernel] { kernel.wake_host_event(HostEvent::Alert); }) : 0);
        return;
    }
    if (op == IPAAlertAnswer) {
        const auto& alerts = kernel.domain().alerts;
        const auto button = alerts ? alerts->answer(uint32_t(c.x(0)), c.x(1) == 1) : IPAAlertClosed;
        c.set_x(0, button ? uint64_t(*button) : IPAAlertOpen);
        return;
    }
    if (op == IPADeviceFiles || op == IPADeviceApp) {
        if (!c.proc.device) return bad("the files of the device are not for this process");
        return op == IPADeviceApp ? c.set_x(0, c.proc.device->pid) : device_files(c, *c.proc.device);
    }
    if (op == IPAPhotoAccess && c.x(0) == IPAAccessCamera) {
        const auto& camera = kernel.domain().camera;
        if (!c.x(1) && c.x(2) == IPACameraPresent) {
            c.set_x(0, c.proc.device && camera && kernel.domain().capture_driver ? IPACameraPresent : 0);
            return;
        }
        // Only the scene host owns the TCC listener and may present this prompt.
        auto state = c.proc.device && camera ? camera->state() : Camera::State::Denied;
        if (const auto port = uint32_t(c.x(1)); port && state == Camera::State::Unknown) {
            if (!kernel.subscribe_host_event(HostEvent::PhotoAccess, port)) return bad("invalid port for the answer of the user");
            state = camera->ask([&kernel] { kernel.wake_host_event(HostEvent::PhotoAccess); });
        }
        c.set_x(0, state == Camera::State::Allowed ? IPAPhotosAllowed : state == Camera::State::Denied ? IPAPhotosDenied : IPAPhotosUnknown);
        return;
    }
    if (op == IPAPhotoAccess && c.x(0) == IPAAccessMicrophone) {
        const auto& microphone = kernel.domain().microphone;
        auto state = microphone ? microphone->state() : Microphone::State::Denied;
        if (const auto port = uint32_t(c.x(1)); port && state == Microphone::State::Unknown) {
            if (!kernel.subscribe_host_event(HostEvent::PhotoAccess, port)) return bad("invalid port for the answer of the user");
            state = microphone->ask([&kernel] { kernel.wake_host_event(HostEvent::PhotoAccess); });
        }
        c.set_x(0, state == Microphone::State::Allowed ? IPAPhotosAllowed : state == Microphone::State::Denied ? IPAPhotosDenied : IPAPhotosUnknown);
        return;
    }
    const auto& photos = kernel.domain().photos;
    if (op == IPAPhotoAccess) {
        if (!photos) {
            c.set_x(0, IPAPhotosDenied);
            return;
        }
        const bool add_only = c.x(0) == 1;
        auto state = photos->access(add_only);
        if (const auto port = uint32_t(c.x(1)); port && state == PhotoLibrary::State::Unknown) {
            if (!kernel.subscribe_host_event(HostEvent::PhotoAccess, port)) return bad("invalid port for the answer of the user");
            state = photos->ask(add_only, [&kernel] { kernel.wake_host_event(HostEvent::PhotoAccess); });
        }
        c.set_x(0, state == PhotoLibrary::State::Allowed ? IPAPhotosAllowed : state == PhotoLibrary::State::Denied ? IPAPhotosDenied : IPAPhotosUnknown);
        return;
    }
    // The files of the PC are for the job that carries them over, which runs no code of the App.
    if (!photos || !c.proc.host_program) return bad("the folder of the photo library is not for this process");
    switch (op) {
    case IPAPhotoFiles: {
        if (const auto port = uint32_t(c.x(2))) { // first, so that no change is missed
            if (!kernel.subscribe_host_event(HostEvent::PhotoFolder, port)) return bad("invalid port for changes of the folder");
            photos->watch([&kernel] { kernel.wake_host_event(HostEvent::PhotoFolder); });
        }
        std::vector<uint8_t> records;
        if (!photos->files(records)) records.clear();
        if (records.size() <= c.x(1) && !c.proc.mem.write(c.x(0), records.data(), records.size())) return bad("invalid buffer for the photo folder");
        c.set_x(0, records.size());
        return;
    }
    case IPAPhotoRead: {
        IPAPhotoBlock block;
        std::string name;
        if (!argument(c, block) || !text(c, block.name, block.name_bytes, name) || block.count > 16u << 20) return bad("invalid read from the photo folder");
        std::vector<uint8_t> bytes(static_cast<size_t>(block.count));
        const int64_t size = photos->read(name, block.size, block.modified, block.offset, bytes.data(), bytes.size());
        if (size > 0 && !c.proc.mem.write(block.bytes, bytes.data(), size_t(size))) return bad("invalid read from the photo folder");
        c.set_x(0, uint64_t(size));
        return;
    }
    case IPAPhotoSave: {
        IPAPhotoNew from;
        std::string name;
        std::vector<uint8_t> bytes;
        if (!argument(c, from) || from.count > 16u << 20 || (from.step == IPAPhotoBegin && !text(c, from.name, from.name_bytes, name)))
            return bad("invalid file for the photo folder");
        int64_t result = kInvalid;
        if (from.step == IPAPhotoBegin) result = photos->begin(name);
        else if (from.step == IPAPhotoWrite) {
            bytes.resize(static_cast<size_t>(from.count));
            if (!c.proc.mem.read(from.bytes, bytes.data(), bytes.size())) return bad("invalid file for the photo folder");
            result = photos->write(from.file, bytes.data(), bytes.size());
        } else if (from.step == IPAPhotoKeep) {
            result = photos->keep(from.file, from.modified, bytes);
            if (result > 0 && (bytes.size() > from.count || !c.proc.mem.write(from.bytes, bytes.data(), bytes.size())))
                return bad("invalid file for the photo folder");
        } else if (from.step == IPAPhotoDrop) result = photos->drop(from.file);
        c.set_x(0, uint64_t(result));
        return;
    }
    case IPAPhotoGone: {
        std::string name;
        if (!text(c, c.x(0), uint32_t(std::min<uint64_t>(c.x(1), UINT32_MAX)), name)) return bad("invalid name for the photo folder");
        c.set_x(0, photos->gone(name));
        return;
    }
    case IPAPhotoProgress:
        photos->progress(size_t(c.x(0)), size_t(c.x(1)));
        c.set_x(0, 0);
        return;
    }
}

// From a thread of the PC to a port of the guest.
bool Kernel::subscribe_host_event(HostEvent event, uint32_t name) {
    std::lock_guard lock(mutex_);
    auto* e = entry(name);
    if (!e || !e->receive || !e->port || e->port->receiver != this) return false;
    host_ports_[size_t(event)] = e->port;
    return true;
}

void Kernel::wake_host_event(HostEvent event) {
    std::lock_guard lock(mutex_);
    const auto port = host_ports_[size_t(event)].lock();
    if (port && port->active && port->receiver == this && !process_.exiting) wake_input_port(*port, "host event");
}
}
