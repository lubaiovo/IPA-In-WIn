// Independent, loopback-only C++20 test. No guest or LAN adapter required.
#define IPA_TEST_MDNS_LOOPBACK
#include "../../native/src/mdns.cpp"

namespace ipa {
uint64_t revision = 1;
uint64_t network_changes() { return revision; }
}

using namespace ipa;
using namespace ipa::dns_wire;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static bool parse(const Packet& p) {
    try {
        auto m = read_message(p);
        for (auto& [r, flush] : m.records) {
            if (r.type == 12) text_name(r.data);
            if (r.type == 33) text_name(std::span(r.data).subspan(6));
        }
        return true;
    } catch (const std::out_of_range&) { return false; }
}

// Check publication lifetime, context-independent watches and registration
// callbacks without access to an interface other than the test peer.
static int services() {
    int peer = socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_len = sizeof addr;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof addr;
    CHECK(!bind(peer,reinterpret_cast<sockaddr*>(&addr),len));
    CHECK(!getsockname(peer,reinterpret_cast<sockaddr*>(&addr),&len));
    CHECK(!setenv("IPA_TEST_MDNS_LOOPBACK_PORT",std::to_string(ntohs(addr.sin_port)).c_str(),1));
    CHECK(!fcntl(peer,F_SETFL,O_NONBLOCK));

    Mdns engine(false);
    Mdns::Handle reg, browser, resolve, txt, address, other, private_reg, subtype;
    Mdns::Request offer{5,0,0,"A.B C","_ipa-test._tcp,_sub"};
    offer.port = 4711;
    offer.txt = {5,'k','=',0,255,'z'};
    Mdns::Request browse{6,0,0,"","_ipa-test._tcp"};
    int adds=0, removes=0, registered=0, resolved=0, conflict=0, renamed=0, sub=0;
    int probes=0, announcements=0, goodbyes=0, received=0;
    auto drain = [&] {
        for (;;) {
            Packet p{Mdns::Bytes(max_packet)};
            auto n=recv(peer,p.bytes.data(),p.bytes.size(),0);
            if (n<0) return;
            p.bytes.resize(size_t(n));
            ++received;
            auto msg=read_message(p);
            if (!msg.answer && msg.authority.size()==2) ++probes;
            if (msg.answer) for (auto& rr : msg.records) {
                if (rr.first.type==12 && rr.first.name=="_ipa-test._tcp.local.") {
                    if (rr.first.ttl) ++announcements;
                    else ++goodbyes;
                }
            }
        }
    };
    auto pump = [&](auto done) {
        const auto until=milliseconds()+4000;
        do {
            engine.poll();
            drain();
            if (done()) return true;
            usleep(10000);
        } while (milliseconds()<until);
        return false;
    };
    auto watch = [&](uint32_t f,uint32_t index,int e,const Mdns::Bytes& body) {
        if (!e && index==1 && std::string((const char*)body.data())=="A.B C") (f&2 ? adds : removes)++;
    };
    CHECK(!engine.start(browse,watch,browser));
    CHECK(!engine.start(offer,[&](uint32_t,uint32_t,int e,const auto&){ if (!e) registered++; },reg));
    CHECK(pump([&]{return adds && announcements==2;}));
    CHECK(registered==1 && adds==1 && probes==3);
    const std::string name="A\\.B\\032C._ipa-test._tcp.local.";
    std::string host;
    Mdns::Request find{7,0,1,offer.name,browse.kind,"local."};
    CHECK(!engine.start(find,[&](uint32_t f,uint32_t i,int e,const Mdns::Bytes& body) {
        if (f || i!=1 || e || name!=(const char*)body.data()) return;
        host=(const char*)body.data()+name.size()+1;
        const size_t at=name.size()+host.size()+2;
        if (be16(body.data()+at)==4711 && be16(body.data()+at+2)==offer.txt.size() &&
            std::equal(offer.txt.begin(),offer.txt.end(),body.begin()+at+4)) resolved++;
    },resolve));
    engine.poll();
    CHECK(resolved==1 && host.ends_with(".local."));
    resolve.reset();
    Mdns::Request ip{15,0,1,host};
    ip.types={1,28};
    int addresses=0;
    CHECK(!engine.start(ip,[&](uint32_t f,uint32_t i,int e,const Mdns::Bytes& body) {
        if (i==1 && !e && (f&2) && be32(body.data()+body.size()-8)==0x7f000001) ++addresses;
    },address));
    Mdns::Request record{8,0,1,name};
    record.types={16};
    std::vector<uint32_t> ttl;
    CHECK(!engine.start(record,[&](uint32_t,uint32_t,int,const Mdns::Bytes& body) {
        ttl.push_back(be32(body.data()+body.size()-4));
    },txt));
    engine.poll();
    CHECK(addresses==1 && ttl.size()==1 && ttl[0]==4500);
    CHECK(!engine.update(reg,{3,'v','=','2'},123));
    engine.poll();
    CHECK(ttl.size()==3 && ttl[1]==0 && ttl[2]==123);
    CHECK(engine.update(reg,Mdns::Bytes(8193),0)==-65540);
    txt.reset(); address.reset();
    offer.flags=8;
    CHECK(!engine.start(offer,[&](uint32_t,uint32_t,int e,const auto&){ conflict=e; },other));
    engine.poll();
    CHECK(conflict==-65548);
    offer.flags=0;
    CHECK(!engine.start(offer,[&](uint32_t,uint32_t,int e,const Mdns::Bytes& body){
        if (!e && std::string((const char*)body.data())=="A.B C (2)") renamed++;
    },other));
    CHECK(pump([&]{return renamed==1;}));
    other.reset();
    reg.reset();
    CHECK(pump([&]{return removes==1 && goodbyes==2;}));
    CHECK(probes==6 && adds==1 && registered==1);
    browser.reset();
    CHECK(!engine.poll());
    const int before=received;
    offer.index=browse.index=UINT32_MAX;
    browse.kind=offer.kind;
    CHECK(!engine.start(browse,[&](uint32_t f,uint32_t i,int e,const auto&){
        if (!e && i==UINT32_MAX) sub+=(f&2) ? 1 : -1;
    },subtype));
    CHECK(!engine.start(offer,[&](uint32_t,uint32_t,int e,const auto&){ if (!e) registered++; },private_reg));
    engine.poll();
    CHECK(sub==1 && registered==2);
    private_reg.reset();
    engine.poll();
    CHECK(sub==0);
    subtype.reset();
    CHECK(!engine.poll());
    drain();
    CHECK(received==before);
    close(peer);
    std::printf("probes=%d announcements=%d bye=%d conflict=%d renamed=%d resolve=%d addresses=%d TXT=4500/0/123 private_packets=%d\n",
                probes,announcements,goodbyes,conflict,renamed,resolved,addresses,received-before);
    return 0;
}

