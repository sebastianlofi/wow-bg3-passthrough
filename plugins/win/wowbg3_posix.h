// wowbg3_posix.h: what the shared plugin files take from POSIX, on Windows. Included by every header of this folder,
// so a shared file gets it with its first system include. Each stand-in does what the POSIX call does for the way
// the shared files use it; where Windows has no such thing the comment says what happens instead.
#ifndef WOWBG3_WIN_POSIX_H
#define WOWBG3_WIN_POSIX_H
#include <windows.h>
// UTF-8 to and from Windows' wide names. Declared here as Windows declares them: a file that leaves the national
// language part of windows.h out (NONLS) still names its files in UTF-8.
#ifdef __cplusplus
extern "C" {
#endif
__declspec(dllimport) int __stdcall MultiByteToWideChar(UINT, DWORD, LPCCH, int, LPWSTR, int);
__declspec(dllimport) int __stdcall WideCharToMultiByte(UINT, DWORD, LPCWCH, int, LPSTR, int, LPCCH, LPBOOL);
#ifdef __cplusplus
}
#endif
// Windows' headers define these as empty words; the shared files use them as names.
#undef near
#undef far
#undef small
#undef interface
#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>

#ifndef CP_UTF8
#define CP_UTF8 65001  /* a file that leaves Windows' national language part out still names files in UTF-8 */
#endif
typedef int pid_t;
typedef int uid_t;
typedef int mode_t;
typedef intptr_t ssize_t;
#ifndef PATH_MAX
#define PATH_MAX 1024
#endif
#define O_CLOEXEC _O_NOINHERIT

