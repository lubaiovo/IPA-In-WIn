// xnu-10002.81.5 vfs_attrlist.c attr_pack_dir: immediate children, not descendants.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
    char path[] = "/private/var/tmp/nchildren.XXXXXX";
    if (!mkdtemp(path)) return 1;
    int dir = open(path, O_RDONLY | O_DIRECTORY);
    if (dir < 0 || mkdirat(dir, "child", 0700) || mkdirat(dir, "child/sub", 0700) ||
        mkdirat(dir, "child/sub/deep", 0700)) return 2;
    int fd = openat(dir, "child/file", O_CREAT | O_RDWR, 0600);
    if (fd < 0 || close(fd)) return 3;
    struct attrlist q = {.bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_NAME | ATTR_CMN_OBJTYPE | ATTR_CMN_ERROR | ATTR_CMN_RETURNED_ATTRS,
        .dirattr = ATTR_DIR_ENTRYCOUNT | ATTR_DIR_MOUNTSTATUS};
    struct { uint32_t length; attribute_set_t attrs; attrreference_t name; uint32_t type, children, mount; char tail[64]; } out;
    if (getattrlistbulk(dir, &q, &out, sizeof out, 0) != 1 || out.attrs.dirattr != q.dirattr ||
        out.type != 2 || out.children != 2 || out.mount || strcmp((char *)&out.name + out.name.attr_dataoffset, "child")) return 4;
    if (unlinkat(dir, "child/file", 0) || unlinkat(dir, "child/sub/deep", AT_REMOVEDIR) ||
        unlinkat(dir, "child/sub", AT_REMOVEDIR) || lseek(dir, 0, SEEK_SET) ||
        getattrlistbulk(dir, &q, &out, sizeof out, 0) != 1 || out.children) return 5;
    // vfs_syscalls.c unlinkat: other flags are EINVAL (MobileSpotlightIndex passes O_NOFOLLOW_ANY), a dataless directory
    // is removed like any other, and AT_SYMLINK_NOFOLLOW_ANY stops at a link on the way.
    if (unlinkat(dir, "child", O_NOFOLLOW_ANY) != -1 || errno != EINVAL) return 7;
    struct stat link;
    if (symlinkat("child", dir, "link") || mkdirat(dir, "child/sub", 0700) ||
        unlinkat(dir, "link/sub", AT_REMOVEDIR | AT_SYMLINK_NOFOLLOW_ANY) != -1 || errno != ELOOP ||
        unlinkat(dir, "link/sub", 0x100 /* AT_REMOVEDIR_DATALESS */) || fstatat(dir, "link", &link, AT_SYMLINK_NOFOLLOW_ANY) || !S_ISLNK(link.st_mode) ||
        faccessat(dir, "link", F_OK, AT_SYMLINK_NOFOLLOW_ANY) ||
        openat(dir, "link", O_RDONLY | O_NOFOLLOW_ANY) != -1 || errno != ELOOP ||
        unlinkat(dir, "link", AT_SYMLINK_NOFOLLOW_ANY)) return 8;
    if (unlinkat(dir, "child", AT_REMOVEDIR) || close(dir) || rmdir(path)) return 6;
    puts("bulk directory children: two then zero");
    return 0;
}
