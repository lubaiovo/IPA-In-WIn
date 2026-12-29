// AppleKeyStoreUserClient::externalMethod, 21D61 com.apple.driver.AppleSEPKeyStore 0xfffffff029284b40.
//
// The keys of a device are held by its Secure Enclave, which does not exist here: files are not encrypted by class, and
// keychain.cpp stands for the keychain. What remains is the state of the device keybag, which system libraries ask for
// before they touch protected data (MobileKeyBag MKBDeviceUnlockedSinceBoot 0x1b762f01c, MKBGetDeviceLockState
// 0x1b762e810). This device has no passcode, so it is unlocked from the start.
#include "key_store.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace {
constexpr uint32_t kError = 0xe00002bc, kBadArgument = 0xe00002c2, kNotOpen = 0xe00002cd, kNoSpace = 0xe00002db;
// keybag_state_t: locked 1, no passcode 2, unlocked since boot 4.
constexpr uint8_t kState = 2 | 4;
// "sls": what MKBGetDeviceLockState returns; 3 is kMobileKeyBagDisabled, a device without a passcode.
constexpr uint8_t kLockState = 3;

// encode_extended_state (AppleKeyStore 0x2052106c8): a DER SET of SEQUENCE { UTF8String key, INTEGER value }. The reader
// (0x205210864) takes 0 for a key that is not there: no back-off, no failed attempts, no grace period.
std::vector<uint8_t> device_state() {
    std::vector<uint8_t> out{0x31, 0};
    const auto number = [&](std::string_view key, uint8_t value) {
        out.insert(out.end(), {0x30, uint8_t(key.size() + 5), 0x0c, uint8_t(key.size())});
        out.insert(out.end(), key.begin(), key.end());
        out.insert(out.end(), {0x02, 1, value});
    };
    number("ss", kState);
    number("sls", kLockState);
    out[1] = uint8_t(out.size() - 2);
    return out;
}
}

KeyStoreAnswer key_store_call(bool& opened, uint32_t selector, const std::vector<uint64_t>& scalars, uint32_t scalar_outputs,
                              uint32_t byte_outputs) {
    if (selector == 0) { // IOService::open of the provider, 0xfffffff029284d44
        opened = true;
        return {};
    }
    if (!opened) return {kNotOpen, {}, {}}; // 0xfffffff029284d3c
    switch (selector) {
    case 7: // aks_get_lock_state(handle) -> state, 0xfffffff029285428
        if (scalars.size() != 1 || scalar_outputs != 1) return {kBadArgument, {}, {}};
        return {0, {kState}, {}};
    case 17: // aks_get_device_state
    case 35: { // aks_get_extended_device_state, 0xfffffff029286018
        if (scalars.size() > 1 || scalar_outputs) return {kBadArgument, {}, {}};
        auto state = device_state();
        if (byte_outputs < state.size()) return {kNoSpace, {}, {}};
        return {0, {}, std::move(state)};
    }
    }
    // The other methods work on the keys of the Secure Enclave. The libraries get the error that they had from a device
    // without this driver, and the log says which one it was.
    static std::array<std::atomic<bool>, 256> told{};
    if (selector < told.size() && !told[selector].exchange(true))
        std::fprintf(stderr, "[keystore] unsupported: AppleKeyStore method %u\n", selector);
    return {kError, {}, {}};
}
