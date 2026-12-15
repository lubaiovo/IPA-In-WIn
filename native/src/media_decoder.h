#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ipa {

// A host video decoder behind the paravirtualized VideoToolbox driver
// (vt_paravirt.cpp). On Windows this is a synchronous Media Foundation
// decoder MFT producing NV12. One instance is used by one thread at a time.
class HostVideoDecoder {
public:
    struct Frame {
        int64_t key = 0;               // the key passed to decode()
        uint32_t width = 0, height = 0; // visible size
        uint32_t stride = 0;           // bytes per row of both planes
        std::vector<uint8_t> luma;     // stride * height
        std::vector<uint8_t> chroma;   // stride * ((height + 1) / 2), interleaved Cb Cr
    };

    // Codec types (CoreMedia FourCC) for which a host decoder exists.
    static std::vector<uint32_t> available_codecs();

    virtual ~HostVideoDecoder() = default;
    // config is the sample description's 'avcC' or 'hvcC' atom payload.
    static std::unique_ptr<HostVideoDecoder> create(uint32_t codec, const std::vector<uint8_t>& config,
                                                    uint32_t width, uint32_t height, std::string& error);
    // One access unit in the length-prefixed form the configuration names.
    // Decoded frames that became available are appended to out.
    virtual bool decode(const uint8_t* data, size_t size, int64_t key, std::vector<Frame>& out, std::string& error) = 0;
    // Outputs every buffered frame; the decoder then accepts new input.
    virtual bool drain(std::vector<Frame>& out, std::string& error) = 0;
    // Discards buffered input and output.
    virtual void flush() = 0;
};

} // namespace ipa
