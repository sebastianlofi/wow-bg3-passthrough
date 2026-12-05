// wowbg3_win_engine.h: the main plugin's engine places in the Windows game (bg3.exe), found by the code that uses
// them, never by a fixed address.
//
// The Windows game names none of its classes (no RTTI, no symbols). What the Mac arms find by the game's own symbols
// is found here by byte patterns in the code that builds or calls each thing, each step checked in the
// instructions, and anything that does not check out is left at 0 with the reason (fail closed). What each pattern
// is and why it is that thing:
//
// Spatial grid (both sides): the server's eoc::spatial_grid::UpdateSystem maker is called with esv::LevelManager
//   and a provider object; the client's builds the provider inline. In each maker the final vptrs are stored
//   (+0, second base +0x10), the provider moved into +0x18, the level manager into +0x20 and the three rebuild
//   flags +0x28..+0x2a cleared. Each side's OnLevelActivate is its second base's slot 1 + its event id (server
//   GameDataEvent<4>: slot 5; client GameDataBufferedEvent<2>: slot 3) and calls the embedded subsystem's
//   OnLevelActivate, which sets the flags (+0x10 = 0x101, +0x12 = 1). The provider's slot 1 is GetAiGridMinMax.
// Surfaces: esv::SurfaceManager's constructor stores its vptrs (+0, +0x60); RemoveCells (esv::SurfaceManager*, u8
//   layer, {first, end}*) clears +0x1d4 first, reads its level at +0x170; per tile it calls the AI grid's surface
//   lookup with the layer turned into a mask by a table (Windows inlines that step into every caller: the body
//   takes (AiGrid*, AiTilePos const*, u64 mask, bool)).
// Shroud: ecl::ShroudManager's constructor stores its vptrs (+0, +0x10); GetRegionIDByWorldPos is
//   (this, Vector3f const&, bool) and reads the holder at +0x48, its table at +0x40, the map's +0x10/+0x18/+0x20.
// Camera: rf::CameraController's constructor stores the vptr, then +0x10 = 0x101 (the dirty flags) and +0x14 = 60
//   degrees in radians (FOV); it is the one class whose GetFov / GetAspectRatio (MSVC slots 3 / 4) read +0x14 / +0x20
//   and whose GetWorldTranslate / GetWorldRotate / GetWorldTransform (9 / 11 / 13) return +0x34 / +0x24 / +0x24 (one
//   Transform at +0x24: quaternion, then translate). The constructor builds the rf::Camera at +0x90: four 4x4
//   matrices (view +0x90, inverse view +0xd0, projection +0x110, inverse projection +0x150; the projection is the one
//   the controller divides by at +0x110 / +0x124). Its subclasses are found by their constructors: each calls this
//   constructor and then stores its own vptr (`call ctor; lea rax, [vtable]; mov [obj], rax`). In the researched
//   build there is one, vtable 0x58cb250 (built in four places): the entity camera, whose getters hand on to the
//   entity's transform (+0x318 entity, +0x320 world) and its GetFov to a behaviour at +0x310 when there is one. The
//   Camera component's Controller is one of these (Linux reaches its +0x310 as "the inner object at +0x300").
// Noesis (statically linked, 3.1): Noesis::GUI::SetTextureProvider's body compares the new provider with the global,
//   moves the old one's TextureChanged off (+0x10, its slot 8), the new one's on (slot 7), counts the reference and
//   stores the global; Noesis's own GetTextureProvider reads that global. BaseObject under MSVC: 0 destructor,
//   1 Equals (`cmp rcx, rdx; sete al; ret`), 2 GetClassType, 3 ToString (calls slot 2), 4 OnDestroy; TextureProvider
//   5 GetTextureInfo, 6 LoadTexture (pure in Noesis's base); RenderDevice 5 GetCaps, 6 CreateRenderTarget,
//   7 CloneRenderTarget, 8 CreateTexture. Uri::Str is `cmp byte [rcx+7], 0; lea rax, [rcx+8]; jne; mov rax, [rax]`
//   (two byte-identical copies in the file: either is the same code).
// AI grid visuals: ecl::Level's constructor stores its vptr and clears +0x90, +0xa8, +0xb0, +0xb8 (the systems it
//   then fills from the world's system table: +0xa8 ecl::SurfaceManager, +0xb8 ecl::ShroudManager, each by the type
//   index its own registrant names) and writes the level into its SurfaceManager's +0x2b0. ecl::SurfaceManager keeps
//   its visuals by subgrid id at +0x2b8 (hash size +4, buckets +8; node: next, key +8, value +0x10), the box list
//   (ecl::SurfaceCullData: boxes, cap, count, root +0x10) at +0x2c8, and a visual its subgrid's Translate at +0x404.
//   The box tree's root is made by a function of its own, (list, AI grid): it reads the grid's tile count (+0x68)
//   and bounds (+0x260..+0x278), allocates the 0x50-byte node (min, max with y 9999999, own list +0x18, 1 at +0x20,
//   four children +0x28, depth byte +0x48) and stores it at list +0x10. ecl::SurfaceCullNode::AddSubgridCullData is
//   (node, box): it stops at depth 4 and cuts the node in half with 0.5; the SurfaceManager's subgrid registration
//   calls it.
// Physics scenes: bg3se's PhysicsSceneBase under MSVC's one-destructor layout (RaycastClosest 7, ... the cylinder
//   sweeps 13 and 17); scene_vtable_ok is true for exactly phx::PhysXScene (client) and phx::SimplePhysXScene
//   (server) in the Windows build it was written against.
//
// The resolver itself is plain C++ over an image laid out at its RVAs (wowbg3_win_engine_resolve), so it can be
// checked off Windows against a copy of the game's file laid out the same way.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace wowbg3_win {

