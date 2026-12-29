#pragma once
#include "camera_frame.h"
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>

namespace ipa {
class Camera;

// The worker owns every COM object. Revocation closes the mailbox immediately,
// including when a driver has not finished opening or shutting down yet.
class CameraReader {
public:
    static bool present(const std::filesystem::path& cache); // enumerate only
    static bool advertises_hd(); // cached enumeration result
private:
    friend class Camera;
    static std::shared_ptr<CameraReader> open(int64_t now, bool hd, std::function<void()> finished);
    void close();
    bool read(CameraFrame& frame);
    void capture(int64_t now, bool hd);
    std::stop_source stop_;
    std::mutex mutex_;
    std::optional<CameraFrame> latest_;
};
} // namespace ipa
