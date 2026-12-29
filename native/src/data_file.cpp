#include "data_file.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <algorithm>
#include <stdexcept>
#include <string>

namespace ipa {
namespace {
[[noreturn]] void failed(const char* operation) {
    throw std::runtime_error(std::string("data file ") + operation + ": Windows " + std::to_string(GetLastError()));
}
OVERLAPPED at(uint64_t offset) { // the handle is synchronous: only says where, and saves a call to move there
    OVERLAPPED position{};
    position.Offset = DWORD(offset);
    position.OffsetHigh = DWORD(offset >> 32);
    return position;
}
[[noreturn]] void io_error(const char* operation, bool picked) {
    if (!picked) failed(operation);
    switch (GetLastError()) {
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: throw DataFile::PickError(28);
    case ERROR_ACCESS_DENIED: throw DataFile::PickError(13);
    case ERROR_FILE_TOO_LARGE: throw DataFile::PickError(27);
    default: throw DataFile::PickError(5);
    }
}
}
DataFile::DataFile(const std::filesystem::path& path, bool create) : path_(path) {
    if (!create) return;
    std::call_once(opened_, [this] { open_now(true); });
    dirty_ = true;
}
void DataFile::open_now(bool create) const {
    // A scanner or a backup can hold the file for a moment.
    for (int tries = 0; ; ++tries) {
        handle_ = CreateFileW(path_.c_str(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ, nullptr, create ? CREATE_NEW : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ != INVALID_HANDLE_VALUE || GetLastError() != ERROR_SHARING_VIOLATION || tries == 500) break;
        Sleep(10);
    }
    if (handle_ == INVALID_HANDLE_VALUE) { handle_ = nullptr; failed("open"); }
    try {
        LARGE_INTEGER size;
        if (!GetFileSizeEx(handle_, &size)) failed("size");
        size_ = size.QuadPart;
        // Microsoft winioctl.h FSCTL_SET_SPARSE / FSCTL_SET_ZERO_DATA:
        // permit large zero-filled holes without allocating the entire file.
        DWORD returned = 0;
        if (!DeviceIoControl(handle_, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr)) failed("sparse");
    } catch (...) { CloseHandle(handle_); handle_ = nullptr; throw; }
}
DataFile::DataFile(std::shared_ptr<void> handle, uint64_t length) : picked_(std::move(handle)) {
    std::call_once(opened_, [this, length] { handle_ = picked_.get(); size_ = length; });
}
DataFile::~DataFile() { if (handle_ && !picked_) CloseHandle(handle_); }
void DataFile::read(uint64_t offset, uint8_t* out, uint64_t length) const {
    open();
    if (offset > size_ || length > size_ - offset) throw std::runtime_error("data file read beyond EOF");
    while (length) {
        DWORD count = DWORD(std::min<uint64_t>(length, 1024 * 1024)), got = 0;
        auto position = at(offset);
        if (!ReadFile(handle_, out, count, &got, &position)) io_error("read", bool(picked_));
        if (!got && picked_) throw PickError(5);
        if (!got) throw std::runtime_error("data file unexpected EOF");
        out += got; offset += got; length -= got;
    }
}
void DataFile::resize(uint64_t length) {
    open();
    if (length == size_) return;
    if (length > INT64_MAX) throw std::runtime_error("data file exceeds signed offsets");
    LARGE_INTEGER position{}; position.QuadPart = length;
    if (!SetFilePointerEx(handle_, position, nullptr, FILE_BEGIN)) io_error("seek", bool(picked_));
    if (!SetEndOfFile(handle_)) io_error("truncate", bool(picked_));
    if (length > size_ && !picked_) {
        FILE_ZERO_DATA_INFORMATION zero{};
        zero.FileOffset.QuadPart = size_; zero.BeyondFinalZero.QuadPart = length;
        DWORD returned = 0;
        if (!DeviceIoControl(handle_, FSCTL_SET_ZERO_DATA, &zero, sizeof zero, nullptr, 0, &returned, nullptr)) failed("zero extension");
    }
    size_ = length; dirty_ = true;
}
void DataFile::write(uint64_t offset, const uint8_t* in, uint64_t length) {
    if (!length) return;
    open();
    if (offset > INT64_MAX || length > INT64_MAX - offset) throw std::runtime_error("data file write overflow");
    // Writing at the end makes the file longer by itself. To set the length
    // first took several times as long as the write, for every line of a log.
    if (offset > size_) resize(offset);
    while (length) {
        DWORD count = DWORD(std::min<uint64_t>(length, 1024 * 1024)), sent = 0;
        auto position = at(offset);
        if (!WriteFile(handle_, in, count, &sent, &position)) io_error("write", bool(picked_));
        if (!sent && picked_) throw PickError(5);
        if (!sent) throw std::runtime_error("data file zero-length write");
        in += sent; offset += sent; length -= sent;
        size_ = std::max(size_, offset);
    }
    dirty_ = true;
}
void DataFile::flush() {
    if (dirty_ && !FlushFileBuffers(handle_)) failed("flush");
    dirty_ = false;
}
}
