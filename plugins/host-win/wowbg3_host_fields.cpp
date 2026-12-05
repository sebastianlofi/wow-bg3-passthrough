// wowbg3_host_fields.cpp: bg3le's field functions on Windows (Ext._Internal.FieldAddress, ObjectFieldAddress,
// EntityProxyHandle, EntityComponentAdd), and honest refusals for the ones the stock Script Extender cannot give.
//
// On Linux bg3le finds a component itself (its own ECS walk) and a field's offset in its field table. Here:
// - the component comes from the stock Script Extender: entity[name] is its own lookup (proxy components, one-frame
//   pools, all its business), and the object it hands Lua is a light C++ object holding the component's address
//   (lua-dos' LUA_TLIGHTCPPOBJECT; the extender's CppLightObjectVal: pointer in bits 0..47, then in the extra word the
//   metatable tag in bits 0..6 and the value class in bit 7, 1 for a reference to an object in memory). This DLL runs the
//   extender's own Lua, so it reads that value as the extender does (object_address, below).
// - the offset comes from the main plugin (plugins/win/wowbg3_layout.cpp: offsetof over the Script Extender's headers,
//   the same ones bg3le's table is made from), by its export wowbg3_field_layout_v1.
// - wherever the extender reads the same field itself, its reading and the bytes at the plugin's offset must agree: a
//   pointer field's value is the address of the object the extender gives for it, a structure or container in place
//   is at the address the extender gives, a number has the same value. A field the two disagree on is refused from then
//   on, and the host log says so. A field the extender has no reading of (a class it was never handed out as) is used
//   on the headers' word alone, and the log says that too, once.
//
// Nothing here knows a game address or offset of its own.

#include <windows.h>

#include <cstdint>
#include <cstdio>

#include "lauxlib.h"
#include "lua.h"

#include "log.h"

namespace {

using bg3le::logf;

// object_address(v) -> address, tag | nil, why (given to the Lua below, not added to Ext). The address of the object a Script Extender value
// refers to: an object (tag 0), array (1), map (2) or set (3) in the game's memory. Values held in Lua itself (an
// enum, an entity handle, a copy) have no address there.
int l_object_address(lua_State* L) {
    if (lua_type(L, 1) != LUA_TLIGHTCPPOBJECT) {
        lua_pushnil(L);
        lua_pushfstring(L, "not an object of the Script Extender in the game's memory (a %s)", luaL_typename(L, 1));
        return 2;
    }
    unsigned long long extra = 0;
    const unsigned long long raw = lua_tolightcppobject(L, 1, &extra);
    const unsigned tag = static_cast<unsigned>(extra & 0x7f);
    const unsigned value_class = static_cast<unsigned>((extra >> 7) & 1);
    if (value_class != 1 || tag > 3) {
        lua_pushnil(L);
        lua_pushfstring(L, "a Script Extender value (tag %d), not an object in the game's memory", static_cast<int>(tag));
        return 2;
    }
    const std::uint64_t address = raw & 0xffffffffffffull;
    if (address == 0) {
        lua_pushnil(L);
        lua_pushstring(L, "a Script Extender object with no address");
        return 2;
    }
    lua_pushinteger(L, static_cast<lua_Integer>(address));
    lua_pushinteger(L, static_cast<lua_Integer>(tag));
    return 2;
}

// The main plugin's field table (plugins/win/wowbg3_layout.cpp).
using LayoutAt = int (*)(int, const char**, const char**, std::uint32_t*, std::uint32_t*, std::uint32_t*);
LayoutAt layout_at() {
    static LayoutAt found;
    if (found == nullptr) {
        if (HMODULE plugin = GetModuleHandleW(L"wowbg3.dll"))
            found = reinterpret_cast<LayoutAt>(GetProcAddress(plugin, "wowbg3_field_layout_v1"));
    }
    return found;
}

// layout_at(i) -> class, field, offset, size, kind | nil, why (past the end: nothing)
int l_field_layout_at(lua_State* L) {
    const LayoutAt at = layout_at();
    if (at == nullptr) {
        lua_pushnil(L);
        lua_pushstring(L, GetModuleHandleW(L"wowbg3.dll") == nullptr
                              ? "the main plugin (wowbg3.dll) is not loaded: it holds the field table on Windows"
                              : "the main plugin (wowbg3.dll) has no field table (wowbg3_field_layout_v1): an older build");
        return 2;
    }
    const char* cls = nullptr;
    const char* field = nullptr;
    std::uint32_t offset = 0, size = 0, kind = 0;
    if (!at(static_cast<int>(luaL_checkinteger(L, 1)), &cls, &field, &offset, &size, &kind)) return 0;
    lua_pushstring(L, cls);
    lua_pushstring(L, field);
    lua_pushinteger(L, offset);
    lua_pushinteger(L, size);
    lua_pushinteger(L, kind);
    return 5;
}

int l_fields_log(lua_State* L) {
    logf("fields: %s", luaL_checkstring(L, 1));
    return 0;
}

// The Lua side. Arguments: the three functions above. Run after the host's prelude, which made Ext._Internal.Peek.
const char kFieldsPrelude[] = R"lua(
local objectAddress, layoutAt, log = ...
local I = Ext._Internal
local peek = I.Peek
local side = Ext.IsServer() and "server" or "client"
local KIND = {"value", "pointer", "in place"}
-- Script Extender objects are compared with nil by rawequal: lua-dos asks an object's own __eq even against nil, and
-- not every one of the extender's metatables has one (LuaLightCppObjectMeta.h: only EqualityComparable kinds).

-- The plugin's table, read once it is there (the plugins load at the game's first event poll, which can come after
-- this Lua state is made).
local layout
local function table_()
  if layout then return layout end
  local t, i = {}, 0
  while true do
    local cls, field, offset, size, kind = layoutAt(i)
    if cls == nil then
      if i == 0 then return nil, field or "the main plugin's field table is empty" end
      break
    end
    t[cls] = t[cls] or {}
    t[cls][field] = {Class = cls, Field = field, Offset = offset, Size = size, Kind = kind}
    i = i + 1
  end
  layout = t
  log(string.format("%s: %d fields from the main plugin's table", side, i))
  return t
