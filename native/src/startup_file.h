#pragma once

#include <cstdint>
#include <fstream>
#include <vector>

namespace ipa {
// Read a startup file in one transfer instead of growing a vector one
// byte at a time. Size and read the same open file. Reject a short read
// or an unexpected suffix before handing any bytes to the guest.
inline std::vector<uint8_t> read_startup_file(std::ifstream& in) {
    if (!in) return {};
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    in.seekg(0);
    std::vector<uint8_t> bytes;
    if (!in || size < 0 || uint64_t(size) > bytes.max_size()) {
        in.setstate(std::ios::badbit);
        return {};
    }
    bytes.resize(size_t(size));
    if ((size && !in.read(reinterpret_cast<char*>(bytes.data()), size)) || in.peek() != EOF) {
        in.setstate(std::ios::badbit);
        return {};
    }
    return bytes;
}
}
