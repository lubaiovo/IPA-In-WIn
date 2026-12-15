// xnu-10002.81.5 mach/task.defs, arm64/machine_task.c machine_task_get_state.
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    natural_t state[ARM_DEBUG_STATE64_COUNT + 1];
    memset(state,0xa5,sizeof state);
    mach_msg_type_number_t n = ARM_DEBUG_STATE64_COUNT;
    if (task_get_state(mach_task_self(),ARM_DEBUG_STATE64,state,&n) || n!=130) return 1;
    for (unsigned i=0;i<n;++i) if (state[i]) return 2;
    if (state[n]!=0xa5a5a5a5) return 3;
    n = 129;
    if (task_get_state(mach_task_self(),ARM_DEBUG_STATE64,state,&n)!=KERN_INVALID_ARGUMENT) return 4;
    n = 131;
    if (task_get_state(mach_task_self(),ARM_DEBUG_STATE64,state,&n)!=KERN_INVALID_ARGUMENT) return 5;
    n = 130;
    if (task_get_state(mach_task_self(),ARM_THREAD_STATE64,state,&n)!=KERN_INVALID_ARGUMENT) return 6;
    puts("task_get_state: initial 130 words, short long wrong-flavor rejected");
    return 0;
}