end

local function entryOf(t, cls, field)
  local e = t[cls] and t[cls][field]
  if e then return e end
  return nil, string.format("%s.%s is not in the Windows field table (plugins/win/wowbg3_layout.cpp)", tostring(cls), tostring(field))
end

local MASK = {[1] = 0xff, [2] = 0xffff, [4] = 0xffffffff}

-- What the extender reads for e.Field of `proxy` (the object at `base`), against the bytes at base + offset:
-- true (they agree), false (they do not), nil (the extender has no reading to compare).
local verify
local function compare(e, base, proxy, depth)
  local ok, v = pcall(function() return proxy[e.Field] end)
  if not ok then return nil end
  local at = base + e.Offset
  local vAddr = not rawequal(v, nil) and objectAddress(v) or nil
  if e.Kind == 2 then
    local p = peek(at, 8)
    if p == nil then return nil end
    if rawequal(v, nil) then return p == 0, p, 0 end
    if vAddr == nil then return nil end
    if p == vAddr and depth < 3 then verify(v, vAddr, depth + 1) end
    return p == vAddr, p, vAddr
  elseif e.Kind == 3 then
    if vAddr == nil then return nil end
    return vAddr == at, at, vAddr
  else
    local p = peek(at, e.Size <= 8 and e.Size or 8)
    if p == nil then return nil end
    if math.type(v) == "integer" then
      local m = MASK[e.Size]
      return (m and (p & m) == (v & m)) or (not m and p == v), p, v
    elseif type(v) == "boolean" and e.Size == 1 then
      return (p ~= 0) == v, p, v
    end
    return nil
  end
end

local function judge(e, base, proxy, depth)
  if e.Bad then return false end
  if e.Agreed then return true end  -- a layout does not change while the game runs
  local agrees, mine, theirs = compare(e, base, proxy, depth)
  if agrees == false then
    e.Bad = string.format("%s.%s at +0x%x (%s) does not match the Script Extender: 0x%x by the field table, 0x%x by the extender: refused",
      e.Class, e.Field, e.Offset, KIND[e.Kind] or "?", mine or 0, theirs or 0)
    log(side .. ": " .. e.Bad)
    return false
  end
  if agrees == true and not e.Agreed then
    e.Agreed = true
    log(string.format("%s: %s.%s at +0x%x (%s, %d bytes) agrees with the Script Extender", side, e.Class, e.Field, e.Offset,
      KIND[e.Kind] or "?", e.Size))
  end
  return true
end

-- Every field the table has for the object's class, compared once the extender hands that class out.
verify = function(proxy, base, depth)
  local t = layout
  if t == nil then return end
  local okc, cls = pcall(Ext.Types.GetObjectType, proxy)
  local fields = okc and t[cls]
  if not fields then return end
  for _, e in pairs(fields) do
    if not e.Agreed and not e.Bad then judge(e, base, proxy, depth) end
  end
end

