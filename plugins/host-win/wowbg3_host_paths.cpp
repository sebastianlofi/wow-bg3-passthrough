// wowbg3_host_paths.cpp: engine file overrides to files outside BG3's Data folder, on Windows.
//
// The mod puts files of its own in place of some of BG3's (WowUi.lua: two GUI XAML files; InventoryClient.lua: the
// icon atlas). They are made at run time from the player's WoW data, so they lie in the mod's IO folder
// (Mods\WOW-BG3\data\io), not in a pak. On Linux bg3le's Ext.IO.AddPathOverride takes any target and honours it in
// ls::FileReader's constructor, which every engine file open goes through (patches/bg3le, src/vendor/path_override.cpp).
// The stock Script Extender honours its overrides in the same place (ScriptExtender::OnFileReaderCreate), but its
// AddPathOverride refuses a target that is not a plain path inside Data: GetAndValidatePath runs IsSafeRelativePath on
// it, which turns down a drive letter and any "..". So the mod's targets got "Destination path invalid or unsafe" and
// BG3 read its own files.
//
// This file gives the host overrides of its own for exactly those targets, chained with the extender's:
//   - The same engine function. ls::FileReader's constructor is found by the extender's own pattern
//     (wowbg3_host_targets.inc). The extender has detoured it by the time any Lua state exists (Microsoft Detours,
//     in ScriptExtender::PostStartup: the function's first instruction becomes a jump to the extender's wrapper). The
//     host puts its own jump there and keeps the extender's as where it goes on: every file open meets the host's
//     table first, then the extender's (its overrides, its stats load-order note), then the game's. Nothing of the
//     extender is replaced. Should the first instruction not be such a jump, nothing is patched and the log says so.
//   - The same keys. A source path is made absolute as the extender's ToPath makes it: the engine's Data root
//     (ls__PathRoots[Data], by the extender's pattern) + "/" + the path with "\" as "/". That is the full path the
//     engine hands the constructor, which the extender's own table relies on too.
//   - The same Lua call. The mod's Lua keeps calling Ext.IO.AddPathOverride with a path that climbs out of the Data
//     root ("../../../C:/...", what bg3le takes on Linux). The host's prelude (wowbg3_host_win.cpp) wraps the
//     extender's Ext.IO.AddPathOverride and GetPathOverride: what the extender would accept still goes to it; only
//     what it would refuse comes here, resolved to the absolute file. So the Lua does not fork per system, and other
//     mods see the extender's behaviour unchanged. bg3le's own names are there too (Ext._Internal.PathOverrideAdd,
//     PathOverrideGet; bg3le_path_override_add/get/clear for native plugins).
//   - The same lifetime as the extender's table: cleared when the client's Lua state shuts down (the extender clears
//     its own in the client's ResetExtensionState); the mod's bootstrap adds them again.
//   - Boot overrides as bg3le has them (patch 0006): boot-path-overrides.txt in the mod's IO folder, read as BG3
//     starts loading its stats (RPGStats::Load, hooked ahead of the extender's wrapper the same way), for files read
//     before any mod's Lua could add an override. A table of their own, which each stats load replaces.
#include <windows.h>

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "lauxlib.h"
#include "lua.h"

#include "log.h"

extern "C" std::uintptr_t bg3le_game_symbol(const char* name);  // wowbg3_host_targets.cpp

