#include "inflate.h"

#include <array>
#include <cstring>
#include <vector>

#include <intrin.h>
#include <nmmintrin.h>
#include <wmmintrin.h>

// RFC 1951. Codes are read least significant bit first; Huffman codes are
// looked up in tables indexed by the next bits of input (bit-reversed codes),
// with a second level for codes longer than the first level's bits.

namespace ipa {
namespace {

inline uint64_t load64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}
inline void store64(uint8_t* p, uint64_t v) { std::memcpy(p, &v, 8); }

// Table entry: bits 0-4 code length (bits consumed by this level), 5-8 extra
// bits (for SUB: index bits of the second level), 9-12 kind, 16-31 value
// (literal, base length or distance, or the second level's first index).
constexpr uint32_t kLiteral = 1u << 9, kLength = 1u << 10, kEnd = 1u << 11, kSub = 1u << 12;
inline uint32_t entry(uint32_t value, uint32_t kind, uint32_t extra, uint32_t length) {
    return value << 16 | kind | extra << 5 | length;
}
inline uint32_t code_length(uint32_t e) { return e & 31; }
inline uint32_t extra_bits(uint32_t e) { return (e >> 5) & 15; }
inline uint32_t value_of(uint32_t e) { return e >> 16; }

constexpr uint16_t kLengthBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                      31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr uint8_t kLengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr uint16_t kDistanceBase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,    65,    97,    129,
                                        193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr uint8_t kDistanceExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

enum class Alphabet { LitLen, Distance, CodeLength };

// Fills `table` (first level of 1 << bits entries, then second levels) for
// the code lengths of `count` symbols. False for an over-subscribed code;
// an incomplete one leaves zero entries, which decoding rejects.
bool build(std::vector<uint32_t>& table, unsigned bits, const uint8_t* lengths, unsigned count, Alphabet alphabet) {
    unsigned histogram[16] = {};
    for (unsigned s = 0; s < count; ++s) ++histogram[lengths[s]];
    histogram[0] = 0;
    int left = 1;
    for (unsigned len = 1; len <= 15; ++len) {
        left = left * 2 - int(histogram[len]);
        if (left < 0) return false;
    }
    unsigned next[16] = {};
    for (unsigned len = 1, code = 0; len <= 15; ++len) {
        code = (code + histogram[len - 1]) << 1;
        next[len] = code;
    }
    const auto symbol_entry = [&](unsigned s, unsigned length) -> uint32_t {
        switch (alphabet) {
        case Alphabet::LitLen:
            if (s < 256) return entry(s, kLiteral, 0, length);
            if (s == 256) return entry(0, kEnd, 0, length);
            if (s - 257 < 29) return entry(kLengthBase[s - 257], kLength, kLengthExtra[s - 257], length);
            return 0; // 286 and 287 never occur in valid data
        case Alphabet::Distance:
            if (s < 30) return entry(kDistanceBase[s], kLength, kDistanceExtra[s], length);
            return 0;
        case Alphabet::CodeLength:
            return entry(s, kLiteral, 0, length);
        }
        return 0;
    };
    const unsigned first = 1u << bits;
    std::vector<uint8_t> longest(first, 0);
    std::vector<uint32_t> reversed(count, 0);
    for (unsigned s = 0; s < count; ++s) {
        const unsigned len = lengths[s];
        if (!len) continue;
        const unsigned code = next[len]++;
        unsigned r = 0;
        for (unsigned i = 0; i < len; ++i) r |= ((code >> i) & 1) << (len - 1 - i);
        reversed[s] = r;
        if (len > bits) longest[r & (first - 1)] = uint8_t(std::max<unsigned>(longest[r & (first - 1)], len));
    }
    table.assign(first, 0);
    for (unsigned prefix = 0; prefix < first; ++prefix) {
        if (!longest[prefix]) continue;
        const unsigned sub_bits = longest[prefix] - bits;
        table[prefix] = entry(uint32_t(table.size()), kSub, sub_bits, bits);
        table.resize(table.size() + (size_t(1) << sub_bits), 0);
    }
    for (unsigned s = 0; s < count; ++s) {
        const unsigned len = lengths[s];
        if (!len) continue;
        const unsigned r = reversed[s];
        if (len <= bits) {
            const uint32_t e = symbol_entry(s, len);
            for (unsigned i = r; i < first; i += 1u << len) table[i] = e;
        } else {
            const uint32_t sub = table[r & (first - 1)];
            const unsigned sub_bits = extra_bits(sub);
            const uint32_t e = symbol_entry(s, len - bits);
            for (unsigned i = r >> bits; i < (1u << sub_bits); i += 1u << (len - bits)) table[value_of(sub) + i] = e;
        }
    }
    return true;
}

constexpr unsigned kLitLenBits = 11, kDistanceBits = 8, kCodeLengthBits = 7;

struct Decoder {
    const uint8_t* const in_begin;
    const uint8_t* ip;
    const uint8_t* const in_end;
    uint8_t* const out_begin;
    uint8_t* op;
    uint8_t* const out_end;
    uint64_t bitbuf = 0;
    unsigned bitcount = 0;
    unsigned padding = 0; // zero bytes added past the end of the input

