#pragma once
#include "local_stream.h"
#include <string>
namespace ipa {
// Host implementation of the mDNSResponder dnssd_ipc service, not a hook in
// libsystem_info/libsystem_dnssd. One request worker per guest process.
class DnsService {
public:
    using ExtractSocket = std::function<std::shared_ptr<LocalStream>(const std::shared_ptr<void>&)>;
    // Whether the program may ask for a Bonjour service type such as "_http._tcp" at all (NSBonjourServices).
    using Declared = std::function<bool(const std::string& type)>;
    // Without a network it answers the names of /etc/hosts and asks nobody else.
    DnsService(std::function<void()> changed, std::function<void(const std::string&)> failure, ExtractSocket, Declared, bool network, bool local_network, bool trace);
    ~DnsService();
    void stop();
    std::shared_ptr<LocalStream> connect();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
