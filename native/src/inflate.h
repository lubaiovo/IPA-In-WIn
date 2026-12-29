// Raw DEFLATE (RFC 1951) into a buffer of known size, and the zip CRC-32.
// Unpacking an IPA spends most of its time in one large member (a game
// engine framework of several hundred MB), which one thread must inflate
// from start to end: this decoder is about twice as fast as miniz's.
#pragma once
#include <cstddef>
#include <cstdint>

namespace ipa {
// True when `in` is one complete DEFLATE stream that decodes to exactly
// `out_size` bytes. Never reads or writes outside the two buffers.
bool inflate_raw(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size);
// One member of a zip archive whose bytes are all in `archive`: its local
// header is at `local_header`, its central directory gives the rest. True when
// it is stored or deflated and its bytes match `crc`; then `out` holds them.
bool unzip_member(const uint8_t* archive, uint64_t archive_size, uint64_t local_header, uint64_t compressed_size,
                  unsigned method, uint32_t crc, uint8_t* out, uint64_t out_size);
// The CRC-32 of zip and gzip (reflected polynomial 0xEDB88320).
uint32_t crc32_zip(const uint8_t* data, size_t size, uint32_t crc = 0);
} // namespace ipa