    // At least 56 bits in the buffer afterwards.
    void refill() {
        if (in_end - ip >= 8) {
            bitbuf |= load64(ip) << bitcount;
            ip += (63 - bitcount) >> 3;
            bitcount |= 56;
            return;
        }
        while (bitcount <= 56) {
            uint64_t byte = 0;
            if (ip < in_end) byte = *ip++;
            else ++padding;
            bitbuf |= byte << bitcount;
            bitcount += 8;
        }
    }
    uint32_t take(unsigned n) {
        const uint32_t v = uint32_t(bitbuf & ((uint64_t(1) << n) - 1));
        bitbuf >>= n;
        bitcount -= n;
        return v;
    }
    // Padding must never be consumed: past 8 bytes of it the stream is cut.
    bool overran() const { return padding > 8 || padding * 8 > bitcount; }

    uint32_t decode(const std::vector<uint32_t>& table, unsigned bits) {
        uint32_t e = table[bitbuf & ((1u << bits) - 1)];
        if (e & kSub) {
            take(bits);
            e = table[value_of(e) + (bitbuf & ((1u << extra_bits(e)) - 1))];
        }
        take(code_length(e));
        return e;
    }

    bool stored_block() {
        take(bitcount & 7);
        // Hand the whole bytes still buffered back to the input.
        const unsigned buffered = bitcount >> 3;
        if (padding > buffered) return false;
        ip -= buffered - padding;
        padding = 0;
        bitbuf = 0;
        bitcount = 0;
        if (in_end - ip < 4) return false;
        const unsigned length = ip[0] | ip[1] << 8, inverse = ip[2] | ip[3] << 8;
        ip += 4;
        if ((length ^ 0xFFFF) != inverse || size_t(in_end - ip) < length || size_t(out_end - op) < length) return false;
        std::memcpy(op, ip, length);
        ip += length;
        op += length;
        return true;
    }

    bool dynamic_tables(std::vector<uint32_t>& litlen, std::vector<uint32_t>& distance, std::vector<uint32_t>& scratch) {
        refill();
        const unsigned hlit = take(5) + 257, hdist = take(5) + 1, hclen = take(4) + 4;
        if (hlit > 286 || hdist > 30) return false;
        static constexpr uint8_t kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        uint8_t code_lengths[19] = {};
        for (unsigned i = 0; i < hclen; ++i) {
            if (bitcount < 3) refill();
            code_lengths[kOrder[i]] = uint8_t(take(3));
        }
        if (!build(scratch, kCodeLengthBits, code_lengths, 19, Alphabet::CodeLength)) return false;
        uint8_t lengths[286 + 30] = {};
        for (unsigned n = 0; n < hlit + hdist;) {
            refill();
            if (overran()) return false;
            const uint32_t e = decode(scratch, kCodeLengthBits);
            if (!(e & kLiteral)) return false;
            const unsigned symbol = value_of(e);
            if (symbol < 16) { lengths[n++] = uint8_t(symbol); continue; }
            unsigned repeat;
            uint8_t value = 0;
            if (symbol == 16) {
                if (!n) return false;
                value = lengths[n - 1];
                repeat = 3 + take(2);
            } else if (symbol == 17) {
                repeat = 3 + take(3);
            } else {
                repeat = 11 + take(7);
            }
            if (repeat > hlit + hdist - n) return false;
            std::memset(lengths + n, value, repeat);
            n += repeat;
        }
        if (!lengths[256]) return false; // no end of block code
        return build(litlen, kLitLenBits, lengths, hlit, Alphabet::LitLen) &&
               build(distance, kDistanceBits, lengths + hlit, hdist, Alphabet::Distance);
    }

