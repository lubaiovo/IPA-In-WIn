// xnu-10002.81.5 bsd/kern/sys_persona.c (BSD 494) for a mobile task without
// com.apple.private.persona-mgmt, and the host_priv boundary of
// kern/host.c host_set_multiuser_config_flags / host_get_special_port: a task
// that is not the superuser holds the host port, not host_priv
// (bsd/kern/kern_prot.c set_security_token).
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <sys/stat.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct kpersona_info { // sys/persona.h, packed
    uint32_t version, id;
    int32_t type;
    uint32_t gid, ngroups, groups[16], gmuid;
    char name[256];
    uint32_t uid;
} __attribute__((packed));

extern int __persona(uint32_t operation, uint32_t flags, struct kpersona_info *info, uint32_t *id, size_t *idlen,
                     char *path);

static int call(uint32_t op, struct kpersona_info *info, uint32_t *id, size_t *idlen, char *path) {
    errno = 0;
    return __persona(op, 0, info, id, idlen, path) == 0 ? 0 : errno;
}

int main(void) {
    _Static_assert(sizeof(struct kpersona_info) == 348, "kpersona_info");
    struct kpersona_info info;
    memset(&info, 0, sizeof info);
    info.version = 2;
    info.type = 2;
    strcpy(info.name, "sample-persona");
    uint32_t id = 0xffffffffu, ids[4];
    size_t idlen = 4;
    char path[64];
    const int alloc = call(1, &info, &id, NULL, NULL);
    const int palloc = call(2, &info, &id, NULL, "/tmp");
    const int dealloc = call(3, NULL, &id, NULL, NULL);
    const int get = call(4, &info, &id, NULL, NULL);
    id = 501;
    const int foreign = call(5, &info, &id, NULL, NULL);
    id = 0;
    const int own = call(5, &info, &id, NULL, NULL);
    const int nopath = call(8, NULL, &id, NULL, NULL);
    id = 501;
    const int foreign_path = call(8, NULL, &id, NULL, path);
    id = (uint32_t)getpid();
    const int self = call(6, &info, &id, NULL, NULL);
    id = 1;
    const int other = call(6, &info, &id, NULL, NULL);
    info.id = 0xffffffffu;
    info.type = 0;
    const int found = call(7, &info, ids, &idlen, NULL);
    const size_t found_len = idlen;
    info.name[0] = 0;
    idlen = 4;
    const int nothing = call(7, &info, ids, &idlen, NULL);
    info.type = 9;
    const int badtype = call(9, &info, ids, &idlen, NULL);
    info.version = 3;
    const int badversion = call(7, &info, ids, &idlen, NULL);
    const int unknown = call(10, &info, &id, NULL, NULL);
    printf("persona alloc=%d palloc=%d dealloc=%d get=%d foreign=%d own=%d nopath=%d foreign_path=%d "
           "self=%d other=%d find=%d/%zu nothing=%d badtype=%d badversion=%d unknown=%d\n",
           alloc, palloc, dealloc, get, foreign, own, nopath, foreign_path, self, other, found, found_len, nothing,
           badtype, badversion, unknown);

    const mach_port_t host = mach_host_self();
    mach_port_t special = MACH_PORT_NULL;
    uint32_t flags = 0xdeadbeef, mode = 0xdeadbeef;
    const kern_return_t set = host_set_multiuser_config_flags(host, 0x80000001u);
    const kern_return_t port = host_get_special_port(host, HOST_LOCAL_NODE, HOST_PRIV_PORT, &special);
    const kern_return_t flags_kr = host_get_multiuser_config_flags(host, &flags);
    const kern_return_t mode_kr = host_check_multiuser_mode(host, &mode);
    printf("host set=%d special=%d/%u flags=%d/%#x mode=%d/%u\n", set, port, special, flags_kr, flags, mode_kr, mode);

    // vfs_lookup.c: a missing directory on the way is ENOENT, a file on the
    // way ENOTDIR, before a read-only mount refuses to create (EROFS).
    errno = 0; const int data_missing = open("/private/var/no-such-dir/f", O_WRONLY | O_CREAT, 0600) < 0 ? errno : 0;
    errno = 0; const int root_missing = open("/System/no-such-dir/f", O_WRONLY | O_CREAT, 0600) < 0 ? errno : 0;
    errno = 0; const int root_create = open("/System/no-such-file", O_WRONLY | O_CREAT, 0600) < 0 ? errno : 0;
    errno = 0; const int file_parent = open("/System/Library/CoreServices/SystemVersion.plist/f", O_WRONLY | O_CREAT, 0600) < 0 ? errno : 0;
    // First-boot data-volume directories from the AppleKeyStore table.
    struct stat keybags, logs;
    const int kb = stat("/private/var/keybags", &keybags), lg = stat("/private/var/logs", &logs);
    printf("open data_missing=%d root_missing=%d root_create=%d file_parent=%d keybags=%d/%o/%u logs=%d/%o/%u\n",
           data_missing, root_missing, root_create, file_parent, kb, kb ? 0 : keybags.st_mode, kb ? 9 : keybags.st_uid,
           lg, lg ? 0 : logs.st_mode, lg ? 9 : logs.st_uid);
    return 0;
}
