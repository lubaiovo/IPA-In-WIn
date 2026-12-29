#pragma once

#include <array>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include "ipc_mutex.h"
#include <set>
#include <string>
#include <vector>

#include "surface_memory.h"

namespace ipa {

class GuestMemory;
struct SurfaceObject;

// The host side of AppleVideoToolboxParavirtualizationDriver, the IOKit
// service 21D61 VideoToolboxParavirtualizationSupport opens
// (_VTParavirtualizationGuestSupportSetUpWithHandlers, 0x21e116780) so that
// VideoToolbox registers decoders the host provides
// (vtLoadParavirtualizedVideoDecoders, 0x1987d94c0). One object per user
// client. The guest library's external-method use:
//   0  scalar in {size}, out {capacity, send buffer, IODataQueueMemory}
//   1  struct in {guest UUID}: register; 2: deregister
//   3  scalar in {size, five IOSurface IDs}, out {status}: one message
//   4  no arguments, after the guest drained the queue
// Messages are 'vtpv' atoms followed by 'para' atoms (VideoToolbox
// _VTParavirtualizationCreateMessageAndByteStream, 0x1989836e8). Host
// messages and replies go through the data queue; IOSharedDataQueue::enqueue
// rules and its header-only data-available notification apply.
class VideoToolboxConnection : public std::enable_shared_from_this<VideoToolboxConnection> {
public:
    struct Host {
        IpcMutex* domain_mutex = nullptr;   // the IPC domain lock
        std::shared_ptr<void> keep_domain;    // keeps the lock alive for decoder threads
        // Called with the domain mutex held.
        std::function<void()> notify;          // send the data-available message
        std::function<std::shared_ptr<SurfaceObject>(uint32_t)> surface;
        std::function<void(const std::string&)> stop; // records a fault that stops the guest
        bool trace = false;
    };

    explicit VideoToolboxConnection(Host host);
    ~VideoToolboxConnection();

    // External methods; all are called with the domain mutex held and
    // return an IOReturn. An empty `unsupported` means the result is final;
    // otherwise the caller stops the guest with that text.
    int32_t map_buffers(GuestMemory&, uint64_t size, std::array<uint64_t, 3>& out);
    int32_t register_guest(const uint8_t* uuid, bool add);
    int32_t send(uint64_t size, const std::array<uint32_t, 5>& surfaces, uint64_t& status, std::string& unsupported);
    void drained();
    // io_service_close and the last send right: decoders stop.
    void close();

    struct Decoder;
    struct Encoder;
    struct Message;
private:
#ifdef IPA_VT_LIFECYCLE_PROBE
    friend struct VideoLifecycleProbe;
#endif
    // Used by decoder threads: takes the domain mutex.
    bool post_from_decoder(const Message&,const Decoder&);
    bool is_current_decoder(const Decoder&) const; // domain mutex held
    // Session actions, with the domain mutex held.
    void dispose_decoder(Message&&);
    void route_buffer_reply(Message&&);
    bool post_locked(const Message&, std::string& why); // domain mutex held
    bool reply_now(const Message& reply, std::string& unsupported);

    Host host_;
    SharedRegion send_buffer_, queue_;
    std::set<std::array<uint8_t, 16>> guests_;
    std::map<std::array<uint8_t, 16>, std::shared_ptr<Decoder>> decoders_;
    std::map<std::array<uint8_t, 16>, std::shared_ptr<Encoder>> encoders_;
    std::condition_variable_any space_;
    bool closed_ = false;
};

} // namespace ipa
