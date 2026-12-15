// XNU host.c host_kernel_version and kern_sysctl.c KERN_VERSION use version[].
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
int main(void) {
    kernel_version_t mach, bsd;
    size_t n=sizeof bsd;
    if (sysctlbyname("kern.version",bsd,&n,NULL,0) || n<=1 || n>=sizeof bsd) return 1;
    memset(mach,0x5a,sizeof mach);
    if (host_kernel_version(mach_host_self(),mach) || memcmp(mach,bsd,n) || mach[n]!=0x5a) return 2;
    puts("host_kernel_version matches kern.version including NUL");
    return 0;
}
