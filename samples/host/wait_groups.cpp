#include "wait_set.h"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace {
struct Group {
    unsigned checked = 0;
};

bool run(unsigned group_count, bool prewake) {
    constexpr unsigned per_group = 3, ungrouped_count = 3;
    ipa::WaitSet waitset;
    std::mutex mutex;
    std::condition_variable parked_changed;
    std::vector<Group> groups(group_count);
    std::vector<std::jthread> threads;
    const unsigned expected_parked = group_count * per_group + ungrouped_count;
    unsigned parked = 0, ungrouped_checked = 0;
    bool ready = false, count_notifications = false;

    const auto worker = [&](Group* group) {
        std::unique_lock lock(mutex);
        ++parked;
        parked_changed.notify_one();
        auto predicate = [&] {
            if (count_notifications) ++(group ? group->checked : ungrouped_checked);
            return ready;
        };
        if (group) {
            waitset.wait_any(lock, group, predicate);
            waitset.notify_any(group); // hand off to still blocked siblings
        } else {
            waitset.wait(lock, predicate);
        }
    };
    threads.reserve(expected_parked);
    for (auto& group : groups)
        for (unsigned n = 0; n < per_group; ++n)
            threads.emplace_back(worker, &group);
    for (unsigned n = 0; n < ungrouped_count; ++n)
        threads.emplace_back(worker, nullptr);

    std::unique_lock lock(mutex);
    parked_changed.wait(lock, [&] { return parked == expected_parked; });
    ready = true;
    if (prewake)
        for (auto& group : groups) waitset.notify_any(&group);
    const unsigned expected_per_group = prewake ? 0 : 1;
    const auto checks = [&] {
        unsigned total = ungrouped_checked;
        for (const auto& group : groups) total += group.checked;
        return total;
    };
    count_notifications = true;
    waitset.notify_all();
    const auto first = checks();
    const bool per_group_ok = std::all_of(groups.begin(), groups.end(),
        [&](const Group& group) { return group.checked == expected_per_group; });
    const bool ungrouped_ok = ungrouped_checked == ungrouped_count;
    waitset.notify_all(); // keep the mutex so none of the first wakes can be consumed
    const auto second = checks();
    count_notifications = false;
    lock.unlock();
    for (auto& thread : threads) thread.join();

    const unsigned expected = group_count * expected_per_group + ungrouped_count;
    const bool pass = per_group_ok && ungrouped_ok && first == expected && first == second;
    std::printf("groups=%u pending=%d expected=%u first=%u second=%u %s\n",
                group_count, int(prewake), expected, first, second, pass ? "PASS" : "FAIL");
    return pass;
}
} // namespace

int main() {
    bool pass = true;
    for (unsigned groups : {1u, 8u, 9u, 12u})
        for (bool prewake : {false, true})
            pass = run(groups, prewake) && pass;
    if (pass) std::puts("WaitSet group coalescing: 8 cases, no extra notification");
    return pass ? 0 : 1;
}
