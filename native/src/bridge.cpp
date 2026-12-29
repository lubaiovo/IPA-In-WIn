#include "bridge.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdlib>
#include <string>

#include "cpu.h"
#include "guest_process.h"
#include "file_picker.h"
#if defined(_WIN32)
#include "d3d12_metal.h"
#include "gpu_fence.h"
#include "metal_library.h"
#include "graphics_cache.h"
#include "d3d12_surface.h"
#include "frame_capture_pixels.h"
#include "frame_capture_file_win.h"
#include "code_signature.h"
#include "render_window.h"
#include "camera.h"
#include "shared_cache.h"
#include "../guest/capture/camera_bridge.h"
#include "../guest/shim/audio_bridge.h"
#include "vendor_identifier.h"
#include "keychain.h"
#include "certificate_trust.h"
#include "../guest/shim/picker_bridge.h"
#include "../guest/shim/photo_bridge.h"
#include "../guest/shim/service_bridge.h"
#include "../guest/shim/slot_bridge.h"
#include "network_interfaces.h"
#include "open_link.h"
#include <chrono>
#include <array>
#include <algorithm>
#include <future>
#include <mutex>
#include <vector>
#include <thread>
#include <bit>
#include <stdexcept>
#endif

namespace ipa {

namespace {
enum : uint64_t {
    kAttach = 0,  // (shim abi version) -> host abi version or 0
};
#if defined(_WIN32)
int camera_call(Cpu& c) {
    auto& p = c.proc;
    const auto& camera = p.kernel.domain().camera;
    if (!p.camera_hal || !camera || p.exiting || !c.x(1)) return -1;
    const auto caller = p.mem.region_at(c.pc() - 4);
    if (!caller || caller->tag != "mmap:/System/Library/MediaCapture/H13ISP.mediacapture" ||
        !(caller->prot & kProtExec) || (caller->prot & kProtWrite)) return -1;
    const uint64_t token = c.x(1);
    if (c.x(0) == IPACameraStop) {
        camera->stop(p.unique_id, token);
        return 1;
    }
    const auto now = int64_t(mach_ticks() * 5 / 12); // 24 MHz to 100 ns
    if (c.x(0) == IPACameraSupportsHD) return camera->supports_hd();
    if (c.x(0) == IPACameraStart || c.x(0) == IPACameraStartHD) {
        if (!camera->start(now, p.unique_id, token, c.x(0) == IPACameraStartHD)) return -1;
        if (!p.exiting) return 1;
        camera->disconnect(p.unique_id);
        return -1;
    }
    IPACameraBuffer to{};
    static_assert(sizeof to == 56);
    constexpr uint32_t video = 0x34323076, full = 0x34323066;
    if (c.x(0) != IPACameraRead || !p.mem.read(c.x(2), &to, sizeof to) ||
        !((to.width == 640 && to.height == 480) || (to.width == 1280 && to.height == 720)) ||
        (to.format != video && to.format != full)) return -1;
    for (unsigned i = 0; i < 2; ++i) {
        if (!to.plane[i] || to.stride[i] < to.width || to.stride[i] > UINT32_MAX ||
            to.plane[i] >= GuestMemory::kAddressLimit ||
            to.stride[i] * (to.height >> i) > GuestMemory::kAddressLimit - to.plane[i]) return -1;
    }
    return camera->deliver(now, p.unique_id, token, [&](const CameraFrame& frame) {
        if (frame.width != to.width || frame.height != to.height) return false;
        const auto bytes = frame.nv12(to.format == full);
        if (bytes.empty()) return false;
        auto src = bytes.data();
        for (unsigned i = 0; i < 2; ++i) {
            const size_t rows = to.height >> i;
            if (to.stride[i] == to.width) {
                if (!p.mem.write(to.plane[i], src, rows * to.width)) return false;
                src += rows * to.width;
            } else for (size_t y = 0; y < rows; ++y, src += to.width)
                if (!p.mem.write(to.plane[i] + y * to.stride[i], src, to.width)) return false;
        }
        return p.mem.store(c.x(2) + offsetof(IPACameraBuffer, pts), frame.pts);
    });
}

void write_frame(const std::filesystem::path& path, D3D12_RESOURCE_DESC desc, std::vector<uint8_t>& pixels) {
    write_capture_bmp_exclusive(path, desc, pixels);
}
bool capture_next(const Process& proc) {
    const uint64_t index = proc.presented_frames.load()+1;
    if (proc.opts.capture_frame.empty() || proc.captured_last || index < proc.opts.capture_frame_start) return false;
    // Keep the periodic budget separate, even if the first gesture comes
    // after it ran out. Count consecutive presentations, including repeats.
    if (proc.opts.capture_after_press) {
        auto left = proc.press_captures.load();
        while (left && left != UINT32_MAX)
            if (proc.press_captures.compare_exchange_weak(left, left - 1)) return true;
    }
    if (const auto interval = proc.opts.capture_frame_interval_ms) {
        // The first frame is always captured; later ones once per interval.
        const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        auto due = proc.next_capture_ms.load();
        if (proc.interval_captures.load() >= proc.opts.capture_frame_count || now < due) return false;
        if (!proc.next_capture_ms.compare_exchange_strong(due, now + interval)) return false;
        ++proc.interval_captures;
        return true;
    }
    const uint64_t offset = index - proc.opts.capture_frame_start;
    return offset % proc.opts.capture_frame_step == 0 && offset / proc.opts.capture_frame_step < proc.opts.capture_frame_count;
}
struct FrameReadback {
    explicit FrameReadback(Process& proc)
        : save(capture_next(proc)), hash(proc.opts.frame_hashes && !proc.opts.frame_timings.empty()),
          sample(proc.opts.frame_changes) {}
    bool save, hash, sample;
    std::vector<uint8_t> pixels;
    double changed = -1;
    std::vector<uint8_t>* output() { return save || hash ? &pixels : nullptr; }
    double* change() { return sample ? &changed : nullptr; }

