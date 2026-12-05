// wowbg3_host_vk.cpp: the Windows host in front of BG3's Vulkan lookups.
//
// On Linux bg3le exports the Vulkan names it wants to see (vkCreateDevice, vkQueuePresentKHR and the rest) and the
// dynamic linker hands BG3 those instead of the loader's. Windows has no such thing, and it needs none: BG3 loads
// vulkan-1.dll itself and asks for exactly one function by name, vkGetInstanceProcAddr; every other function it has
// comes from that one and from vkGetDeviceProcAddr. So the host answers BG3's GetProcAddress for that one name
// (a swap of one slot in bg3.exe's import table) and from then on hands out, for the names bg3le's own code stands
// in for, the same forwarders and recorders as on Linux (bg3le's src/vulkan_forward.cpp, compiled into this DLL):
//   - vkCreateDevice: the game's device, for host->vk_device()
//   - vkCreatePipelineCache, vkCreateSwapchainKHR: the early plugins start at the first of them
//   - vkQueuePresentKHR, vkCreateImageView: the two functions the render plugin finds BG3's own function table by
//   - the buffer, memory and descriptor-set calls: the records behind bg3le_vk_buffer_host and bg3le_vk_set_dynamic
// Everything else is the loader's own function, untouched. The host exports vkGetDeviceProcAddr, vkQueuePresentKHR
// and vkCreateImageView (and bg3le's record functions) by name, as bg3le does: plugins look them up.
#include <windows.h>

#include <atomic>
#include <cstring>

#include <vulkan/vulkan.h>

#include "log.h"

extern "C" void* bg3le_vulkan_forwarder(char const* name);  // src/vulkan_forward.cpp
extern "C" void* bg3le_vulkan_recorder(char const* name);
void* import_swap(HMODULE module, const char* dll, const char* name, void* with);  // wowbg3_host_win.cpp

namespace bg3le {
// bg3le starts its ImGui overlay from its vkCreateInstance forwarder. The Windows Script Extender has its own.
void imgui_overlay_start() {}
}  // namespace bg3le

namespace {

using bg3le::logf;

HMODULE g_loader;
PFN_vkGetInstanceProcAddr g_real_gipa;
PFN_vkGetDeviceProcAddr g_real_gdpa;
FARPROC(WINAPI* g_real_get_proc)(HMODULE, LPCSTR);
std::atomic<int> g_said{0};

// bg3le's stand-in for a name, if it has one.
PFN_vkVoidFunction stand_in(const char* name) {
    if (void* f = bg3le_vulkan_forwarder(name)) return reinterpret_cast<PFN_vkVoidFunction>(f);
    if (void* f = bg3le_vulkan_recorder(name)) return reinterpret_cast<PFN_vkVoidFunction>(f);
    return nullptr;
}

}  // namespace

// Exported, as bg3le's is: the render plugin names BG3's device functions through it, and must get for each name
// what BG3 got.
extern "C" VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* name) {
    if (g_real_gdpa == nullptr || name == nullptr) return nullptr;
    const PFN_vkVoidFunction real = g_real_gdpa(device, name);
    if (real == nullptr) return nullptr;  // not a function of this device: no stand-in either
    if (const PFN_vkVoidFunction ours = stand_in(name)) return ours;
    return real;
}

namespace {

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL host_gipa(VkInstance instance, const char* name) {
    if (name == nullptr) return nullptr;
    const PFN_vkVoidFunction real = g_real_gipa(instance, name);
    if (real == nullptr) return nullptr;
    if (std::strcmp(name, "vkGetDeviceProcAddr") == 0) {
        if (g_real_gdpa == nullptr) g_real_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(g_loader, "vkGetDeviceProcAddr"));
        return reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceProcAddr);
    }
    if (const PFN_vkVoidFunction ours = stand_in(name)) return ours;
    return real;
}

// BG3's GetProcAddress. Only vulkan-1.dll's two lookup functions are answered here.
FARPROC WINAPI host_get_proc(HMODULE module, LPCSTR name) {
    const FARPROC real = g_real_get_proc(module, name);
    if (real == nullptr || reinterpret_cast<ULONG_PTR>(name) < 0x10000) return real;  // by ordinal: not ours
    const bool gipa = std::strcmp(name, "vkGetInstanceProcAddr") == 0, gdpa = std::strcmp(name, "vkGetDeviceProcAddr") == 0;
    if (!gipa && !gdpa) return real;
    if (g_loader == nullptr) g_loader = module;
    if (module != g_loader) return real;
    if (g_said.fetch_add(1) < 4) logf("host: BG3 asked vulkan-1.dll for %s: it gets the host's", name);
    if (gipa) {
        g_real_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(real);
        return reinterpret_cast<FARPROC>(&host_gipa);
    }
    g_real_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(real);
    return reinterpret_cast<FARPROC>(&vkGetDeviceProcAddr);
}

}  // namespace

// At the host's start, before BG3's own code runs: BG3's GetProcAddress goes through the host.
void vulkan_start() {
    void* was = import_swap(GetModuleHandleW(nullptr), "KERNEL32.dll", "GetProcAddress", reinterpret_cast<void*>(&host_get_proc));
    if (was == nullptr) {
        logf("host: bg3.exe does not import GetProcAddress by that name: its Vulkan lookups are NOT seen (no render plugin, no vk_device)");
        return;
    }
    g_real_get_proc = reinterpret_cast<decltype(g_real_get_proc)>(was);
    logf("host: BG3's Vulkan lookups go through the host");
}
