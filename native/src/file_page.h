#pragma once
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace ipa {
class GuestMemory;

// The vnode and every MAP_SHARED alias hold the same 16 KiB backing page.
class FilePage {
public:
    FilePage();
    ~FilePage();
    FilePage(const FilePage&) = delete;
    FilePage& operator=(const FilePage&) = delete;
    uint8_t* data() const { return data_; }
    bool attach(uint8_t* address) const;
    // Guest views where this page is currently attached. A shrinking file
    // revokes them (ubc_setsize_ex invalidates pages past the new EOF), so
    // the next access faults with SIGBUS. GuestMemory calls these under its
    // own lock; views_mutex_ is a leaf, so the file system copies views()
    // before it calls into GuestMemory.
    void add_view(GuestMemory* memory, uint64_t address);
    void remove_view(GuestMemory* memory, uint64_t address);
    std::vector<std::pair<GuestMemory*, uint64_t>> views() const;
private:
    intptr_t handle_ = 0;
    uint8_t* data_ = nullptr;
    mutable std::mutex views_mutex_;
    std::vector<std::pair<GuestMemory*, uint64_t>> views_;
};
}
