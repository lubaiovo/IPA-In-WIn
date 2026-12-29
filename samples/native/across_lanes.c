// The instructions that make one element of a whole vector (Arm ARM C7.2: UMINV, UMAXV, SMINV, SMAXV, UADDLV, SADDLV,
// ADDV) against plain loops, and the bits above the result, which they clear. strlen and memcmp stand on UMINV.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint64_t seed = 88172645463325252ull;
static uint64_t next(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; }

#define MIN(r, x) ((x) < (r) ? (x) : (r))
#define MAX(r, x) ((x) > (r) ? (x) : (r))
#define ADD(r, x) ((r) + (x))
#define ADDL ADD
#define CHECK(op, reg, lanes, element, result, count, combine) \
    for (int same = 0; same < 2; ++same) { /* the source is the destination as well */ \
        element e[16 / sizeof(element)]; \
        memcpy(e, in, 16); \
        int64_t r = e[0]; \
        for (int i = 1; i < count; ++i) r = combine(r, (int64_t)e[i]); \
        uint64_t want[2] = {(result)r, 0}, got[2]; \
        if (same) __asm__ volatile("ldr q1, [%0]\n " #op " " reg "1, v1." lanes "\n str q1, [%1]" :: "r"(in), "r"(got) : "v1", "memory"); \
        else __asm__ volatile("ldr q1, [%0]\n movi v0.16b, #255\n " #op " " reg "0, v1." lanes "\n str q0, [%1]" :: "r"(in), "r"(got) : "v0", "v1", "memory"); \
        if (memcmp(want, got, 16)) { \
            printf("FAIL " #op " " lanes " of %016llx %016llx: %llx %llx, not %llx\n", in[0], in[1], got[0], got[1], want[0]); \
            return 1; \
        } \
    }

int main(void) {
    static const uint8_t edges[] = {0, 1, 0x7f, 0x80, 0xff, 0xfe};
    for (int round = 0; round < 20000; ++round) {
        _Alignas(16) unsigned long long in[2] = {next(), next()};
        uint8_t* bytes = (uint8_t*)in;
        if (round % 4 == 1) for (int i = 0; i < 16; ++i) bytes[i] = edges[next() % sizeof edges];
        if (round % 4 == 2) { memset(in, edges[next() % sizeof edges], 16); bytes[next() % 16] = edges[next() % sizeof edges]; }
        CHECK(uminv, "b", "8b", uint8_t, uint8_t, 8, MIN)
        CHECK(uminv, "b", "16b", uint8_t, uint8_t, 16, MIN)
        CHECK(uminv, "h", "4h", uint16_t, uint16_t, 4, MIN)
        CHECK(uminv, "h", "8h", uint16_t, uint16_t, 8, MIN)
        CHECK(uminv, "s", "4s", uint32_t, uint32_t, 4, MIN)
        CHECK(umaxv, "b", "8b", uint8_t, uint8_t, 8, MAX)
        CHECK(umaxv, "b", "16b", uint8_t, uint8_t, 16, MAX)
        CHECK(umaxv, "h", "4h", uint16_t, uint16_t, 4, MAX)
        CHECK(umaxv, "h", "8h", uint16_t, uint16_t, 8, MAX)
        CHECK(umaxv, "s", "4s", uint32_t, uint32_t, 4, MAX)
        CHECK(sminv, "b", "8b", int8_t, uint8_t, 8, MIN)
        CHECK(sminv, "b", "16b", int8_t, uint8_t, 16, MIN)
        CHECK(sminv, "h", "4h", int16_t, uint16_t, 4, MIN)
        CHECK(sminv, "h", "8h", int16_t, uint16_t, 8, MIN)
        CHECK(sminv, "s", "4s", int32_t, uint32_t, 4, MIN)
        CHECK(smaxv, "b", "8b", int8_t, uint8_t, 8, MAX)
        CHECK(smaxv, "b", "16b", int8_t, uint8_t, 16, MAX)
        CHECK(smaxv, "h", "4h", int16_t, uint16_t, 4, MAX)
        CHECK(smaxv, "h", "8h", int16_t, uint16_t, 8, MAX)
        CHECK(smaxv, "s", "4s", int32_t, uint32_t, 4, MAX)
        CHECK(uaddlv, "h", "8b", uint8_t, uint16_t, 8, ADDL)
        CHECK(uaddlv, "h", "16b", uint8_t, uint16_t, 16, ADDL)
        CHECK(uaddlv, "s", "4h", uint16_t, uint32_t, 4, ADDL)
        CHECK(uaddlv, "s", "8h", uint16_t, uint32_t, 8, ADDL)
        CHECK(uaddlv, "d", "4s", uint32_t, uint64_t, 4, ADDL)
        CHECK(saddlv, "h", "8b", int8_t, uint16_t, 8, ADDL)
        CHECK(saddlv, "h", "16b", int8_t, uint16_t, 16, ADDL)
        CHECK(saddlv, "s", "4h", int16_t, uint32_t, 4, ADDL)
        CHECK(saddlv, "s", "8h", int16_t, uint32_t, 8, ADDL)
        CHECK(saddlv, "d", "4s", int32_t, uint64_t, 4, ADDL)
        CHECK(addv, "b", "8b", uint8_t, uint8_t, 8, ADD)
        CHECK(addv, "b", "16b", uint8_t, uint8_t, 16, ADD)
        CHECK(addv, "h", "4h", uint16_t, uint16_t, 4, ADD)
        CHECK(addv, "h", "8h", uint16_t, uint16_t, 8, ADD)
        CHECK(addv, "s", "4s", uint32_t, uint32_t, 4, ADD)
    }
    char text[80], other[80];
    for (int offset = 0; offset < 16; ++offset)
        for (int length = 0; length < 60; ++length) {
            memset(text, 'a', sizeof text), memset(other, 'a', sizeof other);
            text[offset + length] = 0;
            size_t (*volatile measure)(const char*) = strlen;
            int (*volatile compare)(const void*, const void*, size_t) = memcmp;
            void* (*volatile find)(const void*, int, size_t) = memchr;
            const char* start = text + offset;
            if (measure(start) != (size_t)length || compare(start, other + 3, length) || compare(start, other + 3, length + 1) >= 0 ||
                find(start, 0, 61) != start + length || find(start, 0, length)) {
                printf("FAIL text of %d at %d\n", length, offset);
                return 1;
            }
        }
    puts("PASS across lanes");
    return 0;
}
