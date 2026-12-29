// 21D61 AppleMobileFileIntegrity registers security.mac.amfi and its leaves:
// Developer Mode (off), resolved (1), the trust cache interface (3) and the
// launch constraint constants: read-only ints; launch_env_logging is root's. Names resolve to a four-component MIB under security.mac.
#include <errno.h>
#include <stdio.h>
#include <sys/sysctl.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s errno=%d\n", __LINE__, #c, errno); return 1; } } while (0)

static int read_int(const char *name, int *value) {
    size_t size = sizeof *value;
    return sysctlbyname(name, value, &size, NULL, 0) == 0 && size == sizeof *value;
}

int main(void) {
    int value = -1;
    CHECK(read_int("security.mac.amfi.developer_mode_status", &value) && value == 0);
    CHECK(read_int("security.mac.amfi.developer_mode_resolved", &value) && value == 1);
    CHECK(read_int("security.mac.amfi.trust_cache_interface", &value) && value == 3);
    CHECK(read_int("security.mac.amfi.launch_constraints_enforced", &value) && value == 1);
    CHECK(read_int("security.mac.amfi.launch_constraints_3rd_party_allowed", &value) && value == 0);
    CHECK(read_int("security.mac.amfi.launch_constraints_cc_types_enforced", &value) && value == 3);
    CHECK(read_int("security.mac.amfi.launch_env_logging", &value) && value == 0);
    int mib[8];
    size_t count = 8;
    CHECK(sysctlnametomib("security.mac.amfi.developer_mode_status", mib, &count) == 0 && count == 4);
    CHECK(mib[0] == 100 && mib[1] == 100);
    int on = 1;
    errno = 0;
    CHECK(sysctlbyname("security.mac.amfi.developer_mode_status", NULL, NULL, &on, sizeof on) == -1 && errno == EPERM);
    errno = 0; // RW, but only for the superuser
    CHECK(sysctlbyname("security.mac.amfi.launch_env_logging", NULL, NULL, &on, sizeof on) == -1 && errno == EPERM);
    CHECK(read_int("security.mac.amfi.launch_env_logging", &value) && value == 0);
    puts("AMFI sysctls verified");
    return 0;
}