namespace {

using bg3le::logf;

// ---- the engine's strings and paths, as the extender declares them ----
// STDString is MSVC's std::basic_string with the extender's GameAllocator (CoreLib/Base/BaseString.h), and that
// allocator's size_type is uint32_t (CoreLib/Base/BaseMemory.h), which the string takes for its size and capacity:
// 16 bytes of text or a pointer to it, then two 32-bit fields, 24 bytes in all. (Read as two 64-bit fields, the Data
// root's size came out as 0x1f00000018 in the Windows slot: its length, 24, and capacity, 31, in one number.)
// Path is the string and a 32-bit field (CoreLib/Base/BaseTypes.h).
struct EngineString {
    union {
        char buf[16];
        const char* ptr;
    } bx;
    std::uint32_t size;
    std::uint32_t res;  // capacity: past 15 the text is behind ptr, else in buf
};
static_assert(sizeof(EngineString) == 24, "the engine's STDString is 24 bytes");
struct EnginePath {
    EngineString full;
    std::uint32_t unknown;
};

std::string_view view(const EngineString& s) {
    return std::string_view(s.res > 15 ? s.bx.ptr : s.bx.buf, static_cast<std::size_t>(s.size));
}

// A path the engine only reads (the constructor takes `Path const&`), pointing at `text`, which outlives the call.
void make_path(EnginePath* p, const std::string& text) {
    std::memset(p, 0, sizeof *p);
    p->full.size = static_cast<std::uint32_t>(text.size());
    if (text.size() <= 15) {
        std::memcpy(p->full.bx.buf, text.c_str(), text.size() + 1);
        p->full.res = 15;
    } else {
        p->full.bx.ptr = text.c_str();
        p->full.res = static_cast<std::uint32_t>(text.size());
    }
}

bool safe_read(const void* at, void* out, std::size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), at, out, n, &got) && got == n;
}

// ---- the Data root ----
// ls__PathRoots[PathRootType::Data], read as the extender's GetRootPath reads it (GameDefinitions/GameHelpers.cpp),
// which is what its ToPath puts in front of every key. Looked for whenever an override needs it, not once at start;
// the log says when it became known, and when it cannot be read, each step of the read. The prelude also hands in the
// root as the extender's own calls give it (its AddPathOverride and GetPathOverride on a made-up path): a check only,
// logged when the two differ.
std::mutex g_root_mutex;
std::string g_root, g_root_from_extender;
int g_root_misses = 0;

// ls__PathRoots[Data], or "" with every step's value in `why` (the first time the root was asked for in the Windows
// slot this read came back empty, with no word of which step).
std::string read_path_roots(std::string* why) {
    char line[1024];
    const std::uintptr_t roots = bg3le_game_symbol("ls__PathRoots");
    const auto image = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    if (roots == 0) { *why = "the symbol ls__PathRoots was not found"; return ""; }
    std::uintptr_t table[9] = {};
    if (!safe_read(reinterpret_cast<const void*>(roots), table, sizeof table)) {
        std::snprintf(line, sizeof line, "ls__PathRoots (rva 0x%llx) is not readable", static_cast<unsigned long long>(roots - image));
        *why = line;
        return "";
    }
    int n = std::snprintf(line, sizeof line, "ls__PathRoots rva 0x%llx, [0..8] =", static_cast<unsigned long long>(roots - image));
    for (int i = 0; i < 9 && n < static_cast<int>(sizeof line) - 24; i++) n += std::snprintf(line + n, sizeof line - n, " %llx", static_cast<unsigned long long>(table[i]));
    *why = line;
    const auto* str = reinterpret_cast<const EngineString*>(table[1]);
    EngineString copy;
    if (str == nullptr) { *why += "; [1] (Data) is null"; return ""; }
    if (!safe_read(str, &copy, sizeof copy)) { *why += "; [1] (Data) is not readable"; return ""; }
    const unsigned char* raw = reinterpret_cast<const unsigned char*>(&copy);
    n = std::snprintf(line, sizeof line, "; [1] holds size %llu, capacity %llu, bytes", static_cast<unsigned long long>(copy.size),
                      static_cast<unsigned long long>(copy.res));
    for (std::size_t i = 0; i < sizeof copy; i++) n += std::snprintf(line + n, sizeof line - n, " %02x", raw[i]);
    *why += line;
    if (copy.size == 0 || copy.size > 4096 || copy.res < copy.size) { *why += ": not a string of a path"; return ""; }
    std::string text(static_cast<std::size_t>(copy.size), '\0');
    if (!safe_read(copy.res > 15 ? copy.bx.ptr : str->bx.buf, &text[0], text.size())) { *why += ": its text is not readable"; return ""; }
    return text;
}

std::string data_root() {
    std::lock_guard<std::mutex> held(g_root_mutex);
    if (!g_root.empty()) return g_root;
    std::string why;
    const std::string read = read_path_roots(&why);
    if (read.empty()) {
        if (g_root_misses++ < 3) logf("paths: the engine's Data root is not known yet: %s", why.c_str());
        return "";
    }
    g_root = read;
    logf("paths: the engine's Data root is %s (ls__PathRoots[Data])", g_root.c_str());
    if (!g_root_from_extender.empty() && g_root_from_extender != g_root)
        logf("paths: the extender's own calls give the Data root as %s, not %s: the keys may not match the engine's paths", g_root_from_extender.c_str(), g_root.c_str());
    return g_root;
}

