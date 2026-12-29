// Owned RGBA bytes and simulated frame events. No renderer, device or window.
#include "d3d12_overlay_contract.h"
#include "d3d12_surface.h"

#include <cstdio>
#include <initializer_list>
#include <string_view>
#include <type_traits>
#include <vector>

namespace {
using ipa::WindowOverlay;
using ipa::overlay_contract::PresentOverlayPlanes;
using ipa::overlay_contract::preflight_overlay_planes;
using Prepared=PresentOverlayPlanes<WindowOverlay>;
static_assert(!std::is_default_constructible_v<Prepared>);
static_assert(!std::is_constructible_v<Prepared,std::span<const WindowOverlay>>);

enum class Event { surface_change, base_copy, signal, restore, record, overlay_plane, submit };
enum class Base { fresh, retained };
using Events=std::vector<Event>;
void require(bool okay,const char* why) { if (!okay) throw std::runtime_error(why); }
struct Recorder {
    Events events;
    bool recording=false;
    unsigned published=0;
    void begin(Base base) {
        if (recording) throw std::logic_error("surface frame already recording");
        events.push_back(Event::surface_change);
        if (base==Base::fresh) {
            events.push_back(Event::base_copy);
            events.push_back(Event::signal);
        } else events.push_back(Event::restore);
        events.push_back(Event::record);
        recording=true;
    }
    void blend(std::span<const WindowOverlay> layers) {
        for (const auto& layer:layers) {
            if (layer.masked && !layer.backdrop && (!layer.texture || layer.rgba.empty()))
                throw std::invalid_argument("masked UIKit overlay plane");
            events.push_back(Event::overlay_plane);
            ++published;
        }
    }
    void submit() {
        require(recording,"submit without record");
        events.push_back(Event::submit);
        recording=false;
    }
};
template<class Fn>
bool rejects(Fn&& run,std::string_view wanted) {
    try { run(); }
    catch (const std::invalid_argument& e) { return e.what()==wanted; }
    return false;
}

// Source-order model of old path. The real GPU work is never requested here.
void old_order(Recorder& f,Base route,const WindowOverlay* root) {
    f.begin(route);
    if (root && (root->texture || !root->rgba.empty() || !root->layers.empty())) {
        if (!root->revision) throw std::invalid_argument("invalid UIKit overlay");
        f.blend(preflight_overlay_planes(*root));
    }
    f.submit();
}

void present(Recorder& f,Base route,const WindowOverlay* root) {
    const auto checked=Prepared::check(root);
    f.begin(route);
    if (!checked.empty()) f.blend(checked.planes());
    f.submit();
}

Events expected(Base route,unsigned planes,bool terminal) {
    Events sequence{Event::surface_change};
    if (route==Base::fresh) {
        sequence.push_back(Event::base_copy);
        sequence.push_back(Event::signal);
    } else sequence.push_back(Event::restore);
    sequence.push_back(Event::record);
    for (unsigned i=0;i<planes;++i) sequence.push_back(Event::overlay_plane);
    if (terminal) sequence.push_back(Event::submit);
    return sequence;
}

WindowOverlay bitmap(UINT w,UINT h) {
    WindowOverlay layer;
    layer.width=w;
    layer.height=h;
    layer.rgba.assign(std::size_t(w)*h*4,0x5a);
    layer.revision=11;
    layer.bitmap_revision=19;
    return layer;
}
void invalid_and_retry() {
    unsigned trials=0,legacy_retry_blocked=0,legacy_published=0;
    for (const auto route:{Base::fresh,Base::retained}) {
        for (unsigned kind=0;kind<3;++kind) {
            WindowOverlay value;
            value.revision=kind==1 ? 0 : 21;
            value.layers={bitmap(1,2),bitmap(2,1)};
            const auto why=kind==0 ? "UIKit overlay bitmap size" :
                          kind==1 ? "invalid UIKit overlay" : "masked UIKit overlay plane";
            if (!kind) value.layers.back().rgba.pop_back();
            if (kind==2) value.layers.back().masked=true;
            Recorder old_model,corrected;
            require(rejects([&]{old_order(old_model,route,&value);},why),"old-order negative failed");
            const unsigned old_count=kind==2 ? 1 : 0;
            require(old_model.recording && old_model.published==old_count &&
                    old_model.events==expected(route,old_count,false),"old-order effects no longer reproduced");
            legacy_published+=old_model.published;
            require(rejects([&]{present(corrected,route,&value);},why),"checked negative failed");
            require(corrected.events.empty() && !corrected.recording && !corrected.published,
                    "invalid overlay touched frame state");

            value.revision=21;
            value.layers.back()=bitmap(2,1);
            const auto view=Prepared::check(&value);
            require(view.planes().size()==2 && view.planes().data()==value.layers.data(),
                    "checked view copied or reordered planes");
            bool stuck=false;
            try { old_order(old_model,route,&value); }
            catch (const std::logic_error& e) { stuck=std::string_view(e.what())=="surface frame already recording"; }
            require(stuck,"old-order retry negative control did not reproduce");
            ++legacy_retry_blocked;
            present(corrected,route,&value);
            require(corrected.events==expected(route,2,true) && !corrected.recording && corrected.published==2,
                    "corrected frame did not record and submit exactly once");
            ++trials;
        }
    }
    std::printf("present-preflight-cpu: invalid_trials=%u base_copy_routes=3 retained_routes=3 old_retry_blocked=%u old_prior_plane_publications=%u fixed_invalid_mutations=0 fixed_retries=6\n",
                trials,legacy_retry_blocked,legacy_published);
}

struct Tokens {
    unsigned revision=0;
    bool texture=false,masked=false,backdrop=false;
    UINT width=0,height=0;
    std::vector<unsigned char> rgba;
    std::vector<Tokens> layers;
};
void preservation() {
    WindowOverlay empty;
    empty.width=7; empty.height=6; // irrelevant CPU dimensions with empty payload
    for (const auto route:{Base::fresh,Base::retained}) {
        for (const WindowOverlay* p:std::initializer_list<const WindowOverlay*>{nullptr,&empty}) {
            Recorder ok;
            present(ok,route,p);
            require(ok.events==expected(route,0,true),"base-only selection changed");
        }
    }
    auto lone=bitmap(2,1);
    const auto single=Prepared::check(&lone);
    require(single.planes().size()==1 && single.planes().data()==&lone,"legacy single bitmap selection changed");
    using TokenBatch=PresentOverlayPlanes<Tokens>;
    Tokens gpu;
    gpu.revision=2; gpu.texture=true;
    require(TokenBatch::check(&gpu).planes().data()==&gpu,"texture-only token changed");
    gpu.masked=true;
    require(rejects([&]{(void)TokenBatch::check(&gpu);},"masked UIKit overlay plane"),"mask without RGBA accepted");
    gpu.width=1; gpu.height=1; gpu.rgba.assign(4,0);
    require(TokenBatch::check(&gpu).planes().data()==&gpu,"valid mask token rejected");
    gpu.backdrop=true; gpu.texture=false;
    require(TokenBatch::check(&gpu).planes().data()==&gpu,"backdrop precedence changed");
    // Synthetic count limit guards the presentation boundary too.
    lone.layers.resize(129);
    require(rejects([&]{(void)Prepared::check(&lone);},"too many UIKit overlay planes"),"plane limit bypassed");
    std::puts("present-preflight-cpu: base_only=4 single=1 texture_token=1 valid_mask_token=1 mask_missing_rgba=1 backdrop_precedence=1 plane_limit=1 renderer_device=0");
}
} // namespace

int main() {
    try {
        invalid_and_retry();
        preservation();
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr,"present-preflight-cpu failed: %s\n",e.what());
        return 1;
    }
}