    bool huffman_block(const std::vector<uint32_t>& litlen_table, const std::vector<uint32_t>& distance_table) {
        // The state lives in locals here: stores through `op` could otherwise
        // alias the members, and the compiler would reload them for every byte.
        const uint32_t* const litlen = litlen_table.data();
        const uint32_t* const distance = distance_table.data();
        const uint8_t* in = ip;
        uint8_t* out = op;
        uint64_t buf = bitbuf;
        unsigned count = bitcount;
        unsigned pad = padding;
        const uint8_t* const in_fast = in_end - in_begin >= 8 ? in_end - 8 : in_begin - 1;
        const auto refill = [&]() -> bool {
            if (in <= in_fast) {
                buf |= load64(in) << count;
                in += (63 - count) >> 3;
                count |= 56;
                return true;
            }
            while (count <= 56) {
                uint64_t byte = 0;
                if (in < in_end) byte = *in++;
                else ++pad;
                buf |= byte << count;
                count += 8;
            }
            return pad <= 8 && pad * 8 <= count;
        };
        const auto take = [&](unsigned n) {
            const uint32_t v = uint32_t(buf & ((uint64_t(1) << n) - 1));
            buf >>= n;
            count -= n;
            return v;
        };
        const auto decode = [&](const uint32_t* table, unsigned bits) {
            uint32_t e = table[buf & ((1u << bits) - 1)];
            if (e & kSub) {
                buf >>= bits;
                count -= bits;
                e = table[value_of(e) + (buf & ((1u << extra_bits(e)) - 1))];
            }
            buf >>= code_length(e);
            count -= code_length(e);
            return e;
        };
        const auto finish = [&](bool ok) {
            ip = in;
            op = out;
            bitbuf = buf;
            bitcount = count;
            padding = pad;
            return ok;
        };
        for (;;) {
            if (!refill()) return finish(false);
            uint32_t e = decode(litlen, kLitLenBits);
            // A refill leaves at least 56 bits: room for two literals, or a
            // length code with its extra bits (20) and a distance (28).
            if (e & kLiteral) {
                if (out == out_end) return finish(false);
                *out++ = uint8_t(value_of(e));
                e = decode(litlen, kLitLenBits);
                if (e & kLiteral) {
                    if (out == out_end) return finish(false);
                    *out++ = uint8_t(value_of(e));
                    continue;
                }
                if (count < 48 && !refill()) return finish(false);
            }
            if (e & kEnd) return finish(true);
            if (!(e & kLength)) return finish(false);
            const size_t length = value_of(e) + take(extra_bits(e));
            const uint32_t d = decode(distance, kDistanceBits);
            if (!(d & kLength)) return finish(false);
            const size_t offset = value_of(d) + take(extra_bits(d));
            if (offset > size_t(out - out_begin) || length > size_t(out_end - out)) return finish(false);
            const uint8_t* src = out - offset;
            uint8_t* const end = out + length;
            if (offset >= 8 && out_end - end >= 8) {
                // Each 8-byte load reads bytes written before it.
                do {
                    store64(out, load64(src));
                    out += 8;
                    src += 8;
                } while (out < end);
                out = end;
            } else if (offset == 1) {
                std::memset(out, src[0], length);
                out = end;
            } else {
                while (out < end) *out++ = *src++;
            }
        }
    }
};

} // namespace

