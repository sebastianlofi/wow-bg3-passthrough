// sys/uio.h for the Windows builds: process_vm_readv on this process, the read that cannot fault (a mapping may go
// away under it). Only the one-to-one form the shared files use.
#ifndef WOWBG3_WIN_SYS_UIO_H
#define WOWBG3_WIN_SYS_UIO_H
#include "../wowbg3_posix.h"
struct iovec { void* iov_base; size_t iov_len; };
static inline ssize_t process_vm_readv(pid_t pid, const struct iovec* local, unsigned long nl, const struct iovec* remote, unsigned long nr, unsigned long flags) {
    (void)pid; (void)flags;
    if (nl != 1 || nr != 1 || local->iov_len != remote->iov_len) return -1;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), remote->iov_base, local->iov_base, remote->iov_len, &got) ? (ssize_t)got : -1;
}
#endif
