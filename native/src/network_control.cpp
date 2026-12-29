#include "kernel_files.h"
#include "guest_process.h"
#include "network_interfaces.h"
#include <algorithm>
#include <cstring>
namespace ipa {
namespace {
template<class T> T read(const uint8_t* p) { T n; std::memcpy(&n,p,sizeof n); return n; }
template<class T> void put(std::vector<uint8_t>& b,size_t at,T n) { std::memcpy(b.data()+at,&n,sizeof n); }
// Virtual kernel's default RFC 6724 policy table, exactly the defaults in
// xnu-10002.81.5 bsd/netinet6/in6_src.c::addrsel_policy_init. Not host identity.
std::pair<uint16_t,uint16_t> policy(std::span<const uint8_t> sa) {
    if(sa.size()<2) return {0,0};
    if(sa[1]==2) return {4,35};
    if(sa[1]!=30 || sa.size()<28) return {0,0};
    auto p=sa.subspan(8,16);
    auto zero=[&](size_t n){return std::all_of(p.begin(),p.begin()+n,[](uint8_t b){return !b;});};
    if(zero(15) && p[15]==1) return {0,50};
    if(zero(10) && p[10]==255 && p[11]==255) return {4,35};
    if(zero(12)) return {3,1};
    if(p[0]==0x20 && p[1]==2) return {2,30};
    if(p[0]==0x20 && p[1]==1 && p[2]==0 && p[3]==0) return {5,5};
    if((p[0]&0xfe)==0xfc) return {13,3};
    if(p[0]==0xfe && (p[1]&0xc0)==0xc0) return {11,1};
    if(p[0]==0x3f && p[1]==0xfe) return {12,1};
    return {1,40};
}
int netsrc(std::span<const uint8_t> request,std::vector<uint8_t>& reply,bool network) {
    // bsd/net/netsrc.h: req=36, repv1=40, repv2=56; native-endian fields.
    if(request.size()<36) return 22;
    uint32_t version=read<uint32_t>(request.data()),scope=read<uint32_t>(request.data()+4);
    if(version!=1 && version!=2) return 22;
    auto destination=request.subspan(8,28);
    if((destination[1]!=2 && destination[1]!=30) || destination[0]<(destination[1]==2?16:28)) return 22;
    size_t start=destination[1]==2?4:8,end=destination[1]==2?8:24;
    if(std::all_of(destination.begin()+start,destination.begin()+end,[](uint8_t b){return !b;})) return 22;
    auto route=attached_route(destination,scope,network);
    if(version==1 && !route) return 65;
    reply.assign(version==1?40:56,0);
    uint32_t flags=0;
    if(route) {
        std::copy(route->source.begin(),route->source.end(),reply.begin());
        flags=0x20 | (route->direct?0x40:0);
        if(version==2) put<uint16_t>(reply,52,uint16_t(route->index));
    } else if(destination[1]==30) { reply[0]=28; reply[1]=30; }
    // No nstat route collector is installed in this virtual kernel, so its
    // optional RTT/connection counters remain zero, as netsrc_common specifies.
    const size_t p=version==1?30:44;
    if(version==1) put<uint16_t>(reply,28,uint16_t(flags&0x1f)); else put<uint32_t>(reply,40,flags);
    auto [src_label,src_precedence]=policy(std::span(reply).first(28));
    auto [dst_label,dst_precedence]=policy(destination);
    put<uint16_t>(reply,p,src_label); put<uint16_t>(reply,p+2,src_precedence);
    put<uint16_t>(reply,p+4,dst_label); put<uint16_t>(reply,p+6,dst_precedence);
    return 0;
}
}
// xnu-10002.81.5 proc_info.c pid_socketinfo / fill_fileinfo, socket_info.c
// fill_common_sockinfo and kern_control.c kctl_fill_socketinfo. Caller owns
// the fd/namespace lock. The only PF_SYSTEM endpoint here is the datagram
// controller, without listen queues, out-of-band data or deferred errors.
void KernelFiles::fill_control_info(const Descriptor& descriptor, ProcFdSocketInfoSnapshot& snapshot) const {
    const auto& file = *descriptor.file;
    const auto& socket = *file.socket;
    const auto& endpoint = *socket.control;
    // Fileports and SCM_RIGHTS cannot carry a kernel control socket in this
    // runtime. Only installed fileprocs count. Ignore temporary C++ owners.
    for (const auto& [fd, other] : descriptors_) {
        if (&other != &descriptor && other.file == descriptor.file) {
            snapshot.status |= 1; // PROC_FP_SHARED
            break;
        }
    }
    auto& out = snapshot.output.emplace(); // pid_socketinfo bzero, including union tail
    out.open_flags = snapshot.open_flags;
    out.status = snapshot.status;
    out.offset = file.offset;
    out.type = 2; // DTYPE_SOCKET
    out.guard_flags = snapshot.guard_flags;
    auto& si = out.info;
    si.socket = endpoint.socket_id;
    si.pcb = endpoint.pcb_id;
    si.type = socket.type;
    si.family = socket.domain;
    si.protocol = socket.protocol;
    si.options = uint16_t(socket.options);
    si.linger = int16_t(socket.linger[1]);
    // soisconnected, socreate_internal, soo_ioctl FIONBIO/FIOASYNC
    si.state = (endpoint.unit ? 2 : 0) | (socket.uid == 0 ? 0x80 : 0) |
               (file.flags & 4 ? 0x100 : 0) | (file.flags & 0x40 ? 0x200 : 0);
    auto fill_buffer = [&](socket_abi::BufferInfo& buf, size_t side) {
        buf.high = uint32_t(socket.buffer_bytes[side]);
        buf.max_memory = std::min(buf.high * 8, socket_abi::sb_max); // sbreserve
        buf.low = endpoint.low[side];
        buf.ticks = snapshot.timeout_ticks[side];
        // SB_KCTL is bit 16, discarded by fill_sockbuf_info's short cast.
        const auto& watches = endpoint.watches[side];
        const bool attached = std::any_of(watches.begin(), watches.end(),
            [](const auto& watch) { return !ControlEndpoint::expired(watch); });
        buf.flags = (side ? 4 : 0) | (endpoint.selected[side] ? 8 : 0) |
                    (file.flags & 0x40 ? 0x10 : 0) | (attached ? 0x40 : 0) |
                    (endpoint.user_size[side] ? 0x200 : 0);
    };
    fill_buffer(si.send, 0);
    fill_buffer(si.receive, 1);
    // netsrc_reply is 40 or 56 bytes with CTL_DATA_EOR. Each record fits
    // one internal packet mbuf (m_allocpacket_internal, sballoc). _MSIZE is
    // 512 on arm64 (sys/mbuf.h, CONFIG_MBUF_MCACHE only on MASTER.x86_64).
    si.receive.bytes = endpoint.queued_bytes;
    si.receive.memory = uint32_t(socket.control_replies.size()) * 512;
    si.kind = 6; // SOCKINFO_KERN_CTL
    if (!endpoint.unit) return; // kcb->kctl == NULL
    auto& ctl = si.control;
    ctl.id = socket_abi::netsrc_id;
    ctl.registered_unit = UINT32_MAX;
    ctl.receive_size = socket_abi::control_space[1];
    ctl.send_size = socket_abi::control_space[0];
    ctl.unit = endpoint.unit;
    std::memcpy(ctl.name, socket_abi::netsrc_name, sizeof socket_abi::netsrc_name);
}

bool KernelFiles::control_socket_call(Cpu& c,int64_t call,std::unique_lock<std::mutex>& lock, const SocketWrite* input) {
    auto fail=[&](int e){c.set_x(0,e);c.set_pstate(c.pstate()|(1u<<29));return true;};
    auto done=[&](uint64_t n=0){c.set_x(0,n);c.set_pstate(c.pstate()&~(1u<<29));return true;};
    auto missing=[&](const std::string& s){c.fault("kernel control "+s+" is not implemented",c.pc()-4,0);return true;};
    auto& mem=c.proc.mem;
    // kern_control.c: PF_SYSTEM/SYSPROTO_CONTROL datagram endpoint.
    if(call==97 && c.x(0)==32) {
        if(c.x(1)!=2 || c.x(2)!=2) return missing("socket type/protocol");
        ensure_network(c.proc);
        auto file=std::make_shared<OpenFile>();file->flags=2;
        file->socket.emplace(32,2,c.proc);
        auto& socket = *file->socket;
        socket.protocol = 2; // SYSPROTO_CONTROL
        socket.buffer_bytes = {}; // ctl_attach, no soreserve until ctl_setup_kctl
        socket.control = std::make_unique<ControlEndpoint>();
        socket.control->socket_id = namespace_->next_socket_object++;
        socket.control->pcb_id = namespace_->next_socket_object++;
        const int fd=allocate_fd({file,0}); return fd<0?fail(24):done(fd);
    }
    auto it=descriptors_.find(int(c.x(0)));
    if(it==descriptors_.end() || !it->second.file->socket || it->second.file->socket->domain!=32) return false;
    auto file=it->second.file;auto& socket=*file->socket;
    auto& endpoint = *socket.control;
    if(call==54 && c.x(1)==0xc0644e03) { // kern_control.h CTLIOCGINFO, ctl_info=100
        std::array<uint8_t,100> info{};
        if(!mem.read(c.x(2),info.data(),info.size())) return fail(14);
        const auto end=std::find(info.begin()+4,info.end(),0);
        if(end==info.end()) return fail(22);
        std::string name(info.begin()+4,end);
        if(name!=socket_abi::netsrc_name) return missing("service "+name);
        std::memcpy(info.data(),&socket_abi::netsrc_id,4);
        return mem.write(c.x(2),info.data(),info.size())?done():fail(14);
    }
    if(call==98 || call==409) {
        if(endpoint.unit) return fail(56);
        std::array<uint8_t,32> address{};
        if(c.x(2)!=32) return fail(22);
        if(!mem.read(c.x(1),address.data(),32)) return fail(14);
        if(address[1]!=32 || read<uint16_t>(address.data()+2)!=2) return fail(47);
        socket.update_owner(c.proc);
        if(read<uint32_t>(address.data()+4)!=socket_abi::netsrc_id) return fail(2);
        // kern_control.c ctl_setup_kctl: one namespace for all guest tasks.
        // An automatic unit uses the first hole in the list of live PCBs.
        auto& units = namespace_->control_units;
        std::erase_if(units, [](const auto& entry) { return entry.second.expired(); });
        uint32_t unit = read<uint32_t>(address.data()+8);
        if (unit && units.contains(unit)) return fail(16); // EBUSY
        if (!unit) {
            for (unit = 1; unit < 65536 && units.contains(unit); ++unit) {}
            if (unit == 65536) return fail(16);
        }
        units.emplace(unit, file);
        endpoint.unit = unit;
        socket.buffer_bytes = socket_abi::control_space;
        endpoint.low = {socket_abi::cluster_bytes, 1}; // uipc_socket2.c soreserve
        endpoint.selected = {};
        return done();
    }
    if (call == 32) return fail(102); // kctlsw uses pru_sockaddr_notsupp
    if (call == 31) { // getpeername / ctl_peeraddr
        if (!endpoint.unit) return fail(57);
        const auto length = mem.load<uint32_t>(c.x(2));
        if (!length) return fail(14);
        std::vector<uint8_t> address(32);
        address[0] = 32; address[1] = 32;
        put<uint16_t>(address,2,2);
        put(address,4,socket_abi::netsrc_id);
        put(address,8,endpoint.unit);
        if (*length && !mem.write(c.x(1),address.data(),std::min(*length,32u))) return fail(14);
        return mem.store<uint32_t>(c.x(2),32) ? done() : fail(14);
    }
    if (call == 118 && int(c.x(1)) == 0xffff && (int(c.x(2)) == 0x1003 || int(c.x(2)) == 0x1004)) {
        const auto size = c.x(3) ? mem.load<uint32_t>(c.x(4)) : std::optional<uint32_t>(0);
        if (!size) return fail(14);
        const auto n = std::min(*size,4u);
        if (n && !mem.write(c.x(3), &endpoint.low[int(c.x(2)) == 0x1004], n)) return fail(14);
        return mem.store<uint32_t>(c.x(4),n) ? done() : fail(14);
    }
    if(call==54 && c.x(1)==0x4004667f)
        return mem.store<uint32_t>(c.x(2),endpoint.queued_bytes)?done():fail(14); // soo_ioctl FIONREAD
    const bool send=call==133 || call==413 || input;
    const bool receive=call==29 || call==403 || call==3 || call==396;
    if(!send && !receive) return false;
    if(!endpoint.unit) return fail(57);
    const size_t count=input?input->size:c.x(2);
    if(count>INT32_MAX) return fail(22);
    const bool addressed=call==133 || call==413 || call==29 || call==403;
    int flags=addressed?int(c.x(3)):0;
    if(flags&~(send?0x80:0x82)) return missing("send/receive flags");
    if(addressed && c.x(4)) return missing("send/receive address");
    socket.update_owner(c.proc);
    if(send) {
        if (count > uint32_t(socket.buffer_bytes[0])) return fail(40); // sosendcheck, PR_ATOMIC
        std::vector<uint8_t> request(count,0),reply;
        if(!(input?input->copy(c,request.data()):mem.read(c.x(1),request.data(),count))) return fail(14);
        int e=netsrc(request,reply,c.proc.opts.network);if(e)return fail(e);
        // netsrc_reply -> ctl_enqueuedata(CTL_DATA_EOR). SB_KCTL uses
        // character space for admission, not a count of datagrams.
        if (endpoint.queued_bytes + reply.size() > uint32_t(socket.buffer_bytes[1])) return fail(55);
        endpoint.queued_bytes += uint32_t(reply.size());
        endpoint.selected[1] = false; // sorwakeup
        socket.control_replies.push_back(std::move(reply));++socket.control_sequence;
        network_->wake();return done(request.size());
    }
    while(socket.control_replies.empty()) {
        if((file->flags&4) || (flags&0x80)) return fail(35);
        const auto generation=readiness_generation_;
        if(const int slept=sleep(c,file_locks_changed_,lock,std::chrono::steady_clock::time_point::max(),
                                 [&]{return generation!=readiness_generation_;})) return fail(slept);
    }
    const auto& reply=socket.control_replies.front();const size_t n=std::min<size_t>(c.x(2),reply.size());
    if(n && !mem.write(c.x(1),reply.data(),n)) return fail(14);
    if(!(flags&2)) {
        endpoint.queued_bytes -= uint32_t(reply.size()); // discard tail of truncated datagram too
        socket.control_replies.pop_front();
    }
    return done(n);
}
}
