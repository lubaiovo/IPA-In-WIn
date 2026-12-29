// Purely simulated descriptor memory. No graphics device, DLL factory or renderer.
#include "d3d12_overlay_contract.h"

#include <array>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {
using namespace ipa::overlay_contract;
struct FakeResource { unsigned id; };
struct Write { FakeResource* src; SIZE_T address; bool valid; };
constexpr SIZE_T first=1009;
constexpr UINT stride=37;

void need(bool yes,const char* why) {
    if (!yes) throw std::runtime_error(why);
}

struct FakeTable {
    std::array<Write,texture_table_srvs> bank{};
    std::vector<Write> writes;
    void update(std::initializer_list<FakeResource*> live) {
        populate_texture_table(D3D12_CPU_DESCRIPTOR_HANDLE{first},stride,live,
                               [&](FakeResource* resource,const D3D12_SHADER_RESOURCE_VIEW_DESC* view,
                                   D3D12_CPU_DESCRIPTOR_HANDLE where) {
            const auto index=(where.ptr-first)/stride;
            need(index<bank.size() && first+index*stride==where.ptr,"wrong fake descriptor address");
            if (resource) {
                need(!view,"live texture lost default view behavior");
            } else {
                need(view && view->Format==DXGI_FORMAT_R8G8B8A8_UNORM &&
                     view->ViewDimension==D3D12_SRV_DIMENSION_TEXTURE2D &&
                     view->Shader4ComponentMapping==D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING &&
                     view->Texture2D.MostDetailedMip==0 && view->Texture2D.MipLevels==1 &&
                     view->Texture2D.PlaneSlice==0 && view->Texture2D.ResourceMinLODClamp==0,
                     "null tail is not a valid Texture2D default");
            }
            const Write entry{resource,where.ptr,true};
            bank[index]=entry;
            writes.push_back(entry);
        });
    }
    void exact(FakeResource* a,FakeResource* b,FakeResource* c) const {
        const std::array want{a,b,c};
        for(std::size_t i=0;i<bank.size();++i) {
            need(bank[i].valid && bank[i].src==want[i] && bank[i].address==first+i*stride,
                 "missing or stale slot survived a published table");
        }
    }
};

void fresh_and_reused() {
    FakeResource a{1},b{2},c{3},d{4};
    FakeTable one,two,three;
    one.update({&a}); one.exact(&a,nullptr,nullptr);
    two.update({&a,&b}); two.exact(&a,&b,nullptr);
    three.update({&a,&b,&c}); three.exact(&a,&b,&c);
    for(const auto* table:{&one,&two,&three}) need(table->writes.size()==3,"not exactly one complete table write");
    three.update({&d,&c}); three.exact(&d,&c,nullptr);
    three.update({&b}); three.exact(&b,nullptr,nullptr);
    need(three.writes.size()==9 && three.writes[5].src==nullptr &&
         three.writes[7].src==nullptr && three.writes[8].src==nullptr,"stale live tail not cleared");
}

void preflight() {
    FakeResource a{1};
    unsigned n=0;
    const auto record=[&](FakeResource*,const D3D12_SHADER_RESOURCE_VIEW_DESC*,D3D12_CPU_DESCRIPTOR_HANDLE){++n;};
    const auto reject=[&](SIZE_T base,UINT pitch,std::initializer_list<FakeResource*> live) {
        bool threw=false;
        try {populate_texture_table(D3D12_CPU_DESCRIPTOR_HANDLE{base},pitch,live,record);}
        catch(const std::invalid_argument&){threw=true;}
        need(threw&&n==0,"invalid input reached writer");
    };
    constexpr auto max_handle=(std::numeric_limits<SIZE_T>::max)();
    reject(first,stride,{});
    reject(first,stride,{&a,&a,&a,&a});
    reject(first,stride,{&a,nullptr});
    reject(first,0,{&a});
    reject(0,stride,{&a});
    reject(max_handle-2*stride+1,stride,{&a,&a,&a});
    SIZE_T end=0;
    populate_texture_table(D3D12_CPU_DESCRIPTOR_HANDLE{max_handle-2*stride},stride,{&a},
        [&](FakeResource*,const D3D12_SHADER_RESOURCE_VIEW_DESC*,D3D12_CPU_DESCRIPTOR_HANDLE where) {
            ++n;
            end=where.ptr;
        });
    need(n==3&&end==max_handle,"inclusive safe address boundary rejected");
}
} // namespace

int main() {
    try {
        fresh_and_reused();
        preflight();
        std::puts("overlay-srv-cpu: fresh_tables=3 replacements=2 real_slots=9 null_slots=6 stale_tails_cleared=1");
        std::puts("overlay-srv-cpu: bad_preflights=6 writes_on_bad=0 exact_max_handle=1 device=0");
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"overlay-srv-cpu failed: %s\n",e.what());
        return 1;
    }
}
