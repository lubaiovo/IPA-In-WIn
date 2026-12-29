#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ipa {

// A host video decoder behind the paravirtualized VideoToolbox driver
// (vt_paravirt.cpp). On Windows this is a synchronous Media Foundation
// decoder MFT producing NV12, or P010 for ten bit video. It decodes H.264 on
// the graphics processor where there is one that can. One instance is used by one thread at a time.
class HostVideoDecoder {
public:
    struct Frame {
        int64_t key = 0;               // the key passed to decode()
        uint32_t width = 0, height = 0; // visible size
        uint32_t stride = 0;           // bytes per row of both planes
        uint32_t sample = 1;           // bytes of a component; of two the upper ten bits count (P010)
        std::vector<uint8_t> luma;     // stride * height
        std::vector<uint8_t> chroma;   // stride * ((height + 1) / 2), interleaved Cb Cr
        // A mapped staging texture can have extra rows before CbCr.
        // Keep the mapping alive through the last read of either plane.
        std::shared_ptr<const uint8_t> mapped;
        size_t chroma_offset = 0;
        const uint8_t* y_data() const { return mapped ? mapped.get() : luma.data(); }
        const uint8_t* uv_data() const { return mapped ? mapped.get() + chroma_offset : chroma.data(); }
    };

    // Codec types (CoreMedia FourCC) for which a host decoder exists.
    static std::vector<uint32_t> available_codecs();

    virtual ~HostVideoDecoder() = default;
    // config is the sample description's 'avcC' or 'hvcC' atom payload.
    static std::unique_ptr<HostVideoDecoder> create(uint32_t codec, const std::vector<uint8_t>& config,
                                                    uint32_t width, uint32_t height, std::string& error,
                                                    bool* unsupported_format = nullptr);
    // One access unit in the length-prefixed form the configuration names.
    // Decoded frames that became available are appended to out.
    virtual bool decode(const uint8_t* data, size_t size, int64_t key, std::vector<Frame>& out, std::string& error) = 0;
    // Outputs every buffered frame; the decoder then accepts new input.
    virtual bool drain(std::vector<Frame>& out, std::string& error) = 0;
    // Whether its pictures have ten bits a component.
    virtual bool deep() const = 0;
    // Discards buffered input and output.
    virtual void flush() = 0;

    // VT consumes the output on this same thread, before the next command.
    // Other clients retain the vector-backed snapshots by default.
    void allow_mapped_frames() { map_frames_ = true; }
protected:
    bool map_frames_ = false;
};

} // namespace ipa
