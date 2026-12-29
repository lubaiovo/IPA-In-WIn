// Owned descriptor-free metadata. No authentic pixels, device or allocation at limits.
#include "d3d12_overlay_contract.h"

#include <cstdio>
#include <string_view>
#include <vector>

namespace {
using namespace ipa::overlay_contract;

struct OwnedSize {
    std::size_t bytes=0;
    mutable unsigned reads=0;
    std::size_t size() const noexcept {++reads;return bytes;}
};
struct OwnedPlane {
    UINT width=0,height=0;
    OwnedSize rgba{};
    std::vector<OwnedPlane> layers;
};
void require(bool okay,const char* why) {
    if(!okay) throw std::runtime_error(why);
}
unsigned handle_validated(const OwnedPlane& overlay, unsigned& processed) {
    const auto view=preflight_overlay_planes(overlay);
    for (const auto& layer:view) {
        require(layer.rgba.reads==1,"processed plane before all metadata was checked");
        ++processed;
    }
    return static_cast<unsigned>(view.size());
}

void positive() {
    static_assert(max_bitmap_dimension==16'384);
    constexpr std::size_t length=1'073'741'824; // Fake byte metadata only.
    OwnedPlane single{5,3,{60},{}};
    const auto fallback=preflight_overlay_planes(single);
    require(fallback.size()==1&&fallback.data()==&single&&single.rgba.reads==1,"legacy single plane mismatch");

    OwnedPlane gpu_only{0,0,{},{}};
    unsigned processed=0;
    require(handle_validated(gpu_only,processed)==1&&processed==1,"empty CPU bitmap lost GPU-only compatibility");

    OwnedPlane mixed{1,1,{3},{{16'384,16'384,{length},{}},{5,3,{60},{}},{0,0,{},{}}}};
    const auto view=preflight_overlay_planes(mixed);
    require(view.size()==3&&view.data()==mixed.layers.data()&&!mixed.rgba.reads &&
            mixed.layers[0].rgba.reads==1&&mixed.layers[1].rgba.reads==1&&mixed.layers[2].rgba.reads==1,
            "ordered layers or ignored container metadata changed");

    OwnedPlane limit;
    limit.layers.resize(128);
    processed=0;
    require(handle_validated(limit,processed)==128&&processed==128,"prior frame count limit no longer valid");
}

void negative() {
    const auto rejects=[](const OwnedPlane& bad,std::string_view expected) {
        unsigned processed=0;
        bool failed=false;
        try {(void)handle_validated(bad,processed);}
        catch(const std::invalid_argument& e) {failed=e.what()==expected;}
        require(failed&&!processed,"rejected metadata reached recording callback");
    };
    constexpr auto shape="UIKit overlay bitmap size";
    rejects(OwnedPlane{0,2,{8},{}},shape);
    rejects(OwnedPlane{2,0,{8},{}},shape);
    rejects(OwnedPlane{16'385,1,{65'540},{}},shape);
    rejects(OwnedPlane{1,16'385,{65'540},{}},shape);
    rejects(OwnedPlane{2,2,{15},{}},shape);
    rejects(OwnedPlane{2,2,{17},{}},shape);
    OwnedPlane too_many;
    too_many.layers.resize(129);
    rejects(too_many,"too many UIKit overlay planes");
    for (const auto& layer:too_many.layers)
        require(!layer.rgba.reads,"too-many frame examined metadata before count rejection");
    OwnedPlane late{0,0,{},{{3,1,{12},{}},{3,1,{11},{}},{4,4,{64},{}}}};
    rejects(late,shape);
    require(late.layers[0].rgba.reads==1&&late.layers[1].rgba.reads==1&&!late.layers[2].rgba.reads,
            "preflight did not stop cleanly before processing any planes");
}
} // namespace

int main() {
    try {
        positive();
        negative();
        std::puts("overlay-bitmap-cpu: legacy_plane=1 gpu_only=1 ordered_planes=3 accepted_limit=128 max_fake_metadata_bytes=1073741824");
        std::puts("overlay-bitmap-cpu: invalid_cases=8 recording_after_invalid=0 later_plane_preflight=1 no_device_or_payload_allocation=1");
        return 0;
    }catch(const std::exception& e) {
        std::fprintf(stderr,"overlay-bitmap-cpu failed: %s\n",e.what());
        return 1;
    }
}
