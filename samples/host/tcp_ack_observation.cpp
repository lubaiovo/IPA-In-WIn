// Independent process-owned IPv4 loopback observations. No EStats setters.
// SDK contracts: GetPerTcpConnectionEStats, TCP_ESTATS_DATA_ROD_v0,
// TCP_ESTATS_SEND_BUFF_ROD_v0 and TCP_INFO_v0 (Microsoft Learn).
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <mstcpip.h>
#include <tcpestats.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

static ULONGLONG start_ms;
static uint64_t sent[2]{}, received[2]{};
static void require(bool condition, const char* what) {
    if (!condition) throw std::runtime_error(what);
}
struct Socket {
    SOCKET value = INVALID_SOCKET;
    ~Socket() { if (value != INVALID_SOCKET) closesocket(value); }
};
static void hex(const void* p, size_t size) {
    auto bytes = static_cast<const unsigned char*>(p);
    std::putchar('"');
    for (size_t i = 0; i < size; ++i) std::printf("%02x", bytes[i]);
    std::putchar('"');
}
static sockaddr_in address(SOCKET s, bool peer) {
    sockaddr_in a{};
    int size = sizeof(a);
    require((peer ? getpeername(s, reinterpret_cast<sockaddr*>(&a), &size)
                  : getsockname(s, reinterpret_cast<sockaddr*>(&a), &size)) == 0,
            "socket address query failed");
    require(a.sin_family == AF_INET && a.sin_addr.s_addr == htonl(INADDR_LOOPBACK),
            "socket escaped IPv4 loopback");
    return a;
}
static DWORD row_for(SOCKET s, MIB_TCPROW& row) {
    const auto local = address(s, false), remote = address(s, true);
    DWORD size = 0;
    DWORD result = GetTcpTable(nullptr, &size, FALSE);
    if (result != ERROR_INSUFFICIENT_BUFFER) return result;
    std::vector<unsigned char> data(size);
    auto table = reinterpret_cast<PMIB_TCPTABLE>(data.data());
    result = GetTcpTable(table, &size, FALSE);
    if (result != NO_ERROR) return result;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& r = table->table[i];
        if (r.dwLocalAddr == local.sin_addr.s_addr &&
            r.dwRemoteAddr == remote.sin_addr.s_addr &&
            r.dwLocalPort == local.sin_port && r.dwRemotePort == remote.sin_port) {
            row = r;
            return NO_ERROR;
        }
    }
    return ERROR_NOT_FOUND;
}
template<class RW, class ROD>
static void estats(MIB_TCPROW& row, TCP_ESTATS_TYPE type) {
    RW rw{};
    DWORD status = GetPerTcpConnectionEStats(&row, type,
        reinterpret_cast<PUCHAR>(&rw), 0, sizeof(rw), nullptr, 0, 0, nullptr, 0, 0);
    std::printf("{\"rw_status\":%lu,\"enabled\":", status);
    if (status == NO_ERROR) std::printf("%s", rw.EnableCollection ? "true" : "false");
    else std::printf("null");
    std::printf(",\"rw_raw\":"); hex(&rw, sizeof(rw));
    if (status != NO_ERROR || !rw.EnableCollection) {
        std::printf(",\"rod_status\":null,\"rod\":null}");
        return;
    }
    ROD rod{};
    RW recheck{};
    status = GetPerTcpConnectionEStats(&row, type,
        reinterpret_cast<PUCHAR>(&recheck), 0, sizeof(recheck), nullptr, 0, 0,
        reinterpret_cast<PUCHAR>(&rod), 0, sizeof(rod));
    std::printf(",\"rod_status\":%lu,\"enabled_recheck\":%s,\"rod\":",
                status, recheck.EnableCollection ? "true" : "false");
    if (status != NO_ERROR || !recheck.EnableCollection) std::printf("null");
    else if constexpr (sizeof(ROD) == sizeof(TCP_ESTATS_DATA_ROD_v0)) {
        const auto& d = reinterpret_cast<const TCP_ESTATS_DATA_ROD_v0&>(rod);
        std::printf("{\"DataBytesOut\":%llu,\"DataSegsOut\":%llu,\"DataBytesIn\":%llu,"
          "\"DataSegsIn\":%llu,\"SegsOut\":%llu,\"SegsIn\":%llu,\"SoftErrors\":%lu,"
          "\"SoftErrorReason\":%lu,\"SndUna\":%lu,\"SndNxt\":%lu,\"SndMax\":%lu,"
          "\"ThruBytesAcked\":%llu,\"RcvNxt\":%lu,\"ThruBytesReceived\":%llu,\"raw\":",
          d.DataBytesOut,d.DataSegsOut,d.DataBytesIn,d.DataSegsIn,d.SegsOut,d.SegsIn,
          d.SoftErrors,d.SoftErrorReason,d.SndUna,d.SndNxt,d.SndMax,d.ThruBytesAcked,
          d.RcvNxt,d.ThruBytesReceived);
        hex(&rod,sizeof(rod)); std::putchar('}');
    } else {
        const auto& d = reinterpret_cast<const TCP_ESTATS_SEND_BUFF_ROD_v0&>(rod);
        std::printf("{\"CurRetxQueue\":%llu,\"MaxRetxQueue\":%llu,\"CurAppWQueue\":%llu,"
                    "\"MaxAppWQueue\":%llu,\"raw\":", static_cast<uint64_t>(d.CurRetxQueue),
                    static_cast<uint64_t>(d.MaxRetxQueue),static_cast<uint64_t>(d.CurAppWQueue),
                    static_cast<uint64_t>(d.MaxAppWQueue));
        hex(&rod,sizeof(rod)); std::putchar('}');
    }
    std::putchar('}');
}
static void snapshot(const char* stage, SOCKET s, int side) {
    const auto local = address(s,false), remote = address(s,true);
    std::printf("{\"kind\":\"snapshot\",\"stage\":\"%s\",\"side\":%d,\"elapsed_ms\":%llu,"
      "\"local_port\":%u,\"remote_port\":%u,\"accepted_bytes\":%llu,\"read_bytes\":%llu,",
      stage,side,GetTickCount64()-start_ms,ntohs(local.sin_port),ntohs(remote.sin_port),sent[side],received[side]);
    MIB_TCPROW row{};
    DWORD status = row_for(s,row);
    std::printf("\"row_status\":%lu,\"row_state\":%lu,\"data\":",status,row.dwState);
    if (status == NO_ERROR) estats<TCP_ESTATS_DATA_RW_v0,TCP_ESTATS_DATA_ROD_v0>(row,TcpConnectionEstatsData);
    else std::printf("null");
    std::printf(",\"send_buff\":");
    if (status == NO_ERROR) estats<TCP_ESTATS_SEND_BUFF_RW_v0,TCP_ESTATS_SEND_BUFF_ROD_v0>(row,TcpConnectionEstatsSendBuff);
    else std::printf("null");
    TCP_INFO_v0 info{};
    DWORD version=0, returned=0;
    const int result=WSAIoctl(s,SIO_TCP_INFO,&version,sizeof(version),&info,sizeof(info),&returned,nullptr,nullptr);
    std::printf(",\"tcp_info\":{\"result\":%d,\"wsa_error\":%d,\"returned\":%lu,\"fields\":",
                result,result ? WSAGetLastError() : 0,returned);
    if (result || returned < sizeof(info)) std::printf("null");
    else {
        std::printf("{\"State\":%d,\"Mss\":%lu,\"ConnectionTimeMs\":%llu,\"TimestampsEnabled\":%u,"
          "\"RttUs\":%lu,\"MinRttUs\":%lu,\"BytesInFlight\":%lu,\"Cwnd\":%lu,\"SndWnd\":%lu,"
          "\"RcvWnd\":%lu,\"RcvBuf\":%lu,\"BytesOut\":%llu,\"BytesIn\":%llu,"
          "\"BytesReordered\":%lu,\"BytesRetrans\":%lu,\"FastRetrans\":%lu,\"DupAcksIn\":%lu,"
          "\"TimeoutEpisodes\":%lu,\"SynRetrans\":%u}",info.State,info.Mss,info.ConnectionTimeMs,
          info.TimestampsEnabled,info.RttUs,info.MinRttUs,info.BytesInFlight,info.Cwnd,info.SndWnd,
          info.RcvWnd,info.RcvBuf,info.BytesOut,info.BytesIn,info.BytesReordered,info.BytesRetrans,
          info.FastRetrans,info.DupAcksIn,info.TimeoutEpisodes,info.SynRetrans);
    }
    std::printf(",\"raw\":"); hex(&info,sizeof(info));
    std::printf("}}\n"); std::fflush(stdout);
}
static unsigned char pattern(uint64_t offset,int side) { return static_cast<unsigned char>((offset*37+side*91+13)%251); }
static bool send_some(SOCKET s,int side,uint64_t target) {
    if (sent[side]>=target) return false;
    char buffer[4096];
    int n=static_cast<int>((target-sent[side])<sizeof(buffer) ? target-sent[side] : sizeof(buffer));
    for(int i=0;i<n;++i) buffer[i]=static_cast<char>(pattern(sent[side]+i,side));
    n=send(s,buffer,n,0);
    if(n==SOCKET_ERROR) { require(WSAGetLastError()==WSAEWOULDBLOCK,"send failed"); return false; }
    require(n>0,"zero send"); sent[side]+=n; return true;
}
static bool read_some(SOCKET s,int side) {
    char buffer[8192];
    const int n=recv(s,buffer,sizeof(buffer),0);
    if(n==SOCKET_ERROR) { require(WSAGetLastError()==WSAEWOULDBLOCK,"recv failed"); return false; }
    require(n>0,"unexpected EOF");
    for(int i=0;i<n;++i) require(static_cast<unsigned char>(buffer[i])==pattern(received[side]+i,1-side),"payload mismatch");
    received[side]+=n; return true;
}
static void transfer(SOCKET a,SOCKET b,int side,uint64_t target) {
    const auto deadline=GetTickCount64()+8000;
    while(sent[side]<target || received[1-side]<target) {
        require(GetTickCount64()<deadline,"transfer deadline exceeded");
        const bool wrote=send_some(a,side,target);
        const bool read=read_some(b,1-side);
        if(!wrote && !read) Sleep(1);
    }
}
int main() {
    try {
        start_ms=GetTickCount64();
        WSADATA data{}; require(WSAStartup(MAKEWORD(2,2),&data)==0,"WSAStartup failed");
        HANDLE token=nullptr; TOKEN_ELEVATION elevation{}; DWORD bytes=0;
        BOOL elevation_ok=OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token);
        if(elevation_ok) { elevation_ok=GetTokenInformation(token,TokenElevation,&elevation,sizeof(elevation),&bytes); CloseHandle(token); }
        std::printf("{\"kind\":\"metadata\",\"pid\":%lu,\"token_query_ok\":%s,\"elevated\":%s,"
          "\"scope\":\"process-owned IPv4 loopback only\",\"estats_setters\":false,"
          "\"tcp_info_size\":%zu,\"data_rod_size\":%zu,\"send_buff_rod_size\":%zu}\n",
          GetCurrentProcessId(),elevation_ok?"true":"false",elevation.TokenIsElevated?"true":"false",
          sizeof(TCP_INFO_v0),sizeof(TCP_ESTATS_DATA_ROD_v0),sizeof(TCP_ESTATS_SEND_BUFF_ROD_v0));
        require(elevation_ok && !elevation.TokenIsElevated,"ordinary process token required");
        Socket listener,client,peer;
        listener.value=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
        client.value=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
        require(listener.value!=INVALID_SOCKET && client.value!=INVALID_SOCKET,"socket failed");
        sockaddr_in addr{}; addr.sin_family=AF_INET; addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        require(bind(listener.value,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))==0,"bind failed");
        require(listen(listener.value,1)==0,"listen failed"); addr=address(listener.value,false);
        require(connect(client.value,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))==0,"connect failed");
        peer.value=accept(listener.value,nullptr,nullptr); require(peer.value!=INVALID_SOCKET,"accept failed");
        int small=4096;
        require(setsockopt(client.value,SOL_SOCKET,SO_SNDBUF,reinterpret_cast<char*>(&small),sizeof(small))==0,"SO_SNDBUF failed");
        require(setsockopt(peer.value,SOL_SOCKET,SO_RCVBUF,reinterpret_cast<char*>(&small),sizeof(small))==0,"SO_RCVBUF failed");
        u_long mode=1;
        require(ioctlsocket(client.value,FIONBIO,&mode)==0 && ioctlsocket(peer.value,FIONBIO,&mode)==0,"nonblocking failed");
        for(int side=0;side<2;++side) {
            SOCKET s=side?peer.value:client.value; int snd=0,rcv=0,len=sizeof(int);
            require(getsockopt(s,SOL_SOCKET,SO_SNDBUF,reinterpret_cast<char*>(&snd),&len)==0,"get SO_SNDBUF failed");
            len=sizeof(int); require(getsockopt(s,SOL_SOCKET,SO_RCVBUF,reinterpret_cast<char*>(&rcv),&len)==0,"get SO_RCVBUF failed");
            std::printf("{\"kind\":\"socket_buffers\",\"side\":%d,\"SO_SNDBUF\":%d,\"SO_RCVBUF\":%d}\n",side,snd,rcv);
        }
        auto both=[&](const char* stage) { snapshot(stage,client.value,0); snapshot(stage,peer.value,1); };
        both("connected");
        transfer(client.value,peer.value,0,1); both("one_byte_read");
        transfer(client.value,peer.value,0,32); both("thirty_two_bytes_read");
        const uint64_t target=512*1024;
        while(send_some(client.value,0,target)) {}
        both("receiver_paused_immediate"); Sleep(200); both("receiver_paused_200ms");
        transfer(client.value,peer.value,0,target); Sleep(20); both("forward_drained");
        transfer(peer.value,client.value,1,8192); Sleep(20); both("reverse_drained");
        std::printf("{\"kind\":\"complete\",\"payload_verified\":true,\"client_sent\":%llu,\"peer_read\":%llu,"
                    "\"peer_sent\":%llu,\"client_read\":%llu,\"elapsed_ms\":%llu}\n",sent[0],received[1],sent[1],received[0],GetTickCount64()-start_ms);
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"probe failure: %s, WSA=%d, win32=%lu\n",e.what(),WSAGetLastError(),GetLastError());
        return 1;
    }
}
