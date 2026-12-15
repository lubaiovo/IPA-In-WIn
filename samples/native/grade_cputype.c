// kern.grade_cputype：xnu-10002.81.5 bsd/kern/kern_sysctl.c sysctl_grade_cputype
// 与 bsd/dev/arm/kern_machdep.c grade_binary（arm64e 宿主，iOS）。
// 先 SYSCTL_IN 读 {cpu_type_t, cpu_subtype_t}，再 SYSCTL_OUT 一个 int 等级。
#include <errno.h>
#include <mach/machine.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

static int grade(cpu_type_t type, cpu_subtype_t subtype) {
    int tuple[2] = {type, subtype}, out = -1;
    size_t len = sizeof out;
    if (sysctlbyname("kern.grade_cputype", &out, &len, tuple, sizeof tuple) || len != sizeof out) return -100 - errno;
    return out;
}

int main(void) {
    const cpu_subtype_t abi = (cpu_subtype_t)0x80000000; // CPU_SUBTYPE_PTRAUTH_ABI
    const struct { cpu_type_t type; cpu_subtype_t subtype; int expected; } cases[] = {
        {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64E | abi, 12},                 // 当前 ptrauth ABI 版本 0
        {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64E | abi | (1 << 24), 11},     // 未来版本
        {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64E | abi | (15 << 24), 11},
        {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64E, 0},                        // iOS 13 未版本化切片
        {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_V8, 10},
        {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, 9},
        {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL | abi, 9},               // 特性位只影响 arm64e
        {CPU_TYPE_ARM64, 3, 0},
        {CPU_TYPE_ARM64_32, 1, 0},
        {CPU_TYPE_ARM, CPU_SUBTYPE_ARM_V7, 0},                          // __arm64__ 内核不建 32 位表
        {CPU_TYPE_ARM, CPU_SUBTYPE_ARM_V8, 0},
        {CPU_TYPE_X86_64, CPU_SUBTYPE_X86_64_ALL, 0},
        {0, 0, 0},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        const int got = grade(cases[i].type, cases[i].subtype);
        if (got != cases[i].expected) {
            printf("case %u type %#x subtype %#x: %d, expected %d\n", i, cases[i].type, cases[i].subtype, got,
                   cases[i].expected);
            return 1;
        }
    }
    // 没有 new：type_tuple 保持零，等级 0。
    int out = -1;
    size_t len = sizeof out;
    if (sysctlbyname("kern.grade_cputype", &out, &len, NULL, 0) || out != 0 || len != 4) return 2;
    // new 不足 8 字节：sysctl_new_user 返回 EINVAL，不输出。
    int tuple[2] = {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_V8};
    out = -1;
    len = sizeof out;
    if (sysctlbyname("kern.grade_cputype", &out, &len, tuple, 4) != -1 || errno != EINVAL || out != -1) return 3;
    // 只问长度。
    len = 0;
    if (sysctlbyname("kern.grade_cputype", NULL, &len, tuple, sizeof tuple) || len != 4) return 4;
    // 坏的 new 指针：EFAULT。
    out = -1;
    len = sizeof out;
    if (sysctlbyname("kern.grade_cputype", &out, &len, (void *)8, sizeof tuple) != -1 || errno != EFAULT) return 5;
    // 名称、kind 与格式。
    int mib[CTL_MAXNAME];
    size_t miblen = CTL_MAXNAME;
    if (sysctlnametomib("kern.grade_cputype", mib, &miblen) || miblen != 2 || mib[0] != CTL_KERN || mib[1] < 100) return 6;
    int fmtq[4] = {0, 4, mib[0], mib[1]};
    unsigned char fmt[16] = {0};
    size_t fmtlen = sizeof fmt;
    uint32_t kind;
    if (sysctl(fmtq, 4, fmt, &fmtlen, NULL, 0) || fmtlen != 6) return 7;
    memcpy(&kind, fmt, 4);
    if (kind != 0xd4e00005u || strcmp((char *)fmt + 4, "S")) return 8;
    printf("grade_cputype kind=%#x fmt=%s: arm64e 12/11/0, arm64 10/9, others 0; EINVAL/EFAULT verified\n", kind,
           (char *)fmt + 4);
    return 0;
}
