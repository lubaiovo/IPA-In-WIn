// XNU vfs_attrlist.c vattr_get_alt_data / getattrlist_fixupattrs.
#include <sys/attr.h>
#include <sys/stat.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(void) {
    struct attrlist query = {.bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_FILEID | ATTR_CMN_PARENTID,
        .forkattr = ATTR_CMNEXT_LINKID};
    struct { uint32_t length; attribute_set_t actual; uint64_t file, ids[2]; } out;
    struct stat root;
    if (stat("/", &root)) return 1;
    for (int pack = 0; pack < 2; ++pack) {
        memset(&out, 0xa5, sizeof out);
        unsigned options = FSOPT_ATTR_CMN_EXTENDED | FSOPT_NOFOLLOW | FSOPT_REPORT_FULLSIZE;
        if (getattrlist("/", &query, &out, sizeof out, options | (pack ? FSOPT_PACK_INVAL_ATTRS : 0)) ||
            out.length != sizeof out || out.actual.commonattr != (ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_FILEID) ||
            out.actual.forkattr != ATTR_CMNEXT_LINKID || out.file != root.st_ino || out.ids[pack] != root.st_ino) return 2;
    }
    query.commonattr = ATTR_CMN_PARENTID;
    query.forkattr = 0;
    if (getattrlist("/", &query, &out, sizeof out, 0) != -1 || errno != EINVAL) return 3;
    puts("root: no parent, link ID compact and padded");
    return 0;
}
