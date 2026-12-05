// wowbg3_host_gates.cpp: the loading-screen hold on Windows (bg3le patch 0004's behaviour, from beside the extender).
//
// On Linux bg3le hooks slot 6 of ecl::GameStatePrepareRunning's vtable, the predicate the client's state machine asks
// before it leaves PrepareRunning for the queued Running: while a plugin's state gate holds "PrepareRunning" ->
// "Running" the predicate answers "not yet", so the loading screen stays up while the server runs the level. The
// Windows game is the same machine with MSVC's layout (one destructor slot, derived fields not packed into the base):
//   - ecl::GameStateMachine::Update asks the current state's slot 5 (vtable+0x28) when a state is queued and takes it
//     only on yes; on no it runs the state's slot 4 (the per-frame update) as every frame.
//   - PrepareRunning's slot 5 starts `cmp byte [rcx+0x18], 0; je` (its done flag, set by slot 4 once the level's
//     start is synced) and also asks one engine flag of its own.
// The server half of patch 0004: a Save the server queued next while it runs needs the client to save too, which a
// held client cannot, so the server would wait in Save and the level would not run under the held loading screen.
// esv::GameStateMachine::Update asks the current server state's slot 6 (vtable+0x30) before it takes a queued state;
// on the server's Running state that slot answers "not yet" while the client is held and the next queued state is
// Save (server state ids: Running 13, Save 14, bg3se's esv::GameState). The Save is taken as the hold ends.
//
// Both vtables are found in bg3.exe by the code that builds the state objects (the id written at +0x10, then the
// vtable), every match coming to one vtable, and each slot is checked by its first instructions before it is
// written. Anything else leaves the gates off and says so (state_gate_can_hold answers 0, add_state_gate -2): never
// a guess.
//
// What is not here: holding a queued switch (patch 0003: SwapLevel -> StopLoading and the like). The launcher holds
// at PrepareRunning wherever the host can (state_gate_can_hold("PrepareRunning", "Running") = 1), so it is not asked.

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "game_state.h"
#include "log.h"

extern "C" std::uintptr_t bg3le_game_symbol(const char* name);  // wowbg3_host_targets.cpp

namespace bg3le {
bool plugins_state_held(char const* from, char const* to);  // src/plugins.cpp
}  // namespace bg3le

namespace {

using bg3le::logf;

bool safe_read(const void* at, void* out, size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), at, out, n, &got) && got == n;
}

std::uintptr_t image() { return reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)); }

// bg3.exe's code section.
bool text_section(const std::uint8_t** text, std::size_t* size) {
    auto* base = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (std::memcmp(sec[i].Name, ".text", 6) == 0) {
            *text = base + sec[i].VirtualAddress;
            *size = sec[i].Misc.VirtualSize;
            return true;
        }
    }
    return false;
}

// The vtable that every place matching `pat` (-1: any byte) loads with the `lea rax, [rip+x]` at `lea`; 0 when there
// is no match or the matches disagree. `*count` gets the number of matches.
std::uintptr_t vtable_by_builder(const short* pat, int n, int lea, int* count) {
    const std::uint8_t* text = nullptr;
    std::size_t size = 0;
    *count = 0;
    if (!text_section(&text, &size) || size < (std::size_t)n) return 0;
    std::uintptr_t found = 0;
    for (std::size_t at = 0; at + n <= size; at++) {
        if (text[at] != (std::uint8_t)pat[0]) continue;
        bool all = true;
        for (int i = 1; i < n && all; i++) all = pat[i] < 0 || text[at + i] == (std::uint8_t)pat[i];
        if (!all) continue;
        const std::uint8_t* l = text + at + lea;
        if (l[0] != 0x48 || l[1] != 0x8d || l[2] != 0x05) return 0;
        std::int32_t rel;
        std::memcpy(&rel, l + 3, 4);
        const std::uintptr_t vt = reinterpret_cast<std::uintptr_t>(l) + 7 + rel;
        if (found != 0 && vt != found) return 0;
        found = vt;
        ++*count;
    }
    return found;
}

// mov dword [rax+0x10], 17 (ecl::GameState PrepareRunning); lea rax, [vtable]; mov [rbx], rax; mov [rbx+0x18], sil
constexpr short kPrepareBuilder[] = {0xC7, 0x40, 0x10, 0x11, 0x00, 0x00, 0x00, 0x48, 0x8D, 0x05, -1, -1, -1, -1,
                                     0x48, 0x89, 0x03, 0x40, 0x88, 0x73, 0x18};
