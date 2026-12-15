// AppleMobileFileIntegrity 21D61 amfi_interface_query_bootarg_state
// (0x1f22aeaac); kernel dispatch 0xfffffff02904b100, slot 6.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

int main(void) {
    uint64_t state = UINT64_MAX;
    if (syscall(381, "AMFI", 96, &state) != -1 || errno != ENOSYS || state != UINT64_MAX) return 1;
    if (syscall(381, "AMFI", 96, (void *)1) != -1 || errno != ENOSYS) return 2;
    puts("AMFI bootarg query: ENOSYS without touching payload");
    return 0;
}
