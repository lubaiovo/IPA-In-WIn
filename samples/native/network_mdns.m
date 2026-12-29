// Exercise the stock libsystem_dnssd stub, Network and Foundation.
// No other Bonjour devices are required.
#import <Foundation/Foundation.h>
#import <Network/Network.h>
#include <arpa/inet.h>
#include <dns_sd.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("mdns line %d: %s (callback %d)\n", __LINE__, #x, failure); return 1; } } while (0)
static const char kind[] = "_ipa-test._tcp";
static char instance[64], fullname[1024], target[1024];
static const unsigned char txt[] = {5,'k','=',0,255,'z',3,'v','=','1'};
static const unsigned char updated[] = {3,'v','=','2'};
static int failure, registered, added, removed, resolved, addresses, txt_added, txt_removed, changed, batch;
static uint32_t scope;
static void registration(DNSServiceRef ref, DNSServiceFlags flags, DNSServiceErrorType e,
                         const char *name, const char *type, const char *domain, void *ctx) {
    if (ctx) {
        if (e != kDNSServiceErr_NameConflict) failure = e ? e : __LINE__;
        else *(int *)ctx = 1;
        return;
    }
    if (e || strcmp(instance, name) || strcmp("_ipa-test._tcp.", type) || strcmp("local.", domain))
        failure = e ? e : __LINE__;
    else registered = 1;
}
static void renamed(DNSServiceRef ref, DNSServiceFlags flags, DNSServiceErrorType e,
                    const char *name, const char *type, const char *domain, void *ctx) {
    char expected[80];
    snprintf(expected, sizeof expected, "%s (2)", instance);
    if (e || strcmp(name, expected)) failure = e ? e : __LINE__;
    else *(int *)ctx = 1;
}
static void browse(DNSServiceRef ref, DNSServiceFlags flags, uint32_t index, DNSServiceErrorType e,
                   const char *name, const char *type, const char *domain, void *ctx) {
    if (e) { failure = e; return; }
    if (!ctx) {
        printf("browse %s %s %s on %u\n", flags & kDNSServiceFlagsAdd ? "+" : "-", name, type, index);
        return;
    }
    if (strcmp(name, instance)) return;
    if (!index || strcmp(type, "_ipa-test._tcp.") || strcmp(domain, "local.")) failure = __LINE__;
    if (flags & kDNSServiceFlagsAdd) {
        if (!added) scope = index;
        ++added;
    } else if (index == scope) removed = 1;
}
static void resolve(DNSServiceRef ref, DNSServiceFlags flags, uint32_t index, DNSServiceErrorType e,
                    const char *name, const char *host, uint16_t port, uint16_t n, const unsigned char *data, void *ctx) {
    if (e || index != scope || ntohs(port) != 4711 || n != sizeof txt || memcmp(data, txt, n) ||
        !strstr(name, "\\.") || !strstr(name, "\\032") || !strstr(host, ".local.")) {
        failure = e ? e : __LINE__;
        return;
    }
    snprintf(fullname, sizeof fullname, "%s", name);
    snprintf(target, sizeof target, "%s", host);
    printf("resolved %s -> %s:%u TXT %u bytes on %u\n", fullname, host, ntohs(port), n, index);
    resolved = 1;
}
static void address(DNSServiceRef ref, DNSServiceFlags flags, uint32_t index, DNSServiceErrorType e,
                    const char *name, const struct sockaddr *addr, uint32_t ttl, void *ctx) {
    if (e || !addr || index != scope || !ttl || !(flags & kDNSServiceFlagsAdd) || strcmp(name, target)) {
        failure = e ? e : __LINE__;
        return;
    }
    char text[INET6_ADDRSTRLEN];
    const void *ip = addr->sa_family == AF_INET ? (const void *)&((const struct sockaddr_in *)addr)->sin_addr :
                                                 (const void *)&((const struct sockaddr_in6 *)addr)->sin6_addr;
    if (!inet_ntop(addr->sa_family, ip, text, sizeof text) || !strcmp(text, "0.0.0.0") || !strcmp(text, "::"))
        failure = __LINE__;
    else { printf("address %s on %u ttl %u\n", text, index, ttl); ++addresses; }
}
static void record(DNSServiceRef ref, DNSServiceFlags flags, uint32_t index, DNSServiceErrorType e, const char *name,
                   uint16_t type, uint16_t cls, uint16_t n, const void *data, uint32_t ttl, void *ctx) {
    if (e || type != 16 || cls != 1 || index != scope || strcmp(name, fullname)) { failure = e ? e : __LINE__; return; }
    if (flags & kDNSServiceFlagsAdd) {
        if (ttl && n == sizeof txt && !memcmp(data, txt, n)) txt_added++;
        else if (ttl == 123 && n == sizeof updated && !memcmp(data, updated, n)) changed++;
        else failure = __LINE__;
    } else if (!ttl && n == sizeof txt && !memcmp(data, txt, n)) {
        txt_removed++;
        batch = !!(flags & kDNSServiceFlagsMoreComing);
    } else failure = __LINE__;
}
static int wait_for(DNSServiceRef ref, int *condition) {
    struct pollfd p = {DNSServiceRefSockFD(ref), POLLIN, 0};
    const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 6000000000ULL;
    while (!*condition && !failure && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < end) {
        const int n = poll(&p, 1, 500);
        if (n < 0 || (n && DNSServiceProcessResult(ref))) return 0;
    }
    return !failure && *condition;
}