// The extender's root, from the prelude: compared with ls__PathRoots[Data], never used in its place.
void data_root_from_extender(const std::string& root) {
    if (root.empty()) return;
    const std::string mine = data_root();
    std::lock_guard<std::mutex> held(g_root_mutex);
    if (g_root_from_extender == root) return;
    g_root_from_extender = root;
    if (mine.empty()) logf("paths: the extender's own calls give the Data root as %s; ls__PathRoots[Data] is not read (see above)", root.c_str());
    else if (mine != root) logf("paths: the extender's own calls give the Data root as %s, not %s: the keys may not match the engine's paths", root.c_str(), mine.c_str());
    else logf("paths: the extender's own calls give the same Data root");
}

// The extender's IsSafeRelativePath (Extender/Shared/FilesystemHelpers.inl), on UTF-8 bytes: what its AddPathOverride
// takes. No control character or < > : " | ? *, no empty path, no part that ends in "." or " " (so no "." or "..").
bool extender_safe(std::string_view path) {
    if (path.empty()) return false;
    for (unsigned char c : path) {
        if (c < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' || c == '|' || c == '?' || c == '*') return false;
    }
    std::size_t start = 0;
    while (start < path.size()) {
        std::size_t end = path.find_first_of("\\/", start);
        if (end == std::string_view::npos) end = path.size();
        const std::string_view part = path.substr(start, end - start);
        start = end + 1;
        if (!part.empty() && (part.back() == '.' || part.back() == ' ')) return false;
    }
    return true;
}

// The extender's ToPath(path, Data): the key the engine's full path is looked up by.
std::string absolute(std::string_view path, const std::string& root) {
    std::string out = root + "/";
    for (char c : path) out += c == '\\' ? '/' : c;
    return out;
}

// A target as one absolute file: a path from the Data root (climbing out of it with "..", as the mod's Lua gives it)
// or an absolute one, with "." and ".." resolved. Empty when it does not come to a drive's path.
std::string resolve(std::string_view target, const std::string& root) {
    std::string joined;
    const bool drive = target.size() >= 2 && target[1] == ':';
    if (drive) joined.assign(target);
    else joined = root + "/" + std::string(target);
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= joined.size()) {
        std::size_t end = joined.find_first_of("\\/", start);
        if (end == std::string::npos) end = joined.size();
        std::string part = joined.substr(start, end - start);
        start = end + 1;
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (parts.empty()) return "";
            parts.pop_back();
            continue;
        }
        parts.push_back(std::move(part));
    }
    // A drive first ("C:"), and no other part with a colon in it (a stream name or a second drive).
    if (parts.size() < 2 || parts[0].size() != 2 || parts[0][1] != ':' || !std::isalpha(static_cast<unsigned char>(parts[0][0]))) return "";
    std::string out = parts[0];
    for (std::size_t i = 1; i < parts.size(); i++) {
        if (parts[i].find(':') != std::string::npos) return "";
        out += "/" + parts[i];
    }
    return out;
}

// ---- the table ----
struct KeyHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view s) const { return std::hash<std::string_view>{}(s); }
};
std::shared_mutex g_lock;
std::unordered_map<std::string, std::string, KeyHash, std::equal_to<>> g_overrides;
std::atomic<bool> g_any{false};

// Boot overrides (bg3le patch 0006): "game path<TAB>absolute file" lines in boot-path-overrides.txt, which WOW-BG3's
// coordinator writes at every start (today: our level's AI grid with the camp in it). Read as BG3 starts loading its
// stats, as bg3le reads them, into a table of their own that each stats load replaces. Not the table above: the
// extender's stats-load wrapper can reset the client's extension state, which shuts the client's Lua state down and
// clears that table, before the load itself runs. Looked up after the table above.
std::unordered_map<std::string, std::string, KeyHash, std::equal_to<>> g_boot;
std::atomic<bool> g_boot_any{false};

