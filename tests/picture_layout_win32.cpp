// Only private, never-shown Win32 objects in this process. No OS input,
// cursor, focus, capture, foreground window, display capture or GPU calls.
#include <Windows.h>
#include "picture_layout.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <stdexcept>

namespace {
using ipa::MouseContact;
using ipa::PointerViewport;

constexpr auto klass=L"IPAOwnedHiddenPlacementS325";
constexpr UINT placement_flags=SWP_NOACTIVATE|SWP_NOZORDER;

void require(bool condition,const char* detail) {
    if (!condition) throw std::runtime_error(detail);
}
bool equal(PointerViewport a,PointerViewport b) noexcept {
    return a.left==b.left && a.top==b.top && a.right==b.right && a.bottom==b.bottom;
}
PointerViewport view(RECT r) noexcept {
    return {int(r.left),int(r.top),int(r.right),int(r.bottom)};
}
int width(PointerViewport a) noexcept { return a.right-a.left; }
int height(PointerViewport a) noexcept { return a.bottom-a.top; }

struct Observation {
    PointerViewport* published=nullptr;
    PointerViewport previous{};
    unsigned before=0, after=0;
    bool armed=false, no_early_publication=true;
};

LRESULT CALLBACK observe_layout(HWND own,UINT message,WPARAM wp,LPARAM lp) noexcept {
    const auto o=reinterpret_cast<Observation*>(GetWindowLongPtrW(own,GWLP_USERDATA));
    if (o && o->armed && (message==WM_WINDOWPOSCHANGING || message==WM_WINDOWPOSCHANGED)) {
        if (message==WM_WINDOWPOSCHANGING) ++o->before;
        else ++o->after;
        o->no_early_publication &= equal(*o->published,o->previous);
    }
    return DefWindowProcW(own,message,wp,lp);
}

struct FixtureClass {
    HINSTANCE module=GetModuleHandleW(nullptr);
    FixtureClass() {
        require(module!=nullptr,"current process module unavailable");
        WNDCLASSW w{};
        w.lpfnWndProc=observe_layout;
        w.hInstance=module;
        w.lpszClassName=klass;
        require(RegisterClassW(&w)!=0,"could not register private window class");
    }
    ~FixtureClass() { UnregisterClassW(klass,module); }
    FixtureClass(const FixtureClass&)=delete;
    FixtureClass& operator=(const FixtureClass&)=delete;
};

struct OwnWindow {
    HWND h;
    bool& destroyed;
    OwnWindow(HINSTANCE module,DWORD ex,DWORD style,int x,int y,int w,int ht,HWND owner,bool& closed)
        : h(CreateWindowExW(ex,klass,L"Owned hidden s325 fixture",style,x,y,w,ht,owner,nullptr,module,nullptr)),
          destroyed(closed) {
        require(h!=nullptr,"could not create private hidden fixture");
    }
    ~OwnWindow() { destroyed=DestroyWindow(h)!=FALSE; }
    OwnWindow(const OwnWindow&)=delete;
    OwnWindow& operator=(const OwnWindow&)=delete;
};

void is_own_hidden(HWND h) {
    DWORD pid=0;
    require(GetWindowThreadProcessId(h,&pid)==GetCurrentThreadId() && pid==GetCurrentProcessId() &&
            (GetWindowLongPtrW(h,GWL_STYLE)&WS_VISIBLE)==0 && !IsWindowVisible(h),
            "fixture must still be hidden and owned by this process/thread");
}

PointerViewport parent_coords(HWND parent,HWND child) {
    RECT client{};
    require(GetClientRect(child,&client)!=FALSE,"child client query failed");
    POINT a{client.left,client.top}, b{client.right,client.bottom};
    require(ClientToScreen(child,&a) && ClientToScreen(child,&b) &&
            ScreenToClient(parent,&a) && ScreenToClient(parent,&b),"owned client mapping failed");
    return {int(a.x),int(a.y),int(b.x),int(b.y)};
}

PointerViewport parent_fit(HWND parent,int bar,double screen,double drawable) {
    RECT bounds{};
    require(GetClientRect(parent,&bounds)!=FALSE,"hidden parent client query failed");
    return ipa::fit_picture_viewport(int(bounds.right),int(bounds.bottom),bar,screen,drawable);
}

void test_owner(bool& parent_closed,bool& child_closed) {
    PointerViewport published{};
    Observation obs{&published};
    const FixtureClass klass_reg;
    const OwnWindow parent(klass_reg.module,WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE,WS_POPUP,73,59,240,340,nullptr,parent_closed);
    const OwnWindow child(klass_reg.module,WS_EX_NOPARENTNOTIFY,WS_CHILD,0,0,1,1,parent.h,child_closed);
    require(GetParent(child.h)==parent.h,"expected owned private child");
    is_own_hidden(parent.h);
    is_own_hidden(child.h);
    SetLastError(ERROR_SUCCESS);
    const auto ptr=SetWindowLongPtrW(child.h,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(&obs));
    require(ptr==0 && GetLastError()==ERROR_SUCCESS,"could not attach probe to owned child");

    unsigned publications=0, calls=0, child_reads=0, real_callbacks=0, real_success=0;
    const auto publish=[&](PointerViewport v) { ++publications; published=v; };
    const auto child_view=[&] {
        return ipa::pointer_input_view(published,true,[&]{
            ++child_reads;
            RECT r{};
            require(GetClientRect(child.h,&r)!=FALSE,"owned child dimensions unavailable");
            return view(r);
        });
    };
    const auto place=[&](PointerViewport result) {
        ++calls;
        obs.previous=published;
        obs.before=0; obs.after=0; obs.no_early_publication=true; obs.armed=true;
        const BOOL ok=SetWindowPos(child.h,nullptr,result.left,result.top,width(result),height(result),placement_flags);
        obs.armed=false;
        require(ok!=FALSE && obs.no_early_publication && obs.before>0 && obs.after>0,
                "real synchronous child notification did not see the old viewport");
        ++real_success;
        real_callbacks+=obs.before+obs.after;
        return true;
    };
    auto fit=parent_fit(parent.h,20,.75,4.0/3);
    require(equal(fit,{0,90,240,270}) && ipa::place_picture_viewport(fit,place,publish) &&
            equal(published,fit) && equal(parent_coords(parent.h,child.h),fit),"first real child layout");
    auto local=child_view();
    require(equal(local,{0,0,240,180}),"child-local rectangle must use child coordinates");

    constexpr std::array<std::uint8_t,12> authored{
        9,29,52,78, 101,120,147,173, 191,209,231,249
    };
    const auto sample=[&](const ipa::PointerContact& contact) {
        const auto x=static_cast<unsigned>(contact.x*4);
        const auto y=static_cast<unsigned>(contact.y*3);
        require(x<4 && y<3,"synthetic point did not hit an authored cell");
        return authored[y*4+x];
    };
    POINT point{fit.left+90,fit.top+75};
    require(ClientToScreen(parent.h,&point) && ScreenToClient(child.h,&point) &&
            point.x==90 && point.y==75,"parent point did not map to child-local");
    ipa::PointerContact pointer;
    unsigned synthetic_acquire=0;
    const auto local_only=[&]() noexcept { ++synthetic_acquire; return true; };
    require(pointer.apply(MouseContact::Down,local,local.right,0,local_only)==0 &&
            synthetic_acquire==0,"exclusive child right edge emitted a Down");
    require(pointer.apply(MouseContact::Down,local,int(point.x),int(point.y),local_only)==IPAPointerDown &&
            synthetic_acquire==1 && sample(pointer)==120,"owned synthetic Down");
    require(pointer.apply(MouseContact::Move,local,-10,195,local_only)==IPAPointerMove &&
            pointer.x<0 && pointer.y>1,"outside synthetic drag should keep a contact");
    require(pointer.apply(MouseContact::Up,local,210,150,local_only)==IPAPointerUp &&
            !pointer.dragging && sample(pointer)==249,"owned synthetic Up");

    require(SetWindowPos(parent.h,nullptr,0,0,321,241,placement_flags|SWP_NOMOVE)!=FALSE,
            "could not resize owned hidden parent");
    fit=parent_fit(parent.h,21,4.0/3,.75);
    require(equal(fit,{78,21,243,241}) && ipa::place_picture_viewport(fit,place,publish) &&
            equal(published,fit) && equal(parent_coords(parent.h,child.h),fit),"real fit after resize");
    local=child_view();
    require(equal(local,{0,0,165,220}),"resized hidden child client rectangle");
    require(pointer.apply(MouseContact::Down,local,80,100,local_only)==IPAPointerDown,"second local Down");

    unsigned actual_invalid_handle=0;
    const auto refuses=[&](PointerViewport next) {
        ++calls;
        SetLastError(ERROR_SUCCESS);
        // nullptr is not any other person's HWND; there is no real target.
        const BOOL ok=SetWindowPos(nullptr,nullptr,next.left,next.top,width(next),height(next),placement_flags);
        if (!ok && GetLastError()==ERROR_INVALID_WINDOW_HANDLE) ++actual_invalid_handle;
        return ok!=FALSE;
    };
    require(!ipa::place_picture_viewport(fit,refuses,publish) && actual_invalid_handle==1 &&
            !published.valid() && !child_view().valid() && child_reads==2 &&
            equal(parent_coords(parent.h,child.h),fit),"real failed placement did not clear the stale child gate");

    ipa::PointerLayoutLoss loss;
    require(loss.defer(pointer) && !loss.defer(pointer),"synthetic cancellation was not latched");
    const auto restored=parent_fit(parent.h,21,1.0,1.0);
    require(ipa::place_picture_viewport(restored,place,publish) &&
            equal(published,restored) && equal(parent_coords(parent.h,child.h),restored) &&
            child_view().valid() && child_reads==3,"real restore placement");
    unsigned cancelled=0, released=0;
    const auto on_cancel=[&](unsigned phase) {
        require(phase==IPAPointerCancel && !loss.pending && !pointer.dragging,"cancel timing");
        ++cancelled;
    };
    const auto local_release=[&] { require(cancelled==1,"release before cancel"); ++released; };
    loss.finish(pointer,on_cancel,local_release);
    loss.finish(pointer,on_cancel,local_release);
    require(cancelled==1 && released==1,"duplicate local cancellation/release");

    const auto invalid=parent_fit(parent.h,241,1.0,1.0);
    require(!ipa::place_picture_viewport(invalid,place,publish) && calls==4 && publications==5 &&
            !published.valid() && child_reads==3 &&
            equal(parent_coords(parent.h,child.h),restored),"invalid geometry called a Win32 placement or reused stale child");
    const auto blocked=child_view();
    require(!blocked.valid() && child_reads==3 && pointer.apply(MouseContact::Down,blocked,0,0,local_only)==0,
            "invalid hidden geometry should not read old child or emit a Down");
    is_own_hidden(parent.h);
    is_own_hidden(child.h);
    require(real_success==3 && real_callbacks>=6 && synthetic_acquire==2,"incomplete fixture");
    std::printf("hidden-placement: own_hwnds=2 placements_ok=3 notifications=%u failed_null_hwnd=1 invalid_skipped=1\n",
                real_callbacks);
    std::puts("hidden-placement: parent_to_child=ok local_samples=120,249 stale_reads=0 cancel_release=1 no_system_input=1");
}
} // namespace

int main() {
    try {
        bool parent_closed=false,child_closed=false;
        test_owner(parent_closed,child_closed);
        require(parent_closed && child_closed,"an owned hidden window did not close");
        std::puts("hidden-placement: private fixture destroyed; no user window, GPU or IPA");
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"hidden-placement fixture: %s\n",e.what());
        return 1;
    }
}