    // Hash top-down RGB after compositing. Alpha is ignored by the swap
    // chain. Include dimensions alongside the digest to distinguish a resize
    // that leaves the packed pixels unchanged. Preserve original BMP bytes.
    std::string columns(const D3D12_RESOURCE_DESC& desc) {
        const bool rgba = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        const bool bgra = desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        if ((!rgba && !bgra) || pixels.empty() || pixels.size() != desc.Width * desc.Height * 4)
            throw std::runtime_error("frame hash requires a complete RGBA8 or BGRA8 readback");
        const auto begin = std::chrono::steady_clock::now();
        const size_t bytes = pixels.size() / 4 * 3;
        std::vector<uint8_t> kept;
        if (save) kept.resize(bytes);
        uint8_t* dst = save ? kept.data() : pixels.data();
        for (size_t i = 0, j = 0; i < pixels.size(); i += 4, j += 3) {
            const auto r = pixels[i + (rgba ? 0 : 2)], g = pixels[i+1], b = pixels[i + (rgba ? 2 : 0)];
            dst[j] = r; dst[j+1] = g; dst[j+2] = b;
        }
        const auto digest = sha256({dst, bytes});
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin).count();
        std::string extra = "," + std::to_string(desc.Width) + "," + std::to_string(desc.Height) + ",";
        constexpr char hex[] = "0123456789abcdef";
        for (const auto byte : digest) { extra += hex[byte >> 4]; extra += hex[byte & 15]; }
        return extra + "," + std::to_string(us);
    }
};
void record_frame(Process& proc, bool metal, std::chrono::steady_clock::time_point begin, double accepted,
                  D3D12_RESOURCE_DESC desc, FrameReadback& readback) {
    const auto end = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(end - begin).count();
    const auto index = ++proc.presented_frames;
    if (index == 1) {
        proc.first_present_us = elapsed;
        LARGE_INTEGER ticks, frequency;
        QueryPerformanceCounter(&ticks);
        QueryPerformanceFrequency(&frequency);
        if (proc.opts.runner_start_qpc_us)
            proc.first_present_after_start_us = static_cast<int64_t>(double(ticks.QuadPart) / double(frequency.QuadPart) * 1.0e6) -
                                                proc.opts.runner_start_qpc_us;
        if (proc.render_window) proc.render_window->first_frame();
    }
    if (proc.frame_summary)
        proc.frame_summary->record(stderr, metal, static_cast<int64_t>(accepted*1.0e6), elapsed,
                                   proc.opts.runner_start_qpc_us);
    if (!readback.pixels.empty()) standardize_capture_preview(desc, readback.pixels);
    if (!proc.opts.frame_timings.empty()) {
        // DXGI acceptance is measured before CPU pixel readback. Keep every
        // frame available to the offscreen driver even on an external timeout.
        if (!proc.timing_stream) {
            proc.timing_stream.reset(_wfopen(proc.opts.frame_timings.c_str(),L"wbx"));
            if (!proc.timing_stream) throw std::runtime_error("cannot create new frame timings file");
            if (std::fprintf(proc.timing_stream.get(),"frame,source,dxgi_present_us,host_work_us,captured,compile_us,schedule_us,complete_us,resources_us,draw_calls,shared_buffers,upload_bytes,changed%s\n",
                             readback.hash ? ",width,height,rgb_sha256,hash_us" : "") < 0)
                throw std::runtime_error("cannot write frame timings header");
        }
        const auto costs = proc.metal ? proc.metal->timings : MetalGraphics::Timings{};
        const auto extra = readback.hash ? readback.columns(desc) : std::string{};
        if (std::fprintf(proc.timing_stream.get(),"%llu,%s,%lld,%lld,%d,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%.5f%s\n",
                static_cast<unsigned long long>(index),metal ? "CAMetalLayer" : "UIWindow",
                static_cast<long long>(accepted*1.0e6),static_cast<long long>(elapsed),int(readback.save),
                costs.compile_us,costs.schedule_us,costs.complete_us,costs.resources_us,costs.draw_calls,
                costs.shared_buffers,costs.upload_bytes,readback.changed,extra.c_str()) < 0 ||
            std::fflush(proc.timing_stream.get()) != 0) throw std::runtime_error("cannot write frame timings");
        if (proc.metal) proc.metal->timings = {};
    }
    if (!readback.save || readback.pixels.empty()) return;
    auto path = proc.opts.capture_frame;
    if (index > 1)
        path.replace_filename(path.stem().wstring() + L"-" + std::to_wstring(index) + L".bmp");
    write_frame(path, desc, readback.pixels);
    proc.last_captured_frame = index;
    proc.captured_frames.push_back({metal, std::chrono::duration_cast<std::chrono::microseconds>(
        end - proc.frame_epoch).count(), elapsed});
}

WindowOverlay& window_overlay(Process& proc) {
    if (!proc.window_overlay) {
        proc.window_overlay = std::make_unique<WindowOverlay>();
        const auto& display = proc.opts.display;
        proc.window_overlay->display_width = (proc.scene_width ? proc.scene_width : display.width_points) * display.scale;
        proc.window_overlay->display_height = (proc.scene_height ? proc.scene_height : display.height_points) * display.scale;
    }
    return *proc.window_overlay;
}

std::unique_ptr<MetalGraphics> open_metal(uint32_t pid, bool prewarm = false) {
    auto metal = std::make_unique<MetalGraphics>(pid);
    // Service devices must never replace the public library.
    if (graphics_cache::preparing) {
        if (prewarm) metal->open_pipeline_library(graphics_cache::common(), true);
    } else if (prewarm) {
        metal->open_pipeline_library(graphics_cache::local(), true, graphics_cache::common(), shader_cache_directory());
    } else {
        metal->open_pipeline_library(graphics_cache::local());
    }
    return metal;
}

// IPA_METAL_COST: the time of each bridge operation, summed until the next
// present and printed there for the first frames, the slowest operations first.
class MetalCost {
public:
    explicit MetalCost(uint64_t op) : op_(op) {
        static const bool enabled = std::getenv("IPA_METAL_COST") != nullptr;
        if ((active_ = enabled && op < 128)) start_ = std::chrono::steady_clock::now();
    }
    ~MetalCost() {
        if (!active_) return;
        static std::mutex mutex;
        static std::array<std::pair<double, unsigned>, 128> sums{};
        static unsigned frames = 0;
        std::lock_guard lock(mutex);
        auto& sum = sums[op_];
        sum.first += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start_).count();
        ++sum.second;
        if (op_ != IPAMetalPresent || ++frames > 8) return;
        std::vector<unsigned> order;
        for (unsigned i = 0; i < sums.size(); ++i) if (sums[i].first >= 0.2) order.push_back(i);
        std::sort(order.begin(), order.end(), [&](unsigned a, unsigned b) { return sums[a].first > sums[b].first; });
        std::string text;
        for (auto i : order) {
            char item[64];
            std::snprintf(item, sizeof item, " op%u=%.1fms/%u", i, sums[i].first, sums[i].second);
            text += item;
        }
        std::fprintf(stderr, "[metal-cost] present=%u%s\n", frames, text.c_str());
        sums = {};
    }
    MetalCost(const MetalCost&) = delete;
private:
    uint64_t op_;
    bool active_ = false;
    std::chrono::steady_clock::time_point start_;
};