@interface Discovery : NSObject <NSNetServiceBrowserDelegate, NSNetServiceDelegate>
@property BOOL published;
@property int starts, stops, results;
@property NSInteger searchError;
@property BOOL found;
@end
@implementation Discovery
- (void)netServiceDidPublish:(NSNetService *)service {
    printf("NSNetService published %s\n", service.name.UTF8String);
    self.published = [service.name isEqualToString:@"Foundation peer"];
}
- (void)netService:(NSNetService *)service didNotPublish:(NSDictionary *)error {
    printf("NSNetService error %s\n", error.description.UTF8String);
    failure = __LINE__;
}
- (void)netServiceBrowserWillSearch:(NSNetServiceBrowser *)browser { self.starts++; }
- (void)netServiceBrowserDidStopSearch:(NSNetServiceBrowser *)browser { self.stops++; }
- (void)netServiceBrowser:(NSNetServiceBrowser *)browser didFindService:(NSNetService *)service moreComing:(BOOL)more {
    self.results++;
    if ([service.name isEqualToString:[NSString stringWithUTF8String:instance]]) self.found = YES;
}
- (void)netServiceBrowser:(NSNetServiceBrowser *)browser didNotSearch:(NSDictionary *)error {
    printf("NSNetServiceBrowser error %s\n", error.description.UTF8String);
    self.searchError = [error[NSNetServicesErrorCode] integerValue];
}
@end
static void pump(void) {
    [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
}

// Keep both references alive until process exit, without an explicit stop.
static NSNetService *publication;
static NSNetServiceBrowser *listener;
static Discovery *observer;
static int foundation_peer(void) {
    strcpy(instance, "DNS peer");
    observer = [Discovery new];
    listener = [NSNetServiceBrowser new];
    listener.delegate = observer;
    [listener searchForServicesOfType:@"_ipa-test._tcp." inDomain:@"local."];
    publication = [[NSNetService alloc] initWithDomain:@"local." type:@"_ipa-test._tcp."
                                                 name:@"Foundation peer" port:4711];
    publication.delegate = observer;
    [publication publish];
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:6];
    while (!failure && (!observer.published || !observer.found) && end.timeIntervalSinceNow > 0) pump();
    CHECK(observer.published && observer.found && !failure);
    puts("NSNetServiceBrowser found DNS peer");
    return 0;
}

static bool foundation_result(nw_browse_result_t result) {
    if (!result) return false;
    const char *name = nw_endpoint_get_bonjour_service_name(nw_browse_result_copy_endpoint(result));
    return name && !strcmp(name, "Foundation peer");
}

static int network_peer(void) {
    __block BOOL found = NO, gone = NO;
    nw_browser_t nw = nw_browser_create(nw_browse_descriptor_create_bonjour_service(kind, "local."), NULL);
    nw_browser_set_queue(nw, dispatch_get_main_queue());
    nw_browser_set_state_changed_handler(nw, ^(nw_browser_state_t state, nw_error_t error) {
        printf("NWBrowser state %d error %d\n", state, error ? nw_error_get_error_code(error) : 0);
    });
    nw_browser_set_browse_results_changed_handler(nw, ^(nw_browse_result_t before, nw_browse_result_t after, bool complete) {
        if (foundation_result(after)) found = YES;
        if (foundation_result(before) && !after) gone = YES;
    });
    nw_browser_start(nw);
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:6];
    while (!found && end.timeIntervalSinceNow > 0) pump();
    CHECK(found);
    puts("NWBrowser found Foundation peer");
    // The other process will exit only after it sees this announcement.
    strcpy(instance, "DNS peer");
    DNSServiceRef ref = NULL;
    CHECK(!DNSServiceRegister(&ref, 0, 0, instance, kind, "local.", NULL,
                              htons(4712), 0, NULL, registration, NULL) && wait_for(ref, &registered));
    end = [NSDate dateWithTimeIntervalSinceNow:6];
    while (!gone && end.timeIntervalSinceNow > 0) pump();
    CHECK(gone);
    puts("NWBrowser removed Foundation peer");
    DNSServiceRefDeallocate(ref);
    nw_browser_cancel(nw);
    return 0;
}

