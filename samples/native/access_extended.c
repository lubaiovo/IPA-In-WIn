// xnu-10002.81.5 sys/unistd.h, vfs_syscalls.c access_extended (BSD 284).
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"accessx line %d: %s errno=%d\n",__LINE__,#x,errno); return 1; } } while (0)
int main(void) {
    char path[] = "/var/tmp/accessx-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0 && !close(fd));
    struct { struct accessx_descriptor d[6]; char file[64], missing[64]; } table = {0};
    strcpy(table.file,path);
    snprintf(table.missing,sizeof table.missing,"%s.missing",path);
    table.d[0].ad_name_offset = sizeof table.d;
    table.d[0].ad_flags = 1<<10; // _WRITE_OK, as used by CoreServicesInternal 0x1816e2350
    table.d[1].ad_flags = X_OK;
    table.d[2].ad_flags = (1<<9)|X_OK; // _READ_OK suppresses the POSIX low bits
    table.d[3].ad_name_offset = sizeof table.d + sizeof table.file;
    table.d[4].ad_flags = W_OK;
    table.d[5].ad_name_offset = sizeof table.d;
    int out[6] = {-1,-1,-1,-1,-1,-1};
    CHECK(!accessx_np(table.d,sizeof table,out,getuid()));
    CHECK(!out[0] && out[1] == EACCES && !out[2] && out[3] == ENOENT && out[4] == ENOENT && !out[5]);
    table.d[1].ad_name_offset = sizeof(struct accessx_descriptor);
    out[0] = -1;
    CHECK(accessx_np(table.d,sizeof table,out,0) == -1 && errno == EINVAL && out[0] == -1);
    table.d[1].ad_name_offset = 0;
    table.d[0].ad_name_offset = 0;
    CHECK(accessx_np(table.d,sizeof table,out,0) == -1 && errno == EINVAL);
    CHECK(accessx_np(NULL,17,out,0) == -1 && errno == EINVAL);
    CHECK(accessx_np(NULL,18,out,0) == -1 && errno == EFAULT);
    CHECK(accessx_np(NULL,16385,out,0) == -1 && errno == ENOMEM);
    struct { struct accessx_descriptor d; char name[2]; } root = {{16,W_OK},{'/','x'}};
    CHECK(!accessx_np(&root.d,18,out,0) && out[0] == EROFS);
    CHECK(accessx_np(&root.d,18,NULL,0) == -1 && errno == EFAULT);
    struct { struct accessx_descriptor d[101]; char name[2]; } huge = {0};
    huge.d[0].ad_name_offset = sizeof huge.d;
    CHECK(accessx_np(huge.d,sizeof huge,out,0) == -1 && errno == ENOMEM);
    CHECK(!unlink(path));
    puts("accessx: chained permissions, mixed lookup errors, offsets, limits and copy faults verified");
    return 0;
}