void metal_call(Cpu& c, uint64_t op) {
    if (!c.proc.shim_attached) throw std::runtime_error("Metal bridge without attached IPAShim");
    const MetalCost cost(op);
    static const bool trace_locks = std::getenv("IPA_METAL_LOCK_TIMING") != nullptr;
    const auto waiting = trace_locks ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const bool composes = op == IPAMetalFilteredOverlayLayers || op == IPAMetalOverlayLayers || op == IPAMetalOverlayTexture ||
                          (op == IPAMetalPresent && !(c.x(2) & 1));
    std::unique_lock order(c.proc.present_mutex, std::defer_lock);
    if (composes) order.lock();
    const auto ordered = trace_locks ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::unique_lock lock(c.proc.metal_mutex);
    // Releasing the displayed layer or turning it into an upper layer
    // also detaches the swap chain. Never race an unlocked finish or
    // snapshot. Drop the device lock before joining the frame queue.
    if (!composes && (op == IPAMetalPresent || op == IPAMetalRelease) &&
        c.proc.window_layer && c.proc.window_layer == c.x(0)) {
        lock.unlock();
        order.lock();
        lock.lock();
    }
    if (GpuCall::cancelled()) throw GpuCancelled();
    const auto locked = trace_locks ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    // The frame before this one still reads the pictures that are replaced here.
    if (composes && c.proc.metal && c.proc.window_layer) c.proc.metal->finish_frame(c.proc.window_layer, lock);
    const auto acquired = trace_locks ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (!c.proc.metal) {
        if (c.proc.metal_ahead.valid()) {
            c.proc.metal_ahead.get();
            c.proc.metal = std::move(c.proc.opened_metal);
        } else c.proc.metal = open_metal(c.proc.pid);
        if (trace_locks)
            std::fprintf(stderr,"[metal-adapter] pid=%u name=\"%s\" luid=0x%016llx\n",
                (unsigned)c.proc.pid,c.proc.metal->adapter_name().c_str(),
                (unsigned long long)c.proc.metal->adapter_id());
    }
    auto& gpu = *c.proc.metal;
    const bool profile = !c.proc.opts.frame_timings.empty() && op != IPAMetalPresent;
    gpu.measure_submissions = profile;
    const auto start = profile ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    // IPA_METAL_TRACE: one line per bridge call (process, operation, arguments, result).
    static const bool trace_calls = std::getenv("IPA_METAL_TRACE") != nullptr;
    const uint64_t arguments[3] = {c.x(0), c.x(1), c.x(2)};
    uint64_t result = 0;
    switch (op) {
    case IPAMetalWideDrawable:
        if (!c.proc.shim_wide_color) throw std::invalid_argument("wide drawable without negotiation");
        if (!c.x(0)) result = gpu.supports_xr();
        else gpu.set_drawable_space(c.x(0), c.x(1));
        break;
    case IPAMetalDeviceName: {
        const auto& name = gpu.adapter_name();
        if (c.x(1) < name.size()+1 || !c.proc.mem.write(c.x(0), name.c_str(), name.size()+1))
            throw std::invalid_argument("invalid MTLDevice name buffer");
        if (c.x(2) && !c.proc.mem.store(c.x(2), uint32_t(metal_patch_stages_available())))
            throw std::invalid_argument("invalid MTLDevice patch capability buffer");
        result = kAcceleratorRegistryID;
        break;
    }
    case IPAMetalNewQueue: result = gpu.new_queue(); break;
    case IPAMetalFilteredOverlayLayers:
    case IPAMetalOverlayLayers:
    case IPAMetalOverlayTexture: {
        auto& proc = c.proc;
        static const bool trace_overlay = std::getenv("IPA_TRACE_OVERLAY") != nullptr;
        using Clock = std::chrono::steady_clock;
        const auto stamp = [] { return trace_overlay ? Clock::now() : Clock::time_point{}; };
        const auto entry = stamp();
        unsigned snapshots = 0, backdrops = 0;
        uint64_t copies = 0, uploads = 0, unchanged = 0;
        std::array<MetalGraphics::OverlaySnapshot, 128> batch;
        const auto snapshot = [&](uint64_t texture, WindowOverlay& dst) {
            batch[snapshots++] = {texture, &dst};
        };
        auto& composite = window_overlay(proc);
        if (op != IPAMetalOverlayTexture) {
            if (!c.x(1) || c.x(1) > 128) throw std::invalid_argument("GPU overlay layer count");
            std::vector<IPAFilteredOverlayLayer> layers(size_t(c.x(1)));
            if (op == IPAMetalFilteredOverlayLayers) {
                if (!proc.mem.read(c.x(0),layers.data(),layers.size()*sizeof(layers[0])))
                    throw std::invalid_argument("GPU filtered overlay address");
            } else {
                std::vector<IPAMetalOverlayLayer> plain(layers.size());
                if (!proc.mem.read(c.x(0),plain.data(),plain.size()*sizeof(plain[0])))
                    throw std::invalid_argument("GPU overlay layers address");
                for (size_t i=0; i<plain.size(); ++i) layers[i].plane = plain[i];
            }
            composite.layers.resize(layers.size());
            composite.rgba.clear(); composite.texture.Reset();
            for (size_t i = 0; i < layers.size(); ++i) {
                const auto& effect = layers[i];
                const auto& data = effect.plane;
                auto& target = composite.layers[i];
                const bool same_kind = target.backdrop == (effect.backdrop == 1) &&
                                       target.masked == (effect.backdrop == 2);
                if (effect.backdrop > 2 || (effect.backdrop == 2 && (!data.texture || op != IPAMetalFilteredOverlayLayers)))
                    throw std::invalid_argument("GPU overlay plane kind");
                if (effect.backdrop == 1 && (data.texture || !std::isfinite(effect.sigma_x) || !std::isfinite(effect.sigma_y) ||
                    effect.sigma_x < 0 || effect.sigma_y < 0 || !std::isfinite(effect.saturation) ||
                    !std::isfinite(effect.curve[0]) || !std::isfinite(effect.curve[1]) || !std::isfinite(effect.curve[2]) ||
                    !std::isfinite(effect.curve[3]) || !std::isfinite(effect.curve_amount) || !std::isfinite(effect.brightness)))
                    throw std::invalid_argument("invalid backdrop filter parameters");
                if (effect.color_matrix_mode > 2 || effect.reserved ||
                    (effect.color_matrix_mode && (effect.backdrop != 1 || effect.saturation != 1 ||
                     effect.curve_amount != 0 || effect.brightness != 0)))
                    throw std::invalid_argument("invalid backdrop color matrix mode");
                for (float value : effect.color_matrix)
                    if (!std::isfinite(value)) throw std::invalid_argument("invalid backdrop color matrix coefficients");
                target.backdrop = effect.backdrop == 1;
                backdrops += target.backdrop;
                target.masked = effect.backdrop == 2; // a drawable shown through the bitmap's coverage
                // Every slot update replaces the mode, including a return to
                // legacy or plain planes after a matrix backdrop used the slot.
                target.color_matrix_mode = effect.color_matrix_mode;
                std::copy(std::begin(effect.color_matrix), std::end(effect.color_matrix), std::begin(target.color_matrix));
                target.sigma_x = effect.sigma_x; target.sigma_y = effect.sigma_y; target.saturation = effect.saturation;
                if (op == IPAMetalFilteredOverlayLayers) {
                    std::copy(std::begin(effect.curve), std::end(effect.curve), std::begin(target.curve));
                    target.curve_amount = effect.curve_amount; target.brightness = effect.brightness;
                }
                const float* crop = effect.crop;
                if (op != IPAMetalFilteredOverlayLayers || (!crop[0] && !crop[1] && !crop[2] && !crop[3])) {
                    target.crop[0] = target.crop[1] = 0; target.crop[2] = target.crop[3] = 1;
                } else {
                    for (int k = 0; k < 4; ++k)
                        if (!std::isfinite(crop[k]) || crop[k] < 0 || crop[k] > 1.0001f) throw std::invalid_argument("GPU overlay crop");
                    if (crop[2] <= 0 || crop[3] <= 0 || crop[0] + crop[2] > 1.0001f || crop[1] + crop[3] > 1.0001f)
                        throw std::invalid_argument("GPU overlay crop");
                    std::copy(crop, crop + 4, std::begin(target.crop));
                }
                if (!std::isfinite(data.x) || !std::isfinite(data.y) || !std::isfinite(data.width) || !std::isfinite(data.height) ||
                    data.x < 0 || data.y < 0 || data.width <= 0 || data.height <= 0 ||
                    data.x + data.width > 1.0001f || data.y + data.height > 1.0001f)
                    throw std::invalid_argument("GPU overlay layer rectangle");
                target.x = data.x; target.y = data.y; target.span_x = data.width; target.span_y = data.height;
                if (data.texture && !target.masked) target.rgba.clear();
                if (data.texture) snapshot(data.texture,target);
                if (!data.texture || target.masked) {
                    if (data.bitmap.bytes) {
                        if (!data.bitmap.width || !data.bitmap.height || data.bitmap.width > 16384 || data.bitmap.height > 16384)
                            throw std::invalid_argument("GPU overlay layer bitmap size");
                        const size_t bytes = size_t(data.bitmap.width)*data.bitmap.height*4;
                        // A CALayer contents object may be mutable or shared.
                        // Compare the rendered bytes under the guest map lock,
                        // never the object address. The bitmap revision also
                        // controls the cached scissor for normal RGBA planes.
                        bool changed = true;
                        if (same_kind && target.width == data.bitmap.width && target.height == data.bitmap.height &&
                            target.rgba.size() == bytes && target.bitmap_revision) {
                            const auto update = proc.mem.refresh(data.bitmap.bytes,target.rgba.data(),bytes);
                            if (!update) throw std::invalid_argument("GPU overlay layer bitmap address");
                            changed = *update;
                        } else {
                            target.rgba.resize(bytes);
                            if (!proc.mem.read(data.bitmap.bytes,target.rgba.data(),bytes))
                                throw std::invalid_argument("GPU overlay layer bitmap address");
                        }
                        if (changed) {
                            target.width = data.bitmap.width; target.height = data.bitmap.height;
                            target.bitmap_revision = ++composite.bitmap_revision;
                            uploads += bytes;
                        } else unchanged += bytes;
                    } else if ((target.texture && !target.masked) || target.rgba.empty()) throw std::invalid_argument("GPU overlay bitmap cache miss");
                    if (!target.masked) target.texture.Reset();
                }
            }
            ++composite.revision;
        } else {
            composite.layers.clear();
            if (c.x(1)) {
                const auto data = proc.mem.load<IPAMetalOverlayBitmap>(c.x(1));
                if (!data || data->width > 16384 || data->height > 16384 ||
                    ((!data->bytes || !data->width || !data->height) && (data->bytes || data->width || data->height)))
                    throw std::invalid_argument("GPU overlay bitmap descriptor");
                auto& overlay = *proc.window_overlay;
                overlay.rgba.resize(size_t(data->width)*data->height*4);
                if (data->bytes && !proc.mem.read(data->bytes,overlay.rgba.data(),overlay.rgba.size()))
                    throw std::invalid_argument("GPU overlay bitmap address");
                overlay.width = data->width;
                overlay.height = data->height;
                ++overlay.bitmap_revision;
                uploads += overlay.rgba.size();
            }
            snapshot(c.x(0),*proc.window_overlay);
        }
        const auto copying = stamp();
        gpu.snapshot_overlays({batch.data(), snapshots},lock);
        const auto copy_time = stamp() - copying;
        if (trace_overlay) {
            for (unsigned i = 0; i < snapshots; ++i) {
                const auto desc = batch[i].target->texture->GetDesc();
                copies += desc.Width * desc.Height * 4;
            }
        }
        if (proc.window_layer && !proc.overlay_held) {
            const auto begin = std::chrono::steady_clock::now();
            FrameReadback readback(proc);
            double time;
            auto desc = gpu.present(proc.window_layer,0,proc.render_window.get(),
                                    readback.output(),time,lock,proc.window_overlay.get(),readback.change());
            const auto presented = stamp();
            record_frame(proc,false,begin,time,desc,readback);
            if (trace_overlay) {
                const auto us = [](auto d) { return std::chrono::duration_cast<std::chrono::microseconds>(d).count(); };
                std::fprintf(stderr, "[overlay] pid=%u frame=%llu slots=%zu textures=%u backdrops=%u copy_bytes=%llu upload_bytes=%llu prepare_us=%lld copy_us=%lld present_us=%lld record_us=%lld capture=%d hash=%d unchanged_bytes=%llu\n",
                    unsigned(proc.pid), (unsigned long long)proc.presented_frames.load(),
                    composite.layers.empty() ? size_t(1) : composite.layers.size(), snapshots, backdrops,
                    (unsigned long long)copies, (unsigned long long)uploads,
                    (long long)us(begin - entry - copy_time), (long long)us(copy_time),
                    (long long)us(presented - begin), (long long)us(Clock::now() - presented),
                    int(readback.save), int(readback.hash), (unsigned long long)unchanged);
            }
        }
        break;
    }
    case IPAMetalBufferLayout:
        if (!c.proc.mem.store(c.x(1), gpu.buffer_layout(c.x(0)))) throw std::invalid_argument("MTLSizeAndAlign result");
        break;
    case IPAMetalTextureLayout: {
        auto desc = c.proc.mem.load<IPAMetalTextureDescriptor>(c.x(0));
        if (!desc || !c.proc.mem.store(c.x(1), gpu.texture_layout(*desc))) throw std::invalid_argument("MTLTexture heap layout");
        break;
    }
    case IPAMetalNewHeap: // (size, MTLHeapType: 0 automatic, 1 placement)
        if (c.x(1) > 1) throw std::invalid_argument("MTLHeapType " + std::to_string(c.x(1)));
        result = gpu.new_heap(c.x(0), c.x(1) == 1, &lock);
        break;
    case IPAMetalDiscard: gpu.discard(c.x(0), c.proc.mem); break;
    case IPAMetalNewPipeline: {
        auto info = c.proc.mem.load<IPAMetalPipelineInfo>(c.x(0));
        if (!info) throw std::invalid_argument("MTLRenderPipelineDescriptor bridge address");
        result = gpu.new_pipeline(*info, &lock);
        break;
    }
    case IPAMetalCompileLibrary: result = compile_metal_library(gpu, c.proc.mem, c.x(0), lock); break;
    case IPAMetalOpenLibrary: result = open_metal_library(gpu, c.proc.mem, c.x(0), c.x(1)); break;
    case IPAMetalOpenLibraryFile: result = open_metal_library_file(gpu, c.proc.files, int(c.x(0))); break;
    case IPAMetalStitchLibrary: result = stitch_metal_library(gpu, c.proc.mem, c.x(0), c.x(1)); break;
    case IPAMetalFindFunction: result = find_metal_function(gpu, c.proc.mem, c.x(0), c.x(1), c.x(2)); break;
    case IPAMetalFunctionName: result = metal_function_name(gpu, c.proc.mem, c.x(0), c.x(1), c.x(2)); break;
    case IPAMetalTranslateFunction: result = translate_metal_function(gpu, c.proc.mem, c.x(0), lock); break;
    case IPAMetalArgumentLayout: result = metal_argument_layout(gpu, c.proc.mem, c.x(0)); break;
    case IPAMetalFunctionArguments: result = metal_function_arguments(gpu, c.proc.mem, c.x(0)); break;
    case IPAMetalFunctionConstants: result = metal_function_constants(gpu, c.proc.mem, c.x(0)); break;
    case IPAMetalStageAttributes: result = metal_stage_attributes(gpu, c.proc.mem, c.x(0)); break;
    case IPAMetalFunctionReturnType: result = metal_function_return_type(gpu, c.proc.mem, c.x(0), c.x(1)); break;
    case IPAMetalFunctionStitchingArguments: result = metal_function_stitching_arguments(gpu, c.proc.mem, c.x(0)); break;
    case IPAMetalPrepareCompute: gpu.prepare_compute(c.x(0), &lock); break;
    case IPAMetalComputeWidth: result = metal_compute_width(gpu, c.proc.mem, c.x(0), c.x(1)); break;
    case IPAMetalMaxBufferLength: result = gpu.max_buffer_length(); break;
    case IPAMetalAdapterMemorySize:
        if (c.x(0) > 2) throw std::invalid_argument("MTLDevice memory capacity kind");
        result = c.x(0) == 2 ? gpu.allocated_size() : c.x(0) ? gpu.dedicated_memory_size() : gpu.shared_memory_size();
        break;
    case IPAMetalNewSampler: {
        auto info = c.proc.mem.load<IPAMetalSamplerInfo>(c.x(0));
        if (!info) throw std::invalid_argument("invalid MTLSamplerDescriptor");
        result = gpu.new_sampler(*info);
        break;
    }
    case IPAMetalNewDepthStencil: {
        auto info = c.proc.mem.load<IPAMetalDepthInfo>(c.x(0));
        if (!info) throw std::invalid_argument("invalid MTLDepthStencilDescriptor");
        result = gpu.new_depth_stencil(*info);
        break;
    }
    case IPAMetalHeapMetric: result = gpu.heap_metric(c.x(0), c.x(1), c.x(2)); break;
    case IPAMetalHeapBuffer: result = gpu.new_buffer(c.x(1), c.x(2), 0, c.proc.mem, c.x(0)); break;
    case IPAMetalHeapTexture: {
        auto desc = c.proc.mem.load<IPAMetalTextureDescriptor>(c.x(1));
        if (!desc) throw std::invalid_argument("MTLHeap texture descriptor");
        result = gpu.create_texture(*desc, c.x(0));
        break;
    }
    case IPAMetalPlaceResource: {
        auto placed = c.proc.mem.load<IPAMetalPlacedResource>(c.x(2));
        if (!placed) throw std::invalid_argument("MTLHeap placed resource request");
        result = placed->length ? gpu.new_buffer(placed->length, placed->contents, 0, c.proc.mem, c.x(0), c.x(1))
                                : gpu.create_texture(placed->texture, c.x(0), c.x(1));
        break;
    }
    case IPAMetalMakeAliasable: gpu.make_aliasable(c.x(0)); break;
    case IPAMetalNewBuffer:
        result = gpu.new_buffer(c.x(0), c.x(1), c.x(2), c.proc.mem, 0, MetalGraphics::kAutomaticPlacement, &lock);
        break;
    case IPAMetalNewMappedBuffer: {
        uint64_t contents = 0;
        result = gpu.new_mapped_buffer(c.x(0), contents, c.proc.mem, &lock);
        if (result && !c.proc.mem.store(c.x(1), contents)) throw std::invalid_argument("MTLBuffer contents result");
        break;
    }
    case IPAMetalComplete: {
        const auto times = gpu.complete(c.x(0) & ~IPAMetalTicketWritesShared, c.proc.mem, &lock);
        if (!c.proc.mem.store(c.x(1), times)) throw std::invalid_argument("MTLCommandBuffer GPU times result");
        break;
    }
    case IPAMetalSchedule:
    case IPAMetalSubmit:
    case IPAMetalSubmitTransfers: {
        auto stride = op == IPAMetalSubmit ? sizeof(IPAMetalCommandV1) : sizeof(IPAMetalCommand);
        if (c.x(2) > SIZE_MAX / sizeof(IPAMetalCommand)) throw std::length_error("Metal command count");
        size_t bytes = size_t(c.x(2)) * stride;
        if (bytes && !c.proc.mem.check(c.x(1), bytes, kProtRead)) throw std::invalid_argument("invalid Metal command list");
        std::vector<IPAMetalCommand> commands(size_t(c.x(2)));
        if (op == IPAMetalSubmit) {
            for (size_t i=0; i<commands.size(); ++i)
                if (!c.proc.mem.read(c.x(1)+i*stride, &commands[i], stride)) throw std::invalid_argument("unreadable Metal command");
        } else if (bytes && !c.proc.mem.read(c.x(1), commands.data(), bytes)) throw std::invalid_argument("unreadable Metal commands");
        if (profile)
            for (const auto& cmd : commands)
                if (cmd.kind == IPAMetalDrawCall || cmd.kind == IPAMetalRasterDraw) ++gpu.timings.draw_calls;
        if (trace_calls)
            for (size_t i = 0; i < commands.size(); ++i) {
                uint64_t words[6] = {};
                std::memcpy(words, &commands[i], std::min(sizeof words, sizeof commands[i]));
                std::fprintf(stderr, "[metal]   command %zu: %llx %llx %llx %llx %llx %llx\n", i,
                             static_cast<unsigned long long>(words[0]), static_cast<unsigned long long>(words[1]), static_cast<unsigned long long>(words[2]),
                             static_cast<unsigned long long>(words[3]), static_cast<unsigned long long>(words[4]), static_cast<unsigned long long>(words[5]));
            }
        if (op == IPAMetalSchedule) result = gpu.schedule(c.x(0), commands, c.proc.mem, &lock);
        else gpu.submit(c.x(0), commands, c.proc.mem, &lock);
        break;
    }
    case IPAMetalNewTexture: {
        auto info = c.proc.mem.load<IPAMetalTextureInfo>(c.x(0));
        if (!info) throw std::invalid_argument("invalid MTLTextureDescriptor");
        result = gpu.new_texture(*info, &lock);
        break;
    }
    case IPAMetalRelease:
        gpu.release(c.x(0), &lock);
        if (c.proc.window_layer == c.x(0)) c.proc.window_layer = 0;
        break;
    case IPAMetalCreateTexture: {
        auto desc = c.proc.mem.load<IPAMetalTextureDescriptor>(c.x(0));
        if (!desc) throw std::invalid_argument("invalid MTLTextureDescriptor");
        if (c.x(1) || c.x(2)) {
            IPAMetal420Surface layout{};
            if (c.x(2) != sizeof layout || !c.proc.mem.read(c.x(1), &layout, sizeof layout))
                throw std::invalid_argument("Metal 420 IOSurface planes");
            result = gpu.create_420_surface(*desc, layout, c.proc.mem, &lock);
        } else result = gpu.create_texture(*desc, 0, MetalGraphics::kAutomaticPlacement, &lock);
        break;
    }
    case IPAMetalAttachSurface:
        gpu.attach_surface(c.x(0), c.x(1), c.x(2), c.proc.mem);
        break;
    case IPAMetalAttachXRSurface: {
        IPAMetalXRSurface layout{};
        if (c.x(2) != sizeof layout || !c.proc.mem.read(c.x(1), &layout, sizeof layout) || !layout.alpha)
            throw std::invalid_argument("Metal RGB10A8 IOSurface planes");
        gpu.attach_surface(c.x(0), layout.color, layout.color_row, c.proc.mem, layout.alpha, layout.alpha_row);
        break;
    }
    case IPAMetalLinkBufferTexture: {
        uint64_t link[2]{};
        if (!c.proc.mem.read(c.x(2), link, sizeof link)) throw std::invalid_argument("Metal linear texture layout");
        gpu.link_buffer_texture(c.x(0), c.x(1), link[0], link[1]);
        result = 1;
        break;
    }
    case IPAMetalNewTextureView: {
        auto view = c.proc.mem.load<IPAMetalTextureView>(c.x(1));
        if (!view) throw std::invalid_argument("invalid MTLTexture view");
        result = gpu.new_texture_view(c.x(0), *view);
        break;
    }
    case IPAMetalWriteRegion:
    case IPAMetalReadRegionBytes: {
        auto region = c.proc.mem.load<IPAMetalTransfer>(c.x(1));
        if (!region) throw std::invalid_argument("invalid MTLTexture transfer region");
        gpu.transfer(c.x(0), *region, c.proc.mem, op == IPAMetalWriteRegion);
        break;
    }
    case IPAMetalNewLayer: result = gpu.new_layer(); break;
    case IPAMetalPresent: {
        auto& proc = c.proc;
        // Upper drawables belong to the window compositor. Accept completed
        // GPU drawing without an extra, undisplayed DXGI swap chain and copy.
        if (c.x(2) & 1) {
            if (proc.window_layer == c.x(0)) {
                gpu.detach_surface(proc.window_layer);
                proc.window_layer = 0;
            }
            const double time = gpu.accept_overlay(c.x(1),lock);
            result = std::bit_cast<uint64_t>(time);
            break;
        }
        if (proc.software_surface) {
            proc.software_surface->retire();
            proc.software_surface.reset();
        }
        if (GpuCall::cancelled()) throw GpuCancelled();
        if (proc.opts.show_window) {
            if (!proc.render_window) {
                proc.render_window = std::make_unique<RenderWindow>(proc);
            }
        }
        if (proc.window_layer != c.x(0)) {
            if (proc.window_layer) gpu.detach_surface(proc.window_layer);
            gpu.detach_surface(c.x(0)); // this layer may have presented offscreen
            if (GpuCall::cancelled()) throw GpuCancelled();
        }
        proc.window_layer = c.x(0);
        proc.overlay_held = false;
        FrameReadback readback(proc);
        auto begin = std::chrono::steady_clock::now();
        // The rest of the argument is the Mach time at which the picture is due.
        if (const uint64_t due = c.x(2) >> 1) {
            const int64_t ahead = int64_t(due - Cpu::counter_ticks());
            if (ahead > 0 && ahead < 2400000) gpu.present_due = begin + std::chrono::nanoseconds(ahead * 125 / 3);
        }
        double presented_time;
        auto desc = gpu.present(c.x(0), c.x(1), proc.render_window.get(),
                                readback.output(), presented_time, lock, proc.window_overlay.get(), readback.change());
        result = std::bit_cast<uint64_t>(presented_time);
        begin += gpu.present_held; // which is no work
        record_frame(proc, true, begin, presented_time, desc, readback);
        break;
    }
    case IPAMetalCommit: {
        if (c.x(2) > SIZE_MAX / sizeof(IPAMetalClear)) throw std::length_error("MTLCommandBuffer command count");
        const size_t bytes = size_t(c.x(2)) * sizeof(IPAMetalClear);
        if (bytes && !c.proc.mem.check(c.x(1), bytes, kProtRead)) throw std::invalid_argument("invalid MTLCommandBuffer commands");
        std::vector<IPAMetalClear> commands(size_t(c.x(2)));
        if (bytes && !c.proc.mem.read(c.x(1), commands.data(), bytes)) throw std::invalid_argument("unreadable MTLCommandBuffer commands");
        gpu.commit(c.x(0), commands);
        break;
    }
    case IPAMetalReadPixels: {
        auto region = c.proc.mem.load<IPAMetalReadRegion>(c.x(1));
        if (!region) throw std::invalid_argument("invalid getBytes region pointer");
        auto pixels = gpu.read(c.x(0), *region);
        const auto row = size_t(region->width)*4;
        if (region->destination > UINT64_MAX-row || (region->height-1) > (UINT64_MAX-region->destination-row)/region->row_bytes)
            throw std::invalid_argument("getBytes destination overflow");
        for (uint32_t y = 0; y < region->height; ++y)
            if (!c.proc.mem.write(region->destination + y*region->row_bytes, pixels.data()+y*row, row))
                throw std::invalid_argument("invalid getBytes destination");
        break;
    }
    }
    if (trace_locks) {
        const auto done = std::chrono::steady_clock::now();
        const auto waited = std::chrono::duration_cast<std::chrono::microseconds>(acquired-waiting).count();
        const auto held = std::chrono::duration_cast<std::chrono::microseconds>(done-acquired).count();
        if (waited >= 1000 || held >= 1000) {
            // The same steady_clock/QPC epoch as dxgi_present_us. The legacy
            // wait_us includes finish_frame, which may release metal_mutex
            // while awaiting a GPU fence. elapsed_us is operation wall time,
            // not continuous mutex ownership. Preserve both and split phases.
            const auto stamp = [](auto time) {
                return (long long)std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count();
            };
            std::fprintf(stderr,"[metal-lock] op=%llu wait_us=%lld elapsed_us=%lld pid=%u tid=%llu host_tid=%lu composes=%d entry_us=%lld order_us=%lld lock_us=%lld ready_us=%lld end_us=%lld\n",
                (unsigned long long)op,(long long)waited,(long long)held,(unsigned)c.proc.pid,
                (unsigned long long)c.thread.thread_id,(unsigned long)GetCurrentThreadId(),int(composes),
                stamp(waiting),stamp(ordered),stamp(locked),stamp(acquired),stamp(done));
        }
    }
    if (profile) {
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count();
        if (op == IPAMetalCompileLibrary || op == IPAMetalTranslateFunction) gpu.timings.compile_us += us;
        else if (op == IPAMetalComplete) gpu.timings.complete_us += us;
        else if (op == IPAMetalSchedule || op == IPAMetalSubmit || op == IPAMetalSubmitTransfers) gpu.timings.schedule_us += us;
        else gpu.timings.resources_us += us;
    }
    if (trace_calls)
        std::fprintf(stderr, "[metal] pid %d op %llu (%llx, %llx, %llx) -> %llx\n", int(c.proc.pid), static_cast<unsigned long long>(op),
                     static_cast<unsigned long long>(arguments[0]), static_cast<unsigned long long>(arguments[1]),
                     static_cast<unsigned long long>(arguments[2]), static_cast<unsigned long long>(result));
    if (trace_calls && op == IPAMetalRelease) std::fprintf(stderr, "%s", c.backtrace(c.pc()).c_str());
    c.set_x(0, result);
}

