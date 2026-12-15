// xnu-10002.81.5 vfs_attrlist.c attr_pack_dir: immediate children, not descendants.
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
    if (unlinkat(dir, "child", AT_REMOVEDIR) || close(dir) || rmdir(path)) return 6;
    puts("bulk directory children: two then zero");
    return 0;
}
