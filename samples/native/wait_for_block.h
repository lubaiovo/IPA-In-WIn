// After the worker's entry handshake, wait for the blocking call itself.
// Sample twice to avoid mistaking a short syscall on the way in for a wait.
#pragma once
#include <mach/mach.h>
#include <pthread.h>
#include <unistd.h>

static int wait_for_block(pthread_t worker) {
    int waiting = 0;
    for (int i = 0; i < 2000; ++i) {
        usleep(1000);
        thread_basic_info_data_t info;
        mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
        if (thread_info(pthread_mach_thread_np(worker), THREAD_BASIC_INFO, (thread_info_t)&info, &count))
            return 0;
        if (info.run_state == TH_STATE_WAITING) {
            if (waiting) return 1;
            waiting = 1;
        } else waiting = 0;
    }
    return 0;
}
