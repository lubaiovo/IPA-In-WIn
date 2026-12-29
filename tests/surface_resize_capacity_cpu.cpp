// Owned resize dimensions only. No DXGI swap chain or device.
#include "d3d12_surface_capacity.h"

#include <array>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <string_view>

namespace {
using namespace ipa::surface_capacity;
void need(bool okay,const char* why) {if (!okay) throw std::runtime_error(why);}
bool same(Extent a,Extent b) {return a.width==b.width&&a.height==b.height;}

std::uint64_t reference(Extent e,std::size_t stride,std::size_t count) {
    const auto row=std::uint64_t(e.width)*stride;
    const auto pad=(256-row%256)%256;
    return count*row*e.height+2*(row*e.height+pad*(e.height-1));
}
bool raw_guard(Extent before,Extent wanted,std::size_t stride,std::size_t count) {
    const auto pixels=std::uint64_t(wanted.width)*wanted.height;
    const auto extra=std::uint64_t((std::max)(before.width,wanted.width))*(std::max)(before.height,wanted.height)-pixels;
    return extra && stride && extra<=pixels/4 && extra*stride*(count+2)<=8*1024*1024;
}
void edges() {
    for (const auto q:std::initializer_list<std::array<unsigned,4>>{
             {64,4,16132,16384},{32,8,15888,16384}}) {
        const UINT width=q[0],stride=q[1],threshold=q[2],maximum=q[3];
        const Extent old{width+1,40};
        const Extent lower{width,threshold},higher{width,threshold+1},full{width,maximum};
        const auto below=for_growth(old,lower,stride,2),above=for_growth(old,higher,stride,2);
        need(raw_guard(old,lower,stride,2)&&raw_guard(old,higher,stride,2)&&raw_guard(old,full,stride,2),
             "alignment example already rejected by old policy");
        need(below.retained&&same(below.allocation,{width+1,threshold})&&
             !above.retained&&same(above.allocation,higher)&&!for_growth(old,full,stride,2).retained,"threshold alignment gate");
        const auto fits=reference({width+1,threshold},stride,2)-reference(lower,stride,2);
        const auto fails=reference({width+1,threshold+1},stride,2)-reference(higher,stride,2);
        const auto max=reference({width+1,maximum},stride,2)-reference(full,stride,2);
        need(fits==(stride==4 ? 8'388'136ull : 8'388'368ull) &&
             fails==(stride==4 ? 8'388'656ull : 8'388'896ull) &&
             max==(stride==4 ? 8'519'176ull : 8'650'256ull),"independent aligned extra byte count");
        std::printf("surface-capacity-edge: stride=%u width=%u keep_through=%u rejected_from=%u bytes=%llu:%llu max=%llu\n",
                    stride,width,threshold,threshold+1,static_cast<unsigned long long>(fits),
                    static_cast<unsigned long long>(fails),static_cast<unsigned long long>(max));
    }
    need(linear_bytes_unchecked({65,1},4)==260 && linear_bytes_unchecked({65,3},4)==1284,
         "optional footprint must not pad after the final row");
    const Extent w{1024,4096};
    need(for_growth({1023,4608},w,4,2).retained &&
         !for_growth({1023,4609},w,4,2).retained &&
         reference({1024,4608},4,2)-reference(w,4,2)==extra_budget,"inclusive exact budget");
    need(for_growth({320,260},{321,256},4,2).retained,"small axis reuse lost");
    need(for_growth({2,5},{3,4},4,2).retained&&!for_growth({2,4},{3,3},4,2).retained,"inclusive 25 percent guard");
    constexpr Extent prior{1345,1080},portrait{1088,1920};
    need(raw_guard(prior,portrait,4,2) && !for_growth(prior,portrait,4,2).retained &&
         reference({1345,1920},4,2)-reference(portrait,4,2)==8'862'216,"common-sized cross-axis accounting");
    need(linear_bytes_unchecked({65,2},4)==772 && linear_bytes_unchecked({33,2},8)==776 &&
         reference({65,2},4,2)-reference({64,2},4,2)==536 &&
         reference({33,2},8,2)-reference({32,2},8,2)==560,"two-row active-tail goldens");
    std::puts("surface-capacity-cpu: portrait_model_bytes=8862216 legacy_kept=1 aligned_exact=1 two_row_deltas=536:560");
    need(!for_growth({1,128},{2,16},4,2).retained,"25 percent guard weakened");
    need(!for_growth({320,260},{321,256},0,2).retained &&
         !for_growth({320,260},{321,256},(std::numeric_limits<std::size_t>::max)(),2).retained &&
         !for_growth({320,260},{322,262},8,2).retained,"unsupported or exact request selection");
    std::puts("surface-capacity-cpu: one_row_unpadded=1 inclusive_8MiB=1 small_keep=1 percent_guard=1 unknown_format_exact=1");
}

void invariants() {
    unsigned compared=0,refined=0;
    for (const UINT w:{1,17,31,32,33,63,64,65,127,128,129,511,512,1024,8192,16383})
    for (const UINT h:{3,15,21,64,129,255,512,1024,4096,8192,15888,15889,16132,16133,16384})
    for (const auto stride:{4u,8u}) for (const auto buffers:{1u,2u,3u,16u}) {
        const Extent wanted{w,h};
        for (auto old:{Extent{w+1,h-1},Extent{w+1+(16383-w)/5,h-1},Extent{(std::max)(1u,w-1),(std::min)(16384u,h+2)}}) {
            if (old.width>=w && old.height>=h) continue;
            if (old.width<=w && old.height<=h) continue; // invalid/no growth for this selection.
            const Extent max{(std::max)(old.width,w),(std::max)(old.height,h)};
            const auto got=for_growth(old,wanted,stride,buffers);
            const auto estimated=reference(max,stride,buffers)-reference(wanted,stride,buffers);
            const auto legacy=raw_guard(old,wanted,stride,buffers);
            need(estimated==estimate_unchecked(max,stride,buffers)-estimate_unchecked(wanted,stride,buffers),
                 "independent pitch model mismatch");
            need(got.retained==(legacy&&estimated<=extra_budget),"capacity retention changed outside intended gate");
            need(same(got.allocation,got.retained?max:wanted),"wrong compiled resize size");
            if (legacy&&!got.retained) ++refined;
            ++compared;
        }
    }
    unsigned rejected=0;
    const auto reject=[&](Extent a,Extent b,std::size_t count) {
        try {(void)for_growth(a,b,4,count);}
        catch (const std::invalid_argument& e) {
            need(std::string_view(e.what())=="invalid surface growth capacity","wrong resize error");
            ++rejected;return;
        }
        throw std::runtime_error("invalid growth accepted");
    };
    reject({0,1},{1,2},2);reject({2,1},{3,0},2);
    reject({1,16385},{2,3},2);reject({1,1},{2,16385},2);
    reject({3,4},{3,4},2);reject({3,4},{2,3},2);
    reject({1,1},{2,3},0);reject({1,1},{2,3},17);
    need(compared>=5000&&refined>0 && rejected==8,"not enough ordinary alignment guards");
    std::printf("surface-capacity-cpu: compared=%u legacy_kept_overestimate_rejected=%u bad_growth=%u driver=0\n",compared,refined,rejected);
}
}
int main(){
    try {edges();invariants();return 0;}
    catch(const std::exception& e){std::fprintf(stderr,"surface-capacity-cpu failed: %s\n",e.what());return 1;}
}