bool inflate_raw(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size) {
    Decoder d{in, in, in + in_size, out, out, out + out_size};
    std::vector<uint32_t> litlen, distance, scratch;
    litlen.reserve(4096);
    distance.reserve(2048);
    std::vector<uint32_t> fixed_litlen, fixed_distance;
    for (bool last = false; !last;) {
        d.refill();
        if (d.overran()) return false;
        last = d.take(1);
        const unsigned type = d.take(2);
        if (type == 0) {
            if (!d.stored_block()) return false;
        } else if (type == 1) {
            if (fixed_litlen.empty()) {
                uint8_t lengths[288 + 32];
                std::memset(lengths, 8, 144);
                std::memset(lengths + 144, 9, 112);
                std::memset(lengths + 256, 7, 24);
                std::memset(lengths + 280, 8, 8);
                std::memset(lengths + 288, 5, 32);
                build(fixed_litlen, kLitLenBits, lengths, 288, Alphabet::LitLen);
                build(fixed_distance, kDistanceBits, lengths + 288, 32, Alphabet::Distance);
            }
            if (!d.huffman_block(fixed_litlen, fixed_distance)) return false;
        } else if (type == 2) {
            if (!d.dynamic_tables(litlen, distance, scratch) || !d.huffman_block(litlen, distance)) return false;
        } else {
            return false;
        }
    }
    return !d.overran() && d.op == d.out_end;
}

namespace {
struct CrcTables {
    uint32_t t[8][256];
    CrcTables() {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[0][i] = c;
        }
        for (uint32_t i = 0; i < 256; ++i)
            for (int k = 1; k < 8; ++k) t[k][i] = (t[k - 1][i] >> 8) ^ t[0][t[k - 1][i] & 0xFF];
    }
};
const CrcTables kCrc;


// Folding with carry-less multiplication (Intel, "Fast CRC Computation for
// Generic Polynomials Using PCLMULQDQ Instruction", 2009; constants for the
// reflected polynomial from its appendix). `len` is a multiple of 16, >= 64;
// `crc` is the inverted register, as in the table loop.
uint32_t crc32_fold(const uint8_t* buf, size_t len, uint32_t crc) {
    alignas(16) static const uint64_t k1k2[2] = {0x0154442bd4, 0x01c6e41596};
    alignas(16) static const uint64_t k3k4[2] = {0x01751997d0, 0x00ccaa009e};
    alignas(16) static const uint64_t k5k0[2] = {0x0163cd6124, 0x0000000000};
    alignas(16) static const uint64_t poly[2] = {0x01db710641, 0x01f7011641};
    __m128i x0, x1, x2, x3, x4, x5, x6, x7, x8;
    x1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + 0x00));
    x2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + 0x10));
    x3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + 0x20));
    x4 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + 0x30));
    x1 = _mm_xor_si128(x1, _mm_cvtsi32_si128(int(crc)));
    x0 = _mm_load_si128(reinterpret_cast<const __m128i*>(k1k2));
    buf += 64;
    len -= 64;
    while (len >= 64) {
        x5 = _mm_clmulepi64_si128(x1, x0, 0x00);
        x6 = _mm_clmulepi64_si128(x2, x0, 0x00);
        x7 = _mm_clmulepi64_si128(x3, x0, 0x00);
        x8 = _mm_clmulepi64_si128(x4, x0, 0x00);
        x1 = _mm_clmulepi64_si128(x1, x0, 0x11);
        x2 = _mm_clmulepi64_si128(x2, x0, 0x11);
        x3 = _mm_clmulepi64_si128(x3, x0, 0x11);
        x4 = _mm_clmulepi64_si128(x4, x0, 0x11);
        x1 = _mm_xor_si128(_mm_xor_si128(x1, x5), _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + 0x00)));
        x2 = _mm_xor_si128(_mm_xor_si128(x2, x6), _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + 0x10)));
        x3 = _mm_xor_si128(_mm_xor_si128(x3, x7), _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + 0x20)));
        x4 = _mm_xor_si128(_mm_xor_si128(x4, x8), _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + 0x30)));
        buf += 64;
        len -= 64;
    }
    x0 = _mm_load_si128(reinterpret_cast<const __m128i*>(k3k4));
    for (const __m128i next : {x2, x3, x4}) {
        x5 = _mm_clmulepi64_si128(x1, x0, 0x00);
        x1 = _mm_clmulepi64_si128(x1, x0, 0x11);
        x1 = _mm_xor_si128(_mm_xor_si128(x1, next), x5);
    }
    while (len >= 16) {
        x2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf));
        x5 = _mm_clmulepi64_si128(x1, x0, 0x00);
        x1 = _mm_clmulepi64_si128(x1, x0, 0x11);
        x1 = _mm_xor_si128(_mm_xor_si128(x1, x2), x5);
        buf += 16;
        len -= 16;
    }
    // 128 bits to 64, then Barrett reduction to 32.
    x2 = _mm_clmulepi64_si128(x1, x0, 0x10);
    x3 = _mm_setr_epi32(~0, 0, ~0, 0);
    x1 = _mm_srli_si128(x1, 8);
    x1 = _mm_xor_si128(x1, x2);
    x0 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(k5k0));
    x2 = _mm_srli_si128(x1, 4);
    x1 = _mm_and_si128(x1, x3);
    x1 = _mm_clmulepi64_si128(x1, x0, 0x00);
    x1 = _mm_xor_si128(x1, x2);
    x0 = _mm_load_si128(reinterpret_cast<const __m128i*>(poly));
    x2 = _mm_and_si128(x1, x3);
    x2 = _mm_clmulepi64_si128(x2, x0, 0x10);
    x2 = _mm_and_si128(x2, x3);
    x2 = _mm_clmulepi64_si128(x2, x0, 0x00);
    x1 = _mm_xor_si128(x1, x2);
    return uint32_t(_mm_extract_epi32(x1, 1));
}

