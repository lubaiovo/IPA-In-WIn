// Pitched RGBA bytes and a pure local command interpreter; never D3D COM/device.
#include "d3d12_overlay_upload.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <string_view>
#include <type_traits>
#include <vector>

namespace {
using namespace ipa::overlay_upload;
using Bytes=std::vector<std::uint8_t>;
static_assert(!std::is_aggregate_v<Plan> && !std::is_constructible_v<Plan,D3D12_RECT,bool>);
static_assert(!std::is_assignable_v<decltype((std::declval<Plan&>().whole)),bool>);
constexpr UINT w=5,h=3,active=20,pitch=256,capacity=532;
struct Metadata {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{0,{DXGI_FORMAT_R8G8B8A8_UNORM,w,h,1,pitch}};
    UINT rows=h;
    UINT64 row=active,bytes=capacity;
    UINT width=w,height=h;
    std::size_t check() const {return preflight_rgba_footprint(layout,rows,row,bytes,width,height);}
};
void require(bool s,const char* why) {if (!s) throw std::runtime_error(why);}

void apply_fake(const Metadata& d,std::span<const std::uint8_t> upload,std::span<std::uint8_t> dst,
                const BitmapCommand& command) {
    const auto* selected=command.source_box();
    const D3D12_BOX full{0,0,0,d.width,d.height,1};
    const auto region=selected ? *selected : full;
    require(region.front==0 && region.back==1 && !command.dst_z(),"not a 2D copy");
    require(region.left<region.right && region.top<region.bottom &&
            region.right<=d.width && region.bottom<=d.height &&
            region.right-region.left<=d.width-command.dst_x() &&
            region.bottom-region.top<=d.height-command.dst_y(),"source or destination copy out of bounds");
    // Model the command's source footprint and destination origin independently
    // of the CPU upload helper's implementation.
    for (UINT sy=region.top;sy<region.bottom;++sy) {
        const auto dy=command.dst_y()+sy-region.top;
        for (UINT sx=region.left;sx<region.right;++sx) {
            const auto dx=command.dst_x()+sx-region.left;
            const auto from=d.layout.Offset+std::size_t(sy)*d.layout.Footprint.RowPitch+std::size_t(sx)*4;
            const auto to=std::size_t(dy)*d.row+std::size_t(dx)*4;
            require(from+4<=upload.size() && to+4<=dst.size(),"local command would overrun active bytes");
            for (unsigned c=0;c<4;++c) dst[to+c]=upload[from+c];
        }
    }
}

void rows_and_command() {
    constexpr std::size_t guard=19;
    constexpr std::uint8_t sentinel=0xdd;
    const Metadata d;
    require(d.check()==capacity,"exact unpadded final row rejected");
    Bytes base(w*h*4);
    for (std::size_t i=0;i<base.size();++i) base[i]=static_cast<std::uint8_t>((i*13+17)%191+1);
    Bytes changed=base;
    // Original slot and newly painted positions are in the intended dirty union.
    for (UINT x=1;x<3;++x) for (unsigned c=0;c<4;++c) changed[active+4*x+c]=0;
    for (UINT x=2;x<4;++x) for (unsigned c=0;c<4;++c) changed[2*active+4*x+c]=static_cast<std::uint8_t>(x*11+c);
    Bytes allocated(capacity+2*guard,sentinel),decoded(base.size(),0x91);
    std::span<std::uint8_t> upload(allocated.data()+guard,capacity);
    auto shadows=[&] {
        for (std::size_t i=0;i<guard;++i) {
            require(allocated[i]==sentinel && allocated[guard+capacity+i]==sentinel,"outside allocation guard touched");
        }
        for (UINT y=0;y<h-1;++y)
            for (UINT col=active;col<pitch;++col)
                require(upload[std::size_t(y)*pitch+col]==sentinel,"padding touched");
    };

    const auto full=plan_bitmap(w,h,{},D3D12_RECT{1,1,3,2},true);
    const BitmapCommand whole(full);
    require(whole.whole() && !whole.source_box() && !whole.dst_x() && !whole.dst_y() && !whole.dst_z(),"whole copy tuple changed");
    require(whole.cpu_written(pitch).Begin==0 && whole.cpu_written(pitch).End==capacity,"whole active range wrong");
    copy_rows(upload.data(),pitch,base.data(),active,full);
    shadows();
    require(upload.back()==base.back(),"last active byte not written");
    apply_fake(d,upload,decoded,whole);
    require(decoded==base,"full command didn't recover packed image");

    const auto partial=plan_bitmap(w,h,{1,1,3,2},{2,2,4,3},false);
    const BitmapCommand rect(partial);
    require(!rect.whole() && rect.dst_x()==1 && rect.dst_y()==1 && !rect.dst_z(),"partial destination tuple");
    const auto* box=rect.source_box();
    require(box && box->left==1 && box->top==1 && box->front==0 &&
            box->right==4 && box->bottom==3 && box->back==1,"partial source tuple");
    const auto range=rect.cpu_written(pitch);
    require(range.Begin==260 && range.End==528,"precise written envelope");
    const auto before=allocated;
    copy_rows(upload.data(),pitch,changed.data(),active,partial);
    shadows();
    for (std::size_t i=0;i<capacity;++i) {
        const bool a=i>=260&&i<272, b=i>=516&&i<528;
        if (a||b) {
            const auto expected=std::size_t(i/pitch)*active+i%pitch;
            require(upload[i]==changed[expected],"wrong byte in planned CPU interval");
        } else require(upload[i]==before[guard+i],"byte outside two dirty row intervals changed");
    }
    apply_fake(d,upload,decoded,rect);
    require(decoded==changed && decoded[active+4]==0,"partial command or old pixel clearing wrong");
    // A second partial copy reaches the allocation's final byte with no padding.
    auto corner=changed;
    for (UINT y=1;y<3;++y) for (UINT x=2;x<5;++x)
        for (unsigned c=0;c<4;++c) corner[std::size_t(y)*active+4*x+c]=static_cast<std::uint8_t>(201+x*4+c+y);
    const auto edge_plan=plan_bitmap(w,h,{2,1,3,2},{3,2,5,3},false);
    const BitmapCommand edge(edge_plan);
    const auto* e=edge.source_box();
    const auto edge_range=edge.cpu_written(pitch);
    require(!edge.whole() && e && e->left==2 && e->top==1 && e->right==5 && e->bottom==3 &&
            e->front==0 && e->back==1 && edge.dst_x()==2 && edge.dst_y()==1 && !edge.dst_z(),"bottom-right command tuple");
    require(edge_range.Begin==264 && edge_range.End==capacity,"bottom-right final byte range");
    const auto before_edge=allocated;
    copy_rows(upload.data(),pitch,corner.data(),active,edge_plan);
    shadows();
    for (std::size_t i=0;i<capacity;++i) {
        const bool a=i>=264&&i<276, b=i>=520&&i<532;
        if (a||b) require(upload[i]==corner[std::size_t(i/pitch)*active+i%pitch],"edge source byte mismatch");
        else require(upload[i]==before_edge[guard+i],"changed byte outside bottom-right area");
    }
    apply_fake(d,upload,decoded,edge);
    require(decoded==corner && upload.back()==corner.back(),"bottom-right final byte or packed image mismatch");
    std::puts("overlay-copy-cpu: edge_dst=2:1:0 edge_box=2:1:0:5:3:1 edge_written=264:532 edge_intervals=264:276+520:532 unpadded_last_byte=1 immutable_plan=1");
    std::puts("overlay-copy-cpu: full_null_box=1 full_bytes=532 partial_dst=1:1:0 partial_box=1:1:0:4:3:1 written=260:528 changed_intervals=260:272+516:528 complete_rgba=60 padding_intact=1");
}

void invalid_metadata() {
    unsigned count=0;
    const auto rejected=[&](const Metadata& a) {
        unsigned fake_allocations=0;
        bool invalid=false;
        try {(void)a.check(); ++fake_allocations;}
        catch(const std::invalid_argument& e) {invalid=std::string_view(e.what())=="invalid UIKit upload footprint";}
        require(invalid&&!fake_allocations,"bad footprint reached allocation");
        ++count;
    };
    Metadata a;
    a.layout.Offset=512; rejected(a);
    a={}; a.layout.Footprint.RowPitch=0; rejected(a);
    a={}; a.layout.Footprint.RowPitch=252; rejected(a);
    a={}; a.width=65; a.layout.Footprint.Width=65; a.row=260; a.bytes=772; rejected(a);
    a={}; a.row=21; rejected(a);
    a={}; a.rows=4; rejected(a);
    a={}; a.layout.Footprint.Format=DXGI_FORMAT_B8G8R8A8_UNORM; rejected(a);
    a={}; a.layout.Footprint.Width=6; rejected(a);
    a={}; a.layout.Footprint.Height=2; rejected(a);
    a={}; a.layout.Footprint.Depth=2; rejected(a);
    a={}; a.bytes=capacity-1; rejected(a);
    a={}; a.bytes=0; rejected(a);
    a={}; a.bytes=UINT64_MAX; rejected(a);
    a={}; a.width=0; rejected(a);
    a={}; a.width=16'385; rejected(a);
    a={}; a.height=0; rejected(a);
    require(count==16,"wrong negative case count");
    a={}; a.bytes=3*pitch; require(a.check()==capacity,"valid extra allocation padding rejected");
    a={}; a.width=65; a.layout.Footprint.Width=65; a.layout.Footprint.RowPitch=512; a.row=260; a.bytes=1284;
    require(a.check()==1284,"valid wide/padded layout rejected");
    a={}; a.height=1; a.rows=1; a.layout.Footprint.Height=1; a.bytes=active;
    require(a.check()==active,"single-row active-only layout rejected");
    a={}; a.width=a.height=a.rows=16'384; a.row=65'536; a.bytes=1'073'741'824;
    a.layout.Footprint.Width=a.width; a.layout.Footprint.Height=a.height; a.layout.Footprint.RowPitch=65'536;
    require(a.check()==a.bytes,"limit-sized metadata rejected");
    std::printf("overlay-copy-cpu: bad_metadata=%u fake_allocations_for_bad=0 alternate_padded=3 max_metadata_only_bytes=1073741824 device=0\n",count);
}
}
int main() {
    try {
        rows_and_command();
        invalid_metadata();
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"overlay-copy-cpu failed: %s\n",e.what());
        return 1;
    }
}
