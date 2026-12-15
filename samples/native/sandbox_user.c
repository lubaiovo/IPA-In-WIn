// 21D61 Sandbox 0xfffffff02a15e330, 0xfffffff02a15eaf8, 0xfffffff02a1723ec.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

struct item { uint16_t kind, tag; uint32_t value; };
struct state {
    struct item uid, foreground, home; char path[8];
    struct item temp; char tmp[8];
    struct item key; char name[8];
    struct item value; char container[8];
    struct item end;
};

int main(int argc, char **argv) {
    struct state expected = {{1,0,501}, {1,1,1}, {2,2,6}, "/home", {2,16,5}, "/tmp",
                             {2,4,4}, "app", {2,5,6}, "/data", {0}}, result = {0};
    struct { struct state initial; struct item end; } update = {expected, {0}};
    // Insert tag 17 after home and temp. The readback omits the creation command.
    size_t offset = __builtin_offsetof(struct state, key);
    memcpy((char *)&update + offset + 8, (char *)&expected + offset, sizeof expected - offset);
    update.initial.key = (struct item){1,17,0};
    uint64_t send[] = {(uintptr_t)&update, sizeof update}, used = 0;
    uint64_t readback[] = {2, 501, (uintptr_t)&result, sizeof result, (uintptr_t)&used};
    if (argc == 1) {
        if (syscall(381, "Sandbox", 15, send) != -1 || errno != EPERM) return 1;
        puts("user state: update denied");
        return 0;
    }
    if (syscall(381, "Sandbox", 16, readback) != -1 || errno != ESRCH || used) return 2;
    if (syscall(381, "Sandbox", 15, send)) return 3;
    if (syscall(381, "Sandbox", 15, send) != -1 || errno != EINVAL) return 4;
    --readback[3];
    if (syscall(381, "Sandbox", 16, readback) != -1 || errno != ENAMETOOLONG || used != sizeof result || result.uid.kind) return 5;
    ++readback[3];
    if (syscall(381, "Sandbox", 16, readback) || memcmp(&expected, &result, sizeof result)) return 6;
    struct item remove[] = {{1,0,501}, {1,3,0}, {0}};
    send[0] = (uintptr_t)remove;
    send[1] = sizeof remove;
    if (syscall(381, "Sandbox", 15, send) || syscall(381, "Sandbox", 16, readback) != -1 || errno != ESRCH) return 7;
    readback[1] = 0;
    const char root[] = "/private/var/root";
    if (syscall(381, "Sandbox", 16, readback) || result.uid.value || result.home.value != sizeof root ||
        memcmp((char *)&result + __builtin_offsetof(struct state, path), root, sizeof root)) return 8;
    puts("user state: create, short copyout, readback, invalidate, root");
    return 0;
}