// cmp byte [rcx+0x18], 0; je
constexpr unsigned char kPrepareReadyCode[] = {0x80, 0x79, 0x18, 0x00, 0x74};
constexpr int kPrepareReadySlot = 5;
// mov dword [rax+0x10], 13 (esv::GameState Running); lea rax, [vtable]; mov [rbx], rax; mov [rbx+0x18], edi
constexpr short kServerRunningBuilder[] = {0xC7, 0x40, 0x10, 0x0D, 0x00, 0x00, 0x00, 0x48, 0x8D, 0x05, -1, -1, -1, -1,
                                           0x48, 0x89, 0x03, 0x89, 0x7B, 0x18};
// cmp dword [rcx+0x18], 1; seta al; ret
constexpr unsigned char kServerMayLeaveCode[] = {0x83, 0x79, 0x18, 0x01, 0x0F, 0x97, 0xC0, 0xC3};
constexpr int kServerMayLeaveSlot = 6;

// esv::EoCServer +0xa0: its GameStateMachine (bg3se's EoCServer); the machine: +0x08 current state, +0x10 its id,
// +0x18 queued states (a ring of state objects), +0x20 capacity, +0x24 count, +0x28 head, as
// esv::GameStateMachine::Update reads them. A state object's id is at +0x10.
constexpr std::size_t kServerMachine = 0xa0;
constexpr std::size_t kMachineCurrent = 0x08, kMachineCurrentId = 0x10, kMachineQueue = 0x18, kMachineCount = 0x24,
                      kMachineHead = 0x28, kStateId = 0x10;
constexpr std::uint32_t kServerRunning = 13, kServerSave = 14;

using ReadyProc = bool (*)(void*);
std::atomic<ReadyProc> g_prepare_ready{nullptr};
std::atomic<ReadyProc> g_server_may_leave{nullptr};
std::atomic<bool> g_prepare_holding{false};
std::once_flag g_once;
bool g_prepare_ok = false;

// Writes one vtable slot (in .rdata) and gives back what was there.
bool write_slot(std::uintptr_t* slot, std::uintptr_t value) {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) return false;
    __atomic_store_n(slot, value, __ATOMIC_RELEASE);
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof *slot, old, &ignored);
    return true;
}

// The client's PrepareRunning -> Running predicate, as bg3le's prepare_running_ready_hook.
bool prepare_ready_hook(void* state) {
    const bool ready = g_prepare_ready.load(std::memory_order_acquire)(state);
    if (!ready) return false;
    if (bg3le::plugins_state_held("PrepareRunning", "Running")) {
        if (!g_prepare_holding.exchange(true)) {
            char const* server = bg3le::server_game_state();
            logf("gamestate: a plugin holds the client in PrepareRunning (server %s)", server != nullptr ? server : "?");
        }
        return false;
    }
    if (g_prepare_holding.exchange(false)) logf("gamestate: the client's PrepareRunning is released");
    return true;
}

// The server's queued Save while the client is held: the next queued state's id, read from the machine.
bool server_save_is_next(void* state) {
    const std::uintptr_t at = bg3le_game_symbol("esv__EoCServer");
    void* server = nullptr;
    char* machine = nullptr;
    void* current = nullptr;
    void** ring = nullptr;
    void* next = nullptr;
    std::uint32_t id = 0, count = 0, head = 0, nextId = 0;
    return at != 0 && safe_read(reinterpret_cast<void*>(at), &server, sizeof server) && server != nullptr
        && safe_read(static_cast<char*>(server) + kServerMachine, &machine, sizeof machine) && machine != nullptr
        && safe_read(machine + kMachineCurrent, &current, sizeof current) && current == state
        && safe_read(machine + kMachineCurrentId, &id, sizeof id) && id == kServerRunning
        && safe_read(machine + kMachineCount, &count, sizeof count) && count > 0
        && safe_read(machine + kMachineQueue, &ring, sizeof ring) && ring != nullptr
        && safe_read(machine + kMachineHead, &head, sizeof head)
        && safe_read(&ring[head], &next, sizeof next) && next != nullptr
        && safe_read(static_cast<char*>(next) + kStateId, &nextId, sizeof nextId) && nextId == kServerSave;
}

bool server_may_leave_hook(void* state) {
    const bool yes = g_server_may_leave.load(std::memory_order_acquire)(state);
    if (!yes || !g_prepare_holding.load(std::memory_order_acquire) || !server_save_is_next(state)) return yes;
    static std::atomic<bool> told{false};
    if (!told.exchange(true)) logf("gamestate: the server's queued Save waits while the client is held in PrepareRunning");
    return false;
}

