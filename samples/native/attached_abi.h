#pragma once
#include <dlfcn.h>
#include <stdint.h>

// Test fixtures for the unchanged overlay / software-present packets only.
// The injected shim publishes its negotiated ABI. Reject a missing shim,
// mismatched pair (zero), or a revision whose layout has not been checked.
static uint64_t attached_abi(void) {
    const uint64_t *version = dlsym(RTLD_DEFAULT, "IPAShimAbiVersion");
    if (!version || (*version < 19 || *version > 31)) return 0;
    return *version;
}