// An image laid out at its RVAs (the running bg3.exe, or a test's copy of the file).
struct Image {
    const std::uint8_t* base = nullptr;
    std::size_t size = 0;                           // SizeOfImage
    std::size_t text = 0, textSize = 0;             // .text RVA and size
    bool has(std::size_t rva, std::size_t n) const { return rva <= size && n <= size - rva; }
    bool in_text(std::size_t rva, std::size_t n) const { return rva >= text && rva + n <= text + textSize; }
};

// RVAs (0 when not found). [0] server (esv), [1] client (ecl), as the plugin's sides.
struct Engine {
    std::uintptr_t GridVmt[2] = {}, GridVmt2[2] = {};   // spatial_grid::UpdateSystem: vptr at +0 and at +0x10
    std::uintptr_t GridActivate[2] = {};                // their OnLevelActivate
    std::uintptr_t SubsystemActivate = 0;               // eoc::spatial_grid::UpdateSubsystem::OnLevelActivate
    std::uintptr_t ServerLevelManagerGlobal = 0;        // what the server maker is given (esv::LevelManager's global)
    std::uintptr_t ProviderVmt = 0, AiGridMinMax = 0;   // eoc::spatial_grid::UnitTestHelper and its GetAiGridMinMax
    std::uintptr_t SurfMgrVmt = 0, SurfMgrVmt2 = 0;     // esv::SurfaceManager: vptr at +0 and at +0x60
    std::uintptr_t RemoveCells = 0;                     // esv::SurfaceManager::RemoveCells
    std::uintptr_t SurfaceAt = 0;                       // eoc::AiGrid::GetSurface's body (mask, not layer)
    std::uintptr_t SurfaceMasks = 0;                    // the layer -> mask table (.data): u64[layer]
    std::uintptr_t ShroudVmt = 0, ShroudVmt2 = 0;       // ecl::ShroudManager: vptr at +0 and at +0x10
    std::uintptr_t RegionLookup = 0;                    // ecl::ShroudManager::GetRegionIDByWorldPos
    const char* GridWhy = nullptr;                      // null when every grid piece checked out
    const char* SurfWhy = nullptr;
    const char* ShroudWhy = nullptr;
    std::uintptr_t CamVmt = 0;                          // rf::CameraController
    std::uintptr_t CamSubVmt[4] = {};                   // its subclasses (constructors that call its constructor)
    int CamSubCount = 0;                                // how many; -1 when there were more than CamSubVmt holds
    const char* CamWhy = nullptr;
    std::uintptr_t NsProviderGlobal = 0;                // the global Noesis's GetTextureProvider reads (.data)
    std::uintptr_t NsUriStr = 0;                        // Noesis::Uri::Str() const
    std::uintptr_t NsToString = 0;                      // Noesis::BaseObject::ToString() const
    const char* NsWhy = nullptr;
    std::uintptr_t ClientLevelVmt = 0;                  // ecl::Level
    std::uintptr_t VisTreeInit = 0;                     // the box tree's root maker: void (SurfaceCullData*, AiGrid*)
    std::uintptr_t VisTreeInsert = 0;                   // ecl::SurfaceCullNode::AddSubgridCullData: void (node*, box*)
    const char* VisWhy = nullptr;
};

// rf::CameraController under MSVC (bg3se's declaration less one destructor slot) and where its rf::Camera's matrices
// are in this build.
constexpr int kCamFov = 3, kCamAspect = 4, kCamTranslate = 9, kCamRotate = 11, kCamTransform = 13;
constexpr std::ptrdiff_t kCamViewAt = 0x90, kCamInvViewAt = 0xd0, kCamProjectionAt = 0x110;
// Noesis under MSVC (see the header comment).
constexpr int kNsEquals = 1, kNsToString = 3, kNsGetInfo = 5, kNsLoad = 6, kNsCreateTexture = 8;
constexpr unsigned char kNsEqualsCode[] = {0x48, 0x3B, 0xCA, 0x0F, 0x94, 0xC0, 0xC3};