// Compare Foundation's delegate callbacks on the stock and updated runners.
static int foundation_policy(void) {
    Discovery *delegate = [Discovery new];
    NSNetServiceBrowser *browser = [NSNetServiceBrowser new];
    browser.delegate = delegate;
    [browser searchForServicesOfType:@"_ipa-test._tcp." inDomain:@"local."];
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:6];
    while (end.timeIntervalSinceNow > 0) pump();
    printf("Foundation denied starts=%d stops=%d results=%d error=%ld\n", delegate.starts,
           delegate.stops, delegate.results, (long)delegate.searchError);
    [browser stop];
    CHECK(delegate.starts == 1 && !delegate.stops && !delegate.results && !delegate.searchError);
    return 0;
}

static int frameworks(BOOL denied) {
    Discovery *delegate = [Discovery new];
    NSNetServiceBrowser *browser = [NSNetServiceBrowser new];
    browser.delegate = delegate;
    [browser searchForServicesOfType:@"_ipa-test._tcp." inDomain:@"local."];
    __block BOOL found = NO, policy = NO;
    __block int results = 0;
    nw_browser_t nw = nw_browser_create(nw_browse_descriptor_create_bonjour_service(kind, "local."), NULL);
    nw_browser_set_queue(nw, dispatch_get_main_queue());
    nw_browser_set_state_changed_handler(nw, ^(nw_browser_state_t state, nw_error_t error) {
        if (state == nw_browser_state_waiting && error && nw_error_get_error_domain(error) == nw_error_domain_dns &&
            nw_error_get_error_code(error) == kDNSServiceErr_PolicyDenied) policy = YES;
        printf("NWBrowser state %d error %d\n", state, error ? nw_error_get_error_code(error) : 0);
    });
    nw_browser_set_browse_results_changed_handler(nw, ^(nw_browse_result_t before, nw_browse_result_t after, bool complete) {
        if (after) ++results;
        if (after && !strcmp(instance, nw_endpoint_get_bonjour_service_name(nw_browse_result_copy_endpoint(after)))) found = YES;
    });
    nw_browser_start(nw);
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:6];
    while (!failure && end.timeIntervalSinceNow > 0) {
        if (!denied && ((found && delegate.found) || delegate.searchError)) break;
        pump();
    }
    // 21D61 Foundation on the unmodified runner keeps the search open
    // without a delegate error. Network delivers the DNS error directly.
    if (denied) {
        printf("Foundation denied starts=%d stops=%d results=%d error=%ld\n", delegate.starts,
               delegate.stops, delegate.results, (long)delegate.searchError);
        CHECK(delegate.starts == 1 && !delegate.stops && !delegate.results && !delegate.searchError);
    }
    [browser stop];
    nw_browser_cancel(nw);
    printf("NWBrowser=%d NSNetServiceBrowser=%d\n", found, delegate.found);
    if (denied) {
        printf("NWBrowser PolicyDenied=%d NSNetServiceBrowser error=%ld\n", policy, (long)delegate.searchError);
        CHECK(policy && !results && !delegate.results);
    } else CHECK(found && delegate.found && !delegate.searchError);
    return 0;
}

