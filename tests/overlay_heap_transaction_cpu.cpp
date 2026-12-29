// Owned heap identities and slot tokens only. No device, descriptor COM or renderer.
#include "d3d12_overlay_contract.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <new>
#include <string_view>
#include <vector>

namespace {
using ipa::overlay_contract::ensure_descriptor_heap;
constexpr UINT per_plane=12;
struct Token {
    unsigned id;
    unsigned& retired;
    Token(unsigned i,unsigned& r) : id(i),retired(r) {}
    ~Token() {++retired;}
};
using Heap=std::unique_ptr<Token>;
struct Slot {
    std::array<bool,2> ordinary_views{};
    unsigned retained_bitmap=0,retained_revision=0,retained_coverage=0;
    bool operator==(const Slot&) const=default;
};
struct AllocState { bool fail=false; unsigned attempts_rejected=0; };
template<class T>
struct OwnedAllocator {
    using value_type=T;
    AllocState* state=nullptr;
    OwnedAllocator()=default;
    explicit OwnedAllocator(AllocState* s) noexcept : state(s) {}
    template<class U> OwnedAllocator(const OwnedAllocator<U>& a) noexcept : state(a.state) {}
    T* allocate(std::size_t n) {
        if (state && state->fail) {++state->attempts_rejected;throw std::bad_alloc();}
        return std::allocator<T>{}.allocate(n);
    }
    void deallocate(T* q,std::size_t n) noexcept {std::allocator<T>{}.deallocate(q,n);}
    template<class U> bool operator==(const OwnedAllocator<U>& a) const noexcept {return state==a.state;}
};
struct SlotList {
    using value_type=Slot;
    AllocState allocation;
    std::vector<Slot,OwnedAllocator<Slot>> values{OwnedAllocator<Slot>(&allocation)};
    unsigned resize_attempts=0;
    void resize(std::size_t n) {++resize_attempts;values.resize(n);}
    bool matches(std::initializer_list<Slot> wanted) const {
        return std::equal(values.cbegin(),values.cend(),wanted.begin(),wanted.end());
    }
    auto begin() noexcept {return values.begin();}
    auto end() noexcept {return values.end();}
};
void require(bool okay,const char* reason) {
    if (!okay) throw std::runtime_error(reason);
}
template<class E,class Action>
bool catches(Action&& action,std::string_view message={}) {
    try { action(); }
    catch(const E& error) {return message.empty() || error.what()==message;}
    return false;
}

void baseline() {
    unsigned retired=0;
    Heap old=std::make_unique<Token>(41,retired);
    std::size_t capacity=24;
    SlotList slots;
    slots.values={{{true,true},7},{{true,false},9}};
    // Former order: resize, release the active heap, then a throwing Create.
    const auto create=[](UINT) -> Heap {throw std::runtime_error("simulated allocation failure");};
    const auto fail=[&]{
        slots.resize(3);
        old.reset();
        old=create(36);
        capacity=36;
        for (auto& slot:slots) slot.ordinary_views={};
    };
    require(catches<std::runtime_error>(fail,"simulated allocation failure"),"legacy negative control did not throw");
    require(!old && retired==1 && capacity==24 && slots.values.size()==3 &&
            slots.values.front().ordinary_views==std::array{true,true},"legacy cache inconsistency not reproduced");
    require(capacity>=2*per_plane,"same/smaller frame would not reuse stale capacity");
}

void run() {
    unsigned retired=0,created=0,requests=0;
    Heap heap;
    SlotList slots;
    std::size_t capacity=0;
    const auto make=[&](UINT n) {
        require(n>0 && n%per_plane==0,"creation received bad descriptor count");
        ++requests;
        return std::make_unique<Token>(++created,retired);
    };
    const auto ensure=[&](std::size_t count,auto&& f) {
        return ensure_descriptor_heap(count,per_plane,heap,capacity,slots,std::forward<decltype(f)>(f));
    };
    require(ensure(1,make) && heap && heap->id==1 && capacity==12 && slots.matches({Slot{}}) && !retired,
            "initial heap wrong");
    slots.values[0]={{true,true},70,701,19};
    require(ensure(2,make) && heap->id==2 && capacity==24 && retired==1 &&
            slots.matches({{{},70,701,19},{}}),
            "new heap did not invalidate surviving slot but retain bitmap");
    slots.values={{{true,true},70,701,19},{{true,false},90,901,37}};
    const auto before=slots.values;
    const auto* const old=heap.get();
    unsigned failures=0;
    const auto unchanged=[&] {
        require(heap.get()==old && capacity==24 && slots.values==before,"failure changed published heap/capacity/flags/bitmap");
    };

    const auto allocation_fail=[&](UINT need) -> Heap {
        unchanged();
        require(need==36,"allocator failpoint extent");
        ++requests;
        throw std::runtime_error("simulated allocation failure");
    };
    unsigned resizes=slots.resize_attempts;
    require(catches<std::runtime_error>([&]{ensure(3,allocation_fail);},"simulated allocation failure"),"allocator throw not propagated");
    unchanged();
    require(slots.resize_attempts==resizes && retired==1,"allocation failure touched slots or old heap");
    ++failures;
    const auto null_result=[&](UINT need) -> Heap {
        unchanged();
        require(need==36,"null failpoint extent");
        ++requests;
        return {};
    };
    require(catches<std::runtime_error>([&]{ensure(3,null_result);},"Create UIKit overlay SRV heap returned no heap"),
            "null heap not rejected");
    unchanged();
    require(slots.resize_attempts==resizes && retired==1,"null heap affected slots or former heap");
    ++failures;
    require(slots.values.capacity()<3,"test vector already has room for growth failpoint");
    slots.allocation.fail=true;
    require(catches<std::bad_alloc>([&]{ensure(3,make);}),"slot failpoint missing");
    unchanged();
    require(slots.resize_attempts==resizes+1 && retired==2 && requests==5 && slots.allocation.attempts_rejected==1,"failed slot growth did not retire only provisional heap");
    ++failures;

    // Previously provisioned capacity is still usable. This is a helper
    // transaction retry only, not a discarded D3D command list recovery test.
    slots.allocation.fail=false;
    const auto never=[&](UINT) -> Heap {throw std::runtime_error("unexpected allocation inside capacity");};
    require(!ensure(2,never),"same capacity reallocated");
    unchanged();
    require(!ensure(1,never) && heap.get()==old && capacity==24 &&
            slots.matches({before[0]}),"shrink lost still valid descriptor");
    require(!ensure(2,never) && slots.matches({before[0],{}}) && capacity==24,"regrowth below capacity reused a stale new slot");
    slots.values=before;
    require(ensure(3,make) && heap->id==4 && capacity==36 && retired==3 &&
            slots.matches({{{},70,701,19},{{},90,901,37},{}}),
            "successful retry failed to invalidate both tables without dropping bitmap payload");

    unsigned invalid=0;
    const auto before_bad=slots.values;
    resizes=slots.resize_attempts;
    for (const auto args:std::initializer_list<std::pair<std::size_t,UINT>>{
            {0,per_plane},{129,per_plane},{1,0},{2,(std::numeric_limits<UINT>::max)()}}) {
        require(catches<std::invalid_argument>([&]{
            ensure_descriptor_heap(args.first,args.second,heap,capacity,slots,never);
        },"invalid overlay descriptor heap extent"),"bad descriptor extent not rejected");
        ++invalid;
    }
    require(heap->id==4 && capacity==36 && slots.resize_attempts==resizes &&
            slots.values==before_bad && requests==6 && retired==3,"invalid sizes touched published state");

    // Repair a logically inconsistent missing handle without trusting stale count.
    heap.reset();
    require(retired==4 && capacity==36,"missing-handle setup");
    require(ensure(1,make) && heap->id==5 && capacity==12 && slots.matches({{{},70,701,19}}) &&
            requests==7,"stale capacity suppressed new heap allocation");
    std::printf("overlay-heap-cpu: old_lost_heap_with_stale_capacity=1 failed_steps=%u unchanged_published_state=3 retired_provisional=1 real_owned_vector_alloc_throw=1\n",failures);
    std::printf("overlay-heap-cpu: in_capacity_reuses=3 replacement_clears_both_flags=1 bitmap_payload_retained=1 bad_extents=%u missing_handle_recovers=1 device=0\n",invalid);
}
}
int main() {
    try {
        baseline();
        run();
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"overlay-heap-cpu failed: %s\n",e.what());
        return 1;
    }
}