// ---- files: bytes as they are (no text mode), UTF-8 names ----
static inline int wowbg3_wide(const char* s, wchar_t* w, int cap) { return MultiByteToWideChar(CP_UTF8, 0, s, -1, w, cap) > 0; }
static inline int wowbg3_open(const char* path, int flags, ...) {
    wchar_t w[PATH_MAX];
    if (!wowbg3_wide(path, w, PATH_MAX)) { errno = EINVAL; return -1; }
    return _wopen(w, flags | _O_BINARY, 0x0100 | 0x0080 /* owner read and write */);
}
#define open wowbg3_open
#define close _close
#define read _read
#define write _write
#define unlink _unlink
#define access _access
#define getpid _getpid
#ifndef R_OK
#define F_OK 0
#define W_OK 2
#define R_OK 4
#endif
// A read at an offset that leaves the file's own position alone.
static inline ssize_t pread(int fd, void* buf, size_t n, int64_t off) {
    OVERLAPPED o;
    DWORD got = 0;
    memset(&o, 0, sizeof o);
    o.Offset = (DWORD)off; o.OffsetHigh = (DWORD)((uint64_t)off >> 32);
    if (!ReadFile((HANDLE)_get_osfhandle(fd), buf, (DWORD)n, &got, &o)) return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
    return (ssize_t)got;
}
// A write at an offset that leaves the file's own position alone.
static inline ssize_t pwrite(int fd, const void* buf, size_t n, int64_t off) {
    OVERLAPPED o;
    DWORD put = 0;
    memset(&o, 0, sizeof o);
    o.Offset = (DWORD)off; o.OffsetHigh = (DWORD)((uint64_t)off >> 32);
    if (!WriteFile((HANDLE)_get_osfhandle(fd), buf, (DWORD)n, &put, &o)) return -1;
    return (ssize_t)put;
}
// Links are not followed apart on Windows: the folders are the mod's own, under the user's profile.
#define O_NOFOLLOW 0
// The size of a memory page (the one thing the shared files ask sysconf).
#define _SC_PAGESIZE 30
static inline long sysconf(int what) {
    SYSTEM_INFO i;
    if (what != _SC_PAGESIZE) return -1;
    GetSystemInfo(&i);
    return (long)i.dwPageSize;
}
#define fsync _commit
// A variable of this process: in the C runtime's copy (what getenv reads in every module of the process) and in
// Windows' own (what a child process is given).
static inline int setenv(const char* name, const char* value, int replace) {
    if (!replace && getenv(name)) return 0;
    SetEnvironmentVariableA(name, value);
    return _putenv_s(name, value) == 0 ? 0 : -1;
}
// rename() replaces the target in one step, as the shared files count on for the files they publish.
static inline int wowbg3_rename(const char* from, const char* to) {
    wchar_t a[PATH_MAX], b[PATH_MAX];
    if (!wowbg3_wide(from, a, PATH_MAX) || !wowbg3_wide(to, b, PATH_MAX)) { errno = EINVAL; return -1; }
    if (MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 0;
    errno = GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND ? ENOENT : EACCES;
    return -1;
}
#define rename wowbg3_rename
// A folder is the user's own by its place in their profile; there are no mode bits to set.
static inline int wowbg3_mkdir(const char* path, mode_t mode) {
    wchar_t w[PATH_MAX];
    (void)mode;
    if (!wowbg3_wide(path, w, PATH_MAX)) { errno = EINVAL; return -1; }
    if (CreateDirectoryW(w, NULL)) return 0;
    errno = GetLastError() == ERROR_ALREADY_EXISTS ? EEXIST : ENOENT;
    return -1;
}
#define mkdir wowbg3_mkdir
static inline int wowbg3_chmod(const char* path, mode_t mode) { (void)path; (void)mode; return 0; }
#define chmod wowbg3_chmod
static inline char* realpath(const char* path, char* out) {
    wchar_t w[PATH_MAX], full[PATH_MAX];
    if (!wowbg3_wide(path, w, PATH_MAX) || !GetFullPathNameW(w, PATH_MAX, full, NULL)) return NULL;
    if (GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) return NULL;
    if (!WideCharToMultiByte(CP_UTF8, 0, full, -1, out, PATH_MAX, NULL, NULL)) return NULL;
    for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
    return out;
}

// ---- stat with the modification time to the nanosecond ----
#ifndef S_IFMT
#define S_IFMT 0xF000
#define S_IFDIR 0x4000
#define S_IFREG 0x8000
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#endif
struct wowbg3_stat {
    unsigned st_mode;  // S_IFDIR or S_IFREG, with 0700: nobody else's bits
    uid_t st_uid;      // always the caller's (getuid)
    int64_t st_size;
    time_t st_mtime;
    struct timespec st_mtim;
};
static inline void wowbg3_stat_fill(struct wowbg3_stat* st, DWORD attr, uint64_t size, FILETIME t) {
    ULARGE_INTEGER u;
    u.LowPart = t.dwLowDateTime; u.HighPart = t.dwHighDateTime;
    u.QuadPart -= 116444736000000000ull;  // 1601 to 1970, in 100 ns
    st->st_mode = ((attr & FILE_ATTRIBUTE_DIRECTORY) ? S_IFDIR : S_IFREG) | 0700;
    st->st_uid = 0;
    st->st_size = (int64_t)size;
    st->st_mtim.tv_sec = (time_t)(u.QuadPart / 10000000ull);
    st->st_mtim.tv_nsec = (long)(u.QuadPart % 10000000ull) * 100;
    st->st_mtime = st->st_mtim.tv_sec;
}
static inline int wowbg3_stat(const char* path, struct wowbg3_stat* st) {
    wchar_t w[PATH_MAX];
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!wowbg3_wide(path, w, PATH_MAX) || !GetFileAttributesExW(w, GetFileExInfoStandard, &d)) { errno = ENOENT; return -1; }
    wowbg3_stat_fill(st, d.dwFileAttributes, ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow, d.ftLastWriteTime);
    return 0;
}
static inline int wowbg3_fstat(int fd, struct wowbg3_stat* st) {
    BY_HANDLE_FILE_INFORMATION d;
    if (!GetFileInformationByHandle((HANDLE)_get_osfhandle(fd), &d)) { errno = EBADF; return -1; }
    wowbg3_stat_fill(st, d.dwFileAttributes, ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow, d.ftLastWriteTime);
    return 0;
}
#define stat wowbg3_stat
#define fstat wowbg3_fstat
#define lstat wowbg3_stat  /* no links are followed apart: the folders are the mod's own */

// ---- time ----
#ifndef CLOCK_MONOTONIC
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1
#endif
static inline int wowbg3_clock_gettime(int clock, struct timespec* ts) {
    if (clock == CLOCK_MONOTONIC) {
        LARGE_INTEGER f, c;
        QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
        ts->tv_sec = (time_t)(c.QuadPart / f.QuadPart);
        ts->tv_nsec = (long)((c.QuadPart % f.QuadPart) * 1000000000ll / f.QuadPart);
    } else {
        FILETIME ft; ULARGE_INTEGER u;
        GetSystemTimePreciseAsFileTime(&ft);
        u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
        u.QuadPart -= 116444736000000000ull;
        ts->tv_sec = (time_t)(u.QuadPart / 10000000ull);
        ts->tv_nsec = (long)(u.QuadPart % 10000000ull) * 100;
    }
    return 0;
}
#define clock_gettime wowbg3_clock_gettime
static inline int nanosleep(const struct timespec* t, struct timespec* left) {
    (void)left;
    Sleep((DWORD)(t->tv_sec * 1000 + (t->tv_nsec + 999999) / 1000000));
    return 0;
}
static inline unsigned int usleep(unsigned int us) { Sleep((us + 999) / 1000); return 0; }
static inline unsigned int sleep(unsigned int s) { Sleep(s * 1000); return 0; }
// One user per Windows profile: the shared files ask only to tell their own folders from another user's.
static inline uid_t getuid(void) { return 0; }
#endif
