#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ipa {
// Owned and pumped only by DnsService's request worker. Dropping a handle
// cancels the operation, including on a shared DNSServiceRef.
class Mdns {
public:
    using Bytes = std::vector<uint8_t>;
    struct Request {
        uint32_t op, flags, index;
        std::string name, kind, domain, host;
        uint16_t port = 0;
        Bytes txt;
        std::vector<uint16_t> types;
    };
    struct Task;
    using Handle = std::shared_ptr<Task>;
    using Deliver = std::function<void(uint32_t flags, uint32_t index, int error, const Bytes& body)>;

    explicit Mdns(bool trace);
    ~Mdns();
    int start(Request request, Deliver deliver, Handle& handle);
    int update(const Handle& handle, Bytes txt, uint32_t ttl);
    bool poll();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
