// wowbg3_host_win.cpp: the plugin host on Windows.
//
// On Linux the mod's native plugins are loaded by bg3le (the Linux Script Extender, patches/bg3le). Windows BG3 has
// the original Script Extender, which loads no plugins, so this DLL is the host there. It is the same host: bg3le's
// own src/plugins.cpp (with patches/bg3le-win's system seams) and its pak reader are compiled into it, and plugins
// get the same bg3le_host table (bg3le_plugin.h, ABI 1). What bg3le gave them from inside the extender, this file
// gives them from beside it, through the Script Extender's exported native interface
// (BG3Extender/Extender/Shared/APIExports.h: SEUpdaterNotifyWhenLoaded, SERegisterLuaStateChangeCallback,
// SEScheduleCallbackOnThread). Nothing of the extender is patched or replaced.
//
// The Lua the mod runs sees the same names as on Linux: Ext.Plugins.List/Get/Set/GetSettings and the
// Ext._Internal functions the mod calls. They are added to each of the extender's Lua states when it is made.
// This DLL carries its own copy of the extender's Lua (Norbyte's lua-dos, the commit its release was built from) to
// call into those states, so the release pins the extender's version; a state that does not answer as that Lua
// would is left alone (lua_check).
//
// BG3's Vulkan lookups go through wowbg3_host_vk.cpp (the game's device, early plugins, the record of its buffers);
// engine file overrides to files outside BG3's Data folder through wowbg3_host_paths.cpp.
// State gates: wowbg3_host_gates.cpp (the hold at PrepareRunning; a queued switch is not held on Windows).

#include <windows.h>
#include <knownfolders.h>
#include <psapi.h>
#include <objbase.h>
#include <shlobj.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

// The extender builds its Lua as C++ (a Lua error is a C++ exception there), and so does this DLL: as C, an error
// raised in one of the functions below would be a longjmp the extender's Lua never set up.
#include "lauxlib.h"
#include "lua.h"

#include "debug_server.h"
#include "game_state.h"
#include "log.h"

#ifndef WOWBG3_HOST_VERSION
#define WOWBG3_HOST_VERSION "dev"
#endif

void vulkan_start();  // wowbg3_host_vk.cpp
void research_client_state(const char* name, int number);  // wowbg3_host_targets.cpp
union SDL_Event;
void input_start();  // wowbg3_host_input.cpp
bool input_take(SDL_Event* event);
int l_inject_mouse(lua_State* L);
void fields_install(lua_State* L, const char* side);  // wowbg3_host_fields.cpp
// wowbg3_host_paths.cpp
void path_overrides_start(const char* when, bool last);
extern "C" void bg3le_path_override_clear();
int l_path_override_add(lua_State* L);
int l_path_override_get(lua_State* L);
int l_path_override_drop(lua_State* L);
int l_path_override_mine(lua_State* L);
int l_path_root_note(lua_State* L);

// src/plugins.cpp
union SDL_Event;
namespace bg3le {
void plugins_load();
void plugins_dispatch_frame();
bool plugins_dispatch_event(SDL_Event* event);
}  // namespace bg3le
extern "C" int bg3le_ext_plugin_list(lua_State* L);
extern "C" int bg3le_ext_plugin_settings(lua_State* L);
extern "C" int bg3le_ext_plugin_get(lua_State* L);
extern "C" int bg3le_ext_plugin_set(lua_State* L);

// The extender's Lua fork tells the extender of an error that a handler is about to take (ldebug.c,
// luaG_errormsg), so the extender's debugger can break on it. An error raised through this DLL's copy of that Lua
// (an argument error of one of the functions below) has no way to that debugger; the handler still gets it.
void nse_lua_report_handled_error(lua_State*) {}