// The table's lookups, the host's own table first: the absolute file for an engine path, or "".
std::string lookup(std::string_view key) {
    std::shared_lock<std::shared_mutex> held(g_lock);
    if (g_any.load(std::memory_order_relaxed)) {
        auto it = g_overrides.find(key);
        if (it != g_overrides.end()) return it->second;
    }
    if (g_boot_any.load(std::memory_order_relaxed)) {
        auto it = g_boot.find(key);
        if (it != g_boot.end()) return it->second;
    }
    return "";
}

// ---- the hook on ls::FileReader's constructor ----
using CtorProc = void* (*)(void* self, const EnginePath* path, unsigned type, unsigned flags);
std::atomic<CtorProc> g_next{nullptr};  // where the function's first instruction went before the host's jump
std::atomic<int> g_trace{-1};
std::atomic<int> g_redirects_logged{0};

// BG3LE_TRACE_FILES_MATCH: comma-separated pieces of a path ("xaml,aigrid"); with it, only paths holding one of them
// are traced and counted against BG3LE_TRACE_FILES, so a long run does not spend the count on everything else.
// Read once, before the first trace line.
bool trace_wanted(std::string_view path) {
    static const std::vector<std::string> pieces = [] {
        std::vector<std::string> out;
        const char* env = std::getenv("BG3LE_TRACE_FILES_MATCH");
        std::string all = env != nullptr ? env : "";
        std::size_t start = 0;
        while (start <= all.size()) {
            std::size_t end = all.find(',', start);
            if (end == std::string::npos) end = all.size();
            if (end > start) out.push_back(all.substr(start, end - start));
            start = end + 1;
        }
        return out;
    }();
    if (pieces.empty()) return true;
    for (const std::string& piece : pieces) {
        if (path.find(piece) != std::string_view::npos) return true;
    }
    return false;
}

// A path in the host's tables goes on as the file it names, through the extender's wrapper like any other: the
// extender finds no override of its own for it, and its stats load-order note (for ".txt" files) sees the new path.
void* reader_ctor(void* self, const EnginePath* path, unsigned type, unsigned flags) {
    const CtorProc next = g_next.load(std::memory_order_acquire);
    // BG3LE_TRACE_FILES=N logs the first N paths opened (bg3le's switch of the same name): to see the keys and when
    // BG3 reads a file. BG3LE_TRACE_FILES_MATCH narrows it (trace_wanted).
    int left = g_trace.load(std::memory_order_relaxed);
    if (left < 0) {
        const char* env = std::getenv("BG3LE_TRACE_FILES");
        left = env != nullptr ? std::atoi(env) : 0;
        g_trace.store(left);
    }
    if (left > 0 && path != nullptr && trace_wanted(view(path->full)) && g_trace.fetch_sub(1) > 0) {
        const std::string_view p = view(path->full);
        logf("paths: FileReader %.*s (type %u)", static_cast<int>(p.size()), p.data(), type);
    }
    if ((g_any.load(std::memory_order_acquire) || g_boot_any.load(std::memory_order_acquire)) && path != nullptr) {
        const std::string to = lookup(view(path->full));
        if (!to.empty()) {
            // Every use of an override is logged (the first 200): it says when BG3 really read our file, which an
            // override's being set does not (the start-up GUI load came before the mod's overrides on Windows).
            if (g_redirects_logged.fetch_add(1, std::memory_order_relaxed) < 200) {
                const std::string_view p = view(path->full);
                logf("paths: read %.*s from %s", static_cast<int>(p.size()), p.data(), to.c_str());
            }
            EnginePath overridden;
            make_path(&overridden, to);
            return next(self, &overridden, type, flags);
        }
    }
    return next(self, path, type, flags);
}

// ---- the hook on RPGStats::Load: the boot overrides read as BG3 starts loading its stats ----
using StatsLoadProc = void (*)(void* self, void* paths);
std::atomic<StatsLoadProc> g_stats_next{nullptr};
void boot_overrides_read();  // below
void boot_overrides_read_now(bool wait_for_this_start);  // below
void stats_load(void* self, void* paths) {
    boot_overrides_read();
    g_stats_next.load(std::memory_order_acquire)(self, paths);
}

