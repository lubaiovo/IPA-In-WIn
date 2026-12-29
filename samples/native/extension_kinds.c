// Two more sandbox extensions that pickers ask for, 21D61: sandbox_extension_issue_generic (libsystem_sandbox
// 0x1f1e2b6d4, type 3) names no resource, so its token ends with the class (Sandbox 0xfffffff02a175dbc and
// 0xfffffff02a176168). SANDBOX_EXTENSION_NOFOLLOW (0x20) does not follow a link in the last component (0xfffffff02a175ef8).
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char *sandbox_extension_issue_generic(const char *extension_class, uint32_t flags);
extern char *sandbox_extension_issue_file(const char *extension_class, const char *path, uint32_t flags);
extern const uint32_t SANDBOX_EXTENSION_NOFOLLOW;

static int ends(const char *text, const char *end) {
    const size_t a = text ? strlen(text) : 0, b = strlen(end);
    return a >= b && !strcmp(text + a - b, end);
}

int main(void) {
    char *token = sandbox_extension_issue_generic("probe", 0);
    if (!token || strlen(token) < 64 || strcmp(token + 64, ";03;00000000;00000000;00000000;0000000000000005;probe")) return 1;
    free(token);

    char folder[PATH_MAX], real[PATH_MAX], file[PATH_MAX], link[PATH_MAX];
    snprintf(folder, sizeof folder, "%s/kinds.XXXXXX", getenv("TMPDIR") ?: "/tmp");
    if (!mkdtemp(folder) || !realpath(folder, real)) return 2;
    snprintf(file, sizeof file, "%s/file", real);
    snprintf(link, sizeof link, "%s/link", real);
    FILE *out = fopen(file, "w");
    if (!out || fclose(out) || symlink("file", link)) return 3;
    char *followed = sandbox_extension_issue_file("probe", link, 0);
    char *itself = sandbox_extension_issue_file("probe", link, SANDBOX_EXTENSION_NOFOLLOW);
    if (!ends(followed, "/file") || !ends(itself, "/link")) return 4;
    unlink(link);
    unlink(file);
    rmdir(real);
    puts("generic extension without a resource, file extension of a link itself");
    return 0;
}
