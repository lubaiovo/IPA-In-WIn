// One initial TCP subflow only. All parent transitions under KernelFiles::mutex_.
#pragma once
#include <chrono>
#include "host_network.h"
#include "necp_client.h"

namespace ipa {
struct Multipath {
    // mp_proto.c mpsw: connection required, PR_MULTICONN, PR_EVCONNINFO.
    static constexpr uint32_t protocol_flags = 0x04 | 0x1000 | 0x2000 | 0x08 | 0x100 | 0x80 | 0x4000 | 0x8000; // sys/protosw.h
    // mptcp_var.h: MPTCPS_*, MPTCPF_FALLBACK_TO_TCP, MPTSF_*.
    enum : uint8_t { closed = 0, established = 2, close_wait = 3, fin_wait = 4, last_ack = 6, terminate = 9 };
    static constexpr unsigned fallback = 2, initial = 0x40000, active = 0x2000, degraded = 0x100;
    uint8_t phase = closed;
    unsigned flags = 0, subflags = 0;
    uint32_t association = 0, connection = 0, last_id = 0, interface_index = 0;
    std::shared_ptr<std::chrono::steady_clock::time_point> retry;
    uint32_t send_sequence = 0, functional_type = 0, bound_flags = 0;
    uint64_t sent = 0, received = 0;
    int service = 0, alternate_port = 0, notsent_lowat = 0;
    bool checked = false, first_party = false, version_one = false;
    std::map<std::pair<int,int>, int32_t> options;
    std::shared_ptr<HostSocket> flow;
    std::weak_ptr<NecpDescriptor> owner;
    NecpDescriptor::Id client_id{}, registration{};
    std::map<uint8_t, std::string> attributes, flow_attributes;
    void set_attributes(std::span<const uint8_t> tlvs);
    std::vector<uint32_t> interfaces;
    int pending_error = 0;
    HostSocket::State state();
    int take_error();
    void start(std::shared_ptr<HostSocket>, uint32_t index);
    std::vector<uint8_t> information(bool global);
    // mptcp_usr_socheckopt, mptcp_ctloutput. Negative = valid but unsupported.
    int check_option(int level, int name, uint32_t size, bool set) const;
    int option(int level, int name, int32_t& value, bool set);
    int replay(HostSocket& host);
};
}