namespace {

// ---- the log: <mod data>\logs\host.log beside the other logs of the mod, else %TEMP% ----
std::mutex g_log_mutex;
std::FILE* g_log;
char g_log_file[1024];

void log_open() {
    char dir[900] = "";
    const char* data = std::getenv("WOWBG3_DATA");
    const char* local = std::getenv("LOCALAPPDATA");
    if (data && *data) std::snprintf(dir, sizeof dir, "%s\\logs", data);
    else if (local && *local) std::snprintf(dir, sizeof dir, "%s\\Larian Studios\\Baldur's Gate 3\\Mods\\WOW-BG3\\data\\logs", local);
    if (dir[0]) {
        // Each folder of the path in turn: the mod's data folder may not exist yet on a first start.
        for (char* p = dir + 3; *p; p++) {
            if (*p != '\\') continue;
            *p = 0; CreateDirectoryA(dir, nullptr); *p = '\\';
        }
        CreateDirectoryA(dir, nullptr);
        std::snprintf(g_log_file, sizeof g_log_file, "%s\\host.log", dir);
        g_log = std::fopen(g_log_file, "ab");
    }
    if (!g_log) {
        char tmp[600] = ".";
        GetTempPathA(sizeof tmp, tmp);
        std::snprintf(g_log_file, sizeof g_log_file, "%swowbg3-host.log", tmp);
        g_log = std::fopen(g_log_file, "ab");
    }
}

void log_line(const char* tag, const char* fmt, va_list args) {
    char line[2048];
    std::vsnprintf(line, sizeof line, fmt, args);
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::lock_guard<std::mutex> held(g_log_mutex);
    if (!g_log) log_open();
    if (!g_log) return;
    std::fprintf(g_log, "%04d-%02d-%02d %02d:%02d:%02d.%03d %s%s\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
                 t.wMilliseconds, tag, line);
    std::fflush(g_log);
}

}  // namespace

// ---- what bg3le's plugin host and pak reader ask of the extender they were written inside ----
namespace bg3le {

void log_init() {}
void logf(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    log_line("", fmt, args);
    va_end(args);
}
const char* log_path() { return g_log_file; }
void log_mark_crash() {}
const char* log_previous_crash() { return ""; }
void statusf(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    log_line("", fmt, args);
    va_end(args);
}

// The game states, as the extender's own Lua names them (state_note, below). The pointers stay valid: a name is
// written into one of two buffers in turn and the pointer swapped after.
namespace {
struct StateName {
    char text[2][48];
    std::atomic<const char*> now{nullptr};
    int next = 0;
    void set(const char* name) {
        std::snprintf(text[next], sizeof text[next], "%s", name);
        now.store(text[next], std::memory_order_release);
        next ^= 1;
    }
};
StateName g_client_state, g_server_state;
}  // namespace
char const* client_game_state() { return g_client_state.now.load(std::memory_order_acquire); }
char const* server_game_state() { return g_server_state.now.load(std::memory_order_acquire); }
// game_state_gate_hooked, game_state_prepare_holdable: wowbg3_host_gates.cpp (the PrepareRunning hold).

}  // namespace bg3le

namespace {

using bg3le::logf;

// ---- reads of the game's memory that cannot fault the game ----
bool safe_read(const void* at, void* out, size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), at, out, n, &got) && got == n;
}

int l_peek(lua_State* L) {
    const auto addr = static_cast<std::uintptr_t>(luaL_checkinteger(L, 1));
    const int width = static_cast<int>(luaL_optinteger(L, 2, 8));
    std::uint64_t value = 0;
    if (width != 1 && width != 2 && width != 4 && width != 8) return luaL_error(L, "Peek width must be 1, 2, 4 or 8");
    if (!safe_read(reinterpret_cast<const void*>(addr), &value, (size_t)width)) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushinteger(L, static_cast<lua_Integer>(value));
    return 1;
}

int l_peek_string(lua_State* L) {
    const auto addr = static_cast<std::uintptr_t>(luaL_checkinteger(L, 1));
    char buf[512];
    size_t n = 0;
    for (; n + 1 < sizeof buf; n++) {
        if (!safe_read(reinterpret_cast<const void*>(addr + n), buf + n, 1)) {
            lua_pushnil(L);
            return 1;
        }
        if (buf[n] == 0) break;
    }
    buf[n] = 0;
    lua_pushstring(L, buf);
    return 1;
}

int l_getenv(lua_State* L) {
    const char* v = std::getenv(luaL_checkstring(L, 1));
    if (v) lua_pushstring(L, v);
    else lua_pushnil(L);
    return 1;
}

// Ext._Internal.HostStateNote(server, name, number): the extender's GameStateChanged event, for host->game_state().
int l_state_note(lua_State* L) {
    const int server = lua_toboolean(L, 1);
    const char* name = luaL_checkstring(L, 2);
    (server ? bg3le::g_server_state : bg3le::g_client_state).set(name);
    if (!server && lua_isinteger(L, 3)) research_client_state(name, static_cast<int>(lua_tointeger(L, 3)));
    return 0;
}

