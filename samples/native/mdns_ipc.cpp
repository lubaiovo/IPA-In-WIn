// Compile the actual IPC worker, LocalStream and DNS-SD state machine in
// an offline guest. Any attempt to use the Windows unicast path is a failure.
#define IPA_TEST_MDNS_LOOPBACK
#include "../../native/src/local_stream.cpp"
#include "../../native/src/mdns.cpp"
#include <atomic>

namespace ipa {
void Sleep(unsigned) { std::abort(); } // NAT port mapping is outside this fixture.
uint64_t network_changes() { return 1; }
std::optional<NetworkRoute> network_route(std::span<const uint8_t>,uint32_t) { std::abort(); }
std::optional<bool> network_is_expensive(std::span<const uint8_t>) { std::abort(); }
std::vector<dns_wire::Record> query(const std::string&,uint16_t,bool,bool) { std::abort(); }
std::vector<dns_wire::Record> packet_query(const std::string&,uint16_t,bool,bool) { std::abort(); }
}
#include "../../native/src/dns_service.cpp"

using namespace ipa;
using namespace ipa::dns_wire;
using Client = std::shared_ptr<LocalStream>;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::abort(); } } while (0)

static Bytes read_bytes(Client& c, size_t n) {
    Bytes result(n);
    size_t at=0;
    const auto end=milliseconds()+3000;
    while (at<n && milliseconds()<end) {
        size_t count=0;
        LocalStream::Rights rights;
        const auto e=c->receive(std::span(result).subspan(at),rights,false,count);
        CHECK(!e || e==35);
        if (!count) usleep(2000);
        at+=count;
    }
    CHECK(at==n);
    return result;
}
static Bytes response(Client& c,unsigned op,unsigned context,int error=0) {
    auto h=read_bytes(c,28);
    CHECK(be32(h.data())==1 && be32(h.data()+12)==op && be32(h.data()+16)==context);
    auto b=read_bytes(c,be32(h.data()+4));
    CHECK(b.size()>=12 && int32_t(be32(b.data()+8))==error);
    return b;
}
static int request(Client& c,unsigned op,unsigned context,Bytes body={},bool shared=false,int expected=0) {
    Bytes msg;
    auto channel=LocalStream::pair([]{});
    LocalStream::Rights rights;
    if (shared && op!=63) {
        body.insert(body.begin(),0);
        rights.push_back(channel[1]);
    }
    put32(msg,1); put32(msg,uint32_t(body.size())); put32(msg,0); put32(msg,op);
    put32(msg,context); put32(msg,0); put32(msg,op==11 ? UINT32_MAX : 0);
    append(msg,body);
    size_t n=0;
    CHECK(!c->send(msg,rights,n) && n==msg.size());
    if (op!=63) {
        auto status=read_bytes(shared ? channel[0] : c,4);
        CHECK(int32_t(be32(status.data()))==expected);
    }
    return expected;
}
static Bytes service(unsigned op,const std::string& type,uint32_t scope) {
    Bytes b;
    put32(b,0); put32(b,scope);
    if (op!=6) put_string(b,"A.B C");
    put_string(b,type); put_string(b,"local.");
    if (op==5) {
        put_string(b,""); put16(b,4711);
        put16(b,4); append(b,{3,'k','=',0});
    }
    return b;
}
int main() {
    std::atomic<int> failures=0;
    auto launch=[&](bool online,bool granted) {
        return std::make_unique<DnsService>([]{},[&](const std::string& s) {
            std::fprintf(stderr,"IPC failure: %s\n",s.c_str()); ++failures;
        },[](const std::shared_ptr<void>& socket){ return std::static_pointer_cast<LocalStream>(socket); },
        [](const std::string& kind){return lower(kind)=="_ipa-test._tcp";},online,granted,false);
    };
    // There is deliberately no test peer for the denied cases. Even
    // attempting to open the transport will fail the worker.
    unsetenv("IPA_TEST_MDNS_LOOPBACK_PORT");
    const std::string type="_ipa-test._tcp";
    auto denied=[&](DnsService& s){
        auto c=s.connect();
        request(c,6,100,service(6,type,0));
        auto b=response(c,66,100,-65570);
        CHECK(b.size()==16 && b[12]==0 && b[14]=='.');
        c=s.connect();
        request(c,6,101,service(6,"_undeclared._tcp",0),false,-65555);
        c=s.connect();
        Bytes q;
        put32(q,0); put32(q,1); put_string(q,"some.local."); put16(q,1); put16(q,1);
        request(c,8,102,q);
        response(c,68,102,-65570);
    };
    auto app=launch(true,false);
    denied(*app);
    denied(*launch(false,true));
    const int peer=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
    sockaddr_in addr{};
    addr.sin_family=AF_INET; addr.sin_len=sizeof addr; addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    socklen_t len=sizeof addr;
    CHECK(!bind(peer,reinterpret_cast<sockaddr*>(&addr),len));
    CHECK(!getsockname(peer,reinterpret_cast<sockaddr*>(&addr),&len));
    CHECK(!setenv("IPA_TEST_MDNS_LOOPBACK_PORT",std::to_string(ntohs(addr.sin_port)).c_str(),1));
    auto allowed=launch(true,true);
    auto shared=allowed->connect();
    request(shared,1,0);
    request(shared,6,1,service(6,type,0),true);
    request(shared,6,2,service(6,type,0),true);
    request(shared,5,3,service(5,type,0),true);
    auto reg=response(shared,65,3);
    auto first=response(shared,66,1);
    auto last=response(shared,66,2);
    CHECK(be32(reg.data())==3 && be32(first.data())==3 && be32(last.data())==2);
    CHECK(std::string((const char*)first.data()+12)=="A.B C");
    denied(*app);
    auto c=allowed->connect();
    request(c,6,4,service(6,"_undeclared._tcp",0),false,-65555);
    c=allowed->connect();
    request(c,7,5,service(7,type,1));
    auto resolve=response(c,67,5);
    CHECK(be16(resolve.data()+resolve.size()-8)==4711 && be16(resolve.data()+resolve.size()-6)==4);
    c=allowed->connect();
    Bytes query;
    put32(query,0); put32(query,1); put_string(query,"A\\.B\\032C._ipa-test._tcp.local."); put16(query,16); put16(query,1);
    request(c,8,6,query);
    auto original=response(c,68,6);
    CHECK(be32(original.data()+original.size()-4)==4500);
    Bytes update;
    put32(update,0); put16(update,4); append(update,{3,'k','=','v'}); put32(update,123);
    request(shared,11,3,update,true);
    auto remove=response(c,68,6);
    auto add=response(c,68,6);
    CHECK(be32(remove.data())==1 && !be32(remove.data()+remove.size()-4));
    CHECK(be32(add.data())==2 && be32(add.data()+add.size()-4)==123);
    request(shared,63,1,{},true);
    request(shared,63,3,{},true);
    CHECK(!be32(response(shared,66,2).data()));
    auto standalone=allowed->connect();
    request(standalone,5,7,service(5,type,UINT32_MAX));
    response(standalone,65,7);
    CHECK(be32(response(shared,66,2).data()+4)==UINT32_MAX);
    standalone.reset();
    CHECK(!be32(response(shared,66,2).data()));
    allowed->stop();
    allowed.reset();
    app.reset();
    unsetenv("IPA_TEST_MDNS_LOOPBACK_PORT");
    denied(*launch(true,false));
    close(peer);
    CHECK(!failures);
    std::puts("IPC verified: denied=4 shared=2 cancel=1 standalone EOF=1 TXT=4500/0/123 failures=0");
}
