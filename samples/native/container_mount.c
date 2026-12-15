// 21D61 ContainerManagerCommon 0x1d24a1b50..1bd0: root creates the
// shared container parent, not part of the read-only Bundle mount.
#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>

int main(void) {
    struct stat var, containers, bundle;
    if (stat("/private/var", &var) || stat("/private/var/containers", &containers) ||
        stat("/private/var/containers/Bundle", &bundle)) return 1;
    if (containers.st_dev != var.st_dev || bundle.st_dev == var.st_dev || containers.st_uid ||
        containers.st_gid || !S_ISDIR(containers.st_mode) || (containers.st_mode & 07777) != 0755) return 2;
    if (mkdir("/private/var/containers/probe", 0700) != -1 || errno != EACCES ||
        mkdir("/private/var/containers/Bundle/probe", 0700) != -1 || errno != EROFS) return 3;
    puts("containers: root on data, bundle read-only");
    return 0;
}