int l_host_version(lua_State* L) {
    lua_pushstring(L, WOWBG3_HOST_VERSION);
    return 1;
}

extern "C" std::uintptr_t bg3le_game_symbol(const char* name);  // wowbg3_host_targets.cpp
int l_image_base(lua_State* L) {
    lua_pushinteger(L, static_cast<lua_Integer>(reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr))));
    return 1;
}
int l_game_symbol(lua_State* L) {
    lua_pushinteger(L, static_cast<lua_Integer>(bg3le_game_symbol(luaL_checkstring(L, 1))));
    return 1;
}

// ---- the Script Extender's native interface ----
enum class ApiContext : uint32_t { Client = 0, Server = 1 };
enum class ApiLuaEvent : uint32_t { Unloading = 0, Unloaded = 1, Loading = 2, Loaded = 3 };
using LuaStateChangeProc = void(ApiContext, ApiLuaEvent, lua_State*, void*);
using ThreadedProc = void(void*);
using LoadCompletionProc = void(HMODULE, void*);
struct {
    uint32_t (*version)();
    void (*on_lua_state)(LuaStateChangeProc*, void*);
    void (*on_thread)(ApiContext, ThreadedProc*, void*);
} g_se;

// The mod's Lua names, made of the functions above. In Lua, run by this DLL's copy of the extender's Lua.
const char kPrelude[] = R"lua(
local I = Ext._Internal
if type(I) ~= "table" then I = {}; Ext._Internal = I end
I.Peek, I.PeekString, I.Getenv = ...
local list, settings, get, set, note, version, mouse = select(4, ...)
I.InjectMouse = mouse
-- Research (read only): bg3.exe's load address and an engine symbol the host found by the extender's patterns.
I.ImageBase, I.GameSymbol = select(11, ...)
-- Engine file overrides (wowbg3_host_paths.cpp). bg3le's names, and Ext.IO.AddPathOverride as the mod calls it on
-- Linux: the extender refuses a target outside BG3's Data folder (a drive letter or a ".."), which is where the mod's
-- own files are (made at run time in its IO folder); those go to the host, resolved to the absolute file, and
-- everything else to the extender's own function as before. GetPathOverride asks the host first, as the engine's
-- file reader meets the host's table first.
local pathAdd, pathGet, pathDrop, pathMine, pathRoot = select(13, ...)
I.PathOverrideAdd, I.PathOverrideGet = pathAdd, pathGet
local extIO = Ext.IO
if type(extIO) == "table" and type(extIO.AddPathOverride) == "function" and type(extIO.GetPathOverride) == "function" then
  local seAdd, seGet = extIO.AddPathOverride, extIO.GetPathOverride
  -- The Data root as the extender's own calls give it (a made-up path through them, as the mod's Lua finds the root),
  -- once per Lua state before the host's first override: the host compares it with the root it reads itself.
  local rootNoted = false
  local function noteRoot()
    if rootNoted then return end
    rootNoted = true
    if seAdd("WowBg3Host/root-probe", "x") then
      local abs = seGet("WowBg3Host/root-probe")
      if type(abs) == "string" and abs:sub(-2) == "/x" then pathRoot(abs:sub(1, -3)) end
    end
  end
  extIO.AddPathOverride = function(path, overridePath, ...)
    path, overridePath = tostring(path), tostring(overridePath)
    if not pathMine(path, overridePath) then
      pathDrop(path)
      return seAdd(path, overridePath, ...)
    end
    noteRoot()
    if pathAdd(path, overridePath) then return true end
    Ext.Log.PrintError("wowbg3 host: no path override " .. path .. " -> " .. overridePath .. " (the host's log says why)")
    return false
  end
  extIO.GetPathOverride = function(path)
    local p = pathGet(tostring(path))
    if p ~= nil then return p end
    return seGet(path)
  end
