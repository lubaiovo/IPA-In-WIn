#pragma once
#include <cstdint>

// Phones sample ASTC, ETC2 and PVRTC, desktop processors do not. A large picture is given to the
// graphics processor as BC7, a quarter of the memory of RGBA8; its original blocks stay the truth.
namespace ipa {
// Needs AVX2 and FMA: false on a processor without them, where the pictures stay RGBA8.
bool bc7_available();
// `texels`: RGBA8 rows of `pitch` bytes. `blocks`: (width+3)/4 * (height+3)/4 blocks of 16 bytes, rows of `block_pitch`
// bytes. A last block that the picture does not fill repeats its edge.
void encode_bc7(const uint8_t* texels, uint32_t width, uint32_t height, uint64_t pitch, uint8_t* blocks, uint64_t block_pitch);
const uint16_t* bc7_partitions(); // for the test: the second subset of each of the 64 partitions of mode 1
}
