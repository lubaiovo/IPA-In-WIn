#pragma once
#include "../guest/shim/drop_bridge.h"
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace ipa {
struct Process;
struct DropContents;

// Between the thread of the window and the main thread of the App. Only with --drag-drop.
struct DropInbox {
    std::atomic_bool subscribed = false;
    std::mutex mutex;
    void* replied = nullptr; // an event of the window, which waits for the answer
    // Of the drag that is over the window. An App that is busy answers a hover of before; that is news as long
    // as nothing newer has been answered.
    uint64_t serial = 0, session = 0, pending = 0, answered = 0;
    bool accepted = false;
    std::deque<std::vector<uint8_t>> events;
    std::map<uint64_t, std::shared_ptr<DropContents>> transfers;

    uint64_t call(Process&, uint64_t operation, uint64_t argument);
    uint64_t pressed = 0, outgoing = 0;
    bool export_png = false;
    std::vector<uint8_t> export_data;
    uint64_t export_call(Process&, uint64_t operation, uint64_t argument);
};

// Lives on the window STA, from creation of the DXGI child until revoke.
class WindowDrop {
public:
    WindowDrop(Process&, void* picture);
    ~WindowDrop();
    intptr_t simulate(uintptr_t data);
    void button(uint32_t phase);
    void outside(void* owner, std::function<void()> cancel);
    WindowDrop(const WindowDrop&) = delete;
    WindowDrop& operator=(const WindowDrop&) = delete;
private:
    struct Target;
    Target* target_ = nullptr;
    bool initialized_ = false;
    bool exporting_ = false;
    void* replied_ = nullptr;
};
}
