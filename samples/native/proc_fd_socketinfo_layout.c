// Compile against XNU 10002.81.5 bsd/sys/proc_info.h and the iPhoneOS SDK.
// These assertions pin the arm64 ABI independently of the runtime's opaque
// output buffer. They deliberately do not synthesize socket field values.
#include <stddef.h>
#include <stdio.h>
#include <sys/proc_info.h>

_Static_assert(sizeof(struct proc_fileinfo) == 24, "proc_fileinfo ABI size");
_Static_assert(_Alignof(struct proc_fileinfo) == 8, "proc_fileinfo ABI alignment");
_Static_assert(sizeof(struct socket_info) == 768, "socket_info ABI size");
_Static_assert(_Alignof(struct socket_info) == 8, "socket_info ABI alignment");
_Static_assert(sizeof(struct socket_fdinfo) == 792, "socket_fdinfo ABI size");
_Static_assert(_Alignof(struct socket_fdinfo) == 8, "socket_fdinfo ABI alignment");
_Static_assert(PROC_PIDFDSOCKETINFO_SIZE == 792, "socket-info flavor size");
_Static_assert(offsetof(struct socket_info, soi_so) == 136, "soi_so ABI offset");
_Static_assert(offsetof(struct socket_info, soi_pcb) == 144, "soi_pcb ABI offset");
_Static_assert(offsetof(struct socket_info, soi_rcv) == 184, "soi_rcv ABI offset");
_Static_assert(offsetof(struct socket_info, soi_snd) == 208, "soi_snd ABI offset");
_Static_assert(offsetof(struct socket_info, soi_proto) == 240, "soi_proto ABI offset");

int main(void) {
    printf("proc_fileinfo=%zu/%zu socket_info=%zu/%zu socket_fdinfo=%zu/%zu flavor=%zu\n",
           sizeof(struct proc_fileinfo), _Alignof(struct proc_fileinfo),
           sizeof(struct socket_info), _Alignof(struct socket_info),
           sizeof(struct socket_fdinfo), _Alignof(struct socket_fdinfo),
           PROC_PIDFDSOCKETINFO_SIZE);
    printf("offsets soi_so=%zu soi_pcb=%zu soi_rcv=%zu soi_snd=%zu soi_proto=%zu\n",
           offsetof(struct socket_info, soi_so), offsetof(struct socket_info, soi_pcb),
           offsetof(struct socket_info, soi_rcv), offsetof(struct socket_info, soi_snd),
           offsetof(struct socket_info, soi_proto));
    return 0;
}
