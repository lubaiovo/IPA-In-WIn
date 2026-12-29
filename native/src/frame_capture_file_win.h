#pragma once

#include <Windows.h>
#include <wrl/wrappers/corewrappers.h>

#include "frame_capture_bmp.h"

#include <exception>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace ipa {

// Validate without modifying the input until exclusive creation succeeds.
// Once opened, this is a one-shot conversion even if a later write fails.
// Cleanup applies only to the new handle, never to an existing path.
namespace capture_file_detail {

template<class WriteFileFn>
void write_bmp_exclusive_with(const std::filesystem::path& path, D3D12_RESOURCE_DESC desc,
                              std::vector<uint8_t>& pixels, WriteFileFn write_file) {
    const auto plan = capture_bmp_detail::check_pixels(desc,pixels.size());
    Microsoft::WRL::Wrappers::FileHandle out(CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr,
                                                         CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!out.IsValid()) throw std::runtime_error("cannot create new capture BMP, Windows error " + std::to_string(GetLastError()));
    try {
        capture_bmp_detail::pack_bgrx(desc,pixels,plan);
        const auto write = [&](const void* data, DWORD size) {
            DWORD wrote=0;
            const BOOL ok=write_file(out.Get(), data, size, &wrote);
            if (!ok || wrote != size) {
                const DWORD write_error=ok ? ERROR_SUCCESS : GetLastError();
                const std::string cause=ok
                    ? "short write "+std::to_string(wrote)+"/"+std::to_string(size)
                    : "Windows error "+std::to_string(write_error);
                throw std::runtime_error("could not write swap-chain capture BMP ("+cause+")");
            }
        };
        write(plan.header.bytes.data(),static_cast<DWORD>(plan.header.bytes.size()));
        write(pixels.data(),plan.header.image_bytes);
    } catch (...) {
        FILE_DISPOSITION_INFO incomplete{TRUE};
        if (SetFileInformationByHandle(out.Get(), FileDispositionInfo, &incomplete, sizeof incomplete)) throw;
        const DWORD cleanup_error=GetLastError();
        const std::string tail="; could not mark incomplete file for deletion (Windows error "+
            std::to_string(cleanup_error)+"); file may remain";
        try {
            throw;
        } catch (const std::exception& cause) {
            throw std::runtime_error(std::string(cause.what())+tail);
        } catch (...) {
            std::throw_with_nested(std::runtime_error("could not complete swap-chain capture BMP"+tail));
        }
    }
}

} // namespace capture_file_detail

inline void write_capture_bmp_exclusive(const std::filesystem::path& path,
                                        D3D12_RESOURCE_DESC desc,std::vector<uint8_t>& pixels) {
    capture_file_detail::write_bmp_exclusive_with(path, desc, pixels,
        [](HANDLE file, const void* data, DWORD size, DWORD* wrote) {
            return WriteFile(file, data, size, wrote, nullptr);
        });
}

} // namespace ipa