namespace detail {

// A pattern: bytes, -1 for any.
struct Pat {
    const short* b;
    int n;
};

inline bool match_at(Image const& im, std::size_t rva, Pat p) {
    if (!im.has(rva, (std::size_t)p.n)) return false;
    const std::uint8_t* s = im.base + rva;
    for (int i = 0; i < p.n; i++)
        if (p.b[i] >= 0 && s[i] != (std::uint8_t)p.b[i]) return false;
    return true;
}

inline std::int32_t rd32(Image const& im, std::size_t rva) {
    std::int32_t v = 0;
    if (im.has(rva, 4)) std::memcpy(&v, im.base + rva, 4);
    return v;
}
inline std::uint64_t rd64(Image const& im, std::size_t rva) {
    std::uint64_t v = 0;
    if (im.has(rva, 8)) std::memcpy(&v, im.base + rva, 8);
    return v;
}

// call rel32 at rva: its target; 0 unless an E8 is there.
inline std::size_t call_target(Image const& im, std::size_t rva) {
    if (!im.has(rva, 5) || im.base[rva] != 0xE8) return 0;
    return rva + 5 + (std::ptrdiff_t)rd32(im, rva + 1);
}
// lea r64, [rip+x] (48/4C 8D modrm with mod 00 rm 101) at rva: x; 0 otherwise.
inline std::size_t lea_target(Image const& im, std::size_t rva) {
    if (!im.has(rva, 7)) return 0;
    const std::uint8_t* s = im.base + rva;
    if ((s[0] != 0x48 && s[0] != 0x4C) || s[1] != 0x8D || (s[2] & 0xC7) != 0x05) return 0;
    return rva + 7 + (std::ptrdiff_t)rd32(im, rva + 3);
}
// mov r64, [rip+x] at rva (4C 8B 05 and the like): x; 0 otherwise.
inline std::size_t mov_target(Image const& im, std::size_t rva) {
    if (!im.has(rva, 7)) return 0;
    const std::uint8_t* s = im.base + rva;
    if ((s[0] != 0x48 && s[0] != 0x4C) || s[1] != 0x8B || (s[2] & 0xC7) != 0x05) return 0;
    return rva + 7 + (std::ptrdiff_t)rd32(im, rva + 3);
}
// A vtable slot's function RVA (the image holds absolute addresses at the image's preferred base or, running, at
// its real one: `vabase` is that base). 0 unless it lands in code.
inline std::size_t slot_fn(Image const& im, std::uintptr_t vabase, std::size_t vt, int slot) {
    const std::uint64_t a = rd64(im, vt + 8 * (std::size_t)slot);
    if (a < vabase) return 0;
    const std::size_t r = (std::size_t)(a - vabase);
    return im.in_text(r, 16) ? r : 0;
}
inline bool starts(Image const& im, std::size_t rva, const unsigned char* b, int n) {
    return im.has(rva, (std::size_t)n) && std::memcmp(im.base + rva, b, (std::size_t)n) == 0;
}
inline bool contains(Image const& im, std::size_t rva, std::size_t span, const unsigned char* b, int n) {
    if (!im.has(rva, span)) return false;
    for (std::size_t i = 0; i + (std::size_t)n <= span; i++)
        if (std::memcmp(im.base + rva + i, b, (std::size_t)n) == 0) return true;
    return false;
}

// The patterns (see the header comment for what each place is).
constexpr short kServerGridCall[] = {0x48, 0x8B, 0xC8, 0xE8, -1, -1, -1, -1, 0x48, 0x89, 0x45, 0x70, 0x4C, 0x8B, 0x05,
                                     -1, -1, -1, -1, 0x48, 0x8D, 0x55, 0x70, 0x49, 0x8B, 0xCD, 0xE8};
constexpr short kClientGridCall[] = {0x48, 0x8D, 0x0D, -1, -1, -1, -1, 0x48, 0x89, 0x08, 0xEB, 0x03, 0x48, 0x8B, 0xC3,
                                     0x48, 0x89, 0x85, 0x40, 0x01, 0x00, 0x00, 0x4D, 0x8B, 0x46, 0x20, 0x48, 0x8D, 0x95,
                                     0x40, 0x01, 0x00, 0x00, 0x48, 0x8B, 0xCF, 0xE8};
constexpr short kGridVptrs[] = {0x48, 0x8D, 0x05, -1, -1, -1, -1, 0x48, 0x89, 0x07, 0x48, 0x8D, 0x05, -1, -1, -1, -1,
                                0x48, 0x89, 0x03, 0x48, 0x8B, 0x06, 0x48, 0x89, 0x47, 0x18, 0x4C, 0x89, 0x2E, 0x4C, 0x89,
                                0x67, 0x20, 0x66, 0xC7, 0x47, 0x28, 0x00, 0x00, 0xC6, 0x47, 0x2A, 0x00};
constexpr short kProviderCtor[] = {0x48, 0x8D, 0x05, -1, -1, -1, -1, 0x48, 0x89, 0x01, 0x48, 0x8B, 0xC1, 0xC3};
constexpr short kSurfMgrVptrs[] = {0x4C, 0x89, 0x67, 0x68, 0x48, 0x8D, 0x05, -1, -1, -1, -1, 0x48, 0x89, 0x07, 0x48, 0x8D,
                                   0x05, -1, -1, -1, -1, 0x48, 0x89, 0x47, 0x60};
constexpr short kRemoveCells[] = {0x40, 0x57, 0x41, 0x54, 0x48, 0x83, 0xEC, 0x48, 0x48, 0x8B, 0x81, 0x70, 0x01, 0x00,
                                  0x00, 0x48, 0x89, 0x5C, 0x24, 0x60, 0x48, 0x89, 0x6C, 0x24, 0x68, 0xC7, 0x81, 0xD4,
                                  0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x49, 0x8B, 0x68, 0x08, 0x49, 0x8B, 0x18};
constexpr short kShroudVptrs[] = {0x48, 0x8D, 0x05, -1, -1, -1, -1, 0x49, 0x89, 0x07, 0x48, 0x8D, 0x05, -1, -1, -1, -1,
                                  0x49, 0x89, 0x47, 0x10, 0x89, 0x7C, 0x24, 0x30, 0xC7, 0x44, 0x24, 0x34, 0x02, 0x00,
                                  0x00, 0x00};
// GetRegionIDByWorldPos + 0x19: mov rbx, rcx; test r8b, r8b; je; cmp byte [rcx+0x260], 0; je; mov rdi, [rcx+0x48]
constexpr short kRegionBody[] = {0x48, 0x8B, 0xD9, 0x45, 0x84, 0xC0, 0x74, 0x09, 0x80, 0xB9, 0x60, 0x02, 0x00, 0x00,
                                 0x00, 0x74, 0x09, 0x48, 0x8B, 0x79, 0x48, 0x48, 0x85, 0xFF};
constexpr std::size_t kRegionBodyAt = 0x19;
// rf::CameraController's constructor: lea rax, [vtable]; mov [rcx], rax; mov dword [rcx+10h], 101h;
// mov dword [rcx+14h], 3F860A92h (60 degrees in radians)
constexpr short kCamCtor[] = {0x48, 0x8D, 0x05, -1, -1, -1, -1, 0x48, 0x89, 0x01, 0xC7, 0x41, 0x10, 0x01, 0x01, 0x00, 0x00,
                              0xC7, 0x41, 0x14, 0x92, 0x0A, 0x86, 0x3F};
// Noesis's SetTextureProvider body: mov rcx, [global]; cmp rcx, rbx; je; lea rdi, [..]; lea rsi, [..]; test rcx, rcx;
// je; (the delegate) mov [rsp+28h], rdi; mov [rsp+30h], rsi; add rcx, 10h; mov rax, [rcx]; lea rdx, [rsp+28h];
// call [rax+40h]
constexpr short kSetTexProvider[] = {0x48, 0x8B, 0x0D, -1, -1, -1, -1, 0x48, 0x3B, 0xCB, 0x0F, 0x84, -1, -1, -1, -1, 0x48,
                                     0x8D, 0x3D, -1, -1, -1, -1, 0x48, 0x8D, 0x35, -1, -1, -1, -1, 0x48, 0x85, 0xC9, 0x74,
                                     -1, 0x48, 0x89, 0x7C, 0x24, 0x28, 0x48, 0x89, 0x74, 0x24, 0x30, 0x48, 0x83, 0xC1, 0x10,
                                     0x48, 0x8B, 0x01, 0x48, 0x8D, 0x54, 0x24, 0x28, 0xFF, 0x50, 0x40};
// Noesis::BaseObject::ToString: mov [rsp+10h], rdx; push rbx; (stack probe 30h); sub rsp, rax; mov rbx, rdx;
// mov rax, [rcx]; call [rax+10h] (GetClassType); mov rcx, rax; call
constexpr short kNsToStringCode[] = {0x48, 0x89, 0x54, 0x24, 0x10, 0x53, 0xB8, 0x30, 0x00, 0x00, 0x00, 0xE8, -1, -1, -1, -1,
                                     0x48, 0x2B, 0xE0, 0x48, 0x8B, 0xDA, 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x10, 0x48, 0x8B,
                                     0xC8, 0xE8};
// ecl::Level's constructor: lea rax, [vtable]; mov [rcx], rax; mov [rcx+90h], rbp; mov [rcx+0A8h], rbp;
// mov [rcx+0B0h], rbp; mov [rcx+0B8h], rbp
constexpr short kClientLevelCtor[] = {0x48, 0x8D, 0x05, -1, -1, -1, -1, 0x48, 0x89, 0x01, 0x48, 0x89, 0xA9, 0x90, 0x00, 0x00,
                                      0x00, 0x48, 0x89, 0xA9, 0xA8, 0x00, 0x00, 0x00, 0x48, 0x89, 0xA9, 0xB0, 0x00, 0x00, 0x00,
                                      0x48, 0x89, 0xA9, 0xB8, 0x00, 0x00, 0x00};
// The box tree's root maker + 0x40: mov edi, [rdx+68h]; test edi, edi; je; mov eax, [rdx+268h]; cmp [rdx+260h], eax
constexpr short kVisTreeInitBody[] = {0x8B, 0x7A, 0x68, 0x85, 0xFF, 0x0F, 0x84, -1, -1, -1, -1, 0x8B, 0x82, 0x68, 0x02, 0x00,
                                      0x00, 0x39, 0x82, 0x60, 0x02, 0x00, 0x00};
constexpr std::size_t kVisTreeInitBodyAt = 0x40;
// AddSubgridCullData + 0x3a: mov rbx, rdx; mov rdi, rcx; cmp byte [rcx+48h], 4; jae
constexpr short kVisTreeInsertBody[] = {0x48, 0x8B, 0xDA, 0x48, 0x8B, 0xF9, 0x80, 0x79, 0x48, 0x04, 0x0F, 0x83};
constexpr std::size_t kVisTreeInsertBodyAt = 0x3a;
// Noesis::Uri::Str
constexpr short kNsUriStrCode[] = {0x80, 0x79, 0x07, 0x00, 0x48, 0x8D, 0x41, 0x08, 0x75, 0x03, 0x48, 0x8B, 0x00, 0xC3};
constexpr std::size_t kMakerSearch = 0x200;

#define WOWBG3_PAT(a) Pat{a, (int)(sizeof(a) / sizeof(a[0]))}

// Every match of each pattern in one pass over the code; [k] = match count, at[k] = the first (all are kept equal-
// checked by the callers through `unique`).
struct Scan {
    static constexpr int kN = 13;
    Pat pats[kN] = {WOWBG3_PAT(kServerGridCall), WOWBG3_PAT(kClientGridCall), WOWBG3_PAT(kSurfMgrVptrs),
                    WOWBG3_PAT(kRemoveCells), WOWBG3_PAT(kShroudVptrs), WOWBG3_PAT(kRegionBody),
                    WOWBG3_PAT(kCamCtor), WOWBG3_PAT(kSetTexProvider), WOWBG3_PAT(kNsToStringCode),
                    WOWBG3_PAT(kNsUriStrCode), WOWBG3_PAT(kClientLevelCtor), WOWBG3_PAT(kVisTreeInitBody),
                    WOWBG3_PAT(kVisTreeInsertBody)};
    int count[kN] = {};
    std::size_t at[kN] = {};
};

inline void scan(Image const& im, Scan& s) {
    const std::size_t end = im.text + im.textSize;
    for (std::size_t r = im.text; r < end; r++) {
        const std::uint8_t c = im.base[r];
        if (c != 0x48 && c != 0x4C && c != 0x40 && c != 0x80 && c != 0x8B) continue;
        for (int k = 0; k < Scan::kN; k++) {
            if (c != (std::uint8_t)s.pats[k].b[0] || r + (std::size_t)s.pats[k].n > end) continue;
            if (!match_at(im, r, s.pats[k])) continue;
            if (s.count[k]++ == 0) s.at[k] = r;
        }
    }
}

}  // namespace detail

