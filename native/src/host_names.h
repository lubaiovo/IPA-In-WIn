#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

namespace ipa {
// Names of files between the guest and Windows.
std::string utf8(const std::wstring& text);
std::wstring wide(const std::string& text);
std::wstring windows_name(const std::string& text); // `text` with what Windows does not allow in a name taken out
std::filesystem::path unused_name(const std::filesystem::path& folder, const std::wstring& name); // "name (2).jpg" when it exists
int64_t darwin_error(unsigned long windows_error); // a negative errno
bool chinese(); // the language of Windows, for the dialogs
}