// The loopback fixture supplies a compressed announcement and a goodbye.
static int wire(void) {
    strcpy(instance, "Test.box wire");
    DNSServiceRef b = NULL, r = NULL, a = NULL;
    CHECK(!DNSServiceBrowse(&b, 0, 0, kind, NULL, browse, &added) && wait_for(b, &added));
    CHECK(!DNSServiceResolve(&r, 0, scope, instance, kind, "local.", resolve, NULL) && wait_for(r, &resolved));
    CHECK(!strcmp(target, "fixture.local."));
    CHECK(!DNSServiceGetAddrInfo(&a, 0, scope, kDNSServiceProtocol_IPv4, target, address, NULL) && wait_for(a, &addresses));
    CHECK(wait_for(b, &removed) && added == 1);
    DNSServiceRefDeallocate(a);
    DNSServiceRefDeallocate(r);
    DNSServiceRefDeallocate(b);
    puts("compressed multicast reply and goodbye verified");
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "wire")) return wire();
    if (argc > 1 && !strcmp(argv[1], "foundation-policy")) {
        @autoreleasepool { return foundation_policy(); }
    }
    if (argc > 1 && !strcmp(argv[1], "policy")) {
        @autoreleasepool { return frameworks(YES); }
    }
    if (argc > 1 && !strcmp(argv[1], "foundation")) {
        @autoreleasepool { return foundation_peer(); }
    }
    if (argc > 1 && !strcmp(argv[1], "network")) {
        @autoreleasepool { return network_peer(); }
    }
    // The no-argument case must not open even the loopback test transport.
    const uint32_t index = argc > 1 ? 0 : kDNSServiceInterfaceIndexLocalOnly;
    snprintf(instance, sizeof instance, "Test.box %llu", clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    DNSServiceRef parent = NULL, registration_ref = NULL;
    CHECK(!DNSServiceCreateConnection(&parent));
    registration_ref = parent;
    CHECK(!DNSServiceRegister(&registration_ref, kDNSServiceFlagsShareConnection, index, instance, kind, NULL, NULL,
                              htons(4711), sizeof txt, txt, registration, NULL));
    CHECK(wait_for(parent, &registered));
    if (argc > 1 && !strcmp(argv[1], "abrupt")) {
        DNSServiceRef b = NULL;
        CHECK(!DNSServiceBrowse(&b, 0, 0, kind, "local.", browse, &added) && wait_for(b, &added));
        sleep(6); // The test must terminate this process before normal shutdown.
        return 1;
    }
    if (argc > 1 && !strcmp(argv[1], "frameworks")) {
        @autoreleasepool { CHECK(!frameworks(NO)); }
    } else {
        DNSServiceRef b = NULL, r = NULL, q = NULL, a = NULL;
        CHECK(!DNSServiceBrowse(&b, 0, index, kind, "local.", browse, &added) && wait_for(b, &added));
        CHECK(!index || scope == index);
        CHECK(!DNSServiceResolve(&r, 0, scope, instance, kind, "local.", resolve, NULL) && wait_for(r, &resolved));
        DNSServiceRefDeallocate(r);
        CHECK(!DNSServiceGetAddrInfo(&a, 0, scope, 0, target, address, NULL) && wait_for(a, &addresses));
        DNSServiceRefDeallocate(a);
        CHECK(!DNSServiceQueryRecord(&q, 0, scope, fullname, 16, 1, record, NULL) && wait_for(q, &txt_added));
        CHECK(!DNSServiceUpdateRecord(registration_ref, NULL, 0, sizeof updated, updated, 123));
        CHECK(wait_for(q, &changed) && txt_added == 1 && txt_removed == 1 && batch);
        DNSServiceRefDeallocate(q);
        int conflict = 0;
        DNSServiceRef other = NULL;
        CHECK(!DNSServiceRegister(&other, kDNSServiceFlagsNoAutoRename, scope, instance, kind, "local.", NULL,
                                  htons(4712), 0, NULL, registration, &conflict) && wait_for(other, &conflict));
        DNSServiceRefDeallocate(other);
        int automatic = 0;
        CHECK(!DNSServiceRegister(&other, 0, scope, instance, kind, "local.", NULL,
                                  htons(4712), 0, NULL, renamed, &automatic) && wait_for(other, &automatic));
        DNSServiceRefDeallocate(other);
        DNSServiceRefDeallocate(registration_ref);
        registration_ref = NULL;
        CHECK(wait_for(b, &removed));
        DNSServiceRefDeallocate(b);
        // A private registration is visible on Any but never published
        // on a LAN interface. Closing a standalone ref withdraws it too.
        registered = added = removed = 0;
        strcpy(instance, "Test.box private");
        CHECK(!DNSServiceBrowse(&b, 0, index, "_ipa-test._tcp,_private", NULL, browse, &added));
        CHECK(!DNSServiceRegister(&other, 0, kDNSServiceInterfaceIndexLocalOnly, instance, "_ipa-test._tcp,_private",
                                  "local.", NULL, htons(4711), 0, NULL, registration, NULL));
        CHECK(wait_for(other, &registered) && wait_for(b, &added) && scope == kDNSServiceInterfaceIndexLocalOnly);
        DNSServiceRefDeallocate(other);
        CHECK(wait_for(b, &removed));
        DNSServiceRefDeallocate(b);
        CHECK(DNSServiceBrowse(&b, 0, index, "_undeclared._tcp", NULL, browse, NULL) == kDNSServiceErr_NoAuth);
    }
    if (registration_ref) DNSServiceRefDeallocate(registration_ref);
    DNSServiceRefDeallocate(parent);
    puts("multicast DNS verified");
    return 0;
}