// Finds everything in `im`. `vabase` is the base the image's absolute pointers are relative to (the running image's
// own address; for the file, its preferred base).
inline Engine wowbg3_win_engine_resolve(Image const& im, std::uintptr_t vabase) {
    using namespace detail;
    Engine e;
    Scan s;
    scan(im, s);

    // ---- spatial grid ----
    [&] {
        if (s.count[0] != 1) return void(e.GridWhy = "the server's spatial grid maker call is not found once");
        if (s.count[1] != 1) return void(e.GridWhy = "the client's spatial grid maker call is not found once");
        const std::size_t srv = s.at[0], cli = s.at[1];
        const std::size_t srvCtor = call_target(im, srv + 3), srvMake = call_target(im, srv + 26);
        const std::size_t cliMake = call_target(im, cli + 36), cliProvider = lea_target(im, cli);
        e.ServerLevelManagerGlobal = mov_target(im, srv + 12);
        if (srvCtor == 0 || srvMake == 0 || cliMake == 0 || cliProvider == 0 || e.ServerLevelManagerGlobal == 0)
            return void(e.GridWhy = "a spatial grid maker call does not read as one");
        if (!match_at(im, srvCtor, WOWBG3_PAT(kProviderCtor)) || lea_target(im, srvCtor) != cliProvider)
            return void(e.GridWhy = "the two sides' bounds providers are not one class");
        const std::size_t makers[2] = {srvMake, cliMake};
        for (int side = 0; side < 2; side++) {
            std::size_t hit = 0;
            int hits = 0;
            for (std::size_t r = makers[side]; r < makers[side] + kMakerSearch; r++)
                if (match_at(im, r, WOWBG3_PAT(kGridVptrs))) { hit = r; hits++; }
            if (hits != 1) return void(e.GridWhy = "a spatial grid maker does not store its vtables as known");
            e.GridVmt[side] = lea_target(im, hit);
            e.GridVmt2[side] = lea_target(im, hit + 10);
        }
        // server: add rcx, 8; call activate; mov al, 1 ... (second base slot 5)
        // client: add rdx, 8; add rcx, 8; call activate; mov al, 1 ... (second base slot 3)
        static const unsigned char kSrvAct[] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x83, 0xC1, 0x08, 0xE8};
        static const unsigned char kCliAct[] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x83, 0xC2, 0x08, 0x48, 0x83, 0xC1, 0x08, 0xE8};
        const std::size_t sa = slot_fn(im, vabase, e.GridVmt2[0], 5), ca = slot_fn(im, vabase, e.GridVmt2[1], 3);
        if (sa == 0 || ca == 0 || !starts(im, sa, kSrvAct, sizeof kSrvAct) || !starts(im, ca, kCliAct, sizeof kCliAct))
            return void(e.GridWhy = "a spatial grid OnLevelActivate is not the known thunk");
        const std::size_t sub = call_target(im, sa + 8);
        static const unsigned char kFlags[] = {0x66, 0xC7, 0x41, 0x10, 0x01, 0x01, 0xC6, 0x41, 0x12, 0x01};
        if (sub == 0 || call_target(im, ca + 12) != sub || !contains(im, sub, 0x30, kFlags, sizeof kFlags))
            return void(e.GridWhy = "the spatial grid subsystem's OnLevelActivate does not set the three flags");
        e.GridActivate[0] = sa;
        e.GridActivate[1] = ca;
        e.SubsystemActivate = sub;
        static const unsigned char kMinMaxStart[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x45, 0x8B, 0x11};
        static const unsigned char kMinMaxRead[] = {0x8B, 0x81, 0x68, 0x02, 0x00, 0x00, 0x39, 0x81, 0x60, 0x02, 0x00, 0x00};
        const std::size_t mm = slot_fn(im, vabase, cliProvider, 1);
        if (mm == 0 || !starts(im, mm, kMinMaxStart, sizeof kMinMaxStart)
            || !contains(im, mm, 0x120, kMinMaxRead, sizeof kMinMaxRead))
            return void(e.GridWhy = "the bounds provider's GetAiGridMinMax does not read AiGrid +0x260/+0x268");
        e.ProviderVmt = cliProvider;
        e.AiGridMinMax = mm;
    }();
    if (e.GridWhy != nullptr) {
        for (int i = 0; i < 2; i++) e.GridVmt[i] = e.GridVmt2[i] = e.GridActivate[i] = 0;
        e.SubsystemActivate = e.ProviderVmt = e.AiGridMinMax = 0;
    }

    // ---- surfaces ----
    [&] {
        if (s.count[2] != 1) return void(e.SurfWhy = "esv::SurfaceManager's constructor is not found once");
        if (s.count[3] != 1) return void(e.SurfWhy = "esv::SurfaceManager::RemoveCells is not found once");
        e.SurfMgrVmt = lea_target(im, s.at[2] + 4);
        e.SurfMgrVmt2 = lea_target(im, s.at[2] + 14);
        const std::size_t rc = s.at[3];
        const std::size_t table = lea_target(im, rc + 0x50), at = call_target(im, rc + 0x7C);
        static const unsigned char kAtStart[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89,
                                                 0x7C, 0x24, 0x18, 0x44, 0x8B, 0x52, 0x04, 0x41, 0x0F, 0xB6, 0xF1};
        if (e.SurfMgrVmt == 0 || e.SurfMgrVmt2 == 0 || table == 0 || at == 0 || !starts(im, at, kAtStart, sizeof kAtStart)
            || rd64(im, table) != 0xff000000ull || rd64(im, table + 8) != 0xff00000000ull)
            return void(e.SurfWhy = "RemoveCells' surface lookup or its layer masks are not as known");
        e.RemoveCells = rc;
        e.SurfaceAt = at;
        e.SurfaceMasks = table;
    }();
    if (e.SurfWhy != nullptr) e.SurfMgrVmt = e.SurfMgrVmt2 = e.RemoveCells = e.SurfaceAt = e.SurfaceMasks = 0;

    // ---- shroud ----
    [&] {
        if (s.count[4] != 1) return void(e.ShroudWhy = "ecl::ShroudManager's constructor is not found once");
        if (s.count[5] != 1) return void(e.ShroudWhy = "ecl::ShroudManager::GetRegionIDByWorldPos is not found once");
        const std::size_t fn = s.at[5] - kRegionBodyAt;
        static const unsigned char kStart[] = {0x48, 0x89, 0x5C, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x60};
        // holder +0x48, table +0x40, keys +0x20, values +0x30, next +0x10, map width +0x20, cells +0x18
        static const unsigned char k1[] = {0x48, 0x8B, 0x43, 0x48}, k2[] = {0x4C, 0x8B, 0x40, 0x40},
                                   k3[] = {0x4D, 0x8B, 0x48, 0x20}, k4[] = {0x49, 0x8B, 0x40, 0x30},
                                   k5[] = {0x49, 0x8B, 0x40, 0x10}, k6[] = {0x41, 0x0F, 0xAF, 0x50, 0x20},
                                   k7[] = {0x41, 0x3B, 0x50, 0x18};
        if (!starts(im, fn, kStart, sizeof kStart) || !contains(im, fn, 0x140, k1, 4) || !contains(im, fn, 0x140, k2, 4)
            || !contains(im, fn, 0x140, k3, 4) || !contains(im, fn, 0x140, k4, 4) || !contains(im, fn, 0x140, k5, 4)
            || !contains(im, fn, 0x140, k6, 5) || !contains(im, fn, 0x140, k7, 4))
            return void(e.ShroudWhy = "GetRegionIDByWorldPos does not read the region map as known");
        e.ShroudVmt = lea_target(im, s.at[4]);
        e.ShroudVmt2 = lea_target(im, s.at[4] + 10);
        e.RegionLookup = fn;
        if (e.ShroudVmt == 0 || e.ShroudVmt2 == 0) return void(e.ShroudWhy = "ecl::ShroudManager's vtables do not read");
    }();
    if (e.ShroudWhy != nullptr) e.ShroudVmt = e.ShroudVmt2 = e.RegionLookup = 0;

    // ---- camera ----
    [&] {
        if (s.count[6] != 1) return void(e.CamWhy = "rf::CameraController's constructor is not found once");
        const std::size_t vt = lea_target(im, s.at[6]);
        // GetFov: movss xmm0, [rcx+14h]; ret. GetAspectRatio: [rcx+20h]. GetWorldTranslate: lea rax, [rcx+34h]; ret.
        // GetWorldRotate and GetWorldTransform: lea rax, [rcx+24h]; ret.
        static const unsigned char kFov[] = {0xF3, 0x0F, 0x10, 0x41, 0x14, 0xC3}, kAspect[] = {0xF3, 0x0F, 0x10, 0x41, 0x20, 0xC3};
        static const unsigned char kTranslate[] = {0x48, 0x8D, 0x41, 0x34, 0xC3}, kXform[] = {0x48, 0x8D, 0x41, 0x24, 0xC3};
        struct Want { int slot; const unsigned char* b; int n; };
        const Want want[] = {{kCamFov, kFov, 6}, {kCamAspect, kAspect, 6}, {kCamTranslate, kTranslate, 5},
                             {kCamRotate, kXform, 5}, {kCamTransform, kXform, 5}};
        for (Want const& w : want) {
            const std::size_t fn = vt == 0 ? 0 : slot_fn(im, vabase, vt, w.slot);
            if (fn == 0 || !starts(im, fn, w.b, w.n))
                return void(e.CamWhy = "rf::CameraController's getters are not the known ones (slots 3, 4, 9, 11, 13)");
        }
        // lea rcx, [rbx+90h]; call (the rf::Camera's constructor: its matrices from +0x90)
        static const unsigned char kCamera[] = {0x48, 0x8D, 0x8B, 0x90, 0x00, 0x00, 0x00, 0xE8};
        if (!contains(im, s.at[6], 0xA0, kCamera, sizeof kCamera))
            return void(e.CamWhy = "rf::CameraController's constructor does not build its camera at +0x90");
        // The constructor's start: mov [rsp+10h], rbx; mov [rsp+18h], rsi; mov [rsp+8], rcx; push rdi
        static const unsigned char kCtorStart[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89,
                                                   0x4C, 0x24, 0x08, 0x57};
        const std::size_t ctor = s.at[6] - 0x17;
        if (!starts(im, ctor, kCtorStart, sizeof kCtorStart))
            return void(e.CamWhy = "rf::CameraController's constructor does not start as known");
        // Subclasses: call ctor; lea rax, [vtable]; mov [rdi | r14 | ...], rax
        for (std::size_t r = im.text; r + 15 <= im.text + im.textSize; r++) {
            if (im.base[r] != 0xE8 || call_target(im, r) != ctor) continue;
            const std::uint8_t* b = im.base + r + 5;
            if (b[0] != 0x48 || b[1] != 0x8D || b[2] != 0x05 || (b[7] != 0x48 && b[7] != 0x49) || b[8] != 0x89
                || (b[9] & 0xF8) != 0x00 || (b[9] & 7) == 4 || (b[9] & 7) == 5)
                continue;  // the object is kept as rf::CameraController itself (or not as a whole)
            const std::size_t sub = lea_target(im, r + 5);
            bool seen = sub == vt;
            for (int k = 0; k < e.CamSubCount && !seen; k++) seen = e.CamSubVmt[k] == sub;
            if (seen || sub == 0 || e.CamSubCount < 0) continue;
            if (e.CamSubCount == (int)(sizeof e.CamSubVmt / sizeof e.CamSubVmt[0])) { e.CamSubCount = -1; continue; }
            e.CamSubVmt[e.CamSubCount++] = sub;
        }
        if (e.CamSubCount < 0) return void(e.CamWhy = "rf::CameraController has more subclasses than known");
        e.CamVmt = vt;
    }();

    // ---- Noesis ----
    [&] {
        if (s.count[7] != 1) return void(e.NsWhy = "Noesis's SetTextureProvider is not found once");
        if (s.count[8] != 1) return void(e.NsWhy = "Noesis::BaseObject::ToString is not found once");
        if (s.count[9] < 1 || s.at[9] == 0 || im.base[s.at[9] - 1] != 0xCC)
            return void(e.NsWhy = "Noesis::Uri::Str is not found");
        const std::size_t g = mov_target(im, s.at[7]);
        // ... the store at its end: mov [global], rbx
        std::size_t stored = 0;
        for (std::size_t r = s.at[7]; r < s.at[7] + 0xC0 && im.has(r, 7); r++) {
            const std::uint8_t* b = im.base + r;
            if (b[0] == 0x48 && b[1] == 0x89 && b[2] == 0x1D && r + 7 + (std::ptrdiff_t)rd32(im, r + 3) == g) { stored = r; break; }
        }
        if (g == 0 || stored == 0) return void(e.NsWhy = "SetTextureProvider does not store the global it compares");
        e.NsProviderGlobal = g;
        e.NsToString = s.at[8];
        e.NsUriStr = s.at[9];
    }();

    // ---- AI grid visuals ----
    [&] {
        if (s.count[10] != 1) return void(e.VisWhy = "ecl::Level's constructor is not found once");
        if (s.count[11] != 1) return void(e.VisWhy = "the AI grid visuals' box tree root maker is not found once");
        if (s.count[12] != 1) return void(e.VisWhy = "ecl::SurfaceCullNode::AddSubgridCullData is not found once");
        // the constructor writes the level into its SurfaceManager's +0x2b0: mov [rax+2B0h], rdi
        static const unsigned char kBack[] = {0x48, 0x89, 0xB8, 0xB0, 0x02, 0x00, 0x00};
        const std::size_t vt = lea_target(im, s.at[10]);
        if (vt == 0 || !contains(im, s.at[10], 0x400, kBack, sizeof kBack))
            return void(e.VisWhy = "ecl::Level's constructor does not hand its SurfaceManager the level at +0x2b0");
        const std::size_t init = s.at[11] - kVisTreeInitBodyAt, insert = s.at[12] - kVisTreeInsertBodyAt;
        // root maker: mov [rsp+18h], rbx; push rbp, rsi, rdi; sub rsp, 60h ... mov edx, 50h (the node) ...
        // mov [rsi+10h], rbx (the list's root)
        static const unsigned char kInitStart[] = {0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x60};
        static const unsigned char kNode[] = {0xBA, 0x50, 0x00, 0x00, 0x00}, kRoot[] = {0x48, 0x89, 0x5E, 0x10};
        if (!starts(im, init, kInitStart, sizeof kInitStart) || !contains(im, init, 0x1d8, kNode, sizeof kNode)
            || !contains(im, init, 0x1d8, kRoot, sizeof kRoot))
            return void(e.VisWhy = "the box tree root maker is not as known");
        // insert: mov rax, rsp; mov [rax+18h], rbx; mov [rax+20h], rsi; push rbp, rdi, r14
        static const unsigned char kInsertStart[] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x48, 0x89, 0x70, 0x20, 0x55, 0x57,
                                                     0x41, 0x56};
        if (!starts(im, insert, kInsertStart, sizeof kInsertStart))
            return void(e.VisWhy = "AddSubgridCullData does not start as known");
        e.ClientLevelVmt = vt;
        e.VisTreeInit = init;
        e.VisTreeInsert = insert;
    }();
    return e;
}

