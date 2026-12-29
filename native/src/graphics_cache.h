#pragma once
#include <atomic>
#include <filesystem>
#include <string>

namespace ipa::graphics_cache {
// One foreground bundle per runner. Set before starting any guest threads.
// Only the explicit preparation job may collect new public descriptions.
inline std::filesystem::path root;
inline std::string bundle;
inline bool preparing = false;
inline std::atomic<bool> pipelines_ok{}, air_ok{};

std::filesystem::path common();
std::filesystem::path local();
} // namespace ipa::graphics_cache
