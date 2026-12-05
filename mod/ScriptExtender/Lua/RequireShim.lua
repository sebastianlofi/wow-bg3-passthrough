-- RequireShim.lua: Ext.Require("File.lua") from the mod's own files after start-up, on the stock Script Extender too.
-- The stock extender (Windows) knows the calling mod only while it loads the mods' bootstraps: later a call with one
-- argument fails ("Ext.Require() called without a mod, but the current mod UUID is not known!"), and the mod requires
-- many of its modules lazily, from ticks and events. bg3le allows it. Both take the documented two-argument form
-- Ext.Require(ModuleUUID, "File.lua"), cached under the same name as the one-argument call at start-up, so the same
-- module is not loaded twice. Only calls from this mod's own files get its UUID; any other caller is passed on as is.
-- Required first by both bootstraps, while ModuleUUID is set.
local uuid, told = ModuleUUID, false
-- The global ModuleUUID the extender's loader reads (FileLoader.lua): the mod's files run in a per-mod environment whose
-- own ModuleUUID is always set, so it is read from the real globals behind it (the environment's __index).
local mt = getmetatable(_ENV)
local G = mt and type(mt.__index) == "table" and mt.__index or _G
-- Installed on the Ext this file sees and on the global Ext behind it (the mod's modules call through either; seen on
-- Windows: the wrapper on the mod's own Ext alone left Arena.lua's ticks failing). Both keep the extender's function for
-- every other caller.
local function wrap(ext)
    if type(ext) ~= "table" or rawget(ext, "WowBg3RequireShim") then return false end
    local require = ext.Require
    if type(require) ~= "function" then return false end
    rawset(ext, "Require", function(a, b, ...)
        if b == nil and type(a) == "string" and a:sub(1, 10) ~= "builtin://" and rawget(G, "ModuleUUID") == nil then
            -- The first Lua caller up the stack (the extender's own C function can sit between it and this wrapper).
            local ok, src = pcall(function()
                for level = 2, 8 do
                    local info = debug.getinfo(level, "S")
                    if not info then return nil end
                    if info.what ~= "C" then return info.source end
                end
            end)
            if ok and type(src) == "string" and src:find("WOWBG3/", 1, true) then return require(uuid, a) end
            if not told then
                told = true
                Ext.Log.Print(string.format("WOW-BG3 require shim: %s passed on (caller %s)", a, ok and tostring(src) or "?"))
            end
        end
        return require(a, b, ...)
    end)
    rawset(ext, "WowBg3RequireShim", uuid)
    return true
end
if type(uuid) == "string" then
    local here, global = wrap(Ext), (rawget(G, "Ext") ~= Ext) and wrap(rawget(G, "Ext")) or false
    Ext.Log.Print(string.format("WOW-BG3 require shim: %s (mod's Ext %s, global Ext %s)", uuid, tostring(here), tostring(global)))
end
return true
