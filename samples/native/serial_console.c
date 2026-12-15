// xnu-10002.81.5 kern_mib.c sysctl_serialdebugmode: no serial boot argument.
#include <errno.h>
#include <stdio.h>
#include <sys/sysctl.h>
int main(void) {
    char boot[2]={1,1}; size_t len=sizeof boot;
    if (sysctlbyname("kern.bootargs",boot,&len,NULL,0) || len!=1 || boot[0]) return 1;
    const char *key="hw.serialdebugmode";
    int mib[2], value[2]={-1,-1}; size_t count=2;
    len=0;
    if (sysctlbyname(key,NULL,&len,NULL,0) || len!=sizeof(int)) return 2;
    if (sysctlnametomib(key,mib,&count) || count!=2 || mib[0]!=CTL_HW) return 3;
    len=sizeof value;
    if (sysctl(mib,2,value,&len,NULL,0) || len!=4 || value[0] || value[1]!=-1) return 4;
    if (sysctlbyname(key,NULL,NULL,value,4)!=-1 || errno!=EPERM) return 5;
    puts("serialdebugmode: no boot args, read-only int 0");
    return 0;
}