-- Ext._Internal.FieldAddress(handle, component, path) -> address, size | nil, why
I.FieldAddress = function(handle, name, path)
  local t, why = table_()
  if not t then return nil, why end
  if math.type(handle) ~= "integer" then return nil, "FieldAddress: the entity handle must be an integer" end
  local ok, c = pcall(function() return Ext.Utils.IntegerToHandle(handle)[name] end)
  if not ok or rawequal(c, nil) then return nil, tostring(name) .. " is not available on this entity" end
  local base, why2 = objectAddress(c)
  if not base then return nil, tostring(name) .. ": " .. why2 end
  local cls = Ext.Types.GetObjectType(c)
  local e, why3 = entryOf(t, cls, path)
  if not e then return nil, why3 end
  if not judge(e, base, c, 0) then return nil, e.Bad end
  if not e.Agreed and not e.Unchecked then
    e.Unchecked = true
    log(string.format("%s: %s.%s at +0x%x from the headers alone: the Script Extender gives no reading to compare", side, e.Class, e.Field, e.Offset))
  end
  return base + e.Offset, e.Size
end

-- Ext._Internal.ObjectFieldAddress(address, class, path) -> address, size | nil, why
I.ObjectFieldAddress = function(base, cls, path)
  local t, why = table_()
  if not t then return nil, why end
  if math.type(base) ~= "integer" or base == 0 then return nil, "ObjectFieldAddress: no object address" end
  local e, why2 = entryOf(t, cls, path)
  if not e then return nil, why2 end
  if e.Bad then return nil, e.Bad end
  if not e.Agreed and not e.Unchecked then
    e.Unchecked = true
    log(string.format("%s: %s.%s at +0x%x from the headers alone (not compared with the Script Extender yet)", side, e.Class, e.Field, e.Offset))
  end
  return base + e.Offset, e.Size
end

-- Ext._Internal.EntityProxyHandle(value) -> handle, or nil for anything not an entity: the extender's own conversion.
I.EntityProxyHandle = function(v)
  if type(v) ~= "userdata" then return nil end
  local ok, h = pcall(Ext.Utils.HandleToInteger, v)
  if ok and math.type(h) == "integer" then return h end
  return nil
end

-- Ext._Internal.EntityComponentAdd(handle, name, immediate) -> address, class, or nil: the extender's CreateComponent
-- (in the command buffer) or CreateComponentImmediate; the class as the extender names it, for ObjectFieldAddress.
I.EntityComponentAdd = function(handle, name, immediate)
  if math.type(handle) ~= "integer" then return nil end
  local ok, c = pcall(function()
    local e = Ext.Utils.IntegerToHandle(handle)
    if immediate then return e:CreateComponentImmediate(name) end
    return e:CreateComponent(name)
  end)
  if not ok then
    log(string.format("%s: EntityComponentAdd %s: %s", side, tostring(name), tostring(c)))
    return nil
  end
  if rawequal(c, nil) then return nil end
  local addr = objectAddress(c)
  if not addr then return nil end
  local okc, cls = pcall(Ext.Types.GetObjectType, c)
  if okc and layout then verify(c, addr, 0) end
  return addr, okc and cls or nil
end

-- What the stock extender has no way to give. Each says so rather than being missing (a nil call says nothing).
local function absent(name, why)
  I[name] = function() error("wowbg3 host: Ext._Internal." .. name .. " is not on Windows: " .. why, 2) end
end
absent("SizeAudit", "it compares bg3le's struct sizes with the engine's component storages, which the stock Script Extender does not hand out")
absent("SystemProbe", "the stock Script Extender keeps its system table (name to index) to itself and exposes only its mapped systems in Ext.System")
absent("UiRaise", "the stock Script Extender's Noesis objects have no call to raise a routed event")
absent("ObjectGetField", "reading a field by address needs bg3le's typed field reader; only addresses are on Windows (ObjectFieldAddress)")
)lua";

}  // namespace

// Called by wowbg3_host_win.cpp after its own prelude, on each Lua state it adds Ext._Internal to.
void fields_install(lua_State* L, const char* side) {
    const int top = lua_gettop(L);
    if (luaL_loadbuffer(L, kFieldsPrelude, sizeof kFieldsPrelude - 1, "=wowbg3-host-fields") != LUA_OK) {
        logf("fields: the prelude did not load: %s", lua_tostring(L, -1));
        lua_settop(L, top);
        return;
    }
    lua_pushcfunction(L, l_object_address);
    lua_pushcfunction(L, l_field_layout_at);
    lua_pushcfunction(L, l_fields_log);
    if (lua_pcall(L, 3, 0, 0) != LUA_OK) logf("fields: the %s prelude failed: %s", side, lua_tostring(L, -1));
    else logf("fields: FieldAddress, ObjectFieldAddress, EntityProxyHandle and EntityComponentAdd added to the %s Lua state", side);
    lua_settop(L, top);
}
