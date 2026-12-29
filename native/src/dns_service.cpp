// Wire protocol: apple-oss-distributions/mDNSResponder, tag 2200.80.16,
// mDNSShared/{dnssd_ipc.h,dnssd_clientstub.c,uds_daemon.c}.
// Unicast lookups use the Windows resolver. Mdns owns the link-local records.
#include "dns_service.h"
#include "dns_wire.h"
#include "mdns.h"
#include "network_interfaces.h"
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windns.h>
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <span>
#include <stdexcept>
#include <thread>
#include <cstdio>
namespace ipa {
using namespace dns_wire;
namespace {
#ifdef _WIN32
std::string utf8(const wchar_t* s) {
    int n=WideCharToMultiByte(CP_UTF8,0,s,-1,nullptr,0,nullptr,nullptr);
    if (!n) throw std::runtime_error("DNS name UTF-8 conversion");
    std::string out(n,'\0'); WideCharToMultiByte(CP_UTF8,0,s,-1,out.data(),n,nullptr,nullptr); out.pop_back(); return out;
}
std::wstring wide(const std::string& s) {
    int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.c_str(),-1,nullptr,0);
    if (!n) throw std::runtime_error("DNS name UTF-16 conversion");
    std::wstring out(n,L'\0'); MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.c_str(),-1,out.data(),n); return out;
}
std::vector<uint8_t> wire_name(std::string name) {
    std::vector<uint8_t> out;
    for(size_t at=0;at<name.size();) {
        auto end=name.find('.',at); if(end==std::string::npos) end=name.size();
        if(end==at || end-at>63) throw std::runtime_error("DNS label encoding");
        out.push_back(uint8_t(end-at)); out.insert(out.end(),name.begin()+at,name.begin()+end); at=end+1;
    }
    out.push_back(0); return out;
}
// The name a chain of aliases has reached. mDNSCore asks for that name again and so gives the negative answer for it
// (mDNS.c AnswerQuestionByFollowingCNAME): getaddrinfo waits for that answer, which must follow the aliases.
struct Chain {
    std::string name; uint16_t type; bool answered=false;
    void add(const std::string& owner,uint16_t kind,const std::string& target) {
        if(kind==type || type==255) answered=true;
        else if(kind==5 && lower(owner)==lower(name)) name=target;
    }
    void end(std::vector<Record>& records) const { if(!answered) records.push_back({name,type,0,{},-65554}); }
};
std::vector<Record> query(const std::string& name,uint16_t type,bool intermediates,bool trace) {
    PDNS_RECORDW records=nullptr;
    auto w=wide(name);
    // Asked of every interface, Windows gives a negative answer only when the servers of all of them have answered or
    // timed out: 11 s for a name that does not exist, with a VPN that keeps the other interfaces from their servers.
    auto ask=[&](ULONG interface_index) {
        DNS_QUERY_REQUEST request{}; request.Version=DNS_QUERY_REQUEST_VERSION1; request.QueryName=w.c_str(); request.QueryType=type;
        request.QueryOptions=DNS_QUERY_STANDARD|DNS_QUERY_NO_MULTICAST; request.InterfaceIndex=interface_index;
        DNS_QUERY_RESULT answer{}; answer.Version=DNS_QUERY_RESULTS_VERSION1;
        const auto status=DnsQueryEx(&request,&answer,nullptr);
        records=reinterpret_cast<PDNS_RECORDW>(answer.pQueryRecords);
        return status;
    };
    const uint32_t resolver=network_resolver_interface(name);
    auto status=ask(resolver);
    if(resolver && status && status!=DNS_ERROR_RCODE_NAME_ERROR && status!=DNS_INFO_NO_RECORDS && status!=ERROR_INVALID_NAME) {
        if(trace) std::fprintf(stderr,"[dns] name=%s type=%u interface=%u WindowsStatus=%lu\n",name.c_str(),type,resolver,(unsigned long)status);
        if(records) DnsRecordListFree(records,DnsFreeRecordList);
        records=nullptr;
        status=ask(0);
    }
    std::unique_ptr<DNS_RECORDW,void(*)(DNS_RECORDW*)> owner(records,[](DNS_RECORDW* p){if(p) DnsRecordListFree(p,DnsFreeRecordList);});
    if(trace) std::fprintf(stderr,"[dns] name=%s type=%u WindowsStatus=%lu\n",name.c_str(),type,(unsigned long)status);
    if(status) {
        int error;
        switch(status) {
        case DNS_ERROR_RCODE_NAME_ERROR: case DNS_INFO_NO_RECORDS: error=-65554; break;
        case ERROR_TIMEOUT: error=-65568; break;
        case DNS_ERROR_RCODE_REFUSED: error=-65553; break;
        case ERROR_INVALID_NAME: error=-65540; break;
        case DNS_ERROR_RCODE_SERVER_FAILURE: error=-65537; break;
        default: // no name server, an unreachable network, a malformed answer ...
            std::fprintf(stderr,"[dns] lookup failed: Windows status %lu\n",(unsigned long)status);
            error=-65537; break;
        }
        return {{name,type,0,{},error}};
    }
    std::vector<Record> result;
    Chain chain{name,type};
    for(auto p=records;p;p=p->pNext) {
        // DnsQuery's cache/hosts answers may use section 0 (observed for
        // localhost); section is not necessarily a wire packet section here.
        if(p->Flags.S.Section<=DnsSectionAnswer)
            chain.add(utf8(p->pName),p->wType,p->wType==DNS_TYPE_CNAME?utf8(p->Data.PTR.pNameHost)+".":std::string{});
        if(p->Flags.S.Section>DnsSectionAnswer || (p->wType!=type && !(intermediates && p->wType==DNS_TYPE_CNAME))) continue;
        Record record{utf8(p->pName),p->wType,p->dwTtl,{}};
        if(record.name.empty() || record.name.back()!='.') record.name+='.';
        if(p->wType==DNS_TYPE_A) {
            const auto* b=reinterpret_cast<const uint8_t*>(&p->Data.A.IpAddress); record.data.assign(b,b+4);
        } else if(p->wType==DNS_TYPE_AAAA) {
            const auto* b=reinterpret_cast<const uint8_t*>(&p->Data.AAAA.Ip6Address); record.data.assign(b,b+16);
        } else if(p->wType==DNS_TYPE_CNAME || p->wType==DNS_TYPE_PTR) record.data=wire_name(utf8(p->Data.PTR.pNameHost));
        else throw std::runtime_error("DNS response record type " + std::to_string(p->wType));
        result.push_back(std::move(record));
    }
    chain.end(result);
    return result;
}
// The Windows client drops the record types it has no structure for (HTTPS, CAA) and hands out others decoded, so
// everything but addresses and aliases is read from the answer itself, asked of the same servers in the same order.
std::optional<Packet> exchange(const std::string& server,const std::vector<uint8_t>& question,bool stream) {
    addrinfo hints{},*found=nullptr; hints.ai_flags=AI_NUMERICHOST; hints.ai_socktype=stream?SOCK_STREAM:SOCK_DGRAM;
    if(getaddrinfo(server.c_str(),"53",&hints,&found)) return {};
    std::unique_ptr<addrinfo,void(*)(addrinfo*)> address(found,[](addrinfo* p){freeaddrinfo(p);});
    struct Socket { SOCKET value; ~Socket(){if(value!=INVALID_SOCKET) closesocket(value);} } s{socket(found->ai_family,found->ai_socktype,0)};
    const DWORD wait=2000;
    setsockopt(s.value,SOL_SOCKET,SO_RCVTIMEO,reinterpret_cast<const char*>(&wait),sizeof wait);
    setsockopt(s.value,SOL_SOCKET,SO_SNDTIMEO,reinterpret_cast<const char*>(&wait),sizeof wait);
    if(connect(s.value,found->ai_addr,int(found->ai_addrlen))) return {};
    auto asked=question;
    if(stream) { asked.insert(asked.begin(),{uint8_t(question.size()>>8),uint8_t(question.size())}); }
    if(send(s.value,reinterpret_cast<const char*>(asked.data()),int(asked.size()),0)!=int(asked.size())) return {};
    Packet answer; answer.bytes.resize(65536);
    auto* data=reinterpret_cast<char*>(answer.bytes.data());
    int size=0;
    if(stream) {
        uint8_t length[2];
        if(recv(s.value,reinterpret_cast<char*>(length),2,MSG_WAITALL)!=2) return {};
        size=length[0]<<8 | length[1];
        if(size && recv(s.value,data,size,MSG_WAITALL)!=size) return {};
    } else for(;;) {
        size=recv(s.value,data,65536,0);
        if(size<=0) return {};
        if(size>=12 && std::equal(question.begin(),question.begin()+2,answer.bytes.begin())) break; // a late answer to another one
    }
    answer.bytes.resize(size);
    // The same question comes back in front of the answers.
    if(size<int(question.size()) || !(answer.byte(2)&0x80) || !std::equal(question.begin(),question.begin()+2,answer.bytes.begin()) || answer.word(4)!=1) return {};
    return answer;
}
std::vector<Record> packet_query(const std::string& name,uint16_t type,bool intermediates,bool trace) {
    std::vector<uint8_t> question;
    static thread_local std::random_device random;
    put16(question,uint16_t(random())); put16(question,0x0100); put16(question,1); put16(question,0); put32(question,0); // RD
    try { const auto wire=wire_name(name); question.insert(question.end(),wire.begin(),wire.end()); }
    catch(const std::exception&) { return {{name,type,0,{},-65540}}; } // kDNSServiceErr_BadParam
    if(question.size()-12>255) return {{name,type,0,{},-65540}};
    put16(question,type); put16(question,1);
    std::istringstream servers(network_resolver_config());
    int error=-65568; // kDNSServiceErr_Timeout
    size_t asked=0;
    for(std::string word,server;asked<4 && servers>>word>>server;) {
        ++asked;
        try {
            auto answer=exchange(server,question,false);
            if(!answer) answer=exchange(server,question,false);
            if(answer && answer->byte(2)&2) answer=exchange(server,question,true); // truncated
            if(!answer) continue;
            const int code=answer->byte(3)&15;
            if(trace) std::fprintf(stderr,"[dns] name=%s type=%u server %zu: code %d, %u answers\n",name.c_str(),type,asked,code,answer->word(6));
            if(code==3) return {{name,type,0,{},-65554}};
            if(code) { error=code==5?-65553:-65537; continue; }
            size_t at=12; answer->name(at); at+=4;
            std::vector<Record> result;
            Chain chain{name,type};
            for(unsigned left=answer->word(6);left;--left) {
                uint16_t cls; auto record=read_record(*answer,at,cls);
                if(cls==1) chain.add(record.name,record.type,record.type==5?text_name(record.data):std::string{});
                if(cls==1 && (record.type==type || type==255 || (intermediates && record.type==5))) result.push_back(std::move(record));
            }
            chain.end(result);
            return result;
        } catch(const std::out_of_range&) { error=-65537; } // a malformed answer; the next server may do better
    }
    return {{name,type,0,{},error}};
}
#endif
// DNSCommon.c IsLocalDomain.
bool local_domain(const std::string& name) {
    const auto s=lower(name);
    for(const char* domain:{"local","254.169.in-addr.arpa","8.e.f.ip6.arpa","9.e.f.ip6.arpa","a.e.f.ip6.arpa","b.e.f.ip6.arpa"}) {
        const std::string_view d(domain);
        if(s==d || (s.size()>d.size() && s.ends_with(d) && s[s.size()-d.size()-1]=='.')) return true;
    }
    return false;
}
// "_http._tcp" of "Printer._http._tcp.local" (DNSCommon.c DeconstructServiceName); empty when it is no such name.
std::string service_type(const std::string& name) {
    std::vector<std::string> labels{""};
    for(size_t i=0;i<name.size();++i) {
        if(name[i]=='.') { labels.emplace_back(); continue; }
        if(name[i]=='\\' && i+1<name.size()) labels.back()+=name[i++];
        labels.back()+=name[i];
    }
    if(labels.size()<3 || !labels[1].starts_with('_')) return {};
    const auto transport=lower(labels[2]);
    return transport=="_tcp" || transport=="_udp"?labels[1]+"."+labels[2]:std::string{};
}
// kDNSServiceInterfaceIndexLocalOnly. mDNSMacOSX.c mDNSMacOSXCreateEtcHostsEntry
// makes each /etc/hosts address an AuthRecordLocalOnly, kDNSRecordTypeKnownUnique
// record on mDNSInterface_LocalOnly with TTL 1 (aliases become CNAMEs; this
// file has none). Those, and records clients register, are all a LocalOnly
// question sees: it never goes on the wire. 21D61 rootfs private/etc/hosts:
// "127.0.0.1 localhost", "255.255.255.255 broadcasthost", "::1 localhost".
// LocalOnly service records in .local are handled by Mdns.
std::vector<Record> local_only(const std::string& name,uint16_t type) {
    const std::string key=lower(name);
    struct Host { const char* name; uint16_t type; std::vector<uint8_t> data; };
    static const Host hosts[]={{"localhost",1,{127,0,0,1}},{"broadcasthost",1,{255,255,255,255}},
                               {"localhost",28,{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1}}};
    std::vector<Record> result;
    for(const auto& h:hosts) if(key==h.name && type==h.type) result.push_back({key+".",type,1,h.data});
    return result;
}
}
struct DnsService::Impl {
    using Context=std::array<uint8_t,8>;
    struct Connection : std::enable_shared_from_this<Connection> {
        std::shared_ptr<LocalStream> server;
        std::vector<uint8_t> input;
        LocalStream::Rights rights;
        std::deque<std::vector<uint8_t>> output;
        size_t sent=0;
        bool established=false;
        bool shared=false;        // DNSServiceCreateConnection
        std::set<Context> active; // requests whose answers are still wanted
        std::map<Context,Mdns::Handle> multicast;
        std::set<Context> services; // DNSServiceRegister on a shared connection
    };
    struct Finished {
        std::shared_ptr<Connection> connection; Context context{};
        std::vector<std::vector<uint8_t>> replies; std::string failure;
    };
    struct Signal {
        std::mutex mutex; std::condition_variable cv; uint64_t generation=0; bool stopping=false;
        std::deque<Finished> finished;
        std::function<void()> changed;
        void wake() { { std::lock_guard lock(mutex); ++generation; } cv.notify_one(); changed(); }
    };
    std::shared_ptr<Signal> signal=std::make_shared<Signal>();
    std::function<void(const std::string&)> failure;
    ExtractSocket extract;
    Declared declared;
    std::vector<std::shared_ptr<Connection>> connections;
    std::unique_ptr<Mdns> mdns;
    std::thread worker;
    const bool network, allow_multicast;
    bool trace;
    Impl(std::function<void()> changed,std::function<void(const std::string&)> fail,ExtractSocket get,Declared types,bool online,bool granted,bool logging)
        : failure(std::move(fail)),extract(std::move(get)),declared(std::move(types)),network(online),allow_multicast(online && granted),trace(logging) {
        signal->changed=std::move(changed);
        worker=std::thread([this]{try { run(); } catch(const std::exception& e){mdns.reset(); failure(e.what());}});
    }
    ~Impl(){stop();}
    void stop() {
        { std::lock_guard lock(signal->mutex); signal->stopping=true; }
        signal->cv.notify_all(); if(worker.joinable()) worker.join();
    }
    // uds_daemon.c create_reply.
    static std::vector<uint8_t> reply(uint32_t op,const Context& context,uint32_t flags,uint32_t interface_index,int error,std::span<const uint8_t> body) {
        std::vector<uint8_t> out; put32(out,1); put32(out,uint32_t(12+body.size())); put32(out,0); put32(out,op);
        out.insert(out.end(),context.begin(),context.end()); put32(out,0);
        put32(out,flags); put32(out,interface_index); put32(out,uint32_t(error)); out.insert(out.end(),body.begin(),body.end()); return out;
    }
    // Multicast DNS. The 21D61 daemon (mdns_trust_checks_check, 0x1000faf6c) looks for the service type among the
    // NSBonjourServices of an App made with the iOS 14 SDK or later, and then at the "Local Network" switch of the App.
    // Like HostNetwork, use the per-App grant from launch. A change in Studio applies on the next launch.
    // Check before constructing Mdns: even binding 5353 without sending can prompt the Windows firewall.
    // uds_daemon.c _handle_*_request_with_trust: NoAuth at once, or PolicyDenied after a first "no error".
    int local_network(Connection& c,uint32_t op,const Context& context,const std::string& type,bool wants_reply,Mdns::Request request={}) {
        const bool known=type.empty() || declared(type);
        if(trace) std::fprintf(stderr,"[dns] local network request %u for %s: %s\n",op,type.c_str(),!known?"not in NSBonjourServices":allow_multicast?"allowed":"not allowed");
        if(!known) return -65555; // kDNSServiceErr_NoAuth
        if(allow_multicast) {
            if(op==2) return -65544; // registration of an arbitrary resource record
            if(!mdns) mdns=std::make_unique<Mdns>(trace);
            auto deliver=[client=c.weak_from_this(),context,op,wants_reply](uint32_t flags,uint32_t index,int error,const Mdns::Bytes& body){
                if(auto conn=client.lock(); conn && wants_reply) {
                    // Bound a stalled reader's queue even during a multicast storm.
                    if(conn->output.size()>=2048) { conn->server->shutdown(2); return; }
                    conn->output.push_back(reply(op==15?72:op+60,context,flags,index,error,body));
                }
            };
            Mdns::Handle handle;
            if(const int error=mdns->start(std::move(request),std::move(deliver),handle)) return error;
            c.multicast[context]=std::move(handle);
            return 0;
        }
        if(!wants_reply) return 0;
        // The empty bodies of _return_*_request_error: name, type, domain; name, target, port, length; or a record.
        static constexpr std::array<uint8_t,11> nothing{};
        static constexpr std::array<uint8_t,4> browse{0,0,'.',0};
        const std::span<const uint8_t> none(nothing);
        const int denied=-65570; // kDNSServiceErr_PolicyDenied
        switch(op) {
        case 2: c.output.push_back(reply(69,context,0,0,denied,none.first(3))); break;
        case 5: c.output.push_back(reply(65,context,0,0,denied,none.first(3))); break;
        case 6: c.output.push_back(reply(66,context,0,0,denied,browse)); break;
        case 7: c.output.push_back(reply(67,context,0,0,denied,none.first(6))); break;
        default: c.output.push_back(reply(op==8?68:72,context,0,0,denied,none)); break;
        }
        return 0;
    }
    void request(Connection& c) {
        auto& b=c.input;
        const uint32_t flags=be32(b.data()+8),op=be32(b.data()+12);
        if(flags&~7u) throw std::runtime_error("DNS IPC flags " + std::to_string(flags));
        Context context; std::copy_n(b.begin()+16,8,context.begin());
        if(op==63) {
            c.active.erase(context); c.services.erase(context); c.multicast.erase(context);
            size_t index=0;
            std::erase_if(c.output,[&](const auto& reply){
                const bool in_flight=(index++==0 && c.sent!=0);
                return !in_flight && reply.size()>=28 && std::equal(reply.begin()+16,reply.begin()+24,b.begin()+16);
            });
            c.rights.clear(); return;
        }
        size_t at=28;
        std::shared_ptr<LocalStream> errors=c.server;
        const bool error_socket=!(flags&4); // IPC_FLAGS_NOERRSD
        if(c.established && error_socket) {
            if(at==b.size() || b[at++] || c.rights.size()!=1) throw std::runtime_error("DNS shared error socket");
            errors=extract(c.rights.front());
            if(!errors) throw std::runtime_error("DNS invalid error socket");
        }
        auto read32=[&] { if(b.size()-at<4) throw std::runtime_error("DNS truncated request"); auto n=be32(b.data()+at); at+=4; return n; };
        auto read16=[&] { if(b.size()-at<2) throw std::runtime_error("DNS truncated request"); auto n=be16(b.data()+at); at+=2; return n; };
        auto string=[&] { auto e=std::find(b.begin()+at,b.end(),0); if(e==b.end()) throw std::runtime_error("DNS unterminated name");
            std::string s(b.begin()+at,e); at=size_t(e-b.begin())+1; return s; };
        auto txt=[&] {
            const auto n=read16();
            if(n>b.size()-at) throw std::runtime_error("DNS truncated TXT");
            at+=n;
            return Mdns::Bytes(b.begin()+at-n,b.begin()+at);
        };
        const bool wants_reply=!(flags&1);
        int status=0;                        // the result of handle_client_request
        std::vector<std::vector<uint8_t>> replies; // what comes after it
        const size_t queued=c.output.size();
        uint32_t query_flags=0,protocols=0,scope=0;
        bool local=false;
        uint16_t type=0; std::string name;
        bool aaaa_fallback=false,lookup_wanted=false;
        const auto wide_area=[&](const char* what) { throw std::runtime_error(std::string("DNS ")+what+" outside the local network"); };
        switch(op) {
        case 1: case 19: // DNSServiceCreateConnection, DNSServiceCreateDelegateConnection (the pid or UUID it is for)
            c.shared=true; at=b.size(); break;
        case 2: { // DNSServiceRegisterRecord
            if(!c.shared) { c.rights.clear(); c.server->shutdown(2); return; } // request_callback: LightweightOp without a connection
            read32(); read32(); name=string(); at=b.size();
            if(!local_domain(name)) wide_area("record");
            status=local_network(c,op,context,service_type(name),wants_reply); break;
        }
        case 3: case 10: case 11: // DNSServiceRemoveRecord, DNSServiceAddRecord, DNSServiceUpdateRecord
            if(allow_multicast && op==11 && be32(b.data()+24)==UINT32_MAX && c.multicast.contains(context)) {
                read32(); auto data=txt(); const auto ttl=read32();
                status=mdns->update(c.multicast.at(context),std::move(data),ttl);
                at=b.size(); break;
            }
            // No extra records are registered on the connection.
            if(!c.shared) { c.rights.clear(); c.server->shutdown(2); return; }
            at=b.size(); status=op==10 || c.services.contains(context)?-65540:-65541; break; // BadParam, BadReference
        case 4: { // DNSServiceEnumerateDomains: udsserver_init registers "local." for browsing and registration
            read32(); scope=read32();
            static constexpr std::array<uint8_t,7> local_name{'l','o','c','a','l','.',0};
            if(!scope && wants_reply) replies.push_back(reply(64,context,2,0,0,local_name));
            break;
        }
        case 5: case 6: case 7: { // DNSServiceRegister, DNSServiceBrowse, DNSServiceResolve
            query_flags=read32(); scope=read32();
            Mdns::Request request{op,query_flags,scope};
            if(op!=6) request.name=string(); // one literal instance label
            request.kind=string();
            request.domain=string();
            if(op==5 && allow_multicast) {
                request.host=string();
                request.port=read16();
                request.txt=txt();
            }
            at=b.size();
            const auto kind=request.kind.substr(0,request.kind.find(','));
            if(kind.empty()) { status=-65540; break; }
            if(!(op!=7 && request.domain.empty()) && !local_domain(request.domain) && !(op!=5 && query_flags&0x400)) {
                if(allow_multicast) { status=-65544; break; }
                wide_area("service");
            }
            status=local_network(c,op,context,kind,wants_reply,std::move(request));
            if(op==5 && !status) c.services.insert(context);
            break;
        }
        case 9: at=b.size(); status=-65541; break; // DNSServiceReconfirmRecord: no such record in the cache of mDNSCore
        case 12: at=b.size(); break;               // DNSServiceSetDefaultDomainForUser does nothing any more
        case 13: { // DNSServiceGetProperty has its own answer: the error, or 0, the length and the version of dns_sd.h
            std::vector<uint8_t> value;
            if(string()=="DaemonVersion") { put32(value,0); put32(value,4); put32(value,22008016); } else put32(value,uint32_t(-65540));
            c.output.push_back(std::move(value)); c.rights.clear(); return;
        }
        case 14: { // DNSServiceNATPortMappingCreate
            read32(); scope=read32(); protocols=read32()&0xff;
            const uint16_t inside=read16(),outside=read16(); const uint32_t ttl=read32();
            if(protocols?!inside || !(protocols&0x30):inside || outside || ttl) { status=-65540; break; }
            if(!wants_reply) break;
            // No port of the router is opened for an App. It hears what uDNS.c CheckNATMappings says when no gateway
            // answers: after 1/4, 1/2, 1 and 2 seconds (NATMAP_INIT_RETRY) an external address and port of zero.
            std::vector<uint8_t> body; put32(body,0); body.push_back(uint8_t(protocols)); put16(body,inside); put16(body,0); put32(body,0);
            c.active.insert(context);
            std::thread([signal=signal,done=Finished{c.shared_from_this(),context,{reply(71,context,0,0,0,body)},{}}]() mutable {
                Sleep(3750);
                std::lock_guard lock(signal->mutex);
                if(signal->stopping) return;
                signal->finished.push_back(std::move(done)); ++signal->generation; signal->cv.notify_one();
            }).detach();
            break;
        }
        case 18: at=b.size(); status=-65544; break; // DNSServiceSleepKeepalive's release: kDNSServiceErr_Unsupported
        case 8: case 15: { // DNSServiceQueryRecord, DNSServiceGetAddrInfo
            query_flags=read32(); scope=read32();
            local=scope==UINT32_MAX;
            // Ordinary unicast resolution, intermediates and family filtering.
            // The others say nothing new on this network: long-lived, peer-to-peer, wake, AWDL, multicast answers,
            // no constrained or cellular path, and that the caller has looked at the path itself.
            constexpr uint32_t allowed=0x1000|0x4000|0x8000|0x10000|0x80000|0x80000000|
                0x100|0x400|0x2000|0x20000|0x40000|0x100000|0x400000|0x8000000|0x20000000|0x40000000;
            if(query_flags&~allowed) throw std::runtime_error("DNS query flags " + std::to_string(query_flags));
            if(op==15) protocols=read32();
            name=string();
            if(op==8) { type=read16(); if(read16()!=1) throw std::runtime_error("DNS non-IN class"); }
            if(op==15 && (protocols&~3u)) throw std::runtime_error("DNS address protocols");
            if(flags&2) while(at<b.size()) {
                uint16_t tag=read16(),n=read16();
                if(n>b.size()-at) throw std::runtime_error("DNS truncated TLV");
                bool zero=std::all_of(b.begin()+at,b.begin()+at+n,[](uint8_t v){return !v;});
                // Defaults do not request a custom resolver/privacy policy.
                const auto value=n==4?be32(b.data()+at):UINT32_MAX;
                // dns_sd_private.h: FailoverPolicyAllow=1. This service uses
                // the system resolver, with no custom encrypted DNS service
                // to fail away from; both default and allow use that resolver.
                if(tag==4 && n==4 && value<=1) {}
                else if(tag==3 && n==4 && value<=1) aaaa_fallback=value==1;
                else if(!(zero && (tag==2 || tag==6 || tag==8)))
                    throw std::runtime_error("DNS request TLV " + std::to_string(tag) + " value " + std::to_string(value));
                at+=n;
            }
            // mdns_trust_checks_check: every name below "local", and the reverse names of link-local addresses.
            const auto key=lower(name);
            const bool reverse=!key.ends_with(".local") && key!="local";
            if(query_flags&0x400 || (local_domain(name) && (!reverse || op==15 || type==12 || type==255))) {
                Mdns::Request request{op,query_flags,scope,name};
                if(op==8) request.types.push_back(type);
                else {
                    if(!protocols || (protocols&1)) request.types.push_back(1);
                    if(!protocols || (protocols&2)) request.types.push_back(28);
                }
                auto kind=op==8?service_type(name):std::string{};
                if(allow_multicast && op==8 && kind.empty()) {
                    // PTR questions may name the type itself or a subtype.
                    const auto sub=key.find("._sub.");
                    kind=service_type("."+name.substr(sub==std::string::npos?0:sub+6));
                }
                status=local_network(c,op,context,kind,wants_reply,std::move(request));
            } else {
                if(scope && !local) throw std::runtime_error("DNS scoped interface " + std::to_string(scope));
                lookup_wanted=wants_reply;
            }
            break;
        }
        default: throw std::runtime_error("DNS request operation " + std::to_string(op));
        }
        if(at!=b.size()) throw std::runtime_error("DNS trailing request data");
        if(!error_socket) { // returnAsyncErrorCode: only an error is told
            static constexpr std::array<uint8_t,6> nothing{};
            if(status) c.output.push_back(reply(73,context,0,0,status,nothing));
        } else {
            std::vector<uint8_t> result; put32(result,uint32_t(status)); size_t sent=0;
            // The result goes out before anything the request has queued.
            if(errors==c.server) c.output.insert(c.output.begin()+queued,std::move(result));
            else if(errors->send(result,{},sent) || sent!=4) throw std::runtime_error("DNS error reply transport");
        }
        c.rights.clear(); errors.reset(); c.established=true;
        for(auto& r:replies) c.output.push_back(std::move(r));
        if(!lookup_wanted) return;
        std::vector<uint16_t> types=op==8?std::vector<uint16_t>{type}:std::vector<uint16_t>{};
        if(op==15) { if(!protocols || (protocols&1)) types.push_back(1); if(!protocols || (protocols&2)) types.push_back(28); }
        // Each record type is answered as soon as it is known, as mDNSResponder
        // does. A lookup can take many seconds, so it must not hold up others.
        c.active.insert(context);
        for(auto t:types) std::thread([=,signal=signal,connection=c.shared_from_this(),network=network,trace=trace]{
            Finished done{connection,context};
            try { done.replies=lookup(name,t,op,query_flags,aaaa_fallback,local,context,network,trace); }
            catch(const std::exception& e) { done.failure=e.what(); }
            std::lock_guard lock(signal->mutex);
            if(signal->stopping) return;
            signal->finished.push_back(std::move(done)); ++signal->generation; signal->cv.notify_one();
        }).detach();
    }
    static std::vector<std::vector<uint8_t>> lookup(const std::string& name,uint16_t t,uint32_t op,uint32_t query_flags,
                                                    bool aaaa_fallback,bool local,const Context& context,bool network,bool trace) {
        std::vector<Record> records;
        bool usable=true;
        if(local) {
            // dns_sd.h: a LocalOnly question with no local answer gets an
            // immediate negative answer only with ReturnIntermediates (0x1000);
            // otherwise it waits for local records to appear. SuppressUnusable
            // is ignored for LocalOnly.
            records=local_only(name,t);
            if(trace) std::fprintf(stderr,"[dns] name=%s type=%u LocalOnly answers=%zu\n",name.c_str(),t,records.size());
            if(records.empty()) {
                if(query_flags&0x1000) records.push_back({name,t,0,{},-65554});
                else if(query_flags&0x10000) throw std::runtime_error("DNS LocalOnly question timeout (kDNSServiceFlagsTimeout)");
            }
        } else if(!network) {
            // The hosts file answers unscoped questions too. For the others
            // mDNSCore has no DNS server and gives the negative answer at once
            // (uDNS.c, mDNS.c GenerateNegativeResponse).
            records=local_only(name,t);
            if(records.empty()) records.push_back({name,t,0,{},-65554});
            if(trace) std::fprintf(stderr,"[dns] name=%s type=%u without a network: %s\n",name.c_str(),t,records[0].error?"no record":"hosts file");
        } else if(query_flags&0x20008000) { // SuppressUnusable, DenyExpensive
            std::vector<uint8_t> any(t==28?28:16); any[0]=uint8_t(any.size()); any[1]=t==28?30:2;
            if(query_flags&0x8000) usable=network_route(any).has_value();
            if(query_flags&0x20000000 && network_is_expensive(any).value_or(false)) usable=false;
        }
        if(local || !network) {}
        else if(!usable) records.push_back({name,t,0,{},-65554});
        else {
            records=(t==1 || t==5 || t==12 || t==28?query:packet_query)(name,t,(query_flags&0x1000)!=0,trace);
            if(t==28 && aaaa_fallback && records.back().error==-65554) {
                records.pop_back(); // the aliases stay
                auto addresses=query(name,1,(query_flags&0x1000)!=0,trace);
                records.insert(records.end(),addresses.begin(),addresses.end());
            }
        }
        std::vector<std::vector<uint8_t>> replies;
        for(size_t i=0;i<records.size();++i) {
            const auto& r=records[i]; std::vector<uint8_t> payload;
            // mDNSPlatformInterfaceIndexfromInterfaceID: LocalOnly answers
            // report kDNSServiceInterfaceIndexLocalOnly.
            payload.insert(payload.end(),r.name.begin(),r.name.end()); payload.push_back(0);
            put16(payload,r.type); put16(payload,1); put16(payload,uint16_t(r.data.size()));
            payload.insert(payload.end(),r.data.begin(),r.data.end()); put32(payload,r.ttl);
            replies.push_back(reply(op==8?68:72,context,2u | (i+1<records.size()?1u:0u),local?UINT32_MAX:0,r.error,payload));
        }
        return replies;
    }
    void run() {
        uint64_t seen=0;
        bool polling=false;
        for(;;) {
            std::vector<std::shared_ptr<Connection>> live; std::deque<Finished> finished;
            { std::unique_lock lock(signal->mutex);
                auto changed=[&]{return signal->stopping || seen!=signal->generation;};
                if(polling) signal->cv.wait_for(lock,std::chrono::milliseconds(50),changed);
                else signal->cv.wait(lock,changed);
                if(signal->stopping) {
                    lock.unlock();
                    // Mdns is created lazily and lives until this point. No
                    // instance means no binds, memberships or sends, even transiently.
                    if(trace && !mdns) std::fprintf(stderr,"[dns] mDNS transport never created\n");
                    mdns.reset();
                    return;
                }
                seen=signal->generation; finished.swap(signal->finished);
                live=connections; // keep removed endpoints alive until outside the signal lock
                std::erase_if(connections,[](auto& c){return c->server->state().eof;});
            }
            for(auto& done:finished) {
                if(!done.failure.empty()) throw std::runtime_error(done.failure);
                if(done.connection->active.contains(done.context))
                    for(auto& reply:done.replies) done.connection->output.push_back(std::move(reply));
            }
            for(auto& p:live) {
                auto& c=*p;
                while(!c.server->state().eof) {
                    size_t need=28;
                    if(c.input.size()>=28) {
                        if(be32(c.input.data())!=1 || be32(c.input.data()+4)>70000) throw std::runtime_error("DNS IPC header");
                        need+=be32(c.input.data()+4);
                    }
                    if(c.input.size()==need && need>=28) {
                        request(c); c.input.clear(); continue;
                    }
                    std::vector<uint8_t> bytes(need-c.input.size()); LocalStream::Rights rights; size_t n=0;
                    int e=c.server->receive(bytes,rights,false,n);
                    if(e==35 || !n) break;
                    if(e) throw std::runtime_error("DNS request transport " + std::to_string(e));
                    c.input.insert(c.input.end(),bytes.begin(),bytes.begin()+n);
                    c.rights.insert(c.rights.end(),rights.begin(),rights.end());
                }
                if(c.server->state().eof) c.multicast.clear();
            }
            polling=mdns && mdns->poll();
            for(auto& p:live) {
                auto& c=*p;
                while(!c.output.empty()) {
                    // uds_daemon.c udsserver_idle: MoreComing spans all
                    // operations on a shared connection. Never edit a partial reply.
                    if(!c.sent && c.output.front().size()>=40 && !c.multicast.empty()) {
                        auto& flags=c.output.front()[31];
                        flags=uint8_t((flags&~1u) | (c.output.size()>1));
                    }
                    size_t n=0; int e=c.server->send(std::span(c.output.front()).subspan(c.sent),{},n);
                    if(e==35 || e==32) break;
                    if(e) throw std::runtime_error("DNS reply transport " + std::to_string(e));
                    c.sent+=n; if(c.sent<c.output.front().size()) break;
                    c.output.pop_front(); c.sent=0;
                }
            }
        }
    }
};
DnsService::DnsService(std::function<void()> changed,std::function<void(const std::string&)> failure,ExtractSocket get,Declared declared,bool network,bool local_network,bool trace)
    : impl_(std::make_unique<Impl>(std::move(changed),std::move(failure),std::move(get),std::move(declared),network,local_network,trace)) {}
DnsService::~DnsService()=default;
void DnsService::stop(){impl_->stop();}
std::shared_ptr<LocalStream> DnsService::connect() {
    auto signal=impl_->signal;
    auto pair=LocalStream::pair([signal]{signal->wake();});
    auto c=std::make_shared<Impl::Connection>(); c->server=pair[1];
    { std::lock_guard lock(signal->mutex); impl_->connections.push_back(c); }
    signal->wake(); return pair[0];
}
}
