// wowbg3_layout.cpp: where BG3's fields sit, for the Windows plugin host. Windows build of wowbg3.dll only.
//
// On Linux bg3le answers Ext._Internal.FieldAddress and ObjectFieldAddress from its field table (bg3le's
// src/vendor/component_meta.cpp: offsetof over the Script Extender's headers). Windows has the stock Script Extender,
// which keeps its field offsets to itself, and the host (plugins/host-win) cannot read those headers where it is built.
// The main plugin is built against them (the vendored Script Extender headers, the same ones bg3le reads), so it
// answers here: each field the mod's Lua asks for, with its offset and size as this compiler lays the structures out for
// Windows (the game's own layout: the headers describe the MSVC build), and what kind of field it is.
//
// The host compares each answer with the Script Extender's own reading of the same field wherever the extender has one
// (plugins/host-win/wowbg3_host_fields.cpp) and refuses a field the two disagree on.
//
// Classes are named as the Script Extender names them (its property maps' class names, what Ext.Types.GetObjectType
// gives), fields as its Lua does. A field the mod starts to use needs a line here.

#include <stdafx.h>

#include <GameDefinitions/Components/Camera.h>
// Visual.h names ConstructionTileTemplate without declaring it: RootTemplates.h first.
#include <GameDefinitions/RootTemplates.h>
#include <GameDefinitions/Components/Visual.h>
#include <GameDefinitions/Render.h>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace {

using namespace bg3se;

// 1: a number or flag read in place; 2: a pointer (the field holds an address); 3: a structure or container in place.
template <class T>
constexpr std::uint32_t kind_of() {
    if constexpr (std::is_pointer_v<T>) return 2;
    else if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T>) return 1;
    else return 3;
}

struct Field {
    const char* cls;
    const char* field;
    std::uint32_t offset;
    std::uint32_t size;
    std::uint32_t kind;
};

#define WOWBG3_FIELD(cls, field) \
    Field{#cls, #field, static_cast<std::uint32_t>(offsetof(cls, field)), static_cast<std::uint32_t>(sizeof(decltype(cls::field))), \
          kind_of<decltype(cls::field)>()}

const Field kFields[] = {
    // Components (Ext._Internal.FieldAddress).
    WOWBG3_FIELD(CameraComponent, Controller),   // Arena.lua: the camera controller the lead follows
    WOWBG3_FIELD(VisualComponent, Visual),       // TavPlan.lua: a character's visual tree
    WOWBG3_FIELD(CustomIconComponent, Icon),     // Portraits.lua: the portrait picture written in place
    // Objects reached by address (Ext._Internal.ObjectFieldAddress), TavPlan.lua.
    WOWBG3_FIELD(Visual, ObjectDescs),
    WOWBG3_FIELD(Visual, Attachments),
    WOWBG3_FIELD(AnimatableObject, Model),
    WOWBG3_FIELD(AnimatableObject, ActiveMaterial),
    WOWBG3_FIELD(AnimatableObject, WorldTransform),
    WOWBG3_FIELD(AnimatableObject, Mesh),
    WOWBG3_FIELD(Model, Attributes),
    WOWBG3_FIELD(Model, VertexCount),
    WOWBG3_FIELD(Model, VertexSize),
    WOWBG3_FIELD(Model, IndexCount),
    WOWBG3_FIELD(Model, IndexSize),
    WOWBG3_FIELD(TransformingVertexModel, BlendShapeModelData),
};

}  // namespace

// The index-th field: 1 with it filled in, 0 past the last. Looked up by name by the host (GetProcAddress).
extern "C" __declspec(dllexport) int wowbg3_field_layout_v1(int index, const char** cls, const char** field, std::uint32_t* offset,
                                                            std::uint32_t* size, std::uint32_t* kind) {
    if (index < 0 || index >= static_cast<int>(sizeof kFields / sizeof kFields[0])) return 0;
    const Field& f = kFields[index];
    *cls = f.cls;
    *field = f.field;
    *offset = f.offset;
    *size = f.size;
    *kind = f.kind;
    return 1;
}
