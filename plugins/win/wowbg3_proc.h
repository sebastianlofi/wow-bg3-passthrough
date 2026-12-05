// wowbg3_proc.h: child processes on Windows, for the launcher plugin: start one, ask it to stop, end it, see whether
// it is gone. Under the POSIX names the shared file uses, with what each means on Windows:
//   - a child is started in a job that ends with BG3's process (as PR_SET_PDEATHSIG does on Linux), with no window,
//     its output appended to its log, and nothing of BG3's open files;
//   - kill(pid, SIGTERM) asks it to stop: Windows has no such signal, so each child gets an event named in its
//     environment (WOWBG3_STOP_EVENT) that is set here; the mod's programs wait on it (tools/wowbg3_stop.py);
//   - kill(pid, SIGKILL) ends the child and everything it started (its own job); kill(pid, 0) asks whether it lives;
//     a negative pid (the child's process group) means the same child;
//   - waitpid(pid, &status, WNOHANG) says whether it has ended, with its exit code as a normal exit's.
#ifndef WOWBG3_WIN_PROC_H
#define WOWBG3_WIN_PROC_H
#include "wowbg3_posix.h"
#include <signal.h>

#ifndef SIGKILL
#define SIGKILL 9
#endif
#define WNOHANG 1
#define WIFEXITED(s) 1
#define WEXITSTATUS(s) (s)
#define WIFSIGNALED(s) 0
#define WTERMSIG(s) 0
#ifndef ECHILD
#define ECHILD 10
#endif

#define WOWBG3_MAX_PROCS 16
typedef struct { pid_t pid; HANDLE process, job, stop; } wowbg3_proc;
static wowbg3_proc g_wowbg3_procs[WOWBG3_MAX_PROCS];
static SRWLOCK g_wowbg3_procs_lock = SRWLOCK_INIT;
static HANDLE g_wowbg3_life_job;  // every child is in it; it closes with BG3's process, and they end with it

static wowbg3_proc* wowbg3_proc_find(pid_t pid) {
    if (pid < 0) pid = -pid;
    for (int i = 0; i < WOWBG3_MAX_PROCS; i++)
        if (g_wowbg3_procs[i].process && g_wowbg3_procs[i].pid == pid) return &g_wowbg3_procs[i];
    return NULL;
}
static void wowbg3_proc_forget(wowbg3_proc* p) {
    CloseHandle(p->process);
    if (p->job) CloseHandle(p->job);
    if (p->stop) CloseHandle(p->stop);
    memset(p, 0, sizeof *p);
}

static inline int kill(pid_t pid, int sig) {
    int r = 0;
    AcquireSRWLockExclusive(&g_wowbg3_procs_lock);
    wowbg3_proc* p = wowbg3_proc_find(pid);
    if (!p || WaitForSingleObject(p->process, 0) == WAIT_OBJECT_0) { errno = ESRCH; r = -1; }
    else if (sig == SIGKILL) { if (!(p->job ? TerminateJobObject(p->job, 137) : TerminateProcess(p->process, 137))) r = -1; }
    else if (sig != 0) { if (!p->stop || !SetEvent(p->stop)) r = -1; }
    ReleaseSRWLockExclusive(&g_wowbg3_procs_lock);
    return r;
}

static inline pid_t waitpid(pid_t pid, int* status, int options) {
    pid_t r = 0;
    AcquireSRWLockExclusive(&g_wowbg3_procs_lock);
    wowbg3_proc* p = wowbg3_proc_find(pid);
    if (!p) { errno = ECHILD; r = -1; }
    else if (WaitForSingleObject(p->process, (options & WNOHANG) ? 0 : INFINITE) == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(p->process, &code);
        if (status) *status = (int)code;
        r = p->pid;
        wowbg3_proc_forget(p);
    }
    ReleaseSRWLockExclusive(&g_wowbg3_procs_lock);
    return r;
}

// One argument as CreateProcess's command line wants it (the rules of CommandLineToArgvW).
static void wowbg3_quote(wchar_t** out, wchar_t* end, const wchar_t* a) {
    wchar_t* o = *out;
    if (o + 3 >= end) return;
    *o++ = L'"';
    for (const wchar_t* p = a;; p++) {
        int slashes = 0;
        while (*p == L'\\') { slashes++; p++; }
        if (o + 2 * slashes + 4 >= end) break;
        if (*p == 0) { for (int i = 0; i < 2 * slashes; i++) *o++ = L'\\'; break; }
        if (*p == L'"') { for (int i = 0; i < 2 * slashes + 1; i++) *o++ = L'\\'; *o++ = L'"'; }
        else { for (int i = 0; i < slashes; i++) *o++ = L'\\'; *o++ = *p; }
    }
    *o++ = L'"'; *o++ = L' '; *o = 0;
    *out = o;
}

