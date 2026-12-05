-- Where Ext.IO.SaveFile writes (the Script Extender folder), as an absolute path: what a path override to one of
-- our own files needs (WowUi.lua, InventoryClient.lua). Client context.
--
-- The folder is under the user's data folder, which is not the same on every system (Linux: XDG data home,
-- ~/.local/share; macOS: ~/Documents), and the extender does not say where it is. So it is not worked out from
-- a rule: a marker is saved through Ext.IO.SaveFile, and each place it could be is asked for that marker through
-- the engine's own file reader (a path override to it, read in the data context). The place that answers with
-- the marker is the folder. On a Mac the old rule (XDG, else ~/.local/share) pointed BG3's two overridden GUI
-- files (DefaultShared.Styles.xaml, CharacterSheetTemplates.xaml) and the icon atlas at files that were not
-- there: BG3's HUD lost its styles.
local M = {}
local SE_DIR = "Larian Studios/Baldur's Gate 3/Script Extender"
local PROBE_FILE = "wow-bg3/gui/se-root-probe.txt"
local PROBE_GAME = "WowBg3/se-root-probe.txt" -- a made-up game path: only the override answers for it
local found, tried = nil, nil

-- The engine's Data root, as Ext.IO.AddPathOverride sees it (it makes both paths absolute against it).
local function dataRoot()
    Ext.IO.AddPathOverride("WowBg3/root-probe", "x")
    local abs = Ext.IO.GetPathOverride("WowBg3/root-probe")
    if type(abs) ~= "string" or abs:sub(-2) ~= "/x" then return nil end
    return abs:sub(1, -3)
end

local function fromRoot(root, abs)
    local depth = 0
    for _ in root:gmatch("[^/]+") do depth = depth + 1 end
    return string.rep("../", depth) .. abs:gsub("^/+", "")
end

-- The folder, or nil and why. Looked for once; M.Tried lists the places asked (for a status file).
function M.Find()
    if found then return found end
    if tried then return nil, "the Script Extender folder is in none of: " .. table.concat(tried, ", ") end
    local root = dataRoot()
    if not root then return nil, "no data root" end
    local marker = string.format("wowbg3 %d %d", Ext.Utils.MonotonicTime(), math.random(1, 2147483647))
    Ext.IO.SaveFile(PROBE_FILE, marker)
    local bases, seen = {}, {}
    local function add(b)
        if type(b) == "string" and b ~= "" and not seen[b] then seen[b] = true; bases[#bases + 1] = b end
    end
    local home = Ext._Internal.Getenv("HOME")
    add(Ext._Internal.Getenv("XDG_DATA_HOME"))
    if type(home) == "string" and home ~= "" then
        add(home .. "/.local/share")
        add(home .. "/Documents")
    end
    local asked = {}
    for _, base in ipairs(bases) do
        local se = base .. "/" .. SE_DIR
        asked[#asked + 1] = se
        Ext.IO.AddPathOverride(PROBE_GAME, fromRoot(root, se .. "/" .. PROBE_FILE))
        local ok, got = pcall(Ext.IO.LoadFile, PROBE_GAME, "data")
        if ok and got == marker then
            found = se
            return found
        end
    end
    tried = asked
    return nil, "the Script Extender folder is in none of: " .. table.concat(asked, ", ")
end

return M
