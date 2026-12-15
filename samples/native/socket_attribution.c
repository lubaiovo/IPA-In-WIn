// XNU 10002.81.5 bsd/sys/socket.h and bsd/kern/uipc_socket.c.
// No remote endpoints. The guest obtains its own UUID from LC_UUID.
#include <errno.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { delegate_pid = 0x1107, delegate_uuid = 0x1108, application_id = 0x1133 };
struct app_id { uint32_t uid; uint8_t uuid[16]; uint32_t persona; };
_Static_assert(sizeof(struct app_id) == 24, "so_application_id_t");
#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "line %d: %s errno=%d\n", __LINE__, #test, errno); return 1; \
} } while (0)
#define REJECT(test, code) do { errno = 0; CHECK((test) == -1 && errno == (code)); } while (0)

static const uint8_t *image_uuid(void) {
    const struct mach_header_64 *h = (const struct mach_header_64 *)_dyld_get_image_header(0);
    const struct load_command *cmd = (const struct load_command *)(h+1);
    for (uint32_t i = 0; i < h->ncmds; ++i) {
        if (cmd->cmd == LC_UUID) return ((const struct uuid_command *)cmd)->uuid;
        cmd = (const struct load_command *)((const uint8_t *)cmd + cmd->cmdsize);
    }
    return NULL;
}

