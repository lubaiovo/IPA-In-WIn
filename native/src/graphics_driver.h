#pragma once
#include <mutex>

namespace ipa {
// Creating a device loads and initializes the graphics driver. The picture
// (D3D12) and the video decoder (D3D11) each start on a thread of their own
// while an App starts, so only one of them may be inside the driver.
inline std::mutex graphics_driver_mutex;
} // namespace ipa