// Starts exec with argv and envp ("NAME=value" strings, the first of a name wins), its output appended to `log`,
// its working folder `cwd`. Returns its process id, or -1 with *err a Windows error code.
static pid_t wowbg3_spawn(const char* exec, char* const* argv, char* const* envp, const char* log, const char* cwd, DWORD* err) {
    static wchar_t cmd[32768], env[65536];
    wchar_t wexec[PATH_MAX], wcwd[PATH_MAX], wlog[PATH_MAX], warg[4096], stopname[64];
    pid_t pid = -1;
    *err = 0;
    AcquireSRWLockExclusive(&g_wowbg3_procs_lock);
    wowbg3_proc* slot = NULL;
    for (int i = 0; i < WOWBG3_MAX_PROCS && !slot; i++) if (!g_wowbg3_procs[i].process) slot = &g_wowbg3_procs[i];
    if (!slot || !wowbg3_wide(exec, wexec, PATH_MAX) || !wowbg3_wide(log, wlog, PATH_MAX) || (cwd && !wowbg3_wide(cwd, wcwd, PATH_MAX))) {
        *err = ERROR_BAD_ARGUMENTS;
        goto out;
    }
    {
        wchar_t* o = cmd;
        for (int i = 0; argv[i]; i++) {
            if (!wowbg3_wide(argv[i], warg, 4096)) { *err = ERROR_BAD_ARGUMENTS; goto out; }
            wowbg3_quote(&o, cmd + 32768, warg);
        }
    }
    // The stop event, named for this child alone and inherited by nobody.
    static LONG serial;
    wsprintfW(stopname, L"Local\\wowbg3-stop-%lu-%ld", GetCurrentProcessId(), InterlockedIncrement(&serial));
    HANDLE stop = CreateEventW(NULL, TRUE, FALSE, stopname);
    {   // the environment block: sorted is not required by CreateProcess; names are kept once (the first wins)
        wchar_t* o = env;
        wchar_t* end = env + 65536 - 2;
        wchar_t line[8192];
        wsprintfW(line, L"WOWBG3_STOP_EVENT=%s", stopname);
        size_t n = wcslen(line) + 1;
        memcpy(o, line, n * sizeof(wchar_t)); o += n;
        for (int i = 0; envp[i]; i++) {
            if (!wowbg3_wide(envp[i], line, 8192)) continue;
            const wchar_t* eq = wcschr(line + 1, L'=');
            if (!eq) continue;
            int seen = 0;
            for (const wchar_t* e = env; e < o && !seen; e += wcslen(e) + 1)
                seen = !_wcsnicmp(e, line, (size_t)(eq - line + 1));
            n = wcslen(line) + 1;
            if (seen || o + n >= end) continue;
            memcpy(o, line, n * sizeof(wchar_t)); o += n;
        }
        *o = 0;
    }
    {
        SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
        HANDLE out = CreateFileW(wlog, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
        // Only these three handles go to the child, nothing else of BG3's.
        HANDLE pass[2] = {nul, out};
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(NULL, 1, 0, &size);
        LPPROC_THREAD_ATTRIBUTE_LIST list = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(size);
        STARTUPINFOEXW si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof si);
        si.StartupInfo.cb = sizeof si;
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = nul; si.StartupInfo.hStdOutput = out; si.StartupInfo.hStdError = out;
        si.lpAttributeList = list;
        BOOL ok = out != INVALID_HANDLE_VALUE && nul != INVALID_HANDLE_VALUE && list && InitializeProcThreadAttributeList(list, 1, 0, &size)
                  && UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, pass, sizeof pass, NULL, NULL)
                  && CreateProcessW(wexec, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                                    env, cwd ? wcwd : NULL, &si.StartupInfo, &pi);
        if (!ok) *err = GetLastError();
        if (list) { DeleteProcThreadAttributeList(list); free(list); }
        if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        if (!ok) { if (stop) CloseHandle(stop); goto out; }
        // Its own job (to end it with what it started), inside the job that ends with BG3.
        if (!g_wowbg3_life_job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
            memset(&li, 0, sizeof li);
            li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            g_wowbg3_life_job = CreateJobObjectW(NULL, NULL);
            if (g_wowbg3_life_job) SetInformationJobObject(g_wowbg3_life_job, JobObjectExtendedLimitInformation, &li, sizeof li);
        }
        HANDLE job = CreateJobObjectW(NULL, NULL);
        if (g_wowbg3_life_job) AssignProcessToJobObject(g_wowbg3_life_job, pi.hProcess);
        if (job && !AssignProcessToJobObject(job, pi.hProcess)) { CloseHandle(job); job = NULL; }
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        slot->pid = (pid_t)pi.dwProcessId; slot->process = pi.hProcess; slot->job = job; slot->stop = stop;
        pid = slot->pid;
    }
out:
    ReleaseSRWLockExclusive(&g_wowbg3_procs_lock);
    return pid;
}

// flock(fd, LOCK_EX | LOCK_NB): the whole file locked for this process, or -1 at once when another holds it.
#define LOCK_EX 2
#define LOCK_NB 4
static inline int flock(int fd, int how) {
    OVERLAPPED o;
    memset(&o, 0, sizeof o);
    return LockFileEx((HANDLE)_get_osfhandle(fd), LOCKFILE_EXCLUSIVE_LOCK | ((how & LOCK_NB) ? LOCKFILE_FAIL_IMMEDIATELY : 0), 0, 1, 0, &o) ? 0 : -1;
}
#define environ _environ
#endif