end
I.PluginList, I.PluginSettings, I.PluginGet, I.PluginSet, I.HostVersion = list, settings, get, set, version
Ext.Plugins = {
  List = function() return list() end,
  GetSettings = function(name) return settings(tostring(name)) end,
  Get = function(name, id) return get(tostring(name), tostring(id)) end,
  Set = function(name, id, value) return set(tostring(name), tostring(id), value) end,
}
-- bg3le's raw physics query, as far as the mod uses it: op 0 is the level's RaycastClosest, which the stock
-- extender has under its own name with the same arguments in the same order (source, destination, type, include,
-- exclude, context). The mod's plugin answers one reserved context of that very call (WowNative.lua).
I.PhysicsQuery = function(op, client, x1, y1, z1, x2, y2, z2, _, _, _, _, _, kind, include, exclude, context)
  if op ~= 0 then error("wowbg3 host: PhysicsQuery op " .. tostring(op) .. " is not on Windows (only 0, RaycastClosest)", 2) end
  local hit = Ext.Level.RaycastClosest({x1, y1, z1}, {x2, y2, z2}, kind, include, exclude, context)
  return hit ~= nil, 0
end
-- The modules BG3 loaded in this session, by place (bg3le: ModCount, ModUuidAt): the stock extender's load order.
I.ModCount = function() return #Ext.Mod.GetLoadOrder() end
I.ModUuidAt = function(i) return Ext.Mod.GetLoadOrder()[i + 1] end
-- An enum's values by place (bg3le: EnumValueAt(name, index) -> label, value; nil past the end): from the stock
-- extender's enum table, which holds each number with its label.
local enumLists = {}
I.EnumValueAt = function(enum, i)
  local list = enumLists[enum]
  if list == nil then
    list = {}
    local e = Ext.Enums[enum]
    if e ~= nil then
      for k, v in pairs(e) do
        if type(k) == "number" then list[#list + 1] = {tostring(v), k} end
      end
      table.sort(list, function(a, b) return a[2] < b[2] end)
    end
    enumLists[enum] = list
  end
  local it = list[i + 1]
  if it ~= nil then return it[1], it[2] end
end
local server = Ext.IsServer()
Ext.Events.GameStateChanged:Subscribe(function(e)
  local ok, number = pcall(function() return e.ToState.Value end)
  note(server, tostring(e.ToState), ok and math.type(number) == "integer" and number or nil)
end)
)lua";

// Whether L answers as the Lua this DLL was built with does: its version number, and Ext as a table.
bool lua_check(lua_State* L) {
    const lua_Number* v = lua_version(L);
    if (v == nullptr || *v != LUA_VERSION_NUM) return false;
    const int top = lua_gettop(L);
    const bool ok = lua_getglobal(L, "Ext") == LUA_TTABLE;
    lua_settop(L, top);
    return ok;
}

bool g_events_hooked;  // set by events_start, below
std::atomic<bool> g_plugins_loaded{false};
std::atomic<bool> g_frames_armed{false};
std::atomic<bool> g_tick_queued{false};

// The plugins' frame, once per client update as bg3le gives it (Linux: from its ecl::GameStateMachine::Update hook).
// Here the extender's client update runs it: SEScheduleCallbackOnThread queues it for the client thread, and the
// extender drains that queue at each update (ThreadedExtenderState::RunPendingTasks, `while (try_pop) fun()`). So the
// tick must never queue itself again from inside: the drain would never end and the client update never return (the
// first Windows starts with the extender stood still in LoadModule that way, the main thread spinning in the tick).
// It is queued from the game's event poll instead (host_poll_event, the main loop, every frame), one at a time.
void frame_tick(void*) {
    g_tick_queued.store(false, std::memory_order_release);
    bg3le::plugins_dispatch_frame();
}
void frame_arm() {
    if (g_frames_armed.load(std::memory_order_acquire) && !g_tick_queued.exchange(true, std::memory_order_acq_rel))
        g_se.on_thread(ApiContext::Client, frame_tick, nullptr);
}

