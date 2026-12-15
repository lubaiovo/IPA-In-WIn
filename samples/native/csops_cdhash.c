// xnu-10002.81.5 bsd/kern/kern_proc.c: csops_internal CS_OPS_CDHASH.
#include <errno.h>
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
extern int csops(pid_t, unsigned, void *, size_t);
extern int csops_audittoken(pid_t, unsigned, void *, size_t, audit_token_t *);

int main(void) {
    audit_token_t token;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &count)) return 1;
    unsigned char bytes[21] = {0}, other[20];
    if (csops(0, 5, bytes, 19) != -1 || errno != EINVAL ||
        csops(0, 5, bytes, 21) != -1 || errno != EINVAL ||
        csops(0, 5, NULL, 20) != -1 || errno != EFAULT) return 2;
    if (csops(0, 5, bytes, 20) || bytes[20] ||
        csops_audittoken(getpid(), 5, other, 20, &token) || memcmp(bytes, other, 20)) return 3;
    token.val[7] ^= 1;
    if (csops_audittoken(getpid(), 5, other, 19, &token) != -1 || errno != ESRCH) return 4;
    for (unsigned i = 0; i < 20; i++) printf("%02x", bytes[i]);
    puts("");
    return 0;
}