// Finds and checks one state's vtable slot, then points it at `hook`. `name` for the log.
ReadyProc hook_state_slot(const char* name, const short* pat, int n, int slot, const unsigned char* code, int codeLen,
                          void* hook) {
    int count = 0;
    const std::uintptr_t vt = vtable_by_builder(pat, n, 7, &count);
    if (vt == 0) {
        logf("gamestate: %s's vtable not found (%d places build it, or they disagree)", name, count);
        return nullptr;
    }
    auto* slots = reinterpret_cast<std::uintptr_t*>(vt);
    std::uintptr_t fn = 0;
    unsigned char got[16] = {};
    if (!safe_read(&slots[slot], &fn, sizeof fn) || fn == 0 || !safe_read(reinterpret_cast<void*>(fn), got, codeLen)
        || std::memcmp(got, code, codeLen) != 0) {
        logf("gamestate: %s's slot %d (vtable rva %#llx) is not the predicate it was: not hooked", name, slot,
             (unsigned long long)(vt - image()));
        return nullptr;
    }
    if (!write_slot(&slots[slot], reinterpret_cast<std::uintptr_t>(hook))) {
        logf("gamestate: %s's slot %d could not be written", name, slot);
        return nullptr;
    }
    logf("gamestate: %s's slot %d hooked (vtable rva %#llx, %d builders, was rva %#llx)", name, slot,
         (unsigned long long)(vt - image()), count, (unsigned long long)(fn - image()));
    return reinterpret_cast<ReadyProc>(fn);
}

void gates_start() {
    // The original is published before the slot points at the hook: the hook never runs without it.
    int count = 0;
    const std::uintptr_t vt = vtable_by_builder(kPrepareBuilder, (int)(sizeof kPrepareBuilder / sizeof kPrepareBuilder[0]), 7, &count);
    std::uintptr_t fn = 0;
    if (vt != 0 && safe_read(reinterpret_cast<std::uintptr_t*>(vt) + kPrepareReadySlot, &fn, sizeof fn) && fn != 0)
        g_prepare_ready.store(reinterpret_cast<ReadyProc>(fn), std::memory_order_release);
    ReadyProc prep = hook_state_slot("ecl::GameStatePrepareRunning", kPrepareBuilder,
                                     (int)(sizeof kPrepareBuilder / sizeof kPrepareBuilder[0]), kPrepareReadySlot,
                                     kPrepareReadyCode, (int)sizeof kPrepareReadyCode,
                                     reinterpret_cast<void*>(&prepare_ready_hook));
    g_prepare_ok = prep != nullptr && prep == g_prepare_ready.load(std::memory_order_acquire);
    if (!g_prepare_ok) {
        logf("gamestate: the client cannot be held in PrepareRunning in this build: the loading screen is not held");
        return;
    }
    // The server half: without it a held client still loads, only the level waits for the release.
    count = 0;
    const std::uintptr_t svt = vtable_by_builder(kServerRunningBuilder,
                                                 (int)(sizeof kServerRunningBuilder / sizeof kServerRunningBuilder[0]), 7, &count);
    fn = 0;
    if (svt != 0 && safe_read(reinterpret_cast<std::uintptr_t*>(svt) + kServerMayLeaveSlot, &fn, sizeof fn) && fn != 0)
        g_server_may_leave.store(reinterpret_cast<ReadyProc>(fn), std::memory_order_release);
    ReadyProc srv = hook_state_slot("esv::GameStateRunning", kServerRunningBuilder,
                                    (int)(sizeof kServerRunningBuilder / sizeof kServerRunningBuilder[0]),
                                    kServerMayLeaveSlot, kServerMayLeaveCode, (int)sizeof kServerMayLeaveCode,
                                    reinterpret_cast<void*>(&server_may_leave_hook));
    if (srv == nullptr || srv != g_server_may_leave.load(std::memory_order_acquire))
        logf("gamestate: the server's queued Save does not wait for a held client in this build (an arrival autosave "
             "will keep the level from running under the held loading screen)");
}

}  // namespace

namespace bg3le {
// Gates are hooked at the first question (a plugin registering its gate at load, before any level): both slots
// belong to states that are not running then.
bool game_state_gate_hooked() {
    std::call_once(g_once, gates_start);
    return g_prepare_ok;
}
bool game_state_prepare_holdable() { return game_state_gate_hooked(); }
}  // namespace bg3le
