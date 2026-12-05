// wowbg3_host_io.cpp: a mod's own IO folder on Windows (bg3le's bg3le_io_root_add, WOW-BG3 patch 0012 there).
//
// The mod's Lua reads and writes Ext.IO's "wow-bg3/...". On Linux the launcher plugin tells bg3le that this name is
// the mod's own folder (Mods/WOW-BG3/data/io), so nothing the mod makes lies outside it. The stock Script Extender
// has one fixed root, <BG3's profile>\Script Extender, and no way to be told otherwise; so the name is made a link
// there: <profile>\Script Extender\<name> becomes a directory junction to the folder. Windows follows it for every
// program, the extender included, and the files are in the mod's folder.
//
// It is made only where nothing is in the way: no such entry yet, or the same junction already. A real folder there
// (files an install made before this) is left alone and the call says no: the launcher then keeps the mod's IO in
// that folder, as it does with a bg3le that has no patch 0012. Nothing is moved.
#include <windows.h>
#include <winioctl.h>

#include <cstdlib>
#include <cstring>
#include <string>

#include "log.h"

namespace {

using bg3le::logf;

std::wstring wide(const std::string& s) {
    std::wstring w(s.size() + 1, L'\0');
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], static_cast<int>(w.size()));
    w.resize(n > 0 ? n - 1 : 0);
    for (auto& c : w) if (c == L'/') c = L'\\';
    return w;
}

// The mount-point reparse data of a junction (winnt.h's REPARSE_DATA_BUFFER, its mount-point arm).
struct Junction {
    ULONG tag;
    USHORT length, reserved;
    USHORT subst_offset, subst_length, print_offset, print_length;
    WCHAR path[2 * MAX_PATH + 16];
};

// Where the junction at `link` points ("" when it is not one).
std::wstring junction_target(const std::wstring& link) {
    HANDLE h = CreateFileW(link.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return L"";
    Junction j;
    DWORD got = 0;
    const BOOL ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, &j, sizeof j, &got, nullptr);
    CloseHandle(h);
    if (!ok || j.tag != IO_REPARSE_TAG_MOUNT_POINT) return L"";
    std::wstring t(j.path + j.subst_offset / 2, j.subst_length / 2);
    if (t.compare(0, 4, L"\\??\\") == 0) t.erase(0, 4);
    return t;
}

bool make_junction(const std::wstring& link, const std::wstring& target) {
    if (!CreateDirectoryW(link.c_str(), nullptr)) return false;
    HANDLE h = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) { RemoveDirectoryW(link.c_str()); return false; }
    const std::wstring subst = L"\\??\\" + target;
    Junction j;
    std::memset(&j, 0, sizeof j);
    if ((subst.size() + target.size() + 2) * sizeof(WCHAR) > sizeof j.path) { CloseHandle(h); RemoveDirectoryW(link.c_str()); return false; }
    j.tag = IO_REPARSE_TAG_MOUNT_POINT;
    j.subst_offset = 0;
    j.subst_length = static_cast<USHORT>(subst.size() * sizeof(WCHAR));
    std::memcpy(j.path, subst.c_str(), (subst.size() + 1) * sizeof(WCHAR));
    j.print_offset = static_cast<USHORT>(j.subst_length + sizeof(WCHAR));
    j.print_length = static_cast<USHORT>(target.size() * sizeof(WCHAR));
    std::memcpy(j.path + subst.size() + 1, target.c_str(), (target.size() + 1) * sizeof(WCHAR));
    j.length = static_cast<USHORT>(8 + j.subst_length + j.print_length + 2 * sizeof(WCHAR));
    DWORD got = 0;
    const BOOL ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, &j, j.length + 8, nullptr, 0, &got, nullptr);
    CloseHandle(h);
    if (!ok) RemoveDirectoryW(link.c_str());
    return ok != 0;
}

}  // namespace

void path_overrides_io_dir(const char* dir);  // wowbg3_host_paths.cpp: the boot overrides are read from here

// Ext.IO's NAME/ is DIR (an absolute folder), for a native plugin at init. False when it cannot be made so.
extern "C" __declspec(dllexport) bool bg3le_io_root_add(const char* name, const char* dir) {
    if (name == nullptr || name[0] == '\0' || std::strpbrk(name, "/\\") != nullptr || std::strstr(name, "..") != nullptr || dir == nullptr
        || std::strlen(dir) < 3 || dir[1] != ':') {
        return false;
    }
    const char* local = std::getenv("LOCALAPPDATA");
    if (local == nullptr || *local == '\0') return false;
    const std::wstring root = wide(std::string(local) + "\\Larian Studios\\Baldur's Gate 3\\Script Extender");
    const std::wstring link = root + L"\\" + wide(name), target = wide(dir);
    CreateDirectoryW(root.c_str(), nullptr);
    CreateDirectoryW(target.c_str(), nullptr);
    const DWORD attr = GetFileAttributesW(link.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES) {
        const std::wstring now = junction_target(link);
        if (!now.empty() && _wcsicmp(now.c_str(), target.c_str()) == 0) {
            logf("io: Ext.IO's %s/ is %s (the link is there)", name, dir);
            path_overrides_io_dir(dir);
            return true;
        }
        logf("io: %s is already in the Script Extender's folder as %s: left as it is, the mod's IO stays there", name,
             now.empty() ? "a folder of its own" : "a link to another place");
        return false;
    }
    if (!make_junction(link, target)) {
        logf("io: the link for Ext.IO's %s/ could not be made (Windows error %lu): the mod's IO stays in the Script Extender's folder", name,
             static_cast<unsigned long>(GetLastError()));
        return false;
    }
    logf("io: Ext.IO's %s/ is %s (a link in the Script Extender's folder)", name, dir);
    path_overrides_io_dir(dir);
    return true;
}
