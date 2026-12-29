#include <dns_sd.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define CHECK(x) do { if(!(x)) { printf("DNS line %d\n",__LINE__); return 1; } } while(0)
struct Result { int calls,good,error; };
static void answer(DNSServiceRef ref,DNSServiceFlags flags,uint32_t iface,DNSServiceErrorType error,
    const char* name,uint16_t type,uint16_t cls,uint16_t length,const void* data,uint32_t ttl,void* context) {
    struct Result* r=context; r->calls++; r->error=error;
    if(!error && type==1 && cls==1 && length==4) {
        char ip[INET_ADDRSTRLEN]; inet_ntop(AF_INET,data,ip,sizeof ip);
        printf("DNS %s %s ttl %u\n",name,ip,ttl); r->good=1;
    }
}
// kDNSServiceInterfaceIndexLocalOnly: answered from /etc/hosts records only
// (TTL 1, reported on the LocalOnly index); none and ReturnIntermediates
// gives an immediate kDNSServiceErr_NoSuchRecord.
struct Local { int calls; uint32_t iface,ttl; DNSServiceErrorType error; uint16_t type,length; unsigned char data[16]; char name[64]; };
static void local_answer(DNSServiceRef ref,DNSServiceFlags flags,uint32_t iface,DNSServiceErrorType error,
    const char* name,uint16_t type,uint16_t cls,uint16_t length,const void* data,uint32_t ttl,void* context) {
    struct Local* r=context; r->calls++; r->iface=iface; r->error=error; r->ttl=ttl; r->type=type; r->length=length;
    snprintf(r->name,sizeof r->name,"%s",name); if(length<=16) memcpy(r->data,data,length);
}
static void local_address(DNSServiceRef ref,DNSServiceFlags flags,uint32_t iface,DNSServiceErrorType error,
    const char* name,const struct sockaddr* address,uint32_t ttl,void* context) {
    struct Local* r=context; r->calls++; r->iface=iface; r->error=error; r->ttl=ttl;
    snprintf(r->name,sizeof r->name,"%s",name);
    if(!error && address->sa_family==AF_INET) { r->length=4; memcpy(r->data,&((const struct sockaddr_in*)address)->sin_addr,4); }
}
static int wait_result(DNSServiceRef ref);
static int local_only(void) {
    static const unsigned char v4[4]={127,0,0,1},v6[16]={[15]=1},broadcast[4]={255,255,255,255};
    DNSServiceRef ref=NULL; struct Local r={0};
    if(DNSServiceQueryRecord(&ref,0,kDNSServiceInterfaceIndexLocalOnly,"LocalHost",1,1,local_answer,&r) || !wait_result(ref)) return __LINE__;
    DNSServiceRefDeallocate(ref);
    if(r.error || r.iface!=kDNSServiceInterfaceIndexLocalOnly || r.ttl!=1 || r.length!=4 || memcmp(r.data,v4,4)) return __LINE__;
    memset(&r,0,sizeof r);
    if(DNSServiceQueryRecord(&ref,0,kDNSServiceInterfaceIndexLocalOnly,"localhost.",28,1,local_answer,&r) || !wait_result(ref)) return __LINE__;
    DNSServiceRefDeallocate(ref);
    if(r.error || r.length!=16 || memcmp(r.data,v6,16)) return __LINE__;
    memset(&r,0,sizeof r);
    if(DNSServiceQueryRecord(&ref,kDNSServiceFlagsReturnIntermediates,kDNSServiceInterfaceIndexLocalOnly,"nothing.invalid",1,1,
                             local_answer,&r) || !wait_result(ref)) return __LINE__;
    DNSServiceRefDeallocate(ref);
    if(r.error!=kDNSServiceErr_NoSuchRecord || r.iface!=kDNSServiceInterfaceIndexLocalOnly || r.length) return __LINE__;
    memset(&r,0,sizeof r);
    if(DNSServiceGetAddrInfo(&ref,0,kDNSServiceInterfaceIndexLocalOnly,kDNSServiceProtocol_IPv4,"broadcasthost",local_address,&r) ||
       !wait_result(ref)) return __LINE__;
    DNSServiceRefDeallocate(ref);
    if(r.error || r.iface!=kDNSServiceInterfaceIndexLocalOnly || r.length!=4 || memcmp(r.data,broadcast,4)) return __LINE__;
    // Without ReturnIntermediates an unanswered LocalOnly question stays quiet.
    memset(&r,0,sizeof r);
    if(DNSServiceQueryRecord(&ref,0,kDNSServiceInterfaceIndexLocalOnly,"nothing.invalid",1,1,local_answer,&r)) return __LINE__;
    struct pollfd p={DNSServiceRefSockFD(ref),POLLIN,0};
    if(poll(&p,1,500)!=0) return __LINE__;
    DNSServiceRefDeallocate(ref);
    return 0;
}
static int wait_result(DNSServiceRef ref) {
    struct pollfd p={DNSServiceRefSockFD(ref),POLLIN,0};
    if(poll(&p,1,15000)!=1 || !(p.revents&POLLIN)) return 0;
    return DNSServiceProcessResult(ref)==0;
}
// The servers of the primary interface alone say that a name does not exist. A Windows with a VPN waited 11 s for
// those of the other interfaces, and a page that asked for such a name stood still for as long.
static int missing(const char* domain) {
    char name[256]; snprintf(name,sizeof name,"no-such-name-%llu.%s",clock_gettime_nsec_np(CLOCK_REALTIME),domain);
    struct addrinfo hints={0},*result=NULL; hints.ai_family=AF_INET; hints.ai_socktype=SOCK_STREAM;
    const unsigned long long start=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const int e=getaddrinfo(name,"80",&hints,&result);
    const unsigned long long ms=(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-start)/1000000;
    printf("DNS missing name error %d after %llu ms\n",e,ms);
    return e==EAI_NONAME && ms<5000;
}
int main(int argc,char** argv) {
    const char* name=argc>1?argv[1]:"localhost";
    DNSServiceRef standalone=NULL; struct Result first={0};
    CHECK(DNSServiceQueryRecord(&standalone,0,0,name,1,1,answer,&first)==0);
    CHECK(wait_result(standalone) && first.good); DNSServiceRefDeallocate(standalone);
    DNSServiceRef parent=NULL; CHECK(DNSServiceCreateConnection(&parent)==0);
    DNSServiceRef shared=parent; struct Result second={0};
    CHECK(DNSServiceQueryRecord(&shared,kDNSServiceFlagsShareConnection,0,name,1,1,answer,&second)==0);
    CHECK(wait_result(parent) && second.good); DNSServiceRefDeallocate(shared); DNSServiceRefDeallocate(parent);
    struct addrinfo hints={0},*result=NULL; hints.ai_family=AF_INET; hints.ai_socktype=SOCK_STREAM;
    int e=getaddrinfo(name,"80",&hints,&result); if(e) printf("getaddrinfo %d %s\n",e,gai_strerror(e));
    CHECK(e==0 && result); freeaddrinfo(result);
    const int local=local_only(); if(local) { printf("DNS LocalOnly line %d\n",local); return 1; }
    puts("LocalOnly /etc/hosts verified");
    if(argc>1 && strcmp(name,"localhost")) CHECK(missing(name));
    puts("real DNS standalone, shared SCM_RIGHTS and libc getaddrinfo verified"); return 0;
}