void on_lua_state(ApiContext context, ApiLuaEvent event, lua_State* L, void*) {
    const char* side = context == ApiContext::Server ? "server" : "client";
    // The host's file overrides last as long as the extender's own: it clears its table when the client's extension
    // state is reset, which shuts the client's Lua state down; the mod's bootstrap adds them again in the next one.
    if (context == ApiContext::Client && event == ApiLuaEvent::Unloading) bg3le_path_override_clear();
    if (event != ApiLuaEvent::Loading) return;
    // The plugins start at the game's first event poll (events_start); without that hook, here: the engine and its
    // allocator are up by the first Lua state. plugins_load runs once whoever calls it.
    if (!g_events_hooked && !g_plugins_loaded.exchange(true)) {
        bg3le::plugins_load();
    }
    // The host's file-reader and stats-load hooks go ahead of the extender's (wowbg3_host_paths.cpp); by the first Lua
    // state the extender has made its own, so this is their last try. After the plugins, as at an event poll.
    path_overrides_start("the first Lua state", true);
    if (context == ApiContext::Client && !g_frames_armed.exchange(true)) {
        if (g_events_hooked) frame_arm();
        else logf("host: no event poll seen (SDL_PollEvent not swapped): the plugins get no per-frame call");
    }
    if (!lua_check(L)) {
        logf("host: the %s Lua state does not answer as Lua %s of this build: Ext.Plugins is not added (extender version changed?)", side,
             LUA_RELEASE);
        return;
    }
    const int top = lua_gettop(L);
    if (luaL_loadbuffer(L, kPrelude, sizeof kPrelude - 1, "=wowbg3-host") == LUA_OK) {
        lua_pushcfunction(L, l_peek);
        lua_pushcfunction(L, l_peek_string);
        lua_pushcfunction(L, l_getenv);
        lua_pushcfunction(L, bg3le_ext_plugin_list);
        lua_pushcfunction(L, bg3le_ext_plugin_settings);
        lua_pushcfunction(L, bg3le_ext_plugin_get);
        lua_pushcfunction(L, bg3le_ext_plugin_set);
        lua_pushcfunction(L, l_state_note);
        lua_pushcfunction(L, l_host_version);
        lua_pushcfunction(L, l_inject_mouse);
        lua_pushcfunction(L, l_image_base);
        lua_pushcfunction(L, l_game_symbol);
        lua_pushcfunction(L, l_path_override_add);
        lua_pushcfunction(L, l_path_override_get);
        lua_pushcfunction(L, l_path_override_drop);
        lua_pushcfunction(L, l_path_override_mine);
        lua_pushcfunction(L, l_path_root_note);
        if (lua_pcall(L, 17, 0, 0) != LUA_OK) {
            logf("host: the %s prelude failed: %s", side, lua_tostring(L, -1));
        } else {
            logf("host: Ext.Plugins and Ext._Internal added to the %s Lua state", side);
            fields_install(L, side);
        }
    } else {
        logf("host: the prelude did not load: %s", lua_tostring(L, -1));
    }
    lua_settop(L, top);
}

void slot_profile(HMODULE module, const char* what);  // below
void on_extender_loaded(HMODULE se, void*) {
    g_se.version = reinterpret_cast<uint32_t (*)()>(GetProcAddress(se, "SEGetAPIVersion"));
    g_se.on_lua_state = reinterpret_cast<void (*)(LuaStateChangeProc*, void*)>(GetProcAddress(se, "SERegisterLuaStateChangeCallback"));
    g_se.on_thread = reinterpret_cast<void (*)(ApiContext, ThreadedProc*, void*)>(GetProcAddress(se, "SEScheduleCallbackOnThread"));
    if (!g_se.version || !g_se.on_lua_state || !g_se.on_thread) {
        logf("host: this Script Extender has no native interface (SEGetAPIVersion and the rest): nothing is added");
        return;
    }
    const uint32_t v = g_se.version();
    if ((v >> 16) != 1) {
        logf("host: the Script Extender's native interface is version %u.%u, this host knows 1.x: nothing is added", v >> 16, v & 0xffff);
        return;
    }
    slot_profile(se, "the Script Extender");
    g_se.on_lua_state(on_lua_state, nullptr);
    logf("host: with the Script Extender (native interface %u.%u)", v >> 16, v & 0xffff);
}

// The loaded module that exports `name`, or null. Not by file name: the extender's updater is a DWrite.dll in the
// game's bin folder, and Windows' own DWrite.dll is loaded beside it under the same name (the first start found that
// one by name, which exports none of the extender's functions).
HMODULE module_exporting(const char* name) {
    HMODULE mods[1024];
    DWORD need = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need)) return nullptr;
    for (DWORD i = 0; i < need / sizeof mods[0] && i < 1024; i++)
        if (GetProcAddress(mods[i], name) != nullptr) return mods[i];
    return nullptr;
}

