// Test build only. The production multicast transport is compiled out.
// Only unicast between 127.0.0.1 ports is possible, even without a peer.
std::vector<NetworkInterface>& test_interfaces() {
    NetworkInterface nic;
    nic.index = 1;
    nic.generation = 1;
    nic.flags = 0x8001;
    Bytes address(16);
    address[0] = 16; address[1] = 2; address[4] = 127; address[7] = 1;
    nic.addresses.push_back({address,8});
    static std::vector<NetworkInterface> adapters{nic};
    return adapters;
}

#ifndef _WIN32
using SOCKET = int;
constexpr int INVALID_SOCKET = -1;
void closesocket(int fd) { ::close(fd); }
#endif
struct Transport {
    bool six;
    SOCKET fd = INVALID_SOCKET;
    std::set<uint32_t> joined;
    explicit Transport(bool ipv6) : six(ipv6) {}
    ~Transport() { close(); }
    void close() {
        if (fd != INVALID_SOCKET) closesocket(std::exchange(fd, INVALID_SOCKET));
        joined.clear();
    }
    void open(const Links& links) {
        close();
        if (six || links.empty()) return;
        const auto port = std::getenv("IPA_TEST_MDNS_LOOPBACK_PORT");
        if (!port) throw std::runtime_error("missing test peer");
        sockaddr_in addr{};
#ifndef _WIN32
        addr.sin_len = sizeof addr;
#endif
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr)) throw std::runtime_error("loopback bind");
        addr.sin_port = htons(uint16_t(std::atoi(port)));
        if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr)) throw std::runtime_error("loopback connect");
#ifdef _WIN32
        u_long nonblock = 1;
        if (ioctlsocket(fd, FIONBIO, &nonblock)) throw std::runtime_error("ioctlsocket");
#else
        if (fcntl(fd, F_SETFL, O_NONBLOCK)) throw std::runtime_error("fcntl");
#endif
        joined.insert(1);
    }
    void send(uint32_t index, const Bytes& data) {
        if (joined.contains(index)) ::send(fd, reinterpret_cast<const char*>(data.data()), int(data.size()), 0);
    }
    void drain(auto&& packet) {
        if (fd == INVALID_SOCKET) return;
        for (int left = 32; left; --left) {
            char raw[max_packet];
            const int n = recv(fd, raw, sizeof raw, 0);
            if (n < 0) break;
            packet(1, Packet{Bytes(raw,raw+n)});
        }
    }
};