static int expiry() {
    const int peer=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
    sockaddr_in addr{};
    addr.sin_family=AF_INET;
    addr.sin_len=sizeof addr;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    socklen_t len=sizeof addr;
    CHECK(!bind(peer,reinterpret_cast<sockaddr*>(&addr),len));
    CHECK(!getsockname(peer,reinterpret_cast<sockaddr*>(&addr),&len));
    CHECK(!setenv("IPA_TEST_MDNS_LOOPBACK_PORT",std::to_string(ntohs(addr.sin_port)).c_str(),1));
    timeval wait{1,0};
    CHECK(!setsockopt(peer,SOL_SOCKET,SO_RCVTIMEO,&wait,sizeof wait));
    Mdns engine(false);
    Mdns::Handle q,offer;
    Mdns::Request req{8,0,0,"test.local."};
    req.types={1};
    std::vector<std::pair<int,int>> events;
    CHECK(!engine.start(req,[&](uint32_t flags,uint32_t,int,const Bytes& b){
        events.emplace_back((flags&2)?1:0,b[b.size()-5]);
    },q));
    engine.poll();
    Bytes question(max_packet);
    CHECK(recvfrom(peer,question.data(),question.size(),0,reinterpret_cast<sockaddr*>(&addr),&len)>0);
    CHECK(addr.sin_addr.s_addr==htonl(INADDR_LOOPBACK));
    auto inject=[&](uint8_t ip,unsigned ttl,bool flush,bool truncate=false) {
        Bytes packet(12);
        packet[2]=0x84; packet[7]=1;
        put_record(packet,{1,"test.local.",1,{127,0,0,ip}},ttl,flush);
        if (truncate) packet[11]=1;
        return sendto(peer,packet.data(),packet.size(),0,reinterpret_cast<sockaddr*>(&addr),len)==int(packet.size());
    };
    auto tick=[&](unsigned ms) {
        auto end=milliseconds()+ms;
        do { usleep(10000); engine.poll(); } while (milliseconds()<end);
    };
    CHECK(inject(1,60,true) && inject(1,60,true) && inject(2,60,true,true));
    tick(1100);
    CHECK(events.size()==1 && events.back()==std::make_pair(1,1));
    CHECK(inject(1,0,false) && inject(1,60,true));
    tick(1100);
    CHECK(events.size()==1);
    CHECK(inject(2,60,true));
    tick(100);
    CHECK(events.size()==2 && events.back()==std::make_pair(1,2));
    tick(1050);
    CHECK(events.size()==3 && events.back()==std::make_pair(0,1));
    CHECK(inject(2,0,false));
    tick(1100);
    CHECK(events.size()==4 && events.back()==std::make_pair(0,2));
    CHECK(inject(3,1,false));
    tick(1100);
    CHECK(events.size()==6 && events.back()==std::make_pair(0,3));
    Mdns::Request register_service{5,8,1,"occupied","_ipa-test._tcp"};
    register_service.port=4711;
    int error=0;
    CHECK(!engine.start(register_service,[&](uint32_t,uint32_t,int e,const Bytes&){ error=e; },offer));
    Bytes reply(12);
    reply[2]=0x84; reply[7]=1;
    Bytes srv{0,0,0,0,0,1};
    append(srv,encode("peer.local."));
    put_record(reply,{1,"Occupied._ipa-test._tcp.local.",33,srv},120,true);
    CHECK(sendto(peer,reply.data(),reply.size(),0,reinterpret_cast<sockaddr*>(&addr),len)==int(reply.size()));
    tick(150);
    CHECK(error==-65548);
    close(peer);
    std::puts("cache expiry verified: duplicate, malformed additional, rescue, flush, goodbye, TTL, peer conflict");
    return 0;
}