// The extender itself (BG3ScriptExtender.dll) once it is in; until then its updater, which tells when it is.
DWORD WINAPI wait_for_extender(void*) {
    using Notify = void(LoadCompletionProc*, void*);
    for (int i = 0; i < 1200; i++) {  // two minutes
        if (HMODULE se = module_exporting("SERegisterLuaStateChangeCallback")) {
            on_extender_loaded(se, nullptr);
            return 0;
        }
        if (HMODULE updater = module_exporting("SEUpdaterNotifyWhenLoaded")) {
            if (auto notify = reinterpret_cast<Notify*>(GetProcAddress(updater, "SEUpdaterNotifyWhenLoaded"))) {
                notify(on_extender_loaded, nullptr);
                return 0;
            }
        }
        Sleep(100);
    }
    logf("host: no Script Extender in this game (no module exports its native interface): the mod's Lua gets no Ext.Plugins");
    return 0;
}

}  // namespace

// ---- a module's imports: one imported function swapped for another (the import table's slot) ----
// Returns the function that was there, or null when `module` does not import `name` from `dll`.
void* import_swap(HMODULE module, const char* dll, const char* name, void* with) {
    auto* base = reinterpret_cast<std::uint8_t*>(module);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0) return nullptr;
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name != 0; d++) {
        if (_stricmp(reinterpret_cast<const char*>(base + d->Name), dll) != 0 || d->OriginalFirstThunk == 0) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->FirstThunk);
        for (; names->u1.AddressOfData != 0; names++, slots++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            auto* by = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (std::strcmp(by->Name, name) != 0) continue;
            DWORD old = 0;
            void* was = reinterpret_cast<void*>(slots->u1.Function);
            // The slot has to hold the function already (Windows fills a program's import slots before it starts any
            // DLL): a slot not yet filled holds no address of a loaded module, and is left alone.
            HMODULE owner = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    static_cast<LPCWSTR>(was), &owner) || owner == nullptr || owner == module) {
                return nullptr;
            }
            if (!VirtualProtect(&slots->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) return nullptr;
            slots->u1.Function = reinterpret_cast<ULONG_PTR>(with);
            VirtualProtect(&slots->u1.Function, sizeof(void*), old, &old);
            return was;
        }
    }
    return nullptr;
}