static int verify(int family, int type, const uint8_t *uuid) {
    int s = socket(family,type,0);
    CHECK(s >= 0);
    int alias = dup(s);
    CHECK(alias >= 0);
    struct app_id a = {0}, readback;
    socklen_t len = sizeof a;
    CHECK(getsockopt(s,SOL_SOCKET,application_id,&a,&len) == 0);
    CHECK(len == sizeof a && a.uid == geteuid() && !memcmp(a.uuid,uuid,16) && a.persona == UINT32_MAX);
    for (int opt = delegate_pid; opt <= delegate_uuid; ++opt) {
        len = sizeof a;
        REJECT(getsockopt(s,SOL_SOCKET,opt,&readback,&len),ENOPROTOOPT);
    }
    uint8_t foreign[17] = {0};
    REJECT(setsockopt(s,SOL_SOCKET,delegate_uuid,foreign,16),EINVAL);
    REJECT(setsockopt(s,SOL_SOCKET,delegate_uuid,uuid,15),EINVAL);
    REJECT(setsockopt(s,SOL_SOCKET,delegate_uuid,NULL,16),EFAULT);
    memcpy(foreign,uuid,16);
    foreign[15] ^= 1;
    REJECT(setsockopt(s,SOL_SOCKET,delegate_uuid,foreign,16),EACCES);
    memcpy(foreign,uuid,16);
    CHECK(setsockopt(alias,SOL_SOCKET,delegate_uuid,foreign,sizeof foreign)==0);
    int pid = 0;
    REJECT(setsockopt(s,SOL_SOCKET,delegate_pid,&pid,sizeof pid),EINVAL);
    pid = getpid()+1;
    REJECT(setsockopt(s,SOL_SOCKET,delegate_pid,&pid,sizeof pid),EACCES);
    pid = getpid();
    REJECT(setsockopt(s,SOL_SOCKET,delegate_pid,&pid,sizeof pid-1),EINVAL);
    CHECK(setsockopt(s,SOL_SOCKET,delegate_pid,&pid,sizeof pid)==0);
    a.persona = 71;
    CHECK(setsockopt(alias,SOL_SOCKET,application_id,&a,sizeof a)==0);
    struct app_id other = a;
    other.persona = 75;
    other.uid ^= 1;
    REJECT(setsockopt(s,SOL_SOCKET,application_id,&other,sizeof other),EINVAL);
    other.uid = a.uid;
    other.uuid[15] ^= 1;
    REJECT(setsockopt(s,SOL_SOCKET,application_id,&other,sizeof other),EACCES);
    other = a;
    other.persona = UINT32_MAX;
    REJECT(setsockopt(s,SOL_SOCKET,application_id,&other,sizeof other-1),EINVAL);
    CHECK(setsockopt(s,SOL_SOCKET,application_id,&other,sizeof other)==0);
    CHECK(close(alias)==0);
    for (unsigned n=0; n<=sizeof a; ++n) {
        memset(&readback,0xa5,sizeof readback);
        len = n;
        CHECK(getsockopt(s,SOL_SOCKET,application_id,&readback,&len)==0 && len == n);
        CHECK(!memcmp(&readback,&a,n));
        for (size_t j=n; j<sizeof a; ++j) CHECK(((uint8_t*)&readback)[j]==0xa5);
    }
    len = sizeof a;
    CHECK(getsockopt(s,SOL_SOCKET,application_id,NULL,&len)==0 && len==0);
    uint8_t large[32];
    memset(large,0xa5,sizeof large);
    len = sizeof large;
    CHECK(getsockopt(s,SOL_SOCKET,application_id,large,&len)==0 && len==sizeof a);
    CHECK(!memcmp(large,&a,sizeof a) && large[sizeof a]==0xa5);
    if (type == SOCK_STREAM && family == AF_INET) {
        struct sockaddr_in addr = {.sin_len=sizeof addr,.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
        CHECK(bind(s,(struct sockaddr*)&addr,sizeof addr)==0 && listen(s,1)==0);
        len = sizeof addr;
        CHECK(getsockname(s,(struct sockaddr*)&addr,&len)==0);
        int client = socket(AF_INET,SOCK_STREAM,0);
        CHECK(client >= 0 && connect(client,(struct sockaddr*)&addr,sizeof addr)==0);
        int child = accept(s,NULL,NULL);
        CHECK(child>=0);
        len = sizeof readback;
        CHECK(getsockopt(child,SOL_SOCKET,application_id,&readback,&len)==0 && !memcmp(&a,&readback,sizeof a));
        CHECK(getsockopt(client,SOL_SOCKET,application_id,&readback,&len)==0 && readback.persona==UINT32_MAX);
        CHECK(close(child)==0 && close(client)==0);
    }
    CHECK(close(s)==0);
    return 0;
}
int main(int argc, char **argv) {
    const uint8_t *uuid = image_uuid();
    CHECK(uuid);
    struct app_id a = {0};
    socklen_t len = sizeof a;
    REJECT(setsockopt(-1,SOL_SOCKET,delegate_uuid,NULL,16),EFAULT);
    REJECT(getsockopt(-1,SOL_SOCKET,application_id,&a,&len),EBADF);
    int fds[2];
    CHECK(pipe(fds)==0);
    REJECT(getsockopt(fds[0],SOL_SOCKET,application_id,&a,&len),ENOTSOCK);
    CHECK(close(fds[0])==0 && close(fds[1])==0);
    int local = socket(AF_UNIX,SOCK_STREAM,0);
    CHECK(local >= 0);
    REJECT(getsockopt(local,SOL_SOCKET,application_id,&a,&len),EINVAL);
    REJECT(setsockopt(local,SOL_SOCKET,application_id,&a,sizeof a),EINVAL);
    CHECK(close(local)==0);
    int mp = socket(39,SOCK_STREAM,0); // PF_MULTIPATH, mptcp_usr_socheckopt
    CHECK(mp >= 0);
    REJECT(getsockopt(mp,SOL_SOCKET,application_id,&a,&len),ENOPROTOOPT);
    CHECK(setsockopt(mp,SOL_SOCKET,delegate_uuid,uuid,16)==0);
    CHECK(close(mp)==0);
    if (argc==2 && !strcmp(argv[1],"offline")) {
        CHECK(!verify(AF_INET,SOCK_DGRAM,uuid) && !verify(AF_INET6,SOCK_STREAM,uuid));
        puts("socket attribution offline verified");
    } else {
        CHECK(!verify(AF_INET,SOCK_STREAM,uuid) && !verify(AF_INET6,SOCK_DGRAM,uuid));
        puts("socket attribution loopback and accept verified");
    }
    return 0;
}