// Memory for a jump to one of the hooks within a rel32 jump's reach of `at` (2 GB either way).
std::uint8_t* alloc_near(std::uintptr_t at) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const std::uintptr_t gran = si.dwAllocationGranularity, reach = 0x7ff00000;
    const std::uintptr_t lo = at > reach ? at - reach : gran, hi = at + reach;
    for (int up = 0; up < 2; up++) {
        for (std::uintptr_t p = (at & ~(gran - 1)) + (up ? gran : 0 - gran); p > lo && p < hi; p += up ? gran : 0 - gran) {
            MEMORY_BASIC_INFORMATION mbi;
            if (VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof mbi) == 0) break;
            if (mbi.State != MEM_FREE) continue;
            if (void* r = VirtualAlloc(reinterpret_cast<void*>(p), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
                return static_cast<std::uint8_t*>(r);
            }
        }
    }
    return nullptr;
}

// One engine function the extender has detoured, and the host's hook to go ahead of the extender's.
struct Chain {
    const char* symbol;  // in wowbg3_host_targets.inc
    const char* what;    // for the log
    void* hook;
    void (*set_next)(std::uintptr_t);
    bool done;           // hooked, or given up on
    bool said_early;     // "not the extender's jump yet" logged once
};

enum class Chained { Yes, NotYet, Never };

// Puts the hook ahead of the extender's jump at the function's start, keeping that jump as where the hook goes on:
// the function's callers meet the host's hook, then the extender's wrapper, then the game's code. NotYet when the
// function does not start with the extender's jump (it has not hooked it yet, or never will: the caller decides).
Chained chain_onto(Chain& c, std::string* why) {
    auto* target = reinterpret_cast<std::uint8_t*>(bg3le_game_symbol(c.symbol));
    if (target == nullptr) { *why = "not found by the extender's pattern"; return Chained::Never; }
    // Eight bytes at once, so a thread calling it sees the old jump or the new one, never half of each: the function
    // starts on an 8-byte boundary (MSVC aligns functions to 16).
    std::uint64_t head = 0;
    if ((reinterpret_cast<std::uintptr_t>(target) & 7) != 0 || !safe_read(target, &head, sizeof head)) {
        *why = "not 8-byte aligned or not readable";
        return Chained::Never;
    }
    std::uint8_t b[8];
    std::memcpy(b, &head, 8);
    // The extender's detour: a rel32 jump (what Detours writes on x64), or an indirect one through a pointer.
    std::uintptr_t next = 0;
    if (b[0] == 0xe9) {
        std::int32_t rel;
        std::memcpy(&rel, b + 1, 4);
        next = reinterpret_cast<std::uintptr_t>(target) + 5 + rel;
    } else if (b[0] == 0xff && b[1] == 0x25) {
        std::int32_t disp;
        std::memcpy(&disp, b + 2, 4);
        if (!safe_read(target + 6 + disp, &next, sizeof next)) next = 0;
    }
    if (next == 0) {
        char line[160];
        std::snprintf(line, sizeof line, "starts %02x %02x %02x %02x %02x, not the Script Extender's jump", b[0], b[1], b[2], b[3], b[4]);
        *why = line;
        return Chained::NotYet;
    }
    std::uint8_t* stub = alloc_near(reinterpret_cast<std::uintptr_t>(target));
    if (stub == nullptr) { *why = "no memory near it for the jump"; return Chained::Never; }
    // jmp [rip+0], then the hook's address.
    const std::uint8_t jmp[6] = {0xff, 0x25, 0, 0, 0, 0};
    std::memcpy(stub, jmp, 6);
    std::memcpy(stub + 6, &c.hook, sizeof c.hook);
    DWORD old = 0;
    VirtualProtect(stub, 4096, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), stub, 14);
    const std::int64_t rel = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(stub)) -
                             static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(target) + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) { *why = "the jump's memory is out of a rel32 jump's reach"; return Chained::Never; }
    c.set_next(next);
    std::uint8_t nb[8];
    std::memcpy(nb, b, 8);  // bytes 5 to 7 stay: the rest of the old instruction and what follows it
    nb[0] = 0xe9;
    const std::int32_t rel32 = static_cast<std::int32_t>(rel);
    std::memcpy(nb + 1, &rel32, 4);
    std::uint64_t now;
    std::memcpy(&now, nb, 8);
    if (!VirtualProtect(target, 8, PAGE_EXECUTE_READWRITE, &old)) {
        char line[96];
        std::snprintf(line, sizeof line, "could not be made writable (Windows error %lu)", GetLastError());
        *why = line;
        return Chained::Never;
    }
    const auto was = static_cast<std::uint64_t>(
        InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(target), static_cast<LONG64>(now), static_cast<LONG64>(head)));
    VirtualProtect(target, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, 8);
    if (was != head) { *why = "changed while it was hooked: left as it is"; return Chained::NotYet; }
    char line[96];
    std::snprintf(line, sizeof line, "rva 0x%llx",
                  static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(target) - reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr))));
    *why = line;
    return Chained::Yes;
}

