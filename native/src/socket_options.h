// The names of xnu-10002.81.5 uipc_socket.c, tcp_usrreq.c, udp_usrreq.c, ip_output.c and ip6_output.c.
#pragma once
namespace ipa {
// What getsockopt or setsockopt answers for a level or name the kernel does not have
// (EINVAL, ENOPROTOOPT or EOPNOTSUPP), or -1 when it has the option.
int missing_socket_option(bool set, int domain, int protocol, int level, int name);
// Traffic classes, radio and power hints, and tuning of TCP timers. Windows has no
// counterpart. They do not change what is transferred: the value is kept for getsockopt.
bool hint_socket_option(int level, int name);
}