int main(int argc,char** argv) {
    if (argc>1 && std::string(argv[1])=="expiry") return expiry();
    if (argc>1 && std::string(argv[1])=="services") return services();
    Packet seed{{0,0,0x84,0, 0,0, 0,1, 0,0, 0,3,
        9,'_','i','p','a','-','t','e','s','t',4,'_','t','c','p',5,'l','o','c','a','l',0,
        0,12,0,1,0,0,0,60,0,16,
        13,'T','e','s','t','.','b','o','x',' ','w','i','r','e',0xc0,12,
        0xc0,44,0,33,0x80,1,0,0,0,60,0,16,0,0,0,0,0x12,0x67,7,'f','i','x','t','u','r','e',0xc0,27,
        0xc0,44,0,16,0x80,1,0,0,0,60,0,10,5,'k','=',0,255,'z',3,'v','=','1',
        0xc0,78,0,1,0x80,1,0,0,0,60,0,4,127,0,0,1}};
    CHECK(parse(seed));
    const auto msg = read_message(seed);
    CHECK(msg.records.size() == 4 && msg.records.back().first.name == "fixture.local.");
    CHECK(text_name(msg.records.front().first.data) == "Test\\.box\\032wire._ipa-test._tcp.local.");
    for (size_t i = 0; i < seed.bytes.size(); ++i) {
        auto p = seed;
        p.bytes.resize(i);
        CHECK(!parse(p));
    }
    for (auto [i, byte] : std::vector<std::pair<int,int>>{{2,0x86},{12,64},{43,15},{43,17},{59,58},{59,60},
                                                            {59,0},{59,36},{58,255},{71,5},{71,15},{100,32},{11,2}}) {
        auto p = seed;
        p.bytes[i] = uint8_t(byte);
        CHECK(!parse(p));
    }
    Packet boundary{Mdns::Bytes(12)};
    boundary.bytes[5] = 1;
    for (int n : {63,63,63,61}) {
        boundary.bytes.push_back(uint8_t(n));
        boundary.bytes.insert(boundary.bytes.end(),n,'a');
    }
    boundary.bytes.insert(boundary.bytes.end(),{0,0,1,0,1});
    CHECK(parse(boundary));
    boundary.bytes[204]++;
    boundary.bytes.insert(boundary.bytes.end()-5,'a');
    CHECK(!parse(boundary));
    auto over = seed;
    over.bytes.resize(max_packet+1);
    CHECK(!parse(over));

    std::mt19937 random(2110);
    int accepted = 0;
    for (int n = 0; n < 100000; ++n) {
        Packet p;
        if (n%2) {
            p = seed;
            for (unsigned j = 1 + random()%8; j; --j) p.bytes[random()%p.bytes.size()] = uint8_t(random());
        } else {
            p.bytes.resize(random()%(n%16 ? 512 : 9200));
            for (auto& b : p.bytes) b = uint8_t(random());
            if (p.bytes.size() >= 12 && n%4) {
                std::fill_n(p.bytes.begin(),12,0);
                p.bytes[2] = 0x84;
                p.bytes[7] = 1;
            }
        }
        accepted += parse(p);
    }
    std::printf("prefixes=%zu malformed=15 random=100000 accepted=%d rejected=%d\n",
                seed.bytes.size(),accepted,100000-accepted);


    auto peer = socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_len = sizeof addr;
    socklen_t length = sizeof addr;
    CHECK(!bind(peer,reinterpret_cast<sockaddr*>(&addr),length));
    CHECK(!getsockname(peer,reinterpret_cast<sockaddr*>(&addr),&length));
    CHECK(!setenv("IPA_TEST_MDNS_LOOPBACK_PORT",std::to_string(ntohs(addr.sin_port)).c_str(),1));
    timeval wait{1,0};
    CHECK(!setsockopt(peer,SOL_SOCKET,SO_RCVTIMEO,reinterpret_cast<char*>(&wait),sizeof wait));
    auto receive = [&] {
        Packet p{Mdns::Bytes(max_packet)};
        int n = recvfrom(peer,reinterpret_cast<char*>(p.bytes.data()),int(p.bytes.size()),0,
                         reinterpret_cast<sockaddr*>(&addr),&length);
        if (n <= 0 || addr.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) throw std::runtime_error("expected datagram");
        p.bytes.resize(n);
        return read_message(p);
    };
    int adds = 0, removes = 0, registrations = 0;
    auto browse = [&](uint32_t f,uint32_t,int e,const auto&) { if (!e) (f&2 ? adds : removes)++; };
    auto registered = [&](uint32_t,uint32_t,int e,const auto&) { if (!e) registrations++; };
    {
        Mdns a(false), b(false);
        Mdns::Handle first, second, registration;
        Mdns::Request question{6,0,0,"","_ipa-test._tcp"};
        CHECK(!a.start(question,browse,first) && !b.start(question,browse,second));
        CHECK(a.poll() && b.poll());
        for (int i=0; i<2; ++i) {
            CHECK(!receive().answer);
            for (size_t n : {seed.bytes.size()-1,seed.bytes.size(),seed.bytes.size()})
                CHECK(sendto(peer,reinterpret_cast<char*>(seed.bytes.data()),int(n),0,
                             reinterpret_cast<sockaddr*>(&addr),length) == int(n));
        }
        for (int i=0; i<20 && adds<2; ++i) { usleep(10000); a.poll(); b.poll(); }
        CHECK(adds==2 && !removes);
        ++test_interfaces().front().generation;
        ++revision;
        a.poll(); b.poll();
        CHECK(removes==2 && !receive().answer && !receive().answer);
        Mdns::Request offer{5,0x800,1,"Device","_ipa-test._tcp"};
        offer.port=4711;
        CHECK(!a.start(offer,registered,registration));
        a.poll();
        CHECK(registrations==1 && adds==3 && receive().answer);
        auto saved=test_interfaces();
        test_interfaces().clear();
        ++revision;
        a.poll();
        CHECK(removes==3);
        test_interfaces()=saved;
        ++revision;
        a.poll();
        CHECK(adds==4 && registrations==1 && receive().answer);
        CHECK(!receive().answer);
        first.reset(); second.reset();
        CHECK(!b.poll());
        // Leave the registration published at destruction.
    }
    auto bye=receive();
    CHECK(bye.answer && !bye.records.empty());
    for (auto& item : bye.records) CHECK(!item.first.ttl);
    close(peer);
    std::printf("browsers=2 adds=%d removes=%d registrations=%d exit_goodbye=%zu\n",
                adds,removes,registrations,bye.records.size());
}