void present_software(Cpu& c) {
    auto& proc = c.proc;
    const uint64_t width = c.x(1), height = c.x(2);
    if (!proc.shim_attached || !width || !height || width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        throw std::invalid_argument("invalid software frame dimensions");
    GpuCall call(proc);
    std::lock_guard order(proc.present_mutex);
    std::unique_lock lock(proc.metal_mutex);
    if (GpuCall::cancelled()) throw GpuCancelled();
    if (proc.window_layer) {
        proc.metal->detach_surface(proc.window_layer);
        proc.window_layer = 0;
    }
    if (GpuCall::cancelled()) throw GpuCancelled();
    proc.window_overlay.reset();
    lock.unlock(); // only this frame can replace the software surface or its upload
    const auto start = std::chrono::steady_clock::now();
    auto& upload = proc.software_upload;
    // A Metal window present releases software_surface. Never reuse old
    // pixels across that transition or a resize, even at equal byte counts.
    const bool reuse = proc.software_surface && width == proc.surface_width && height == proc.surface_height;
    if (reuse) {
        auto changed = proc.mem.refresh(c.x(0), upload.data(), upload.size());
        if (!changed) throw std::invalid_argument("unreadable Core Graphics bitmap");
        if (!*changed) {
            ++proc.software_duplicates;
            c.set_x(0, 0);
            return;
        }
    } else {
        upload.resize(width * height * 4);
        if (!proc.mem.read(c.x(0), upload.data(), upload.size()))
            throw std::invalid_argument("unreadable Core Graphics bitmap");
    }
    if (proc.opts.show_window && !proc.render_window) proc.render_window = std::make_unique<RenderWindow>(proc);
    if (!reuse) {
        // A packed bitmap resize invalidates the byte comparison, but
        // doesn't need to tear down the flip chain (or the whole device).
        const auto hwnd = proc.render_window ? proc.render_window->fit_drawable(UINT(width), UINT(height)) : nullptr;
        if (proc.software_surface) proc.software_surface->set_output_size(UINT(width), UINT(height));
        else proc.software_surface = std::make_unique<D3D12Surface>(hwnd, UINT(width), UINT(height));
        proc.surface_width = UINT(width);
        proc.surface_height = UINT(height);
    }
    FrameReadback readback(proc);
    proc.software_surface->upload_rgba(upload, width * 4);
    auto* pixels = readback.output();
    auto* changed = readback.change();
    if (pixels || changed) proc.software_surface->present(pixels, changed);
    else proc.software_surface->present_without_drain();
    D3D12_RESOURCE_DESC desc{};
    desc.Width = width;
    desc.Height = UINT(height);
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    lock.lock();
    record_frame(proc, false, start, proc.software_surface->presented_time(), desc, readback);
    c.set_x(0, 0);
}

void update_window_overlay(Cpu& c) {
    auto& proc = c.proc;
    const uint64_t address = c.x(0), width = c.x(1), height = c.x(2);
    if (!proc.shim_attached || width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || ((!width || !height || !address) && (width || height || address)))
        throw std::invalid_argument("invalid UIKit overlay bitmap");
    GpuCall call(proc);
    std::lock_guard order(proc.present_mutex);
    std::unique_lock lock(proc.metal_mutex);
    if (GpuCall::cancelled()) throw GpuCancelled();
    if (proc.metal && proc.window_layer) proc.metal->finish_frame(proc.window_layer, lock);
    auto& overlay = window_overlay(proc);
    const bool empty = overlay.rgba.empty() && !overlay.texture && overlay.layers.empty();
    if (!address && empty) { c.set_x(0,0); return; }
    overlay.texture.Reset();
    overlay.layers.clear();
    overlay.rgba.resize(size_t(width)*height*4);
    if (address && !proc.mem.read(address,overlay.rgba.data(),overlay.rgba.size()))
        throw std::invalid_argument("unreadable UIKit overlay bitmap");
    // Windows without content, such as that of a closed keyboard, cost nothing per frame.
    if (std::all_of(overlay.rgba.begin(), overlay.rgba.end(), [](uint8_t v) { return !v; })) overlay.rgba.clear();
    if (empty && overlay.rgba.empty()) { c.set_x(0,0); return; }
    overlay.width = UINT(width);
    overlay.height = UINT(height);
    ++overlay.revision;
    ++overlay.bitmap_revision;
    if (proc.window_layer && !proc.overlay_held) {
        const auto start = std::chrono::steady_clock::now();
        FrameReadback readback(proc);
        double time;
        auto desc = proc.metal->present(proc.window_layer,0,proc.render_window.get(),
                                        readback.output(),time,lock,&overlay,readback.change());
        record_frame(proc,false,start,time,desc,readback);
    }
    c.set_x(0,0);
}
#endif
}  // namespace

