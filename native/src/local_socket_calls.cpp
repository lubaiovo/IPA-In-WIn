// xnu-10002.81.5: uipc_syscalls.c socketpair/sendit/recvit,
// uipc_usrreq.c unp_internalize/unp_externalize, sys/socket.h user64_msghdr.
#include "kernel_files.h"
#include "guest_process.h"
#include <algorithm>
#include <chrono>
#include <cstring>
namespace ipa {
namespace {
struct Message {
    uint64_t name; uint32_t name_length, pad1;
    uint64_t vectors; int32_t vector_count; uint32_t pad2;
    uint64_t control; uint32_t control_length; int32_t flags;
};
static_assert(sizeof(Message) == 48);
struct Control { uint32_t size; int32_t level, type; };
}
// uipc_usrreq.c unp_bind. The vnode lasts for this run: an application unlinks the
// path before it binds, as the file outlives the socket on a device too.
int KernelFiles::bind_local_name(Cpu& c, Socket& socket, std::vector<uint8_t> address, std::string path,
                                 std::shared_ptr<Node>& parent) {
    if (socket.name) return 22;
    if (path.empty()) return 2;
    if (path.front()!='/') path=(c.thread.directory.empty()?directory_:c.thread.directory)+"/"+path;
    int error=0;
    const auto name=resolve(c.proc,path,true,false,error);
    if (!name) return error;
    if (*name=="/" || lookup(c.proc,*name)) return 48; // EADDRINUSE
    parent=lookup(c.proc,name->substr(0,std::max<size_t>(1,name->rfind('/'))));
    if (!parent) return 2;
    if (!parent->directory) return 20;
    if (!parent->data_volume) return 30;
    if (parent->picked) return 45;
    if (parent->immutable(true)) return 1;
    if ((access_bits(c.proc,*parent)&3)!=3) return 13;
    add_node(*name,{});
    auto& node=*nodes_[*name];
    node.socket=node.data_volume=true;
    node.device=parent->device;
    node.mode=0777&~creation_mask_;
    node.uid=c.proc.euid(); node.gid=c.proc.egid();
    socket.name=std::make_shared<LocalName>(LocalName{this});
    socket.address=std::move(address);
    node.local_name=socket.name;
    return 0;
}
// unp_connect, sonewconn and unp_connect2. -1: a kind that is not implemented.
int KernelFiles::connect_local_name(Cpu& c, Descriptor& descriptor, std::string path) {
    auto& socket=*descriptor.file->socket;
    if (path.front()!='/') path=(c.thread.directory.empty()?directory_:c.thread.directory)+"/"+path;
    int error=0;
    const auto name=resolve(c.proc,path,true,false,error);
    if (!name) return error;
    const auto node=lookup(c.proc,*name);
    if (!node) return 2;
    if (!node->socket) return 38;
    if (!(access_bits(c.proc,*node)&2)) return 13;
    const auto listener=node->local_name.lock();
    if (!listener) return 61;
    if (socket.type!=1) return 41; // EPROTOTYPE: only streams have names here
    if (!listener->limit || listener->queue.size()>=size_t(listener->limit)) return 61;
    if (listener->owner!=this) return -1;
    ensure_network(c.proc);
    auto ends=LocalStream::pair([this]{network_->wake();});
    for (int side=0;side<2;++side) {
        ends[0]->capacity(!side,socket.buffer_bytes[side]);
        ends[1]->capacity(!side,listener->buffer_bytes[side]);
    }
    socket.local=ends[0];
    socket.peer_socket_object=namespace_->next_socket_object++;
    socket.peer_pcb_object=namespace_->next_socket_object++;
    for (const auto& [fd,other]:descriptors_) if (const auto& s=other.file->socket; s && s->name==listener) { socket.peer_address=s->address; break; }
    descriptor.socket_token=std::make_shared<uint8_t>(0);
    listener->queue.push_back({ends[1],socket.address});
    ++listener->sequence;
    ++readiness_generation_;
    file_locks_changed_.notify_all();
    network_->wake(); // the event queues of the listener
    return 0;
}
// uipc_syscalls.c accept_nocancel, uipc_usrreq.c uipc_accept.
int KernelFiles::accept_local(Cpu& c, const std::shared_ptr<OpenFile>& listening, std::optional<uint32_t> capacity,
                              std::unique_lock<std::mutex>& lock, int& descriptor) {
    const auto file=listening; // the descriptor may be closed during the wait
    const int fd=int(c.x(0));
    const auto name=file->socket->name;
    if (!name->limit) return 22;
    file->socket->update_owner(c.proc);
    while (name->queue.empty()) {
        if (file->flags&4) return 35;
        int error=0;
        wait_ready(c, [&]{ const auto it=descriptors_.find(fd);
                        return !name->queue.empty() || it==descriptors_.end() || it->second.file!=file; },-1,lock,error);
        if (error) return error;
        const auto it=descriptors_.find(fd);
        if (it==descriptors_.end() || it->second.file!=file) return 53; // SS_DRAINING: ECONNABORTED
    }
    auto connection=std::move(name->queue.front());
    name->queue.pop_front();
    ++name->sequence;
    auto child=std::make_shared<OpenFile>();
    child->flags=file->flags;
    child->socket.emplace(1,1,c.proc);
    auto& socket=*child->socket;
    socket.uid=file->socket->uid; socket.gid=file->socket->gid;
    socket.options=file->socket->options;
    socket.no_sigpipe=file->socket->no_sigpipe;
    socket.buffer_bytes=file->socket->buffer_bytes;
    socket.address=file->socket->address;
    socket.peer_address=connection.peer;
    socket.local=connection.end;
    attach_local_pcb(socket);
    socket.peer_socket_object=namespace_->next_socket_object++;
    socket.peer_pcb_object=namespace_->next_socket_object++;
    descriptor=allocate_fd({child,0});
    if (descriptor<0) return 24;
    if (c.x(1)) {
        std::vector<uint8_t> peer{16,1}; // sun_noname
        peer.resize(16);
        if (!connection.peer.empty()) peer=connection.peer;
        const auto length=uint32_t(peer.size());
        if ((*capacity && !c.proc.mem.write(c.x(1),peer.data(),std::min(*capacity,length))) ||
            !c.proc.mem.store<uint32_t>(c.x(2),length)) { descriptors_.erase(descriptor); return 14; }
    }
    return 0;
}
bool KernelFiles::local_socket_call(Cpu& c, int64_t call, std::unique_lock<std::mutex>& lock, const SocketWrite* input) {
    auto fail = [&](int e) { c.set_x(0,e); c.set_pstate(c.pstate() | (1u<<29)); return true; };
    auto done = [&](uint64_t n=0) { c.set_x(0,n); c.set_pstate(c.pstate() & ~(1u<<29)); return true; };
    auto missing = [&](const std::string& s) { c.fault("AF_LOCAL " + s + " is not implemented",c.pc()-4,0); return true; };
    auto& mem = c.proc.mem;
    if (call == 135) {
        if (c.x(0)!=1 || (c.x(1)!=1 && c.x(1)!=2) || c.x(2)!=0) return missing("socketpair domain/type/protocol");
        ensure_network(c.proc); // event wakeup only; no host network connection
        const int type = int(c.x(1));
        auto ends = LocalStream::pair([this] { network_->wake(); }, type == 2);
        std::array<int32_t,2> fds{-1,-1};
        for (int i=0;i<2;++i) {
            auto file=std::make_shared<OpenFile>(); file->flags=2;
            file->socket.emplace(1,type,c.proc);
            file->socket->local=ends[i];
            attach_local_pcb(*file->socket);
            fds[i]=allocate_fd({file,0});
            if (fds[i]<0) { if (fds[0]>=0) descriptors_.erase(fds[0]); return fail(24); }
        }
        // socketpair: soconnect2 (both ways for SOCK_DGRAM), unp_connect2.
        auto& first=*descriptors_.at(fds[0]).file->socket; auto& second=*descriptors_.at(fds[1]).file->socket;
        first.peer_socket_object=second.socket_object; first.peer_pcb_object=second.pcb_object;
        second.peer_socket_object=first.socket_object; second.peer_pcb_object=first.pcb_object;
        if (!mem.write(c.x(3),fds.data(),sizeof fds)) {
            for (auto fd:fds) descriptors_.erase(fd);
            return fail(14);
        }
        return done();
    }
    auto it=descriptors_.find(int(c.x(0)));
    if (it==descriptors_.end() || !it->second.file->socket || !it->second.file->socket->local) return false;
    auto file=it->second.file; auto& socket=*file->socket; auto stream=socket.local;
    if (call==98 || call==409) return fail(56);
    if (call==134) { int e=stream->shutdown(int32_t(c.x(1))); return e?fail(e):done(); }
    if (call==54 && c.x(1)==0x4004667f)
        return mem.store<int32_t>(c.x(2),int32_t(stream->state().queued_bytes))?done():fail(14);
    const uint8_t unnamed[16]={16,1}; // uipc_usrreq.c sun_noname
    if (call==31 || call==32) {
        // uipc_peeraddr: the peer's unp_addr while connected, else sun_noname.
        // getpeername copies min(sa_len, buffer) and returns sa_len.
        std::vector<uint8_t> name(unnamed,unnamed+16);
        if (call==31 && stream->accounting().peer_detached) return fail(57); // getpeername: not SS_ISCONNECTED
        const auto& known=call==31?socket.peer_address:socket.address;
        if (!known.empty()) name=known;
        auto n=mem.load<uint32_t>(c.x(2));
        const uint32_t size=uint32_t(name.size());
        if (!n || (*n && !mem.write(c.x(1),name.data(),std::min(*n,size))) || !mem.store<uint32_t>(c.x(2),size)) return fail(14);
        return done();
    }
    if ((call==105 || call==118) && c.x(1)==0xffff && (c.x(2)==0x1001 || c.x(2)==0x1002)) {
        const bool send=c.x(2)==0x1001;
        if (call==105) {
            if(c.x(4)<4) return fail(22);
            auto n=mem.load<int32_t>(c.x(3)); if(!n) return fail(14); if(*n<1)return fail(22);
            if(*n>socket_abi::max_reservation) return fail(55); // sbreserve
            stream->capacity(send,*n); socket.tcp_user_size[!send]=true; return done(); // SB_USRSIZE
        }
        auto n=mem.load<uint32_t>(c.x(4)); if(!n)return fail(14);
        int32_t value=int32_t(stream->capacity(send)); auto length=c.x(3)?std::min(*n,4u):0;
        if(length && !mem.write(c.x(3),&value,length))return fail(14);
        return mem.store<uint32_t>(c.x(4),length)?done():fail(14);
    }
    const bool sendmsg=call==28 || call==402, recvmsg=call==27 || call==401;
    const bool readv=call==120 || call==411;
    const bool sendto=call==133 || call==413, recvfrom=call==29 || call==403;
    // uipc_syscalls.c sendit uses file_socket, not preparefilewrite.
    // unp_internalize checks GUARD_SOCKET_IPC on the rights themselves.
    const bool writing=sendmsg || input || sendto;
    const bool reading=recvmsg || readv || recvfrom || call==3 || call==396;
    if (!writing && !reading) return false;
    Message msg{}; std::vector<GuestIoVec> vectors;
    int flags=sendmsg || recvmsg ? int(c.x(2)) : sendto || recvfrom ? int(c.x(3)) : 0;
    // sys/socket.h MSG_NOSIGNAL, uipc_syscalls.c::sendit/sendto: suppress
    // SIGPIPE for this operation only; EPIPE and socket state are unchanged.
    constexpr int no_signal = 0x80000;
    // sendto and the others: MSG_SKIPCFIL is not for applications. uipc_usrreq.c has no
    // out-of-band data; sosend takes MSG_EOR for records only. Every other bit is not looked at.
    if (flags & 0x40000) return fail(1);
    if (flags & 1) return fail(102);
    if (writing && (flags & 8) && socket.type==1) return fail(22);
    if (sendmsg || recvmsg) {
        if (!mem.read(c.x(1),&msg,sizeof msg)) return fail(14);
        if (sendmsg && msg.name) return fail(56);
    } else if (readv) { msg.vectors=c.x(1); msg.vector_count=int32_t(c.x(2)); }
    if (sendmsg || recvmsg || readv) {
        if (msg.vector_count<0 || msg.vector_count>1024) return fail(22);
        vectors.resize(msg.vector_count);
        if (!vectors.empty() && !mem.read(msg.vectors,vectors.data(),vectors.size()*sizeof(GuestIoVec))) return fail(14);
    } else if (!input) vectors.push_back({c.x(1),c.x(2)});
    if (sendto && c.x(4)) return fail(56);
    uint64_t total=input?input->size:0;
    for (auto v:vectors) {
        if (v.size>INT32_MAX-total) return fail(22);
        total+=v.size;
        if (v.size && !mem.check(v.address,v.size,writing?kProtRead:kProtWrite)) return fail(14);
    }
    LocalStream::Rights rights;
    if (sendmsg && msg.control_length) {
        if (msg.control_length>65536) return fail(22);
        std::vector<uint8_t> control(msg.control_length);
        if (!mem.read(msg.control,control.data(),control.size())) return fail(14);
        for (size_t at=0;at<control.size();) {
            Control hdr{};
            if (control.size()-at<sizeof hdr) return fail(22);
            std::memcpy(&hdr,control.data()+at,sizeof hdr);
            // unp_internalize: one message of SCM_RIGHTS over the whole of msg_control.
            if (hdr.size<12 || hdr.size!=control.size() || hdr.level!=0xffff || hdr.type!=1) return fail(22);
            for (size_t p=at+12;p+4<=at+hdr.size;p+=4) {
                int fd; std::memcpy(&fd,control.data()+p,4); auto found=descriptors_.find(fd);
                if (found==descriptors_.end()) return fail(9);
                const auto& passed=found->second.file;
                if (passed->queue || passed->semaphore || passed->confined) return fail(22); // fg_sendable
                if (found->second.guard_flags&4) return guard_fault(c,FdGuard::SocketIpc,fd);
                // Only unp_gc would ever free a socket that waits in its own queue.
                if (passed->socket && passed->socket->local && stream->same_channel(*passed->socket->local))
                    return missing("SCM_RIGHTS cyclic socket reference");
                const auto holder=std::make_shared<PassedFile>(passed, namespace_, network_);
                rights.push_back(std::shared_ptr<void>(holder, passed.get()));
            }
            at+=(hdr.size+3)&~size_t(3);
        }
        if (!total && socket.type == 1) return missing("control-only stream message");
    }
    const bool stream_write=input && socket.type==1;
    if (input && !stream_write) {
        // xnu-10002.81.5 uipc_socket.c sosend: sosendcheck precedes
        // uiomove even when the write fits in a single mbuf.
        const auto state=stream->accounting();
        if (state.write_closed) return socket.no_sigpipe?fail(32):broken_pipe(c,lock);
        if (socket.type==2) {
            if (int error=stream->take_error()) return fail(error);
            if (state.peer_detached) return fail(39);
            if (total>stream->capacity(true)) return fail(40);
        }
        for (auto v:input->vectors) if (v.size && !mem.check(v.address,v.size,kProtRead)) return fail(14);
    }
    std::vector<uint8_t> bytes(stream_write?0:size_t(total),0);
    size_t offset=0;
    if (input && !stream_write && !input->copy(c,bytes.data())) return fail(14);
    if (writing) for (auto v:vectors) {
        if (v.size && !mem.read(v.address,bytes.data()+offset,v.size)) return fail(14);
        offset+=v.size;
    }
    auto [seconds,micros]=socket.timeouts[writing?0:1];
    auto now=std::chrono::steady_clock::now(), until=std::chrono::steady_clock::time_point::max();
    if (seconds || micros) {
        auto max_seconds=std::chrono::duration_cast<std::chrono::seconds>(until-now).count()-1;
        until=now+std::chrono::seconds(std::min(seconds,max_seconds))+std::chrono::microseconds(micros);
    }
    size_t transferred=0;
    // xnu-10002.81.5 uipc_socket.c sosendcheck / sosend and uipc_usrreq.c
    // uipc_send: the peer's unread bytes reduce sbspace. Copy only the
    // admitted prefix. A wake may change both space and the guest mapping.
    auto write_stream=[&](size_t& count) {
        const auto state=stream->state();
        if (state.broken) return 32;
        const size_t left=total-transferred;
        if (state.space<left && state.space<state.send_low) return 35;
        bytes.resize(std::min(left,state.space));
        size_t skip=transferred, copied=0;
        for (auto v:input->vectors) {
            if (copied==bytes.size()) break;
            if (skip>=v.size) { skip-=v.size; continue; }
            const auto n=std::min<size_t>(v.size-skip,bytes.size()-copied);
            if (v.address>UINT64_MAX-skip || !mem.read(v.address+skip,bytes.data()+copied,n)) return 14;
            copied+=n;
            skip=0;
        }
        return stream->send(bytes,rights,count);
    };
    std::shared_ptr<uint8_t> active_wait;
    bool truncated=false, record=false;
    for (;;) {
        size_t count=0; LocalStream::Rights received;
        int error;
        if (stream_write) error=write_stream(count);
        else {
            auto buffer=std::span(bytes).subspan(transferred);
            error=writing?stream->send(buffer,rights,count):stream->receive(buffer,received,flags&2,count,&truncated,&record);
        }
        if (!error) {
            transferred+=count;
            if (reading) rights.insert(rights.end(),received.begin(),received.end());
            if (writing) rights.clear();
            if (socket.type == 2 || transferred==total || !count || (reading && (!(flags&0x40) || (flags&2) || !rights.empty()))) break;
            if (stream_write) continue; // recheck admission before sleeping
        } else if (error!=35) {
            if (transferred && !input) break;
            if (error==32 && !socket.no_sigpipe && !(flags & no_signal)) return broken_pipe(c,lock);
            return fail(error);
        }
        if ((file->flags&4) || (flags&0x20080)) { if (transferred) break; return fail(35); }
        if (socket.draining) return fail(9);
        if (!active_wait) active_wait=register_socket_wait(it->second);
        auto generation=readiness_generation_;
        const int slept=sleep(c,file_locks_changed_,lock,until,[&]{return socket.draining || generation!=readiness_generation_;});
        if (socket.draining) return fail(9); // uipc_socket2.c sbwait
        if (slept) {
            if (transferred) break;
            return fail(slept);
        }
    }
    if (reading) {
        size_t copied=0;
        for (auto v:vectors) {
            size_t n=std::min<size_t>(v.size,transferred-copied);
            if (n && !mem.write(v.address,bytes.data()+copied,n)) return fail(14);
            copied+=n;
        }
        if (recvmsg) {
            std::vector<int32_t> fds;
            size_t capacity=msg.control && msg.control_length>=12 ? (msg.control_length-12)/4 : 0;
            for (auto& right:rights) {
                if (fds.size()==capacity) break;
                int fd=allocate_fd({static_cast<OpenFile*>(right.get())->self.lock(),0});
                if (fd<0) { for(auto n:fds) descriptors_.erase(n); return fail(24); }
                fds.push_back(fd);
            }
            uint32_t control_size=fds.empty()?0:uint32_t(12+fds.size()*4);
            std::vector<uint8_t> control(control_size);
            if (control_size) { Control hdr{control_size,0xffff,1}; std::memcpy(control.data(),&hdr,12); std::memcpy(control.data()+12,fds.data(),fds.size()*4); }
            msg.control_length=control_size;
            const uint32_t copied_name = record && msg.name ? std::min(msg.name_length, 16u) : 0;
            msg.name_length = copied_name ? 16 : 0; // uipc_syscalls.c copyout_sa reports the full length
            msg.flags = (fds.size()<rights.size()?0x20:0) | (truncated?0x10:0);
            if (copied_name && !mem.write(msg.name, unnamed, copied_name)) {
                for (auto fd : fds) descriptors_.erase(fd);
                return fail(14);
            }
            if ((control_size && !mem.write(msg.control,control.data(),control_size)) || !mem.write(c.x(1),&msg,sizeof msg)) {
                for (auto fd:fds) descriptors_.erase(fd);
                return fail(14);
            }
        }
        if (recvfrom && c.x(4)) {
            auto capacity = mem.load<uint32_t>(c.x(5));
            if (!capacity) return fail(14);
            const uint32_t length = record ? std::min(*capacity, 16u) : 0;
            if ((length && !mem.write(c.x(4), unnamed, length)) || !mem.store<uint32_t>(c.x(5),length ? 16u : 0u)) return fail(14);
        }
    }
    return done(transferred);
}
}
