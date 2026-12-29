// Per-fileglob state of an ordinary XNU network policy client descriptor.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ipa {
class Cpu;
class GuestMemory;
struct Multipath;
struct NecpDescriptor {
    ~NecpDescriptor();
    using Id = std::array<uint8_t, 16>;
    struct Client {
        std::vector<uint8_t> parameters;
        std::vector<uint8_t> online_result;
        bool unread = true;
        bool routed = false; // online_result is evaluated against the attached ifnets
    };
    // A flow registration. It has a result once a socket of it is connected.
    struct Flow {
        Id client{};
        const void* socket = nullptr;
        std::weak_ptr<Multipath> multipath;
        std::vector<uint8_t> result;
        bool unread = false;
        int stats_slot = -1; // necp_all_stats object in the stats arena
    };
    std::map<Id, Client> clients;
    std::map<Id, Flow> flows;
    std::atomic<size_t> unread_count{0};
    int action(Cpu&, uint64_t& copied, std::string& unsupported);
    // SO_NECP_CLIENTUUID: `id` is a flow, or a client without flows, which gets one.
    int register_multipath(Id& id, const std::shared_ptr<Multipath>& parent);
    bool attach_socket(const Id& id, const void* socket);
    bool connect_socket(const void* socket, const std::vector<uint8_t>& local, const std::vector<uint8_t>& remote, uint32_t interface_index);
    void detach_socket(const void* socket);
private:
    Id add_flow(const Id& client);
    void mark(Flow& flow, bool unread);
    void release_stats(Flow& flow);
    // necp_arena_create: the per-descriptor stats arena (skmem) mapped into
    // the task, NECP_MAX_PER_PROCESS_CLIENT_STATISTICS_STRUCTS objects.
    GuestMemory* stats_memory_ = nullptr;
    uint64_t stats_base_ = 0, stats_size_ = 0;
    std::vector<bool> stats_used_;
    std::mutex mutex_;
};
// knote_fdclose observes the individual descriptor, even when a dup still
// owns the shared fileglob. Only the descriptor table owns this token.
// The registration of one socket. The socket takes it along when it is closed.
struct NecpSocketFlow {
    std::weak_ptr<NecpDescriptor> owner;
    const void* socket;
    NecpDescriptor::Id id;
    ~NecpSocketFlow() { if (auto o = owner.lock()) o->detach_socket(socket); }
};
struct NecpReadSource { std::shared_ptr<NecpDescriptor> file; };
std::vector<uint8_t> necp_online_result(const NecpDescriptor::Id&, const std::vector<uint8_t>&, bool network, std::string& unsupported);
// NECP_CLIENT_PARAMETER_BOUND_INTERFACE: the index of the interface, 0 without one.
uint32_t necp_bound_interface(const std::vector<uint8_t>& parameters, bool network);
// The sockaddr that the client binds to; empty without one and for the wildcard.
std::vector<uint8_t> necp_local_address(const std::vector<uint8_t>& parameters);
}
