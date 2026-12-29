// Self-authored upload metadata and byte rows. No real Map, GPU or renderer.
#include "d3d12_overlay_upload.h"
#include <array>
#include <cstdio>
#include <string_view>

namespace {
using namespace ipa::overlay_upload;
constexpr std::size_t pitch=64,row=20;
struct State {
    unsigned texture,upload,revision,w,h;
    bool view,independent_view;
    D3D12_RECT visible,uploaded;
};
bool same(D3D12_RECT a,D3D12_RECT b) {
    return a.left==b.left&&a.top==b.top&&a.right==b.right&&a.bottom==b.bottom;
}
bool same(const State& a,const State& b) {
    return a.texture==b.texture&&a.upload==b.upload&&a.revision==b.revision&&a.w==b.w&&a.h==b.h&&
           a.view==b.view&&a.independent_view==b.independent_view&&same(a.visible,b.visible)&&same(a.uploaded,b.uploaded);
}
void need(bool ok,const char* why) {
    if(!ok) throw std::runtime_error(why);
}

void transaction_and_rows() {
    State cached{41,17,9,8,7,true,true,{5,3,8,7},{5,3,8,7}};
    const State existing=cached;
    const D3D12_RECT target{2,1,4,3};
    std::array<std::uint8_t,row*4> input{};
    for(std::size_t i=0;i<input.size();++i) input[i]=static_cast<std::uint8_t>(i+1);
    std::array<std::uint8_t,pitch*4> mapped{};
    mapped.fill(0xE1);
    unsigned prepares=0,records=0,commits=0,released=0;
    const auto begin=[&]{
        return plan_bitmap(5,4,cached.uploaded,target,cached.w!=5||cached.h!=4);
    };
    struct CandidateScope {
        unsigned& released;
        ~CandidateScope(){++released;}
    };
    const auto publish=[&](std::uint8_t* data) {
        need(data==mapped.data(),"successful candidate lost mapping");
        ++commits;
        cached={75,129,10,5,4,false,cached.independent_view,target,target};
    };
    bool caught=false;
    try {
        publish_bitmap_when_ready(begin(),[&](Plan p)->std::uint8_t* {
            CandidateScope local{released};
            ++prepares;
            need(p.whole&&same(p.dirty,{0,0,5,4}),"replacement failed to start full");
            throw std::runtime_error("fixture fake map refused");
        },publish);
    } catch(const std::runtime_error& error) {
        caught=std::string_view(error.what())=="fixture fake map refused";
    }
    need(caught&&prepares==1&&released==1&&records==0&&commits==0&&same(cached,existing)&&
         std::all_of(mapped.begin(),mapped.end(),[](auto b){return b==0xE1;}),"failed fake mapping published");

    publish_bitmap_when_ready(begin(),[&](Plan p) {
        ++prepares;
        need(p.whole&&same(p.dirty,{0,0,5,4}),"same revision retry would leave a fresh texture partially filled");
        copy_rows(mapped.data(),pitch,input.data(),row,p);
        ++records;
        return mapped.data();
    },publish);
    need(prepares==2&&records==1&&commits==1&&cached.w==5&&cached.h==4&&cached.revision==10&&
         cached.texture==75&&cached.upload==129&&!cached.view&&cached.independent_view&&same(cached.uploaded,target),
         "successful retry did not publish coherently");
    for(std::size_t y=0;y<4;++y) for(std::size_t x=0;x<pitch;++x)
        need(mapped[y*pitch+x]==(x<row?input[y*row+x]:0xE1),"full upload active bytes or padding");

    // Model the existing skip of a fully empty ordinary revision: only its
    // visible content changes; the last uploaded footprint still needs clearing.
    cached.visible={};
    const D3D12_RECT next{1,2,3,4};
    const auto partial=plan_bitmap(5,4,cached.uploaded,next,false);
    need(!partial.whole&&same(partial.dirty,{1,1,4,4}),"dirty union lost old pixels after an empty revision");
    const auto written=written_range(pitch,partial);
    need(written.Begin==68&&written.End==208,"partial upload flush range changed");
    mapped.fill(0xE1);
    input[1*row+3*4]=0;
    copy_rows(mapped.data(),pitch,input.data(),row,partial);
    for(std::size_t y=0;y<4;++y) for(std::size_t x=0;x<pitch;++x) {
        const bool touched=y>=1&&x>=4&&x<16;
        need(mapped[y*pitch+x]==(touched?input[y*row+x]:0xE1),"dirty region did not rewrite exact active bytes");
    }
    need(mapped[1*pitch+3*4]==0,"formerly visible pixel was not cleared");
    const auto unknown=plan_bitmap(5,4,existing.uploaded,target,false);
    need(unknown.whole&&same(unknown.dirty,{0,0,5,4}),"foreign cached extent corrupted dirty range");
}
} // namespace

int main() {
    try {
        transaction_and_rows();
        std::puts("overlay-upload-cpu: fake_map_failed=1 prior_state_bytes_preserved=1 staged_scope_released=1 failed_copy_calls=0");
        std::puts("overlay-upload-cpu: full_retry=1 full_active_bytes=80 dirty_active_bytes=36 dirty_flush=68:208 old_visible_cleared=1 device=0");
        return 0;
    }catch(const std::exception& e) {
        std::fprintf(stderr,"overlay-upload-cpu failed: %s\n",e.what());
        return 1;
    }
}