#if defined(_WIN32)
// --capture-frame: a static screen presents rarely, so the captures of the
// first frames may all precede it. At exit, or when the window is closed (an
// App in the background presents an empty picture), the last presented picture
// is written as frame-N for its frame number N, unless it was already captured.
static void capture_presented(Process& proc) {
    try {
        GpuCall call(proc, true);
        std::unique_lock order(proc.present_mutex, std::defer_lock);
        call.capture_lock(order);
        const uint64_t index = proc.presented_frames.load();
        if (index == proc.last_captured_frame) return;
        std::unique_lock lock(proc.metal_mutex, std::defer_lock);
        call.capture_lock(lock);
        std::vector<uint8_t> pixels;
        const auto desc = proc.window_layer ? (proc.metal ? proc.metal->read_presented(proc.window_layer, pixels) : D3D12_RESOURCE_DESC{})
                        : proc.software_surface ? proc.software_surface->read_presented(pixels) : D3D12_RESOURCE_DESC{};
        if (pixels.empty()) {
            std::fprintf(stderr, "[capture] last frame %llu unavailable (layer %llu, metal %d, software %d)\n", static_cast<unsigned long long>(index),
                         static_cast<unsigned long long>(proc.window_layer), proc.metal != nullptr, proc.software_surface != nullptr);
            return;
        }
        lock.unlock();
        auto path = proc.opts.capture_frame;
        if (index > 1) path.replace_filename(path.stem().wstring() + L"-" + std::to_wstring(index) + L".bmp");
        write_frame(path, desc, pixels);
        proc.last_captured_frame = index;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[capture] last frame: %s\n", e.what());
    }
}
void capture_last_frame(Process& proc) {
    if (proc.opts.capture_frame.empty() || !proc.presented_frames.load() || proc.captured_last.exchange(true)) return;
    capture_presented(proc);
}
// --capture-frame-interval-ms leaves out what follows a capture too closely, and with it how an animation ends. With
// IPA_CAPTURE_SETTLED=1 the picture is also written once it has stood for an interval.
void capture_settled_frames(Process& proc, std::stop_token stop) {
    const auto interval = proc.opts.capture_frame_interval_ms;
    if (proc.opts.capture_frame.empty() || !interval || !std::getenv("IPA_CAPTURE_SETTLED")) return;
    std::mutex mutex;
    std::condition_variable_any stopped;
    for (uint64_t seen = 0; !proc.captured_last;) {
        std::unique_lock lock(mutex);
        stopped.wait_for(lock, stop, std::chrono::milliseconds(interval), [] { return false; });
        if (stop.stop_requested()) return;
        const uint64_t now = proc.presented_frames.load();
        if (now && now == std::exchange(seen, now)) capture_presented(proc);
    }
}
#else
void capture_last_frame(Process&) {}
void capture_settled_frames(Process&, std::stop_token) {}
#endif

