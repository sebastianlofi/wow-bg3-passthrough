// sys/mman.h for the Windows builds: anonymous private pages and their protection, as the shared files use them
// (pages for small pieces of code the plugin writes: read-write first, then read-execute).
#ifndef WOWBG3_WIN_SYS_MMAN_H
#define WOWBG3_WIN_SYS_MMAN_H
#include "../wowbg3_posix.h"
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_PRIVATE 2
#define MAP_ANONYMOUS 0x20
#define MAP_FAILED ((void*)-1)
static inline DWORD wowbg3_page_protect(int prot) {
    if (prot & PROT_EXEC) return (prot & PROT_WRITE) ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    if (prot & PROT_WRITE) return PAGE_READWRITE;
    return (prot & PROT_READ) ? PAGE_READONLY : PAGE_NOACCESS;
}
// Only anonymous private memory (fd -1), at an address of the system's choosing or near `addr` if it is free.
static inline void* mmap(void* addr, size_t len, int prot, int flags, int fd, int64_t off) {
    (void)off;
    if (fd != -1 || !(flags & MAP_ANONYMOUS)) return MAP_FAILED;
    void* p = VirtualAlloc(addr, len, MEM_RESERVE | MEM_COMMIT, wowbg3_page_protect(prot));
    if (!p && addr) p = VirtualAlloc(NULL, len, MEM_RESERVE | MEM_COMMIT, wowbg3_page_protect(prot));
    return p ? p : MAP_FAILED;
}
static inline int munmap(void* addr, size_t len) { (void)len; return VirtualFree(addr, 0, MEM_RELEASE) ? 0 : -1; }
static inline int mprotect(void* addr, size_t len, int prot) {
    DWORD old;
    if (!VirtualProtect(addr, len, wowbg3_page_protect(prot), &old)) return -1;
    if (prot & PROT_EXEC) FlushInstructionCache(GetCurrentProcess(), addr, len);
    return 0;
}
#endif