bool has_clmul() {
    static const bool value = [] {
        int info[4];
        __cpuid(info, 1);
        return (info[2] & (1 << 1)) && (info[2] & (1 << 19)); // PCLMULQDQ, SSE4.1
    }();
    return value;
}
} // namespace

uint32_t crc32_zip(const uint8_t* p, size_t n, uint32_t crc) {
    crc = ~crc;
    if (n >= 64 && has_clmul()) {
        const size_t folded = n & ~size_t(15);
        crc = crc32_fold(p, folded, crc);
        p += folded;
        n -= folded;
    }
    for (; n >= 8; n -= 8, p += 8) {
        const uint64_t v = load64(p) ^ crc;
        crc = kCrc.t[7][v & 0xFF] ^ kCrc.t[6][(v >> 8) & 0xFF] ^ kCrc.t[5][(v >> 16) & 0xFF] ^ kCrc.t[4][(v >> 24) & 0xFF] ^
              kCrc.t[3][(v >> 32) & 0xFF] ^ kCrc.t[2][(v >> 40) & 0xFF] ^ kCrc.t[1][(v >> 48) & 0xFF] ^ kCrc.t[0][v >> 56];
    }
    while (n--) crc = kCrc.t[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

bool unzip_member(const uint8_t* archive, uint64_t archive_size, uint64_t local_header, uint64_t compressed_size,
                  unsigned method, uint32_t crc, uint8_t* out, uint64_t out_size) {
    if (local_header > archive_size || archive_size - local_header < 30) return false;
    const uint8_t* h = archive + local_header;
    if (h[0] != 'P' || h[1] != 'K' || h[2] != 3 || h[3] != 4) return false;
    const uint64_t at = local_header + 30 + (h[26] | h[27] << 8) + (h[28] | h[29] << 8);
    if (at > archive_size || compressed_size > archive_size - at) return false;
    if (method == 8) {
        if (!inflate_raw(archive + at, size_t(compressed_size), out, size_t(out_size))) return false;
    } else if (method == 0 && compressed_size == out_size) {
        std::memcpy(out, archive + at, size_t(out_size));
    } else {
        return false;
    }
    return crc32_zip(out, size_t(out_size)) == crc;
}

} // namespace ipa
