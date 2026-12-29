// MSVC /std:c++20 /O2 /EHsc /DNOMINMAX /Inative/src with host_network.cpp,
// network_interfaces.cpp, ws2_32.lib, iphlpapi.lib, ole32.lib and uuid.lib.
// Both TCP endpoints use the runner's transport, with only lo0 attached.
#include "host_network.h"
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Socket = std::shared_ptr<ipa::HostSocket>;
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); std::exit(1); } } while (0)

struct Events {
    std::mutex mutex;
    std::condition_variable changed;
    unsigned count = 0;
    void notify(const std::string& failure) {
        CHECK(failure.empty());
        std::lock_guard lock(mutex);
        ++count;
        changed.notify_one();
    }
    unsigned generation() {
        std::lock_guard lock(mutex);
        return count;
    }
    void wait(unsigned before) {
        std::unique_lock lock(mutex);
        CHECK(changed.wait_for(lock, 5s, [&] { return count != before; }));
    }
};

static double cpu_ms() {
    FILETIME creation, exit, kernel, user;
    CHECK(GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user));
    auto ticks = [](FILETIME t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    return (ticks(kernel) + ticks(user)) / 10000.;
}

static uint64_t cycles() {
    ULONG64 value;
    CHECK(QueryProcessCycleTime(GetCurrentProcess(), &value));
    return value;
}

int main() {
    Events events;
    ipa::HostNetwork network([&](auto& failure) { events.notify(failure); }, true);
    int error = 0;
    auto listener = network.open(2, 1, error);
    std::vector<uint8_t> addr{16, 2, 0, 0, 127, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0}, peer;
    CHECK(listener && !listener->bind(addr) && !listener->name(false, addr) && !listener->listen(16));
    std::vector<Socket> clients, servers;
    auto connect_one = [&] {
        auto client = network.open(2, 1, error);
        CHECK(client);
        int e = client->connect(addr);
        CHECK(!e || e == 36);
        Socket server;
        for (;;) {
            auto before = events.generation();
            if (!server) server = listener->accept(peer, error);
            CHECK(server || error == 35);
            if (server && !client->state().connecting) break;
            events.wait(before);
        }
        CHECK(!client->take_error());
        clients.push_back(client);
        servers.push_back(server);
    };
    std::vector<uint8_t> data(65536), result(data.size());
    for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(i * 13);
    auto transfer = [&](Socket& from, Socket& to, size_t size) {
        size_t sent = 0, received = 0;
        while (received < size) {
            auto before = events.generation();
            size_t n = 0;
            if (sent < size) {
                int e = from->send(std::span(data).subspan(sent, size - sent), 0, {}, n);
                CHECK(!e || e == 35);
                if (!e) sent += n;
            }
            int e = to->receive(std::span(result).subspan(received, size - received), 0, peer, n);
            if (e == 35) events.wait(before);
            else { CHECK(!e && n); received += n; }
        }
        CHECK(sent == size && std::equal(data.begin(), data.begin() + size, result.begin()));
    };
    auto run = [&](const char* test, int count, auto work) {
        auto wakes = events.generation();
        double cpu = cpu_ms();
        auto started = cycles();
        auto start = Clock::now();
        for (int i = 0; i < count; ++i) work(i, start);
        double sec = std::chrono::duration<double>(Clock::now() - start).count();
        std::printf("%s n=%d ms=%.2f us/op=%.2f cpu_ms=%.3f Mcycles=%.2f wakes=%u\n",
                    test, count, sec * 1000, sec * 1e6 / count, cpu_ms() - cpu,
                    (cycles() - started) / 1e6, events.generation() - wakes);
        std::fflush(stdout);
    };
    connect_one();
    auto ping = [&](int i, auto) {
        size_t index = i % clients.size();
        transfer(clients[index], servers[index], 32);
        transfer(servers[index], clients[index], 32);
    };
    for (int i = 0; i < 100; ++i) ping(i, Clock::now());
    run("stream64K", 4096, [&](int, auto) { transfer(clients[0], servers[0], data.size()); });
    run("rtt32", 10000, ping);
    run("video16K", 256, [&](int i, auto start) {
        std::this_thread::sleep_until(start + i * 8ms);
        transfer(servers[0], clients[0], 16384);
    });
    run("add999", 999, [&](int, auto) { connect_one(); });
    run("rtt32x1000", 1000, ping);
    network.stop();
}