std::mutex g_install_mutex;
std::atomic<bool> g_installed{false};     // the file reader's hook
std::atomic<bool> g_all_settled{false};
Chain g_chains[] = {
    {"ls__FileReader__ctor", "ls::FileReader's constructor", reinterpret_cast<void*>(&reader_ctor),
     [](std::uintptr_t n) { g_next.store(reinterpret_cast<CtorProc>(n), std::memory_order_release); }, false, false},
    {"RPGStats__Load", "RPGStats::Load", reinterpret_cast<void*>(&stats_load),
     [](std::uintptr_t n) { g_stats_next.store(reinterpret_cast<StatsLoadProc>(n), std::memory_order_release); }, false, false},
};

}  // namespace

// Puts the hooks in: at the game's first event poll and again at the first Lua state (wowbg3_host_win.cpp). The
// extender detours both functions in its PostStartup, at the engine's core library start; the first stats load can
// begin before any Lua state (the extender makes the client's inside its own stats-load wrapper), so the first event
// poll is tried too. A function that does not yet start with the extender's jump is tried again at the next call;
// `last` is the last chance, after which it is given up on and the log says so.
void path_overrides_start(const char* when, bool last) {
    if (g_all_settled.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> held(g_install_mutex);
    bool settled = true;
    for (Chain& c : g_chains) {
        if (c.done) continue;
        std::string why;
        const Chained r = chain_onto(c, &why);
        if (r == Chained::Yes) {
            c.done = true;
            if (&c == &g_chains[0]) g_installed.store(true, std::memory_order_release);
            logf("paths: %s (%s) hooked ahead of the Script Extender's own hook (%s)", c.what, why.c_str(), when);
        } else if (r == Chained::Never || last) {
            c.done = true;
            logf("paths: %s %s: not hooked (%s)%s", c.what, why.c_str(), when,
                 &c == &g_chains[0] ? ": overrides outside BG3's Data folder are off" : ": no boot overrides");
        } else {
            settled = false;
            if (!c.said_early) {
                c.said_early = true;
                logf("paths: %s %s (%s): tried again later", c.what, why.c_str(), when);
            }
        }
    }
    // The boot overrides file as it is, once the file reader is hooked: BG3 loads its icon atlases in the same batch
    // of jobs as its stats, so the stats-load read can come after the atlas is read. This read comes before BG3's
    // module load (at an event poll, or the first Lua state at the latest); it takes the file a previous run or
    // datagen left (the coordinator writes the atlas lines as soon as the atlas exists), without waiting for this
    // start's. The stats-load read replaces it, with bg3le's wait.
    static bool boot_read_early = false;
    if (g_installed.load(std::memory_order_acquire) && !boot_read_early) {
        boot_read_early = true;
        boot_overrides_read_now(false);
    }
    if (settled) g_all_settled.store(true, std::memory_order_release);
    data_root();  // logs where the root stands; the hooks do not need it
}

// ---- reading the boot overrides ----
namespace {

std::mutex g_io_mutex;
std::string g_io_dir;  // the mod's IO folder, as a plugin registered it (bg3le_io_root_add)

std::wstring widen(const std::string& s) {
    std::wstring w(s.size() + 1, L'\0');
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], static_cast<int>(w.size()));
    w.resize(n > 0 ? n - 1 : 0);
    return w;
}

