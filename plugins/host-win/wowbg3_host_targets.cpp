// wowbg3_host_targets.cpp: the engine's functions and globals the mod's plugins ask the extender for, found in
// bg3.exe on Windows.
//
// On Linux bg3le knows them (its own target table) and exports lookups by name; plugins find those with dlsym. On
// Windows the game has no symbols, and the Script Extender finds what it needs by byte patterns
// (BG3Extender/GameHooks/BinaryMappings.xml) without handing any of it out. The host carries the patterns of the
// few symbols the plugins need (wowbg3_host_targets.inc, made from that file by tools/win/se_mappings.py) and
// resolves them once in the running program, the same way: a pattern has to match (every match coming to one
// address), or the symbol is not there and whoever asks is told so. Nothing is assumed from a build number.
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "log.h"

namespace {

using bg3le::logf;

struct Pattern {
    const char* symbol;
    int indirect;  // 1: the address the instruction at `ref` refers to; 0: the place itself
    int ref, n;
    const short* bytes;
};
const Pattern kPatterns[] = {
#include "wowbg3_host_targets.inc"
};
const int kCount = sizeof kPatterns / sizeof kPatterns[0];
std::uintptr_t g_found[kCount];
std::once_flag g_once;

// The address a rip-relative instruction refers to: call/jmp rel32, or an instruction with a prefix, one opcode
// byte, a modrm byte and a rel32 (mov/lea/cmp reg, [rip+x]), as the extender reads them.
std::uintptr_t refers_to(const std::uint8_t* at) {
    std::int32_t rel;
    if (at[0] == 0xe8 || at[0] == 0xe9) {
        std::memcpy(&rel, at + 1, 4);
        return reinterpret_cast<std::uintptr_t>(at) + 5 + rel;
    }
    if ((at[0] & 0xf0) == 0x40 && (at[2] & 0xc7) == 0x05) {
        std::memcpy(&rel, at + 3, 4);
        return reinterpret_cast<std::uintptr_t>(at) + 7 + rel;
    }
    return 0;
}

void resolve_all() {
    auto* base = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    const std::uint8_t* text = nullptr;
    std::size_t size = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (std::memcmp(sec[i].Name, ".text", 6) == 0) { text = base + sec[i].VirtualAddress; size = sec[i].Misc.VirtualSize; }
    }
    if (text == nullptr) { logf("host: bg3.exe has no .text section: no engine symbol is found"); return; }
    int found = 0;
    for (int k = 0; k < kCount; k++) {
        const Pattern& p = kPatterns[k];
        // The longest run of fixed bytes is searched for; the whole pattern is checked where it is found.
        int best = 0, best_at = 0, run = 0, run_at = 0;
        for (int i = 0; i <= p.n; i++) {
            if (i < p.n && p.bytes[i] >= 0) { if (run++ == 0) run_at = i; }
            else { if (run > best) { best = run; best_at = run_at; } run = 0; }
        }
        std::uint8_t anchor[64];
        if (best > 64) best = 64;
        for (int i = 0; i < best; i++) anchor[i] = static_cast<std::uint8_t>(p.bytes[best_at + i]);
        std::uintptr_t value = 0;
        int matches = 0, differ = 0;
        for (std::size_t at = static_cast<std::size_t>(best_at); best > 0 && at + p.n - best_at <= size; at++) {
            const void* hit = std::memchr(text + at, anchor[0], size - at - (p.n - best_at) + 1);
            if (hit == nullptr) break;
            at = static_cast<const std::uint8_t*>(hit) - text;
            if (std::memcmp(text + at, anchor, best) != 0) continue;
            const std::uint8_t* start = text + at - best_at;
            bool all = true;
            for (int i = 0; i < p.n && all; i++) all = p.bytes[i] < 0 || start[i] == static_cast<std::uint8_t>(p.bytes[i]);
            if (!all) continue;
            const std::uintptr_t v = p.indirect ? refers_to(start + p.ref) : reinterpret_cast<std::uintptr_t>(start + p.ref);
            matches++;
            if (value == 0) value = v;
            else if (v != value) differ = 1;
        }
        if (matches > 0 && value != 0 && !differ) {
            g_found[k] = value;
            found++;
        } else {
            logf("host: engine symbol %s not found (%d matches%s): what needs it stays off", p.symbol, matches, differ ? ", at different addresses" : "");
        }
    }
    logf("host: %d of %d engine symbols found in bg3.exe by the Script Extender's patterns", found, kCount);
}

std::uintptr_t target(const char* symbol) {
    std::call_once(g_once, resolve_all);
    for (int k = 0; k < kCount; k++) if (std::strcmp(kPatterns[k].symbol, symbol) == 0) return g_found[k];
    return 0;
}

