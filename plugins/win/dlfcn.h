// dlfcn.h for the Windows builds: the calls the shared files make, on LoadLibrary. C and C++.
#ifndef WOWBG3_WIN_DLFCN_H
#define WOWBG3_WIN_DLFCN_H
#include "wowbg3_posix.h"
#include <psapi.h>
#include <stdio.h>
#define RTLD_NOW 0
#define RTLD_LOCAL 0
#define RTLD_LAZY 0
#define RTLD_GLOBAL 0
#define RTLD_NOLOAD 0x10000  /* only if it is loaded already */
#define RTLD_DEFAULT ((void*)0)  /* dlsym: every module of the process, the program first */
static inline void* dlopen(const char* file, int flags) {
    wchar_t w[1024];
    if (!file) return (void*)GetModuleHandleW(NULL);
    if (!MultiByteToWideChar(CP_UTF8, 0, file, -1, w, 1024)) return NULL;
    if (flags & RTLD_NOLOAD) return (void*)GetModuleHandleW(w);
    // The library's own folder first, for one it ships beside itself.
    return (void*)LoadLibraryExW(w, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
}
// With RTLD_DEFAULT: the name in any loaded module (the host exports what bg3le exports on Linux).
static inline void* wowbg3_dlsym_any(const char* name) {
    HMODULE mods[1024];
    DWORD need = 0;
    // The host first: it exports under the loader's names the functions it stands in with, as bg3le does.
    HMODULE host = GetModuleHandleW(L"wowbg3_host.dll");
    void* f = host ? (void*)GetProcAddress(host, name) : NULL;
    if (f) return f;
    if ((f = (void*)GetProcAddress(GetModuleHandleW(NULL), name)) != NULL) return f;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) return NULL;
    for (DWORD i = 0; i < need / sizeof mods[0] && i < 1024; i++)
        if ((f = (void*)GetProcAddress(mods[i], name)) != NULL) return f;
    return NULL;
}
static inline void* dlsym(void* handle, const char* name) {
    return handle ? (void*)GetProcAddress((HMODULE)handle, name) : wowbg3_dlsym_any(name);
}
static inline const char* dlerror(void) {
    static __declspec(thread) char text[256];
    const DWORD e = GetLastError();
    if (!FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, e, 0, text, sizeof text, NULL))
        snprintf(text, sizeof text, "error %lu", (unsigned long)e);
    for (char* p = text; *p; p++) if (*p == '\r' || *p == '\n') *p = ' ';
    return text;
}
// The module an address belongs to and its file, as dladdr gives them.
typedef struct { const char* dli_fname; void* dli_fbase; const char* dli_sname; void* dli_saddr; } Dl_info;  // no symbol names: NULL
static inline int dladdr(const void* addr, Dl_info* info) {
    static __declspec(thread) char file[1024];
    HMODULE m = NULL;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)addr, &m)) return 0;
    wchar_t w[1024];
    if (!GetModuleFileNameW(m, w, 1024) || !WideCharToMultiByte(CP_UTF8, 0, w, -1, file, sizeof file, NULL, NULL)) return 0;
    for (char* p = file; *p; p++) if (*p == '\\') *p = '/';
    info->dli_fname = file; info->dli_fbase = (void*)m; info->dli_sname = NULL; info->dli_saddr = NULL;
    return 1;
}
#endif
