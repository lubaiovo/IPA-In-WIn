// Read-only view of an .app bundle, either inside an IPA (zip) or a folder.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <filesystem>
#include <span>
#include <vector>

namespace ipa {

// Studio stores names Windows cannot represent next to the installed .app.
// Each line after the header is one UTF-8 component. The first is number 1.
// Only names found on disk can become host paths, never manifest contents.
inline constexpr char bundle_names_file[] = "bundle-names.v1";
inline constexpr char bundle_alias_prefix[] = "__ipa_resource_";
inline constexpr char bundle_names_magic[] = "IPAStudio names 1";

class Bundle {
public:
    virtual ~Bundle() = default;
    // Paths are relative to the .app root, '/' separated, no leading slash.
    virtual std::optional<std::vector<uint8_t>> read(const std::string& path) = 0;
    virtual bool exists(const std::string& path) = 0;
    // An explicit directory or an implied parent of another bundle entry.
    virtual bool has_directory(const std::string& path) = 0;
    virtual std::optional<uint64_t> size(const std::string& path) = 0; // without reading the file
    // The file's bytes for as long as the bundle lives, when it is unpacked.
    virtual std::optional<std::span<const uint8_t>> view(const std::string&) { return {}; }
    // Explicit directory entries, when requested, end in '/'.
    virtual std::vector<std::string> list(bool include_directories = false) = 0;
    std::string app_name;  // e.g. "arrow.io.app"

    // Opens an .ipa (zip with Payload/<name>.app/) or an .app directory. With a
    // cache directory an .ipa is unpacked there once and its files are mapped.
    static std::unique_ptr<Bundle> open(const std::string& path, std::string& error, const std::filesystem::path& cache = {});
};

// Minimal XML / binary plist reader for Info.plist string values. Whole numbers in arrays are given as text.
using PlistStringArrays = std::map<std::string, std::vector<std::string>>;
std::map<std::string, std::string> read_info_plist(const std::vector<uint8_t>& data, PlistStringArrays* arrays = nullptr,
                                                std::span<const std::string_view> array_keys = {});

// Only the ordinary icon declaration fields in a binary Info.plist.
// Callers resolve these names against existing bundle files, not host paths.
struct InfoIconNames {
    std::vector<std::string> primary, legacy;
    std::string legacy_file;
};
InfoIconNames read_binary_info_icon_names(std::span<const uint8_t> plist);

}  // namespace ipa
