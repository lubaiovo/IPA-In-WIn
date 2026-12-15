// 21D61 Sandbox 0xfffffff02a175d74..5e88 and 0xfffffff02a176128 (Mach token).
#include <mach/mach.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

int main(void) {
    audit_token_t token;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &count)) return 1;
    char out[2048], expected[128];
    uint64_t r[] = {(uintptr_t)"probe", 1, (uintptr_t)"service", 0x10000, (uintptr_t)out, token.val[5], token.val[7]};
    snprintf(expected, sizeof expected, ";01;00030000;%08x;%08x;0000000000000005;probe;service", token.val[5], token.val[7]);
    for (; r[3] <= 0x30000; r[3] += 0x20000) {
        memset(out, 0, sizeof out);
        if (syscall(381, "Sandbox", 5, r) || strcmp(out + 64, expected)) return 2;
    }
    r[3] = 0x30000;
    r[6] ^= 1ULL << 32;
    if (syscall(381, "Sandbox", 5, r) != -1 || errno != ESRCH) return 3;
    r[3] = 0x10000;
    r[5] ^= 1ULL << 32;
    if (syscall(381, "Sandbox", 5, r) != -1 || errno != ESRCH) return 4;
    r[3] = 0x20000;
    if (syscall(381, "Sandbox", 5, r) != -1 || errno != EINVAL) return 5;
    puts("targeted extension: PID, version, ESRCH and orphan flag EINVAL");
    return 0;
}