// Opening the host's graphics device takes a few hundred milliseconds, most
// of them in the driver. An App draws its first window with it, so it opens on
// a host thread while the App starts. A failure is reported by the first use.
void prepare_metal(Process& proc) {
    proc.metal_ahead = std::async(std::launch::async, [&proc] {
        auto metal = open_metal(proc.pid, true);
        metal->prepare_queue();
        prepare_air_index();
        proc.opened_metal = std::move(metal);
    });
}

void finish_metal(Process& proc) {
    // Join even the parts outside metal_mutex before _Exit. Do not drain
    // the GPU here: it may still be serving another process.
    proc.gpu_calls.close();
    if (proc.metal_ahead.valid()) proc.metal_ahead.wait();
    if (auto* device = proc.metal ? proc.metal.get() : proc.opened_metal.get()) {
        device->finish_pipeline_library();
        save_air_index();
    }
}

void bridge_call(Cpu& c) {
    const uint64_t op = c.x(16);
    const MainStallCalls counted(c.thread, 100000 + int64_t(op));
#if defined(_WIN32)
    if (op == IPACameraSource) {
        try { c.set_x(0, uint64_t(camera_call(c))); }
        catch (const std::bad_alloc&) { c.set_x(0, UINT64_MAX); }
        return;
    }
    if (op >= IPAAudioOpen && op <= IPAAudioRate) {
        try {
            if (!c.proc.shim_attached) throw std::runtime_error("shim not attached");
            switch (op) {
            case IPAAudioOpen: c.set_x(0, c.proc.audio.open(c.x(0), c.x(1), c.x(2), c.proc.opts.mute_audio)); break;
            case IPAAudioWrite:
                c.set_x(0, c.proc.audio.write(c.x(0), c.proc.mem, c.x(1), c.x(2), c.proc.exiting));
                break;
            case IPAAudioClose: c.set_x(0, c.proc.audio.close(c.x(0))); break;
            case IPAAudioRate: c.set_x(0, AudioOutput::default_rate()); break;
            }
        } catch (const std::exception& e) { c.fault(std::string("audio output: ") + e.what(), c.pc()-4, 0); }
        return;
    }
    if (op == IPAKeychainLoad || op == IPAKeychainCommit) {
        try { keychain_call(c, op); }
        catch (const std::exception& e) { c.fault(std::string("keychain: ") + e.what(), c.pc()-4, 0); }
        return;
    }
    if (op == IPATrustVerify) {
        try { certificate_trust_call(c); }
        catch (const std::exception& e) { c.fault(std::string("certificate trust: ") + e.what(), c.pc()-4, 0); }
        return;
    }
    if (op >= IPAMetalDeviceName && op <= IPAMetalLastOp) {
        try {
            GpuCall call(c.proc);
            try { metal_call(c, op); }
            catch (const GpuCancelled&) { return; }
            catch (...) {
                std::unique_lock lock(c.proc.metal_mutex, std::try_to_lock);
                if (lock && c.proc.metal) {
                    auto* device = c.proc.metal->device();
                    const auto reason = device->GetDeviceRemovedReason();
                    if (FAILED(reason)) {
                        D3D12Surface::report_removal(device);
                        gpu::lost(reason, "Metal bridge");
                    }
                }
                throw;
            }
        } catch (const GpuCancelled&) { return; }
        catch (const std::exception& e) {
            c.fault(std::string("Metal bridge: ") + e.what() + " (operation " + std::to_string(op) + ")", c.pc()-4, 0);
        }
        return;
    }
#endif
    if (op >= IPAAlertShow && op <= IPADeviceApp) {
        try { photo_bridge_call(c, op); }
        catch (const std::exception& e) { c.fault(std::string("photo library: ") + e.what(), c.pc()-4, 0); }
        return;
    }
    switch (op) {
    case kAttach: {
        const uint64_t guest = c.x(0);
        const bool ok = guest == kBridgeAbiVersion;
        c.proc.shim_attached = ok;
#if defined(_WIN32)
        // Old shims pass two zeros. A legacy host ignores both arguments.
        c.proc.shim_wide_color = ok && c.x(1) && c.x(2) == sizeof(uint64_t) &&
            c.proc.mem.store(c.x(1), uint64_t(IPAShimWideColor));
#endif
        std::fprintf(stderr, "[bridge] shim attached: guest abi %llu, host abi %llu%s\n", (unsigned long long)guest,
                     (unsigned long long)kBridgeAbiVersion, ok ? "" : " (incompatible)");
        c.set_x(0, ok ? kBridgeAbiVersion : 0);
        return;
    }
    case 1: {
        const auto panel = c.proc.opts.panel_display();
        if (!c.proc.shim_attached || !c.proc.opts.display.width_points ||
            c.x(1) != sizeof(IPADisplayConfig) ||
            !c.proc.mem.write(c.x(0), &panel, sizeof(panel))) {
            c.fault("invalid IPAShim display configuration request", c.pc() - 4, 0);
            return;
        }
        c.set_x(0, 0);
        return;
    }
    case IPAServiceDeclare: {
        const auto name = c.proc.mem.cstring(c.x(0), 256);
        if (!c.proc.shim_attached || !name) { c.fault("invalid IPAShim service declaration", c.pc() - 4, 0); return; }
        // mDNSResponder runs on a device without a network as well (localhost, and
        // the prompt negative answer that Network.framework reports as offline).
        const bool served = c.proc.opts.network || *name == "com.apple.dnssd.service";
        if (served) c.proc.kernel.declare_shim_service(*name);
        c.set_x(0, served);
        return;
    }
    case IPANetworkInformation: {
        if (!c.proc.shim_attached || !c.proc.opts.network) {
            c.fault("network information requested without a network", c.pc() - 4, 0);
            return;
        }
        std::vector<uint8_t> state;
        try { state = network_information_state(); }
        catch (const std::exception& e) { c.fault(std::string("network information: ") + e.what(), c.pc() - 4, 0); return; }
        if (state.size() <= c.x(1) && !c.proc.mem.write(c.x(0), state.data(), state.size())) {
            c.fault("invalid network information buffer", c.pc() - 4, 0);
            return;
        }
        c.set_x(0, state.size());
        return;
    }
    case IPAOpenLink: {
        std::string link(size_t(std::min<uint64_t>(c.x(1), 1 << 16)), 0);
        if (!c.proc.shim_attached || !c.proc.mem.read(c.x(0), link.data(), link.size())) {
            c.fault("invalid link to open", c.pc() - 4, 0);
            return;
        }
        const bool test = !c.proc.opts.show_window || c.proc.opts.hide_window; // has no window to be in front
        const bool open = openable_link(link) && (test || app_in_front());
        std::fprintf(stderr, "[link] %s %s\n", open ? "opened on the PC:" : "refused:", link_for_log(link).c_str());
        if (open && !test) open_link(std::move(link));
        c.set_x(0, open);
        return;
    }
    case 2: {
        auto name = c.proc.mem.cstring(c.x(0), 256);
        c.fault("IPAShim unsupported: " + name.value_or("<unreadable interface name>"), c.pc() - 4, 0);
        return;
    }
#if defined(_WIN32)
    case IPATextSubscribe:
        c.set_x(0, c.proc.opts.show_window && c.proc.shim_attached && c.proc.kernel.subscribe_text(uint32_t(c.x(0))));
        return;
    case IPATextNext: {
        Kernel::TextEvent event;
        const size_t room = size_t(c.x(1)), size = c.proc.shim_attached ? c.proc.kernel.next_text(room, event) : 0;
        if (size && size <= room) {
            std::vector<uint8_t> bytes(size);
            std::memcpy(bytes.data(), &event.head, sizeof event.head);
            std::memcpy(bytes.data() + sizeof event.head, event.text.data(), size - sizeof event.head);
            if (!c.proc.mem.write(c.x(0), bytes.data(), size)) {
                c.fault("invalid keyboard event destination", c.pc() - 4, 0);
                return;
            }
        }
        c.set_x(0, size);
        return;
    }
    case IPATextFocus: {
        Kernel::TextFocus focus{uint32_t(c.x(0)), {}};
        if (!c.proc.shim_attached || (c.x(1) && !c.proc.mem.read(c.x(1), &focus.caret, sizeof focus.caret))) {
            c.fault("invalid text field", c.pc() - 4, 0);
            return;
        }
        c.proc.kernel.set_text_focus(focus);
        c.set_x(0, 1);
        return;
    }
    case IPATextCopied: {
        if (c.proc.shim_attached && c.x(2) == 1) {
            IPACopiedPicture from;
            Kernel::CopiedPicture picture;
            bool ok = c.x(1) == sizeof from && c.proc.mem.read(c.x(0), &from, sizeof from) && from.width && from.height &&
                      uint64_t(from.width) * from.height <= 1u << 26 && from.png_size <= 1u << 28;
            if (ok) {
                picture.width = from.width;
                picture.height = from.height;
                picture.pixels.resize(size_t(from.width) * from.height * 4);
                picture.png.resize(size_t(from.png_size));
                ok = c.proc.mem.read(from.pixels, picture.pixels.data(), picture.pixels.size()) &&
                     c.proc.mem.read(from.png, picture.png.data(), picture.png.size());
            }
            if (!ok) {
                c.fault("invalid copied picture", c.pc() - 4, 0);
                return;
            }
            c.proc.kernel.set_copied({}, std::move(picture));
            c.set_x(0, 1);
            return;
        }
        std::u16string text(size_t(std::min<uint64_t>(c.x(1), IPATextCopiedLimit)) / sizeof(char16_t), 0);
        if (!c.proc.shim_attached || c.x(1) > IPATextCopiedLimit || !c.proc.mem.read(c.x(0), text.data(), text.size() * sizeof(char16_t))) {
            c.fault("invalid copied text", c.pc() - 4, 0);
            return;
        }
        c.proc.kernel.set_copied(std::move(text));
        c.set_x(0, 1);
        return;
    }
    case IPAPickBegin: {
        IPAPickRequest from;
        FilePicker::Request request;
        std::string text;
        if (!c.proc.shim_attached || c.x(1) != sizeof from || !c.proc.mem.read(c.x(0), &from, sizeof from) ||
            from.kind < IPAPickOpen || from.kind > IPAPickFolder || from.content > IPAPickPicturesAndVideos ||
            from.text_size > 1u << 20 || (text.resize(from.text_size), !c.proc.mem.read(from.text, text.data(), text.size())) ||
            (!text.empty() && text.back()) || (from.kind == IPAPickSave && text.empty())) {
            c.fault("invalid file picker request", c.pc() - 4, 0);
            return;
        }
        request.kind = from.kind;
        request.content = from.content;
        request.limit = from.limit;
        for (size_t at = 0; at < text.size(); at += request.text.back().size() + 1) request.text.emplace_back(text.c_str() + at);
        if (!c.proc.kernel.subscribe_picker(uint32_t(c.x(2)))) {
            c.fault("invalid port for the answer of a file picker", c.pc() - 4, 0);
            return;
        }
        c.set_x(0, c.proc.file_picker->begin(std::move(request)));
        return;
    }
    case IPAPickScope: {
        IPAPickScopeCall call{};
        std::string input, output;
        int error = 22;
        if (c.proc.shim_attached && c.x(1) == sizeof call && c.proc.mem.read(c.x(0), &call, sizeof call) &&
            call.length && call.length < 1024 && call.operation <= IPAScopeResolve &&
            (input.resize(call.length), c.proc.mem.read(call.input, input.data(), input.size()))) {
            error = c.proc.files.folder_scope(c.proc, call.operation, input, output);
            if (!error && !output.empty() && (call.capacity < output.size() ||
                !c.proc.mem.write(call.output, output.data(), output.size()))) error = 14;
        }
        c.set_x(0, error ? uint64_t(-error) : output.size());
        return;
    }
    case IPAPickAnswer: {
        std::vector<uint8_t> records;
        if (!c.proc.file_picker->answer(uint32_t(c.x(2)), records)) {
            c.set_x(0, IPAPickWaiting);
            return;
        }
        if (records.size() <= c.x(1) && !c.proc.mem.write(c.x(0), records.data(), records.size())) {
            c.fault("invalid destination for the answer of a file picker", c.pc() - 4, 0);
            return;
        }
        c.set_x(0, records.size());
        return;
    }
    case IPAPickBytes: {
        IPAPickBlock block;
        if (c.x(1) != sizeof block || !c.proc.mem.read(c.x(0), &block, sizeof block) || block.size > 16u << 20) {
            c.fault("invalid block of a chosen file", c.pc() - 4, 0);
            return;
        }
        std::vector<uint8_t> bytes(static_cast<size_t>(block.size));
        const bool save = c.proc.file_picker->writes(block.request);
        bool copied = !save || c.proc.mem.read(block.bytes, bytes.data(), bytes.size());
        int64_t size = -14; // EFAULT
        if (copied) size = save ? c.proc.file_picker->write(block.request, block.file, bytes.data(), bytes.size())
                                : c.proc.file_picker->read(block.request, block.file, bytes.data(), bytes.size());
        if (!save && size > 0) copied = c.proc.mem.write(block.bytes, bytes.data(), size_t(size));
        if (!copied) {
            c.fault("invalid memory for a block of a chosen file", c.pc() - 4, 0);
            return;
        }
        c.set_x(0, uint64_t(size));
        return;
    }
    case IPAPickEnd:
        c.set_x(0, c.proc.file_picker->end(uint32_t(c.x(1)), c.x(0) == 1));
        return;
    case IPAPointerEnabled: {
        const bool enabled = c.proc.opts.show_window && c.proc.shim_attached;
        if (c.x(0) == IPA_DROP_TAG && c.proc.drops) { // drop_bridge.h
            c.set_x(0, enabled ? c.proc.drops->call(c.proc, c.x(1), c.x(2)) : 0);
            return;
        }
        // A zero argument is the original query. Let the window thread
        // finish any pending samples before cancelling the hand. Never
        // wait for it while handling the UIKit notification.
        if (enabled && c.x(0) == IPAPointerCancel) {
            if (void* window = c.proc.kernel.text_window.load())
                PostMessageW(static_cast<HWND>(window), WM_CANCELMODE, 0, 0);
        }
        c.set_x(0, enabled ? 1 | (c.x(0) == sizeof(IPAGamepadEvent) && c.proc.opts.gamepads &&
                                  c.proc.kernel.prepare_gamepads() ? IPAGamepadAvailable : 0) |
                                 (!c.x(0) && c.proc.drops ? IPADropAvailable : 0) : 0);
        return;
    }
    case IPAGamepadSubscribe:
        c.set_x(0, c.proc.opts.show_window && c.proc.shim_attached && c.proc.opts.gamepads &&
            c.proc.kernel.subscribe_gamepad(uint32_t(c.x(0))));
        return;
    case IPAGamepadMotors:
        if (c.proc.opts.show_window && c.proc.shim_attached && c.proc.opts.gamepads)
            c.proc.kernel.set_gamepad_motors(uint32_t(c.x(0)), uint32_t(c.x(1)));
        c.set_x(0, 0);
        return;
    case IPAGamepadNext: {
        IPAGamepadEvent event{};
        if (!c.proc.shim_attached || !c.proc.opts.show_window || !c.proc.opts.gamepads || c.x(1) != sizeof(event) ||
            !c.proc.mem.check(c.x(0), sizeof(event), kProtWrite)) {
            c.fault("invalid gamepad event destination", c.pc()-4, 0);
            return;
        }
        const bool available = c.proc.kernel.next_gamepad(event);
        if (available && !c.proc.mem.write(c.x(0), &event, sizeof(event))) {
            c.fault("cannot write gamepad event", c.pc()-4, 0);
            return;
        }
        c.set_x(0, available);
        return;
    }
    case IPAPointerTraceEnabled:
        c.set_x(0, c.proc.shim_attached && pointer_stage_trace_enabled()
            ? IPAPointerTracePackets | IPAPointerTracePresents : 0);
        return;
    case IPAPointerTraceStage:
        if (!c.proc.shim_attached || c.x(0) < 1 || c.x(0) > IPAPointerTraceDirectPublishExit) {
            c.fault("invalid pointer diagnostic stage", c.pc()-4, 0);
            return;
        }
        record_pointer_stage(c.proc, unsigned(c.x(0)), c.x(1), unsigned(c.x(2)), c.thread.pthread_self());
        c.set_x(0, 0);
        return;
    case IPAPointerSubscribe:
        c.set_x(0, c.proc.opts.show_window && c.proc.shim_attached && c.proc.kernel.subscribe_pointer(uint32_t(c.x(0))));
        return;
    case IPAPointerNext: {
        IPAPointerEvent event{};
        const bool extended = c.x(2) == sizeof(event);
        if (!c.proc.shim_attached || c.x(1) != IPA_POINTER_PREFIX ||
            !c.proc.mem.check(c.x(0), extended ? sizeof(event) : IPA_POINTER_PREFIX, kProtWrite)) {
            c.fault("invalid pointer event destination", c.pc()-4, 0);
            return;
        }
        bool available;
        while ((available = c.proc.kernel.next_pointer(event))) {
            if (!event.reserved || extended) break;
            // The first down always occupies slot zero. Keep its entire
            // lifetime for a prefix-only reader, never promoting another
            // finger mid-stroke or repeating a stationary sample.
            const auto& first = event.fingers[0];
            if (!first.phase || first.phase == IPAPointerStationary) continue;
            event.x = first.x;
            event.y = first.y;
            event.phase = first.phase;
            event.reserved = 0;
            break;
        }
        if (available) c.proc.mem.write(c.x(0), &event, event.reserved ? sizeof(event) : IPA_POINTER_PREFIX);
        c.set_x(0, available);
        return;
    }
    case 5:
        c.set_x(0, c.proc.opts.show_window || !c.proc.opts.capture_frame.empty() || !c.proc.opts.frame_timings.empty());
        return;
    case 6:
        try { present_software(c); }
        catch (const GpuCancelled&) { return; }
        catch (const std::exception& e) { c.fault(std::string("UIKit compositor: ") + e.what(), c.pc()-4, 0); }
        return;
    case IPAWindowHoldOverlay: try {
        // The window's base changes between an App's drawable and the picture of
        // its windows: the planes of the new state show with the new base.
        GpuCall call(c.proc);
        std::lock_guard lock(c.proc.metal_mutex);
        c.proc.overlay_held = true;
        c.set_x(0, 0);
        return;
    } catch (const GpuCancelled&) { return; }
    case IPAWindowSceneSize: try {
        auto& proc = c.proc;
        const auto& display = proc.opts.display;
        const uint32_t width = uint32_t(c.x(0)), height = uint32_t(c.x(1));
        // The screen of the device is all it can be, in either orientation.
        if (!proc.shim_attached || !width || !height || c.x(0) > 8192 || c.x(1) > 8192) {
            c.fault("invalid size of the scene", c.pc() - 4, 0);
            return;
        }
        GpuCall call(proc);
        std::lock_guard order(proc.present_mutex);
        if (GpuCall::cancelled()) throw GpuCancelled();
        proc.scene_width = width;
        proc.scene_height = height;
        {
            std::lock_guard lock(proc.metal_mutex);
            if (proc.window_overlay) {
                proc.window_overlay->display_width = width * display.scale;
                proc.window_overlay->display_height = height * display.scale;
            }
        }
        // The window opens as soon as the App has a scene, with its icon, as
        // a device shows a launch screen while the App starts: a first frame
        // can be seconds away, and the App may already be heard.
        if (proc.render_window) proc.render_window->turn(width, height);
        else if (proc.opts.show_window) proc.render_window = std::make_unique<RenderWindow>(proc);
        c.set_x(0, 0);
        return;
    } catch (const GpuCancelled&) { return; }
    catch (const std::exception& e) {
        // The first scene can create the host window before either presenter.
        c.fault(std::string("UIKit window: ") + e.what(), c.pc()-4, 0);
        return;
    }
    case 10:
        try { update_window_overlay(c); }
        catch (const GpuCancelled&) { return; }
        catch (const std::exception& e) { c.fault(std::string("UIKit overlay: ") + e.what(),c.pc()-4,0); }
        return;
    case 4: {
        auto time = c.proc.cpu_clock.microseconds();
        if (!time) c.fault("clock: guest task CPU time unavailable", c.pc()-4, 0);
        else c.set_x(0, *time);
        return;
    }
    case 3: {
        if (!c.proc.shim_attached || c.x(1) != 16 || !c.proc.mem.check(c.x(0), 16, kProtWrite)) {
            c.fault("invalid IPAShim vendor identifier request", c.pc()-4, 0);
            return;
        }
        try {
            const auto id = vendor_identifier(c.proc.opts.device_state, c.proc.bundle_identifier);
            if (!c.proc.mem.write(c.x(0), id.data(), id.size())) throw std::runtime_error("output buffer unavailable");
            c.set_x(0, 0);
        } catch (const std::exception& e) {
            c.fault(std::string("virtual vendor identifier: ") + e.what(), c.pc()-4, 0);
        }
        return;
    }
    case 11: {
        const auto& id = c.proc.opts.device_udid;
        if (!c.proc.shim_attached || id.empty() || c.x(1) < id.size() + 1 ||
            !c.proc.mem.write(c.x(0), id.c_str(), id.size() + 1)) {
            c.fault("invalid virtual device UDID request", c.pc()-4, 0); return;
        }
        c.set_x(0, id.size()); return;
    }
#endif
    case IPARemotePublish:
    case IPARemoteCopy: {
        static_assert(sizeof(IPARemotePlane) == 112);
        const uint32_t context = uint32_t(c.x(0));
        const bool publish = op == IPARemotePublish;
        // A Metal driver client can host another service's layer inside
        // its own remote context. It needs the child plane for placement.
        const auto role = c.proc.shim_inserted;
        if (!c.proc.shim_attached || !context || c.x(2) != sizeof(IPARemotePlane) ||
            (role != 0 && role != (publish ? 2 : 1))) {
            c.fault("invalid CAContext video plane request", c.pc()-4, 0); return;
        }
        if (publish) {
            auto plane = c.proc.mem.load<IPARemotePlane>(c.x(1));
            if (!plane || !c.proc.kernel.publish_remote_plane(context, *plane)) {
                c.fault("cannot register CAContext video plane", c.pc()-4, 0); return;
            }
        } else if (!c.proc.mem.store(c.x(1), c.proc.kernel.copy_remote_plane(context))) {
            c.fault("invalid CAContext video plane destination", c.pc()-4, 0); return;
        }
        c.set_x(0, 0);
        return;
    }
    case IPASlotPublish:
        if (!c.proc.shim_attached || (c.proc.shim_inserted != 2 && c.proc.shim_inserted != 3)) { c.fault("render slot published outside a render-slot daemon", c.pc()-4, 0); return; }
        c.set_x(0, c.proc.kernel.publish_render_slot(uint32_t(c.x(0)), uint32_t(c.x(1)), c.x(2)));
        return;
    case IPASlotRemove:
        if (!c.proc.shim_attached || (c.proc.shim_inserted != 2 && c.proc.shim_inserted != 3)) { c.fault("render slot removed outside a render-slot daemon", c.pc()-4, 0); return; }
        c.proc.kernel.remove_render_slot(uint32_t(c.x(0)));
        c.set_x(0, 0);
        return;
    case IPASlotSurface:
        if (!c.proc.shim_attached) { c.fault("render slot surface requested before attach", c.pc()-4, 0); return; }
        c.set_x(0, c.proc.kernel.copy_render_slot_surface(uint32_t(c.x(0)), uint32_t(c.x(1))));
        return;
    case IPASlotCopy: {
        uint64_t size = 0;
        if (!c.proc.shim_attached || !c.proc.mem.check(c.x(1), 8, kProtWrite)) { c.fault("invalid render slot request", c.pc()-4, 0); return; }
        const uint32_t name = c.proc.kernel.copy_render_slot(uint32_t(c.x(0)), size);
        if (name) c.proc.mem.write(c.x(1), &size, 8);
        c.set_x(0, name);
        return;
    }    case 12:
        // How this process got the shim (guest_process.h shim_inserted):
        // 1 = inserted at exec, 0 = loaded as Metal's driver bundle only.
        if (!c.proc.shim_attached) { c.fault("IPAShim role request before attach", c.pc()-4, 0); return; }
        c.set_x(0, c.proc.shim_inserted);
        return;
    case 13: {
        // Diagnostics: IPA_LAYER_TRACE=1 asks the shim to print the visible
        // windows and their layer trees whenever it composites a frame.
        static const bool trace = [] { const char* v = std::getenv("IPA_LAYER_TRACE"); return v && *v == '1'; }();
        c.set_x(0, trace);
        return;
    }
    default:
        c.fault("unknown IPAShim bridge operation " + std::to_string(op), c.pc() - 4, 0);
        return;
    }
}

}  // namespace ipa