// A file's last write, in FILETIME units; 0 when it is not there.
std::uint64_t written(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(widen(path).c_str(), GetFileExInfoStandard, &a)) return 0;
    return (static_cast<std::uint64_t>(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
}
std::uint64_t now_filetime() {
    FILETIME f;
    GetSystemTimeAsFileTime(&f);
    return (static_cast<std::uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
}
std::uint64_t process_start() {
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0;
    return (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

bool read_file(const std::string& path, std::string* out) {
    HANDLE h = CreateFileW(widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[65536];
    DWORD got = 0;
    out->clear();
    while (ReadFile(h, buf, sizeof buf, &got, nullptr) && got > 0) out->append(buf, got);
    CloseHandle(h);
    return true;
}

}  // namespace

namespace {

// The lines of a boot overrides file as table entries (key: the engine's full path; value: the absolute file).
// Lines without a tab, with a game path the extender would refuse, or with a file that is not on a drive are skipped.
int boot_overrides_parse(const std::string& text, const std::string& root,
                         std::unordered_map<std::string, std::string, KeyHash, std::equal_to<>>* out, int* skipped) {
    int count = 0;
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(start, end - start);
        start = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::size_t tab = line.find('\t');
        if (tab == std::string::npos) continue;
        const std::string game = line.substr(0, tab), file = resolve(line.substr(tab + 1), root);
        if (!extender_safe(game) || file.empty()) {
            logf("paths: boot override skipped: %s", line.c_str());
            (*skipped)++;
            continue;
        }
        (*out)[absolute(game, root)] = file;
        count++;
    }
    return count;
}

// bg3le's bg3le_path_overrides_boot, the same file and the same wait: under WOW-BG3's launcher (WOWBG3_SHM set) its
// coordinator writes the file moments after BG3 starts, so this start's is waited for a little (15 s); while a
// boot-path-overrides.wait of this start is fresh (under 10 s old) the wait goes on, at most 20 minutes. Without the
// launcher, or when late, whatever file is there. In the mod's IO folder when a plugin registered one, else the
// Script Extender's folder.
void boot_overrides_read_now(bool wait_for_this_start) {
    std::string dir;
    {
        std::lock_guard<std::mutex> held(g_io_mutex);
        dir = g_io_dir;
    }
    if (dir.empty()) {
        const char* local = std::getenv("LOCALAPPDATA");
        if (local == nullptr || *local == 0) { logf("paths: no boot overrides: no IO folder and no LOCALAPPDATA"); return; }
        dir = std::string(local) + "\\Larian Studios\\Baldur's Gate 3\\Script Extender";
    }
    const std::string file = dir + "\\boot-path-overrides.txt", wait = dir + "\\boot-path-overrides.wait";
    if (wait_for_this_start && std::getenv("WOWBG3_SHM") != nullptr) {
        const std::uint64_t started = process_start(), asked = now_filetime(), second = 10000000ull;
        bool said = false;
        for (int i = 0; i < 12000 && written(file) < started; i++) {
            const std::uint64_t w = written(wait);
            const bool held = w >= started && now_filetime() - w < 10 * second;
            if (i >= 150 && !held) break;
            if (held && !said) {
                logf("paths: the WoW side's first start makes this load's stats: waiting for %s", file.c_str());
                said = true;
            }
            Sleep(100);
        }
        if (said) logf("paths: waited %llu s for the WoW side's first start", static_cast<unsigned long long>((now_filetime() - asked) / second));
    }
    const std::string root = data_root();
    if (root.empty()) { logf("paths: no boot overrides: the engine's Data root is not known"); return; }
    std::string text;
    std::unordered_map<std::string, std::string, KeyHash, std::equal_to<>> table;
    int skipped = 0, count = 0;
    if (read_file(file, &text)) count = boot_overrides_parse(text, root, &table, &skipped);
    for (const auto& kv : table) logf("paths: boot %s -> %s", kv.first.c_str(), kv.second.c_str());
    {
        std::unique_lock<std::shared_mutex> held(g_lock);
        g_boot.swap(table);
        g_boot_any.store(!g_boot.empty(), std::memory_order_release);
    }
    logf("paths: %d boot override(s) from %s%s", count, file.c_str(), text.empty() && count == 0 ? " (none, or no such file)" : "");
}

void boot_overrides_read() { boot_overrides_read_now(true); }

}  // namespace

// The IO folder a plugin registered (wowbg3_host_io.cpp, bg3le_io_root_add): where the boot overrides are, as bg3le
// reads them from the first such folder.
void path_overrides_io_dir(const char* dir) {
    std::lock_guard<std::mutex> held(g_io_mutex);
    if (g_io_dir.empty() && dir != nullptr) g_io_dir = dir;
}

// ---- under bg3le's names: native plugins find them with dlsym (plugins/win/dlfcn.h asks the host first) ----

// bg3le's (upstream's AddPathOverride): PATH, as the engine opens it from the Data root, reads OVERRIDE instead:
// a path from the Data root that may climb out of it, or an absolute one. False when the hook is not in or the
// override is not a file on a drive.
extern "C" __declspec(dllexport) bool bg3le_path_override_add(const char* path, const char* override_path) {
    if (path == nullptr || override_path == nullptr || !g_installed.load(std::memory_order_acquire)) return false;
    const std::string root = data_root();
    if (root.empty() || !extender_safe(path)) {
        logf("paths: no override for %s: %s", path, root.empty() ? "the Data root is not known yet" : "not a plain path from the Data root");
        return false;
    }
    std::string to = resolve(override_path, root);
    if (to.empty()) {
        logf("paths: no override for %s: %s does not come to a file on a drive", path, override_path);
        return false;
    }
    std::string from = absolute(path, root);
    logf("paths: %s -> %s", from.c_str(), to.c_str());
    std::unique_lock<std::shared_mutex> held(g_lock);
    g_overrides[std::move(from)] = std::move(to);
    g_any.store(true, std::memory_order_release);
    return true;
}

// bg3le's GetPathOverride: the absolute file, or null.
extern "C" __declspec(dllexport) const char* bg3le_path_override_get(const char* path) {
    static thread_local std::string out;
    if (path == nullptr) return nullptr;
    const std::string root = data_root();
    if (root.empty()) return nullptr;
    out = lookup(absolute(path, root));
    return out.empty() ? nullptr : out.c_str();
}

// bg3le's ClearPathOverrides; also when the client's Lua state shuts down (wowbg3_host_win.cpp). The boot
// overrides stay: the next stats load replaces them.
extern "C" __declspec(dllexport) void bg3le_path_override_clear() {
    std::unique_lock<std::shared_mutex> held(g_lock);
    if (!g_overrides.empty()) logf("paths: %zu override(s) cleared", g_overrides.size());
    g_overrides.clear();
    g_any.store(false, std::memory_order_release);
}

// ---- for the prelude's Ext.IO wrapper and bg3le's Ext._Internal names ----

// Ext._Internal.PathOverrideAdd(path, override) -> bool
int l_path_override_add(lua_State* L) {
    lua_pushboolean(L, bg3le_path_override_add(luaL_checkstring(L, 1), luaL_checkstring(L, 2)));
    return 1;
}
// Ext._Internal.PathOverrideGet(path) -> the absolute file, or nil
int l_path_override_get(lua_State* L) {
    const char* to = bg3le_path_override_get(luaL_checkstring(L, 1));
    if (to != nullptr) lua_pushstring(L, to);
    else lua_pushnil(L);
    return 1;
}
// (path): the host's override for PATH dropped, when the extender takes a newer one for it.
int l_path_override_drop(lua_State* L) {
    const std::string root = data_root();
    if (!root.empty()) {
        const std::string key = absolute(luaL_checkstring(L, 1), root);
        std::unique_lock<std::shared_mutex> held(g_lock);
        g_overrides.erase(key);
        g_any.store(!g_overrides.empty(), std::memory_order_release);
    }
    return 0;
}
// (root): the Data root as the extender's ToPath gives it (the prelude's probe through the extender's own calls).
int l_path_root_note(lua_State* L) {
    data_root_from_extender(luaL_checkstring(L, 1));
    return 0;
}
// (path, override) -> bool: whether the host takes it, which is when the extender would refuse the override but not
// the path (a path it refuses goes to it, which says so as it always has).
int l_path_override_mine(lua_State* L) {
    lua_pushboolean(L, extender_safe(luaL_checkstring(L, 1)) && !extender_safe(luaL_checkstring(L, 2)));
    return 1;
}
