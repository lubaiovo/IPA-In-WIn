// The requests of dns_sd.h that need multicast DNS. Check mDNSResponder's answer to an
// App whose user has not allowed the "Local Network": the Info.plist of this one names _http._tcp alone.
#include <arpa/inet.h>
#include <dns_sd.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#ifdef TEST_BONJOUR_BINDINGS
#include <unistd.h>
#endif
#define CHECK(x) do { if (!(x)) { printf("bonjour line %d error %d\n", __LINE__, last.error); return 1; } } while (0)
static struct { int calls; DNSServiceErrorType error; DNSServiceFlags flags; char text[256]; uint16_t type, length; unsigned char data[512]; uint32_t number; } last;

static void note(DNSServiceErrorType error, DNSServiceFlags flags, const char *text) {
    last.calls++; last.error = error; last.flags = flags;
    snprintf(last.text, sizeof last.text, "%s", text ? text : "");
}
static void registered(DNSServiceRef ref, DNSServiceFlags flags, DNSServiceErrorType error, const char *name, const char *type, const char *domain, void *context) {
    note(error, flags, name);
}
static void browsed(DNSServiceRef ref, DNSServiceFlags flags, uint32_t interface, DNSServiceErrorType error, const char *name, const char *type, const char *domain, void *context) {
    note(error, flags, name);
}
static void resolved(DNSServiceRef ref, DNSServiceFlags flags, uint32_t interface, DNSServiceErrorType error, const char *name, const char *host, uint16_t port, uint16_t length, const unsigned char *text, void *context) {
    note(error, flags, name);
}
static void answered(DNSServiceRef ref, DNSServiceFlags flags, uint32_t interface, DNSServiceErrorType error, const char *name, uint16_t type, uint16_t class, uint16_t length, const void *data, uint32_t ttl, void *context) {
    note(error, flags, name); last.type = type; last.length = length;
    memcpy(last.data, data, length < sizeof last.data ? length : sizeof last.data);
}
static void recorded(DNSServiceRef ref, DNSRecordRef record, DNSServiceFlags flags, DNSServiceErrorType error, void *context) { note(error, flags, ""); }
static void found_domain(DNSServiceRef ref, DNSServiceFlags flags, uint32_t interface, DNSServiceErrorType error, const char *domain, void *context) {
    note(error, flags, domain);
}
static void mapped(DNSServiceRef ref, DNSServiceFlags flags, uint32_t interface, DNSServiceErrorType error, uint32_t address, DNSServiceProtocol protocol, uint16_t inside, uint16_t outside, uint32_t ttl, void *context) {
    note(error, flags, ""); last.number = address | outside | ttl; last.type = inside; last.length = protocol;
}
static int heard(DNSServiceRef ref) { // one callback
    struct pollfd p = {DNSServiceRefSockFD(ref), POLLIN, 0};
    last.calls = 0;
    return poll(&p, 1, 15000) == 1 && !DNSServiceProcessResult(ref) && last.calls == 1;
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

int main(int argc, char **argv) {
    DNSServiceRef ref = NULL, shared = NULL, parent = NULL;
    const uint16_t port = htons(4711);
#ifdef TEST_BONJOUR_BINDINGS
    // Keep two dual-stack wildcard binds alive throughout the requests.
    // The host must project both to loopback with no Local Network grant.
    struct sockaddr_in6 any = {.sin6_len = sizeof any, .sin6_family = AF_INET6};
    int tcp = socket(AF_INET6, SOCK_STREAM, 0), udp = socket(AF_INET6, SOCK_DGRAM, 0);
    CHECK(tcp >= 0 && udp >= 0);
    CHECK(!bind(tcp, (struct sockaddr *)&any, sizeof any) && !listen(tcp, 1));
    CHECK(!bind(udp, (struct sockaddr *)&any, sizeof any));
#endif
    // The type of the Info.plist: accepted, then refused by the person.
    CHECK(!DNSServiceRegister(&ref, 0, 0, NULL, "_http._tcp", NULL, NULL, port, 0, NULL, registered, NULL) && heard(ref));
    CHECK(last.error == kDNSServiceErr_PolicyDenied && !last.text[0]);
    // The daemon hangs up on a change to a service that is not there.
    CHECK(DNSServiceUpdateRecord(ref, NULL, 0, 1, "", 0));
    DNSServiceRefDeallocate(ref);
    CHECK(!DNSServiceBrowse(&ref, 0, 0, "_http._tcp,_printer", "local.", browsed, NULL) && heard(ref) && last.error == kDNSServiceErr_PolicyDenied);
    printf("declared browse callback %d\n", last.error);
    DNSServiceRefDeallocate(ref);
    CHECK(!DNSServiceResolve(&ref, 0, 0, "Some one", "_http._tcp.", "local.", resolved, NULL) && heard(ref) && last.error == kDNSServiceErr_PolicyDenied);
    DNSServiceRefDeallocate(ref);
    // Another type: refused at once.
    CHECK(DNSServiceRegister(&ref, 0, 0, NULL, "_ftp._tcp", NULL, NULL, port, 0, NULL, registered, NULL) == kDNSServiceErr_NoAuth && !ref);
    const int denied = DNSServiceBrowse(&ref, 0, 0, "_ftp._tcp", NULL, browsed, NULL);
    printf("undeclared browse immediate %d\n", denied);
    CHECK(denied == kDNSServiceErr_NoAuth && !ref);
    CHECK(DNSServiceQueryRecord(&ref, 0, 0, "Some\\032one._ftp._tcp.local.", kDNSServiceType_SRV, kDNSServiceClass_IN, answered, NULL) == kDNSServiceErr_NoAuth);
    // Names of the local network.
    CHECK(!DNSServiceQueryRecord(&ref, 0, 0, "nobody.local", kDNSServiceType_A, kDNSServiceClass_IN, answered, NULL) && heard(ref));
    CHECK(last.error == kDNSServiceErr_PolicyDenied && !last.type && !last.length);
    DNSServiceRefDeallocate(ref);
    CHECK(!DNSServiceQueryRecord(&ref, kDNSServiceFlagsForceMulticast, 0, "example.com", kDNSServiceType_A, kDNSServiceClass_IN, answered, NULL) && heard(ref));
    CHECK(last.error == kDNSServiceErr_PolicyDenied);
    DNSServiceRefDeallocate(ref);
    struct addrinfo *found = NULL;
    const double start = now();
    const int error = getaddrinfo("nobody.local", "80", NULL, &found);
    CHECK(error && !found && now() - start < 5);
    printf("nobody.local: %s\n", gai_strerror(error));
    // The same on one connection, with records of its own.
    CHECK(!DNSServiceCreateConnection(&parent));
    shared = parent;
    CHECK(!DNSServiceRegister(&shared, kDNSServiceFlagsShareConnection, 0, "Mine", "_http._tcp", "local", NULL, port, 0, NULL, registered, NULL) && heard(parent));
    CHECK(last.error == kDNSServiceErr_PolicyDenied);
    DNSRecordRef record = NULL;
    CHECK(DNSServiceAddRecord(shared, &record, 0, kDNSServiceType_TXT, 1, "", 0) == kDNSServiceErr_BadParam);
    const unsigned char address[4] = {192, 0, 2, 1};
    CHECK(!DNSServiceRegisterRecord(parent, &record, kDNSServiceFlagsUnique, 0, "mine.local", kDNSServiceType_A, kDNSServiceClass_IN, 4, address, 0, recorded, NULL) && heard(parent));
    CHECK(last.error == kDNSServiceErr_PolicyDenied);
    CHECK(!DNSServiceRemoveRecord(parent, record, 0)); // dnssd_clientstub.c takes BadReference for "already gone"
    DNSServiceRefDeallocate(shared);
    DNSServiceRefDeallocate(parent);
    // What needs no permission.
    CHECK(!DNSServiceEnumerateDomains(&ref, kDNSServiceFlagsBrowseDomains, 0, found_domain, NULL) && heard(ref));
    CHECK(!last.error && last.flags == kDNSServiceFlagsAdd && !strcmp(last.text, "local."));
    DNSServiceRefDeallocate(ref);
    uint32_t version = 0, size = sizeof version;
    CHECK(!DNSServiceGetProperty(kDNSServiceProperty_DaemonVersion, &version, &size) && size == 4 && version == 22008016);
    CHECK(DNSServiceReconfirmRecord(0, 0, "nobody.example", kDNSServiceType_A, kDNSServiceClass_IN, 4, address) == kDNSServiceErr_BadReference);
    // No gateway that maps ports: an address and a port of zero, after the four tries of the daemon.
    const double asked = now();
    CHECK(!DNSServiceNATPortMappingCreate(&ref, 0, 0, kDNSServiceProtocol_UDP, port, port, 3600, mapped, NULL) && heard(ref));
    CHECK(!last.error && !last.number && last.type == port && last.length == kDNSServiceProtocol_UDP && now() - asked > 3);
    DNSServiceRefDeallocate(ref);
    // The Internet, for records of every kind.
    if (argc > 1) {
        static const uint16_t types[] = {kDNSServiceType_TXT, kDNSServiceType_NS, kDNSServiceType_SOA, 65 /* HTTPS */, 257 /* CAA */};
        for (unsigned i = 0; i < sizeof types / sizeof *types; ++i) {
            CHECK(!DNSServiceQueryRecord(&ref, 0, 0, argv[1], types[i], kDNSServiceClass_IN, answered, NULL));
            struct pollfd p = {DNSServiceRefSockFD(ref), POLLIN, 0};
            CHECK(poll(&p, 1, 20000) == 1 && !DNSServiceProcessResult(ref));
            printf("type %u error %d %s %u bytes:", types[i], last.error, last.text, last.length);
            for (unsigned j = 0; j < last.length && j < 40; ++j) printf(" %02x", last.data[j]);
            puts("");
            CHECK(!last.error && last.type == types[i] && last.length);
            DNSServiceRefDeallocate(ref);
        }
    }
#ifdef TEST_BONJOUR_BINDINGS
    close(udp);
    close(tcp);
#endif
    puts("Bonjour without the local network verified");
    return 0;
}
