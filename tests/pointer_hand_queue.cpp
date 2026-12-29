#include "pointer_motion_queue.h"
#include "touch_screen.h"
#include <cassert>
#include <cstdio>

using namespace ipa;
int main() {
    for (auto policy : {PointerBacklog::PreserveTail, PointerBacklog::CompactOldMotion, PointerBacklog::CompactBeforeEnd}) {
        TouchScreen screen;
        std::deque<IPAPointerEvent> queue;
        auto emit = [&](IPAPointerEvent event) { enqueue_pointer_sample(queue,event,policy); };
        auto point = [&](unsigned id, unsigned phase, double x) {
            screen.update(id,{x,.4,0,0,0,phase},emit);
        };
        for (int pass = 0; pass < 3; ++pass) {
            point(11,IPAPointerDown,.3);
            point(22,IPAPointerDown,.7);
            for (int i=1; i<=600; ++i) {
                point((i&1) ? 11 : 22,IPAPointerMove,i/1000.);
                screen.sample(emit);
            }
            point(11,IPAPointerUp,.6);
            point(22,IPAPointerCancel,0);
            screen.cancel(emit);
            assert(!screen.active());
        }
        int n=0;
        IPAPointerEvent previous{};
        for (auto event:queue) {
            if (event.phase!=IPAPointerMove) {
                if (n%3==0) assert(event.phase==IPAPointerDown && event.reserved==3);
                if (n%3==1) {
                    assert(event.phase==IPAPointerUp && event.reserved==3);
                    assert(previous.phase==IPAPointerMove && previous.fingers[0].x==.599 && previous.fingers[1].x==.600);
                }
                if (n%3==2) assert(event.phase==IPAPointerCancel && event.reserved==2);
                ++n;
            }
            previous=event;
        }
        assert(n==9);
        printf("%d: %zu packets, %d boundaries\n",int(policy),queue.size(),n);
    }
}
