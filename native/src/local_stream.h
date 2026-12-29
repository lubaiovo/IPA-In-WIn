// AF_LOCAL stream and datagram pairs. ABI lives in local_socket_calls.cpp;
// service endpoints and guest endpoints share the same transport.
#pragma once
#include <array>
#include <functional>
#include <memory>
#include <span>
#include <vector>
#include <cstdint>
namespace ipa {
class LocalStream {
public:
    using Rights = std::vector<std::shared_ptr<void>>;
    struct State {
        size_t bytes, space;
        bool eof, broken;
        uint64_t read_sequence, write_sequence;
        size_t queued_bytes;
        int error;
        size_t receive_high, send_low, peer_space; // kqueue, sampled under the channel lock
    };
    static std::array<std::shared_ptr<LocalStream>, 2> pair(std::function<void()> changed, bool datagram = false);
    ~LocalStream();
    State state() const;
    // What socketinfo reports of both ends (uipc_usrreq.c unp_* accounting).
    struct Accounting {
        size_t bytes, protocol_bytes, records; // own receive queue
        size_t peer_bytes, peer_records;       // the other end's receive queue
        bool read_closed, write_closed, peer_write_closed, peer_detached, datagram;
    };
    Accounting accounting() const;
    int send(std::span<const uint8_t>, const Rights&, size_t& count);
    int receive(std::span<uint8_t>, Rights&, bool peek, size_t& count, bool* truncated = nullptr, bool* record = nullptr);
    int take_error();
    size_t next_size() const; // SO_NREAD: the first record of a datagram socket, else what is queued
    int shutdown(int how);
    size_t capacity(bool send) const;
    void capacity(bool send, size_t bytes);
    bool same_channel(const LocalStream&) const;
private:
    struct Channel;
    std::shared_ptr<Channel> channel_;
    unsigned side_;
    LocalStream(std::shared_ptr<Channel>, unsigned);
};
}
