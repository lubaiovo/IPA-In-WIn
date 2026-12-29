#include "texture_copy_subresource.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <vector>

using namespace ipa::texture_copy;
namespace {
void require(bool value, const char* what) {
    if (!value) throw std::runtime_error(what);
}

constexpr Endpoint array_src{{5,8}, {1,2,3,4}, {2,3}};
constexpr Endpoint array_dst{{4,6}, {1,1,2,3}, {1,2}};
constexpr Endpoint cube{{5,18}, {1,6,2,view_slices(5,1)}, {1,5}};
constexpr Endpoint volume{{4,1}, {1,0,2,view_slices(7,1)}, {0,0}};

void anchors() {
    const auto copy = resolve_pair(array_src, array_dst);
    require(copy && copy->source == Selection{3,5,28} && copy->destination == Selection{2,3,14},
            "pair must use each backing stride");
    require(resolve(Endpoint{{5,1}, {0,0,5,1}, {4,0}}) == Selection{4,0,4}, "full 1D");
    require(resolve(Endpoint{{4,5}, {0,0,4,5}, {3,4}}) == Selection{3,4,19}, "full array");
    require(resolve(Endpoint{{5,8}, {2,4,2,2}, {1,1}}) == copy->source, "accumulated nested bases only once");
    require(resolve(Endpoint{{7,24}, {3,12,2,view_slices(5,1)}, {1,5}}) == Selection{4,17,123},
            "nested cube face");
    require(resolve(cube) == Selection{2,11,57} && view_slices(6,2) == 12, "cube coordinates");
    require(resolve(Endpoint{{5,18}, {0,0,5,view_slices(6,3)}, {4,17}}) == Selection{4,17,89},
            "cube array last face");
    const auto z = resolve(volume);
    require(z == Selection{1,0,1}, "volume subresource");
    require((13u >> z->level) == 6 && (9u >> z->level) == 4 && (7u >> z->level) == 3,
            "volume depth is a mip extent, not a subresource slice");
    require(resolve(Endpoint{{32,65535}, {31,65534,1,1}, {0,0}}) == Selection{31,65534,2097119},
            "address arithmetic at selected storage shape bound");
}

unsigned invalid_pairs() {
    auto src_level = array_src; src_level.relative.level = 3; // absolute 4 exists outside the view
    auto src_slice = array_src; src_slice.relative.slice = 4;
    auto dst_level = array_dst; dst_level.relative.level = 2;
    auto dst_slice = array_dst; dst_slice.relative.slice = 3;
    auto next_face = cube; next_face.relative.slice = 6;
    auto volume_z = volume; volume_z.relative.slice = 1;
    constexpr std::uint32_t u32 = (std::numeric_limits<std::uint32_t>::max)();
    constexpr std::uint64_t u64 = (std::numeric_limits<std::uint64_t>::max)();
    struct Case { Endpoint a, b; };
    const Case cases[]{
        {src_level,array_dst}, {src_slice,array_dst}, {array_src,dst_level}, {array_src,dst_slice},
        {src_level,dst_slice}, {next_face,array_dst}, {array_src,volume_z},
        {{{5,8},{1,2,0,4},{0,0}},array_dst}, {{{5,8},{1,2,3,0},{0,0}},array_dst},
        {{{5,8},{1,2,5,4},{0,0}},array_dst}, {{{5,8},{1,2,3,7},{0,0}},array_dst},
        {{{5,8},{5,2,1,4},{0,0}},array_dst}, {array_src,{{5,8},{1,8,3,1},{0,0}}},
        {{{0,8},{0,0,1,1},{0,0}},array_dst}, {array_src,{{5,0},{0,0,1,1},{0,0}}},
        {{{33,8},{0,0,1,1},{0,0}},array_dst}, {array_src,{{5,65536},{0,0,1,1},{0,0}}},
        {{{5,8},{u32,2,1,4},{1,0}},array_dst}, {array_src,{{5,8},{1,2,1,4},{u32,u32}}},
        {{{5,8},{1,2,3,view_slices(6,u32)},{0,0}},array_dst}, {array_src,{{5,8},{1,2,3,u64},{0,0}}},
    };
    // A fake follow-on callback changes only fixture-owned data, never a D3D call.
    std::array<std::uint32_t,3> tags{17,29,43};
    const auto initial = tags;
    unsigned visits = 0;
    for (const auto& c : cases) {
        if (auto pair = resolve_pair(c.a,c.b)) {
            ++visits;
            tags[1] = pair->source.index + pair->destination.index;
        }
    }
    require(!visits && tags == initial, "invalid endpoint reached follow-on modeled work");
    require(view_slices(6,u32) == 25769803770ULL, "cube face count multiplication is wide");
    return unsigned(std::size(cases));
}

void owned_tiles() {
    // Independently labeled generated backing tiles. Only selected subresources are addressed.
    const auto selections = resolve_pair(array_src,array_dst);
    require(selections.has_value(), "owned tile selection");
    std::vector<std::array<std::uint8_t,16>> source(5*8), dest(4*6);
    for (unsigned i=0; i<source.size(); ++i)
        for (unsigned j=0; j<source[i].size(); ++j) source[i][j]=std::uint8_t(17*i+j);
    for (unsigned i=0; i<dest.size(); ++i) dest[i].fill(std::uint8_t(0xc0+i));
    const auto original = dest;
    dest[selections->destination.index] = source[selections->source.index];
    for (unsigned i=0; i<dest.size(); ++i)
        for (unsigned j=0; j<dest[i].size(); ++j)
            require(dest[i][j] == std::uint8_t(i==14 ? 17*28+j : original[i][j]), "wrong owned tile or neighbor changed");
}

std::optional<Selection> wide_reference(const Endpoint& endpoint) {
    const auto [levels,slices] = endpoint.backing;
    const auto [first_level,first_slice,view_levels,view_slices] = endpoint.view;
    const auto [level,slice] = endpoint.relative;
    const std::uint64_t backing_level = std::uint64_t(first_level) + level;
    const std::uint64_t backing_slice = std::uint64_t(first_slice) + slice;
    const std::uint64_t end_level = std::uint64_t(first_level) + view_levels;
    const std::uint64_t end_slice = std::uint64_t(first_slice) + view_slices; // bounded generated domain only
    if (end_level > levels || end_slice > slices ||
        backing_level >= end_level || backing_slice >= end_slice) return std::nullopt;
    return Selection{std::uint32_t(backing_level),std::uint32_t(backing_slice),std::uint32_t(backing_slice*levels+backing_level)};
}
std::array<unsigned,2> grid() {
    unsigned n = 0, accepted = 0;
    using U = std::uint32_t;
    for (U levels=1; levels<=12; ++levels) for (U slices=1; slices<=18; ++slices)
        for (U first_level : {0u,levels/2,levels-1}) for (U first_slice : {0u,slices/2,slices-1})
            for (U view_levels : {1u,levels-first_level}) for (U view_slices : {1u,slices-first_slice})
                for (U level : {0u,view_levels-1,view_levels}) for (U slice : {0u,view_slices-1,view_slices}) {
                    const Endpoint endpoint{{levels,slices},{first_level,first_slice,view_levels,view_slices},{level,slice}};
                    const auto got = resolve(endpoint);
                    require(got == wide_reference(endpoint), "wide interval reference mismatch");
                    ++n;
                    accepted += got.has_value();
                }
    require(n == 69984 && accepted == 31104, "unexpected grid coverage");
    return {n,accepted};
}
} // namespace

int main() {
    try {
        anchors();
        owned_tiles();
        const auto negatives = invalid_pairs();
        const auto [n,accepted] = grid();
        std::printf("texture-copy-subresource-cpu: grid=%u accepted=%u rejected=%u invalid_pairs=%u owned_tile_bytes=16 untouched_tiles=23\n",
            n,accepted,n-accepted,negatives);
        std::puts("texture-copy-subresource-cpu: CPU metadata and generated tiles only; no renderer or device calls");
    } catch (const std::exception& error) {
        std::fprintf(stderr,"texture-copy-subresource-cpu: %s\n",error.what());
        return 1;
    }
}
