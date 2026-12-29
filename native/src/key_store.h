// The lock state that the AppleKeyStore driver reports (IOService:/IOResources/AppleKeyStore).
#pragma once
#include <cstdint>
#include <vector>

struct KeyStoreAnswer {
    uint32_t result = 0;
    std::vector<uint64_t> scalars;
    std::vector<uint8_t> bytes;
};
// One external method. opened: whether this client has called selector 0.
KeyStoreAnswer key_store_call(bool& opened, uint32_t selector, const std::vector<uint64_t>& scalars, uint32_t scalar_outputs,
                              uint32_t byte_outputs);
