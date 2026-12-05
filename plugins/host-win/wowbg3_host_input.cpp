// wowbg3_host_input.cpp: pointer input put into the game's own event queue (bg3le's harness mouse input, WOW-BG3
// patch 0002 there: Ext._Internal.InjectMouse). The mod uses it for its right-click attack, and the test tools for
// every click: a queued event is handed to the game at its next event poll, ahead of SDL's own, and a move warps
// the real pointer on the event thread first, so the pointer is where a player's would be.
//   kind 0: move the pointer to (x, y) and queue the motion event; kind 1: a button (1 to 3) down or up at (x, y).
#include <windows.h>

#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>

#include <SDL.h>

// As C++: the extender's Lua is built that way (wowbg3_host_win.cpp).
#include "lauxlib.h"
#include "lua.h"

void* import_swap(HMODULE module, const char* dll, const char* name, void* with);  // wowbg3_host_win.cpp

namespace {

std::mutex g_mutex;
std::deque<SDL_Event> g_queue;
std::atomic<bool> g_have{false};
std::atomic<SDL_Window*> g_window{nullptr};
std::atomic<bool> g_warp{false};
std::atomic<int> g_warp_x{0}, g_warp_y{0};
SDL_Window* (*g_real_create)(const char*, int, int, int, int, Uint32);

template <typename Fn>
Fn sdl(const char* name) {
    HMODULE m = GetModuleHandleW(L"SDL2.dll");
    return m ? reinterpret_cast<Fn>(GetProcAddress(m, name)) : nullptr;
}

SDL_Window* host_create_window(const char* title, int x, int y, int w, int h, Uint32 flags) {
    SDL_Window* window = g_real_create(title, x, y, w, h, flags);
    if (window != nullptr) g_window.store(window, std::memory_order_release);
    return window;
}

}  // namespace

// At the host's start: the game's window is noted when the game makes it.
void input_start() {
    void* was = import_swap(GetModuleHandleW(nullptr), "SDL2.dll", "SDL_CreateWindow", reinterpret_cast<void*>(&host_create_window));
    if (was != nullptr) g_real_create = reinterpret_cast<decltype(g_real_create)>(was);
}

// From the host's event poll, before SDL's own events: a pending warp, then one queued event if there is one.
bool input_take(SDL_Event* event) {
    if (g_warp.exchange(false, std::memory_order_acq_rel)) {
        static const auto warp = sdl<void (*)(SDL_Window*, int, int)>("SDL_WarpMouseInWindow");
        SDL_Window* window = g_window.load(std::memory_order_acquire);
        if (warp != nullptr && window != nullptr) warp(window, g_warp_x.load(), g_warp_y.load());
    }
    if (event == nullptr || !g_have.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_queue.empty()) return false;
    *event = g_queue.front();
    g_queue.pop_front();
    g_have.store(!g_queue.empty(), std::memory_order_release);
    return true;
}

extern "C" __declspec(dllexport) void bg3le_sdl_inject_mouse(int kind, int button, bool down, int x, int y) {
    if (x < 0 || y < 0 || x > 16384 || y > 16384) return;
    static const auto window_id = sdl<Uint32 (*)(SDL_Window*)>("SDL_GetWindowID");
    static const auto ticks = sdl<Uint32 (*)()>("SDL_GetTicks");
    SDL_Window* window = g_window.load(std::memory_order_acquire);
    const Uint32 id = (window != nullptr && window_id != nullptr) ? window_id(window) : 0;
    SDL_Event evt;
    std::memset(&evt, 0, sizeof evt);
    if (kind == 0) {
        g_warp_x.store(x);
        g_warp_y.store(y);
        g_warp.store(true, std::memory_order_release);
        evt.type = SDL_MOUSEMOTION;
        evt.motion.timestamp = ticks ? ticks() : 0;
        evt.motion.windowID = id;
        evt.motion.x = x;
        evt.motion.y = y;
    } else if (kind == 1 && button >= 1 && button <= 3) {
        evt.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
        evt.button.timestamp = ticks ? ticks() : 0;
        evt.button.windowID = id;
        evt.button.button = static_cast<Uint8>(button);
        evt.button.state = down ? SDL_PRESSED : SDL_RELEASED;
        evt.button.clicks = 1;
        evt.button.x = x;
        evt.button.y = y;
    } else {
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_queue.push_back(evt);
    g_have.store(true, std::memory_order_release);
}

// Ext._Internal.InjectMouse(kind, button, down, x, y)
int l_inject_mouse(lua_State* L) {
    bg3le_sdl_inject_mouse(static_cast<int>(luaL_checkinteger(L, 1)), static_cast<int>(luaL_checkinteger(L, 2)), lua_toboolean(L, 3) != 0,
                           static_cast<int>(luaL_checkinteger(L, 4)), static_cast<int>(luaL_checkinteger(L, 5)));
    return 0;
}
