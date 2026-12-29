#pragma once
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <memory>
#include <stdexcept>

namespace ipa {
// A data-volume payload, addressed by an opaque name, never a guest path.
// The vnode table serializes access. Bytes are read on demand by the OS. An
// existing file is opened at its first use: an App keeps tens of thousands of
// files, and reads a few of them in one run.
class DataFile {
public:
    struct PickError : std::runtime_error {
        int error;
        explicit PickError(int number) : std::runtime_error("picked file I/O failed"), error(number) {}
    };
    DataFile(const std::filesystem::path&, bool create);
    DataFile(std::shared_ptr<void> handle, uint64_t length);
    ~DataFile();
    DataFile(const DataFile&) = delete;
    DataFile& operator=(const DataFile&) = delete;
    uint64_t size() const { open(); return size_; }
    void read(uint64_t offset, uint8_t* out, uint64_t length) const;
    void write(uint64_t offset, const uint8_t* in, uint64_t length);
    void resize(uint64_t length);
    void flush();
private:
    void open() const { std::call_once(opened_, [this] { open_now(false); }); }
    void open_now(bool create) const;
    std::filesystem::path path_;
    std::shared_ptr<void> picked_;
    mutable std::once_flag opened_;
    mutable void* handle_ = nullptr;
    mutable uint64_t size_ = 0;
    bool dirty_ = false;
};
}
