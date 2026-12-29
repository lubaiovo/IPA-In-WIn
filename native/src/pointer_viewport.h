#pragma once
#include "../guest/shim/pointer_bridge.h"

namespace ipa {
enum class MouseContact { Down, Move, Up };
struct PointerViewport {
    int left=0,top=0,right=0,bottom=0;
    bool valid() const noexcept { return right>left && bottom>top; }
    bool contains(int x,int y) const noexcept { return x>=left && x<right && y>=top && y<bottom; }
};

inline bool usable_picture_client(bool queried, int width, int height, int bar) noexcept {
    return queried && width > 0 && height > bar;
}

template<class ReadChild>
PointerViewport pointer_input_view(PointerViewport fitted, bool child, ReadChild read_child) {
    if (!fitted.valid()) return {};
    return child ? read_child() : fitted;
}

// A host-side mouse contact only. The caller owns capture and timestamps.
// A lost viewport is not a reason to keep an already-started contact down.
struct PointerContact {
    double x=0,y=0;
    bool dragging=false;

    unsigned cancel() noexcept {
        if (!dragging) return 0;
        dragging=false;
        return IPAPointerCancel;
    }

    struct AssumeCapture { bool operator()() const noexcept { return true; } };
    template<class Capture=AssumeCapture>
    unsigned apply(MouseContact action,PointerViewport view,int client_x,int client_y,Capture acquire={})
        noexcept(noexcept(acquire())) {
        if (action==MouseContact::Down) {
            if (dragging || !view.valid() || !view.contains(client_x,client_y)) return 0;
            // SetCapture can synchronously notify the previously owning
            // window. No active guest contact exists until acquisition wins.
            if (!acquire()) return 0;
            dragging=true;
        } else if (!dragging) {
            return 0;
        }
        if (!view.valid()) return action==MouseContact::Up ? cancel() : 0;
        // Drag coordinates deliberately extend past the edge. Widen before
        // subtraction so a large or negative client coordinate stays defined.
        x=(double(client_x)-view.left)/(double(view.right)-view.left);
        y=(double(client_y)-view.top)/(double(view.bottom)-view.top);
        if (action==MouseContact::Down) return IPAPointerDown;
        if (action==MouseContact::Move) return IPAPointerMove;
        dragging=false;
        return IPAPointerUp;
    }
};

// A synchronous layout operation may invalidate geometry before it is safe to
// notify the guest. Preserve that loss even if another fit succeeds first.
struct PointerLayoutLoss {
    bool pending = false;

    bool defer(const PointerContact& contact) noexcept {
        if (!contact.dragging || pending) return false;
        pending = true;
        return true;
    }

    template<class Emit, class Release>
    void finish(PointerContact& contact, Emit emit, Release release) {
        pending = false;
        if (const auto phase = contact.cancel()) {
            emit(phase);
            release();
        }
    }
};
} // namespace ipa
