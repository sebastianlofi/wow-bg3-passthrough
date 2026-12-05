// pthread.h for the Windows builds of the plugins: the calls the shared files make, over Windows' own slim locks,
// condition variables and threads. Only what is used; a call that is not here fails to compile rather than doing
// something else. Mutexes and condition variables start as all zeros, as their static initialisers say.
#ifndef WOWBG3_WIN_PTHREAD_H
#define WOWBG3_WIN_PTHREAD_H
#include "wowbg3_posix.h"

typedef SRWLOCK pthread_mutex_t;
#define PTHREAD_MUTEX_INITIALIZER SRWLOCK_INIT
static inline int pthread_mutex_lock(pthread_mutex_t* m) { AcquireSRWLockExclusive(m); return 0; }
static inline int pthread_mutex_unlock(pthread_mutex_t* m) { ReleaseSRWLockExclusive(m); return 0; }
static inline int pthread_mutex_trylock(pthread_mutex_t* m) { return TryAcquireSRWLockExclusive(m) ? 0 : EBUSY; }

// A condition variable waits by the monotonic clock here always (what pthread_condattr_setclock asks for).
typedef CONDITION_VARIABLE pthread_cond_t;
typedef int pthread_condattr_t;
#define PTHREAD_COND_INITIALIZER CONDITION_VARIABLE_INIT
static inline int pthread_condattr_init(pthread_condattr_t* a) { *a = 0; return 0; }
static inline int pthread_condattr_setclock(pthread_condattr_t* a, int clock) { *a = clock; return 0; }
static inline int pthread_cond_init(pthread_cond_t* c, const pthread_condattr_t* a) { (void)a; InitializeConditionVariable(c); return 0; }
static inline int pthread_cond_signal(pthread_cond_t* c) { WakeConditionVariable(c); return 0; }
static inline int pthread_cond_broadcast(pthread_cond_t* c) { WakeAllConditionVariable(c); return 0; }
static inline int pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) { return SleepConditionVariableSRW(c, m, INFINITE, 0) ? 0 : EINVAL; }
// `until` is a time of the monotonic clock.
static inline int pthread_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m, const struct timespec* until) {
    struct timespec now;
    wowbg3_clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t ms = ((int64_t)until->tv_sec - now.tv_sec) * 1000 + (until->tv_nsec - now.tv_nsec) / 1000000;
    if (ms < 0) ms = 0;
    if (SleepConditionVariableSRW(c, m, (DWORD)ms, 0)) return 0;
    return GetLastError() == ERROR_TIMEOUT ? ETIMEDOUT : EINVAL;
}

typedef INIT_ONCE pthread_once_t;
#define PTHREAD_ONCE_INIT INIT_ONCE_STATIC_INIT
static BOOL CALLBACK wowbg3_once_run(PINIT_ONCE o, PVOID fn, PVOID* ctx) { (void)o; (void)ctx; ((void (*)(void))fn)(); return TRUE; }
static inline int pthread_once(pthread_once_t* o, void (*fn)(void)) { return InitOnceExecuteOnce(o, wowbg3_once_run, (PVOID)fn, NULL) ? 0 : EINVAL; }

typedef HANDLE pthread_t;
typedef struct { void* (*fn)(void*); void* arg; } wowbg3_thread_start;
static unsigned __stdcall wowbg3_thread_run(void* p) {
    wowbg3_thread_start s = *(wowbg3_thread_start*)p;
    free(p);
    s.fn(s.arg);
    return 0;
}
// Thread attributes are not used by the shared files (always NULL); a thread's return value is not read.
static inline int pthread_create(pthread_t* t, const void* attr, void* (*fn)(void*), void* arg) {
    (void)attr;
    wowbg3_thread_start* s = (wowbg3_thread_start*)malloc(sizeof *s);
    if (!s) return ENOMEM;
    s->fn = fn; s->arg = arg;
    const uintptr_t h = _beginthreadex(NULL, 0, wowbg3_thread_run, s, 0, NULL);
    if (!h) { free(s); return EAGAIN; }
    *t = (HANDLE)h;
    return 0;
}
// A name for the calling thread to keep and compare (its id; not a handle to wait on).
static inline pthread_t pthread_self(void) { return (pthread_t)(uintptr_t)GetCurrentThreadId(); }
static inline int pthread_detach(pthread_t t) { return CloseHandle(t) ? 0 : EINVAL; }
static inline int pthread_join(pthread_t t, void** ret) {
    if (ret) *ret = NULL;
    if (WaitForSingleObject(t, INFINITE) != WAIT_OBJECT_0) return EINVAL;
    CloseHandle(t);
    return 0;
}
#endif