namespace {

// ---- a test slot's own profile ----
// With WOWBG3_PROFILE_ROOT set (the harness's slot script; no player sets it), BG3 and the extender are told that
// folder is the user's local application data, so the slot's saves and mod list are its own and the player's
// profile is never read or written. Unset: nothing is swapped.
wchar_t g_profile_root[600];
HRESULT(WINAPI* g_real_known_folder)(REFKNOWNFOLDERID, DWORD, HANDLE, PWSTR*);
HRESULT WINAPI slot_known_folder(REFKNOWNFOLDERID id, DWORD flags, HANDLE token, PWSTR* out) {
    if (IsEqualGUID(id, FOLDERID_LocalAppData)) {
        const size_t bytes = (wcslen(g_profile_root) + 1) * sizeof(wchar_t);
        *out = static_cast<PWSTR>(CoTaskMemAlloc(bytes));
        if (*out == nullptr) return E_OUTOFMEMORY;
        memcpy(*out, g_profile_root, bytes);
        return S_OK;
    }
    return g_real_known_folder(id, flags, token, out);
}
void slot_profile(HMODULE module, const char* what) {
    if (g_profile_root[0] == 0) return;
    void* was = import_swap(module, "SHELL32.dll", "SHGetKnownFolderPath", reinterpret_cast<void*>(&slot_known_folder));
    if (was != nullptr && was != reinterpret_cast<void*>(&slot_known_folder) && g_real_known_folder == nullptr) {
        g_real_known_folder = reinterpret_cast<decltype(g_real_known_folder)>(was);
    }
    logf("host: test slot: %s %s the slot's profile folder", what, was ? "is given" : "does not ask the shell for a profile folder, so it is NOT given");
}
// A test slot is no player's game: it runs as BG3 does with Steam closed. BG3 is told Steam is not there (the three
// calls it starts Steam's interface with), so the slot never restarts itself through Steam into the player's own
// install, and no achievement, play time or cloud file of the player's account is touched by a test.
bool slot_no_steam_bool() { return false; }
bool slot_no_restart(std::uint32_t) { return false; }
void slot_profile_start() {
    const char* root = std::getenv("WOWBG3_PROFILE_ROOT");
    if (root == nullptr || *root == 0 || !MultiByteToWideChar(CP_UTF8, 0, root, -1, g_profile_root, 600)) return;
    CreateDirectoryW(g_profile_root, nullptr);
    SetEnvironmentVariableW(L"LOCALAPPDATA", g_profile_root);  // what reads the variable follows too
    _wputenv_s(L"LOCALAPPDATA", g_profile_root);
    g_real_known_folder = &SHGetKnownFolderPath;
    HMODULE exe = GetModuleHandleW(nullptr);
    void* folder = import_swap(exe, "SHELL32.dll", "SHGetKnownFolderPath", reinterpret_cast<void*>(&slot_known_folder));
    void* restart = import_swap(exe, "steam_api64.dll", "SteamAPI_RestartAppIfNecessary", reinterpret_cast<void*>(&slot_no_restart));
    void* init = import_swap(exe, "steam_api64.dll", "SteamAPI_Init", reinterpret_cast<void*>(&slot_no_steam_bool));
    void* running = import_swap(exe, "steam_api64.dll", "SteamAPI_IsSteamRunning", reinterpret_cast<void*>(&slot_no_steam_bool));
    if (folder == nullptr || restart == nullptr || init == nullptr || running == nullptr) {
        // Not a slot then: rather no game than a test in the player's own profile or on the player's Steam account.
        logf("host: test slot: BG3 could not be given the slot's profile folder (%d) or kept from Steam (%d %d %d): ending this BG3",
             folder != nullptr, restart != nullptr, init != nullptr, running != nullptr);
        TerminateProcess(GetCurrentProcess(), 3);
    }
    logf("host: test slot: BG3's profile folder is the slot's, and it runs as with Steam closed");
}

// ---- the game's events ----
// BG3 takes its input from SDL_PollEvent (the one event call bg3.exe imports from SDL2.dll). As in bg3le: the plugins
// start at the game's first poll, when the engine is up, and see each event the game is about to get; an event a
// plugin keeps is not handed to the game.
int (*g_real_poll)(SDL_Event*);
int host_poll_event(SDL_Event* event) {
    bg3le::plugins_load();
    // After the plugins: the launcher has registered the mod's IO folder, where the boot overrides are. Before BG3's
    // module load if the extender has hooked by now (wowbg3_host_paths.cpp).
    path_overrides_start("an event poll", false);
    frame_arm();  // the plugins' frame for the client's next update (frame_tick, above)
    if (input_take(event)) return 1;  // a queued click or move, ahead of SDL's own (wowbg3_host_input.cpp)
    int result = g_real_poll(event);
    if (result == 1 && event != nullptr && bg3le::plugins_dispatch_event(event)) result = 0;
    return result;
}
void events_start() {
    void* was = import_swap(GetModuleHandleW(nullptr), "SDL2.dll", "SDL_PollEvent", reinterpret_cast<void*>(&host_poll_event));
    if (was == nullptr) {
        logf("host: bg3.exe does not import SDL_PollEvent: plugins get no events and start with the first Lua state");
        return;
    }
    g_real_poll = reinterpret_cast<int (*)(SDL_Event*)>(was);
    g_events_hooked = true;
}

}  // namespace

// ---- bg3le's functions that plugins look up by name, under the very names they have on Linux ----
// (Plugins find them with dlsym, which on Windows asks the host first: plugins/win/dlfcn.h.) What is not here yet is
// simply not found, and each plugin already stays out of what it cannot find: the engine's allocator and level
// managers, symbols by name, path overrides and the boot overrides (wowbg3_host_paths.cpp), the mod's IO folder.
extern "C" {
__declspec(dllexport) const char* _ZN5bg3le17client_game_stateEv() { return bg3le::client_game_state(); }
__declspec(dllexport) const char* _ZN5bg3le17server_game_stateEv() { return bg3le::server_game_state(); }
}

// The proxy in the game's bin folder loads this DLL at the start of the process and calls nothing else.
BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(self);
        logf("host: WOW-BG3 host %s, Lua %s", WOWBG3_HOST_VERSION, LUA_RELEASE);
        slot_profile_start();
        vulkan_start();
        events_start();
        input_start();
        if (HANDLE t = CreateThread(nullptr, 0, wait_for_extender, nullptr, 0, nullptr)) CloseHandle(t);
    }
    return TRUE;
}
