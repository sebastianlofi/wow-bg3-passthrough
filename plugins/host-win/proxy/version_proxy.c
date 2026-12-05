// version_proxy.c: version.dll for BG3's bin folder, the way the plugin host gets into the game on Windows.
//
// bg3.exe loads version.dll by name, and Windows looks in the program's own folder first. This one loads the
// plugin host (wowbg3_host.dll, in the mod's folder) and hands every call on to Windows' own version.dll, whose
// functions it exports under the same names. It does nothing else: the host is the mod's and comes with the mod's
// folder, this file only has to be put beside bg3.exe once (the Script Extender's DWrite.dll gets in the same way).
// No host found: the game runs as without the mod.
//
// The host: $WOWBG3_HOME\wowbg3_host.dll when that variable names the mod's folder (the harness), else
// <BG3's profile>\Mods\WOW-BG3\wowbg3_host.dll, the profile under %LOCALAPPDATA% (or under WOWBG3_PROFILE_ROOT, the
// test slot's own).
#include <windows.h>

#define NAMES(X) \
    X(GetFileVersionInfoA) X(GetFileVersionInfoByHandle) X(GetFileVersionInfoExA) X(GetFileVersionInfoExW) \
    X(GetFileVersionInfoSizeA) X(GetFileVersionInfoSizeExA) X(GetFileVersionInfoSizeExW) X(GetFileVersionInfoSizeW) \
    X(GetFileVersionInfoW) X(VerFindFileA) X(VerFindFileW) X(VerInstallFileA) X(VerInstallFileW) X(VerLanguageNameA) \
    X(VerLanguageNameW) X(VerQueryValueA) X(VerQueryValueW)

// Windows' own function for each name, and an exported jump to it (no frame: the arguments pass through untouched).
#define X(name) void* real_##name;
NAMES(X)
#undef X
// (Named jump_<name> here and exported as <name> by the build: Windows' headers declare the real ones.)
#define X(name) __attribute__((naked)) void jump_##name(void) { __asm__("jmpq *real_" #name "(%rip)"); }
NAMES(X)
#undef X

static void load_real(void) {
    wchar_t path[MAX_PATH + 16];
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    lstrcatW(path, L"\\version.dll");
    HMODULE real = LoadLibraryW(path);
    if (!real) return;
#define X(name) real_##name = (void*)GetProcAddress(real, #name);
    NAMES(X)
#undef X
}

static void load_host(void) {
    wchar_t path[1024], root[700];
    DWORD n = GetEnvironmentVariableW(L"WOWBG3_HOME", root, 700);
    if (n > 0 && n < 700) {
        wsprintfW(path, L"%s\\wowbg3_host.dll", root);
    } else {
        n = GetEnvironmentVariableW(L"WOWBG3_PROFILE_ROOT", root, 700);
        if (n == 0 || n >= 700) n = GetEnvironmentVariableW(L"LOCALAPPDATA", root, 700);
        if (n == 0 || n >= 700) return;
        wsprintfW(path, L"%s\\Larian Studios\\Baldur's Gate 3\\Mods\\WOW-BG3\\wowbg3_host.dll", root);
    }
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return;  // no mod here: plain BG3
    LoadLibraryW(path);
}

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(self);
        load_real();
        // Only in the game itself: BG3's launcher and crash reporter load version.dll from this folder too.
        wchar_t exe[MAX_PATH];
        DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
        if (n >= 8 && !lstrcmpiW(exe + n - 8, L"\\bg3.exe")) load_host();
    }
    return TRUE;
}
