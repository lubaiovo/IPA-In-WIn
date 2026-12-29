// ioctl of a socket that asks about a network interface or its addresses.
#pragma once
#include <cstdint>
#include <span>
namespace ipa {
// xnu-10002.81.5 net/if.c ifioctl for the address commands, which go to
// in_control / in6_control / uipc of the socket's domain, and SIOCGIFMETRIC,
// SIOCGIFPHYS, SIOCGIFEFLAGS. `data` is the structure of the command, already copied in; it
// is copied out when the result is 0. The result is an errno, or -1 for a
// command that is not implemented.
int interface_ioctl(uint32_t command, int domain, std::span<uint8_t> data, bool network);
// soioctl for the groups other than 'i': there is no interface in the request,
// so in_control and in6_control answer ENXIO, a protocol without pru_control EOPNOTSUPP.
int other_socket_ioctl(uint32_t command, int domain);
}