#undef WOWBG3_PAT

// bg3se's PhysicsSceneBase under MSVC: the slot numbers the main plugin hooks on Windows.
constexpr int kSceneRayClosest = 7, kSceneRayAll = 8, kSceneRayAny = 9, kSceneSphereClosest = 10,
              kSceneCapsuleClosest = 11, kSceneCylinderClosest = 13, kSceneSphereAll = 14, kSceneCapsuleAll = 15,
              kSceneCylinderAll = 17;

// Whether a scene's first 18 slots' code is the physics scene's: the cylinder sweeps `xor al, al; ret`, RaycastClosest
// `mov r11, rsp; push rbx, rbp, rsi, rdi, r14; sub rsp, imm32`, RaycastAll (11 arguments) `sub rsp, 78h; mov rax,
// [rsp+0D0h]`, RaycastAny (10 arguments) `sub rsp, 68h; mov rax, [rsp+0B8h]`. `code(fn, out, n)` reads n bytes of a
// slot's function (false when unreadable).
template <class ReadCode>
bool scene_vtable_ok(std::uint64_t const* slots, ReadCode code) {
    static const unsigned char kStub[] = {0x32, 0xC0, 0xC3};
    static const unsigned char kClosest[] = {0x4C, 0x8B, 0xDC, 0x53, 0x55, 0x56, 0x57, 0x41, 0x56, 0x48, 0x81, 0xEC};
    static const unsigned char kAll[] = {0x48, 0x83, 0xEC, 0x78, 0x48, 0x8B, 0x84, 0x24, 0xD0, 0x00, 0x00, 0x00};
    static const unsigned char kAny[] = {0x48, 0x83, 0xEC, 0x68, 0x48, 0x8B, 0x84, 0x24, 0xB8, 0x00, 0x00, 0x00};
    struct Want { int slot; const unsigned char* b; int n; };
    const Want want[] = {{kSceneCylinderClosest, kStub, 3}, {kSceneCylinderAll, kStub, 3}, {kSceneRayClosest, kClosest, 12},
                         {kSceneRayAll, kAll, 12}, {kSceneRayAny, kAny, 12}};
    for (Want const& w : want) {
        unsigned char got[12] = {};
        if (!code(slots[w.slot], got, w.n) || std::memcmp(got, w.b, (std::size_t)w.n) != 0) return false;
    }
    return true;
}

}  // namespace wowbg3_win