// What a global holds, read without a fault (0 before the engine has set it).
void* global_value(const char* symbol) {
    const std::uintptr_t at = target(symbol);
    void* value = nullptr;
    SIZE_T got = 0;
    if (at == 0 || !ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(at), &value, sizeof value, &got) || got != sizeof value) return nullptr;
    return value;
}

}  // namespace

// ---- research: where the client's state machine and its current state are (logged; changes nothing) ----
// bg3le holds the loading screen through the PrepareRunning state's readiness slot (Linux: slot 6, which starts
// `cmp byte [rdi+0x14], 0`). No vtable in the Windows file has a slot 6 of that form, so it is found in the running
// game: at each of the client's state changes the EoCClient object's fields are searched for its GameStateMachine
// (bg3se's layout: the current state's object at +0, the state's number at +8), and the state's vtable and the
// first bytes of its slots are logged. Read with ReadProcessMemory only.
namespace {
bool readable(const void* at, void* out, size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), at, out, n, &got) && got == n;
}
bool in_image(std::uintptr_t v) {
    auto* base = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto b = reinterpret_cast<std::uintptr_t>(base);
    return v >= b && v < b + nt->OptionalHeader.SizeOfImage;
}
}  // namespace
void research_client_state(const char* name, int number) {
    static int said = 0;
    if (said > 40) return;
    void* client = global_value("ecl__EoCClient");
    if (client == nullptr) { if (said++ == 0) logf("research: no EoCClient yet (%s)", name); return; }
    const auto image = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    std::uintptr_t fields[96] = {};
    if (!readable(client, fields, sizeof fields)) return;
    for (int f = 0; f < 96; f++) {
        std::uintptr_t m = fields[f], cur = 0, vt = 0;
        std::uint32_t state = 0;
        if (m < 0x10000 || in_image(m) || !readable(reinterpret_cast<void*>(m), &cur, 8)
            || !readable(reinterpret_cast<void*>(m + 8), &state, 4) || static_cast<int>(state) != number) continue;
        if (cur < 0x10000 || !readable(reinterpret_cast<void*>(cur), &vt, 8) || !in_image(vt)) continue;
        std::uintptr_t slots[12] = {};
        readable(reinterpret_cast<void*>(vt), slots, sizeof slots);
        char line[1400];
        int n = std::snprintf(line, sizeof line, "research: client state %s (%d): EoCClient+0x%x is its machine; state object vtable rva 0x%llx; slots:",
                              name, number, f * 8, static_cast<unsigned long long>(vt - image));
        for (int k = 0; k < 12 && n < static_cast<int>(sizeof line) - 60; k++) {
            std::uint8_t code[12] = {};
            readable(reinterpret_cast<void*>(slots[k]), code, sizeof code);
            n += std::snprintf(line + n, sizeof line - n, " [%d] rva 0x%llx ", k, static_cast<unsigned long long>(slots[k] - image));
            for (int b = 0; b < 12; b++) n += std::snprintf(line + n, sizeof line - n, "%02x", code[b]);
        }
        logf("%s", line);
        said++;
        return;
    }
    if (said++ < 40) logf("research: client state %s (%d): no field of EoCClient holds a machine in that state", name, number);
}

// Under bg3le's names, for the plugins' lookups (plugins/win/dlfcn.h asks the host first).
extern "C" {
// The server's and the client's level manager, or null before there is one.
__declspec(dllexport) void* bg3le_server_level_manager() { return global_value("esv__LevelManager"); }
__declspec(dllexport) void* bg3le_client_level_manager() { return global_value("ecl__LevelManager"); }
// An engine function or global by the name the Script Extender's table gives it; 0 when it is not found.
__declspec(dllexport) std::uintptr_t bg3le_game_symbol(const char* name) { return name ? target(name) : 0; }
// The engine's own allocator: memory the engine may free, and memory of the engine's the plugin may free.
__declspec(dllexport) bool bg3le_game_allocator_ready() {
    return target("ls__GlobalAllocator__Get") && target("ls__GlobalAllocator__Alloc") && target("ls__GlobalAllocator__Free");
}
__declspec(dllexport) void* _ZN5bg3se12GameAllocRawEm(std::size_t size) {
    if (!bg3le_game_allocator_ready()) return nullptr;
    auto get = reinterpret_cast<void* (*)()>(target("ls__GlobalAllocator__Get"));
    auto alloc = reinterpret_cast<void* (*)(void*, std::size_t, int, int, std::uint64_t)>(target("ls__GlobalAllocator__Alloc"));
    return alloc(get(), size, 2, 0, 8);  // pool 2, alignment 8: as the extender's own BG3Alloc
}
__declspec(dllexport) void _ZN5bg3se8GameFreeEPv(void* p) {
    if (p == nullptr || !bg3le_game_allocator_ready()) return;
    auto get = reinterpret_cast<void* (*)()>(target("ls__GlobalAllocator__Get"));
    auto free_ = reinterpret_cast<void (*)(void*, void*)>(target("ls__GlobalAllocator__Free"));
    free_(get(), p);
}
}
