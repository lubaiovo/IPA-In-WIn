// xnu-10002.81.5 kern_newsysctl.c sysctl.next / sysctl.name / sysctl.oidfmt:
// walk every registered OID the way sysctl(8) -a does, then read each leaf.
// A leaf may fail with an errno; any OID the kernel cannot serve stops the run.
#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/sysctl.h>

static int oid_name(const int *oid, size_t len, char *out, size_t size) {
    int query[CTL_MAXNAME + 2] = {0, 1};
    memcpy(query + 2, oid, len * sizeof(int));
    size_t got = size;
    return sysctl(query, (u_int)(len + 2), out, &got, NULL, 0);
}

int main(void) {
    int oid[CTL_MAXNAME] = {1};
    size_t len = 1;
    int leaves = 0, readable = 0, failed = 0, last_errno = 0, kern_first = 0;
    char kern_name[64] = "", last_name[128] = "";
    for (;;) {
        int query[CTL_MAXNAME + 2] = {0, 2};
        memcpy(query + 2, oid, len * sizeof(int));
        int next[CTL_MAXNAME];
        size_t size = sizeof next;
        if (sysctl(query, (u_int)(len + 2), next, &size, NULL, 0) != 0) {
            if (errno != ENOENT) { printf("next failed errno=%d\n", errno); return 1; }
            break;
        }
        len = size / sizeof(int);
        memcpy(oid, next, size);
        ++leaves;
        char name[128];
        if (oid_name(oid, len, name, sizeof name) != 0) { printf("name failed errno=%d\n", errno); return 1; }
        if (leaves == 1) { strncpy(kern_name, name, sizeof kern_name - 1); kern_first = oid[0] == 1; }
        strncpy(last_name, name, sizeof last_name - 1);
        int fmtq[CTL_MAXNAME + 2] = {0, 4};
        memcpy(fmtq + 2, oid, len * sizeof(int));
        unsigned char fmt[64];
        size_t fmtlen = sizeof fmt;
        int fmt_error = sysctl(fmtq, (u_int)(len + 2), fmt, &fmtlen, NULL, 0) ? errno : 0;
        unsigned char value[8192];
        size_t valuelen = sizeof value;
        if (sysctl(oid, (u_int)len, value, &valuelen, NULL, 0) == 0) ++readable;
        else { ++failed; last_errno = errno; }
        if (fmt_error && fmt_error != ENOENT) { printf("oidfmt %s errno=%d\n", name, fmt_error); return 1; }
    }
    // Round trips through the registered tree.
    int mib[CTL_MAXNAME];
    size_t miblen = CTL_MAXNAME;
    if (sysctlnametomib("hw.optional.arm.FEAT_LSE", mib, &miblen) != 0) { printf("nametomib errno=%d\n", errno); return 1; }
    char back[128];
    if (oid_name(mib, miblen, back, sizeof back) != 0 || strcmp(back, "hw.optional.arm.FEAT_LSE")) {
        printf("name round trip gave %s\n", back);
        return 1;
    }
    int fmtq[4] = {0, 4, 1, 1};
    unsigned char fmt[16];
    size_t fmtlen = sizeof fmt;
    uint32_t kind = 0;
    if (sysctl(fmtq, 4, fmt, &fmtlen, NULL, 0) != 0) { printf("oidfmt kern.ostype errno=%d\n", errno); return 1; }
    memcpy(&kind, fmt, 4);
    // A short buffer keeps the components that fit before the first that does not.
    int nameq[4] = {0, 1, 6, 3};
    char partial[4] = {0};
    size_t partial_len = 3;
    int partial_rc = sysctl(nameq, 4, partial, &partial_len, NULL, 0);
    int partial_errno = errno;
    int kern_node[2] = {1, 14};
    size_t dummy = 4;
    int node_rc = sysctl(kern_node, 2, mib, &dummy, NULL, 0);
    int node_errno = errno;
    printf("sysctl walk: first=%s kern=%d leaves>100=%d readable>80=%d failed=%d last=%s "
           "kind=%#x fmt=%s short=%d/%d/%zu node=%d/%d\n",
           kern_name, kern_first, leaves > 100, readable > 80, failed > 0, last_name, kind, fmt + 4,
           partial_rc, partial_errno, partial_len, node_rc, node_errno);
    (void)last_errno;
    return 0;
}
