-- WowSave (server, plug-and-play plan "Save sync"): the WoW side of
-- every BG3 save and load. the save-sync notes has the whole flow.
--
-- Save: on the switch to Save (F5, an autosave, the menu) a fresh snapshot id goes into the save as a
-- persistent user variable on every player character (Ext.Vars, written by bg3le during the save; the
-- mod's PersistentVars would need a mod UUID, which the unpacked harness mod has not), and
-- wow-bg3/wowsave-request.json asks the lifecycle watcher (link/tools/lifecycle.py) for a snapshot of
-- every party member's WoW character under that id.
-- Load: bg3le rebuilds the Lua states on every load, so this module starts fresh in the loaded
-- session. wow-bg3/lifecycle.json tells the watcher what the session is: its token (Hero.SESSION),
-- the game state (Loading while BG3 is not in a running level), the loaded save's snapshot id (the
-- host character's variable) and the party with each member's WoW character (variable WowBg3Char,
-- kept in the save) and race, class and body (for a WoW character still to be made). The watcher logs
-- the WoW characters out, restores that snapshot, makes missing characters, logs them in, and writes
-- wow-bg3/wowchars.json, whose names this module stores on the members (so the next save keeps them).
-- Mid-fight save (decided): a load drops the stand-ins the save carried (they are
-- temporary copies of WoW mobs whose WoW fight ended when the WoW character logged out for the
-- restore); BG3's fight ends with them. See save-sync.md.
local M = {}
local Hero = Ext.Require("Hero.lua")
local Party = Ext.Require("Party.lua")

local VAR, CHARVAR = "WowBg3Save", "WowBg3Char"
local OPTS = {Server = true, Client = false, SyncToClient = false, Persistent = true}
pcall(Ext.Vars.RegisterUserVariable, VAR, OPTS)
pcall(Ext.Vars.RegisterUserVariable, CHARVAR, OPTS)
-- Game states of a session in play (Session.lua's held ones and Running); anything else is a load,
-- an unload or the menu: the WoW side logs out.
local LIVE = {Running = true, Save = true, Paused = true, GameMasterPause = true}

local function q(fn, ...)
    local ok, v = pcall(fn, ...)
    return ok and v or nil
end
local function uuidOf(s) return Hero.UuidOf(tostring(s)) end
local function players()
    local out = {}
    for _, row in ipairs(q(function() return Osi.DB_Players:Get(nil) end) or {}) do
        local u = uuidOf(row[1])
        if u then out[#out + 1] = u end
    end
    return out
end
local function getVar(u, name)
    local e = q(Ext.Entity.Get, u)
    local v = e and q(function() return e.Vars[name] end)
    return type(v) == "string" and v or nil
end
local function setVar(u, name, v)
    local e = q(Ext.Entity.Get, u)
    return e ~= nil and pcall(function() e.Vars[name] = v end)
end
local function nameOf(u) return q(function() return Osi.ResolveTranslatedString(Osi.GetDisplayName(u)) end) end
local function readJson(name)
    local raw = Ext.IO.LoadFile(name)
    if not raw or #raw > 65536 then return nil end
    local ok, v = pcall(Ext.Json.Parse, raw)
    return ok and type(v) == "table" and v or nil
end

-- The party (hero first) with what the watcher needs per member.
local function members()
    local out = {}
    for _, u in ipairs(Party.Party()) do
        local m = Hero.Body(u)
        m.Uuid, m.Name, m.Hero, m.Char = u, nameOf(u), #out == 0, getVar(u, CHARVAR)
        m.Dead = q(Osi.IsDead, u) == 1
        -- Down (DOWNED or 0 HP) and HP: at a load the lifecycle brings each WoW
        -- character to this state (alive at BG3's HP fraction, or dead in place), whatever the snapshot had.
        local e = q(Ext.Entity.Get, u)
        local h = e and q(function() return {e.Health.Hp, e.Health.MaxHp} end)
        if h then m.Hp, m.MaxHp = h[1], h[2] end
        m.Down = not m.Dead and (q(Osi.HasActiveStatus, u, "DOWNED") == 1 or (h ~= nil and h[1] <= 0))
        out[#out + 1] = m
    end
    return out
end

-- Stand-ins in a save (mid-fight saves). At the save, the stand-ins world mode owns (Mirrors.lua's
-- WOWBG3MirrorOwned: every mirrored WoW mob's temporary BG3 copy, fight members included) are listed in
-- the save itself (user variable WowBg3StandIns on the host character). After a load those very
-- characters are removed (Osiris RequestDeleteTemporary, as StandIns.lua's Clear does), once per
-- session and before world mode starts again; nothing else is touched.
local SIVAR = "WowBg3StandIns"
pcall(Ext.Vars.RegisterUserVariable, SIVAR, OPTS)
local function listStandIns()
    local out = {}
    for u in pairs(WOWBG3MirrorOwned or {}) do
        if type(u) == "string" and u:find("^%x+%-%x+%-%x+%-%x+%-%x+$") then out[#out + 1] = u end
    end
    table.sort(out)
    return table.concat(out, ",")
end
local function dropSavedStandIns(host)
    local list = getVar(host, SIVAR) or ""
    local listed, gone = 0, {}
    for u in list:gmatch("[%x%-]+") do
        listed = listed + 1
        if q(Ext.Entity.Get, u) and q(Osi.IsPlayer, u) ~= 1 then
            pcall(Osi.SetOnStage, u, 0)
            local ok = pcall(Osi.RequestDeleteTemporary, u)
            gone[#gone + 1] = {Uuid = u, Name = nameOf(u), OK = ok}
        end
    end
    if listed > 0 then
        Ext.Log.Print(string.format("WOW-BG3 wowsave: the save listed %d stand-in(s); %d still there, removed", listed, #gone))
    end
    return gone
end

-- A new game's first save (the maintainer's ask: "the game auto saves at the beginning of the game after
-- the first load"): BG3's own autosave, once per new game, as soon as the play is on: world mode started in this run
-- (world-status.json Active: WorldMode.lua runs on the client, so its IsActive is not this Lua state's; a new game
-- never starts at camp), every party member with its WoW character (wowchars.json's names, kept below, so the
-- save's snapshot holds them), no fight, no dialog, for CALM_CHECKS checks in a row. Its Save state takes the
-- snapshot as any save does. A loaded save is no new game (NewGame.Enabled), so it never runs twice.
local CALM_CHECKS = 5
local function readyForFirstSave(host, runId)
    local w = readJson("wow-bg3/world-status.json")
    if not (w and w.RunId == runId and w.Active == true) then return false end
    if q(Osi.IsInCombat, host) == 1 then return false end
    for _, row in ipairs(q(function() return Osi.DB_DialogSpeakers:Get(nil, nil, nil) end) or {}) do
        if uuidOf(row[2]) == host then return false end
    end
    local ps = players()
    if #ps == 0 then return false end
    for _, u in ipairs(ps) do
        if not getVar(u, CHARVAR) then return false end
    end
    return true
end

function M.Start(runId)
    local seq, known = 0, nil
    local firstSave, calm = false, 0
    local state = tostring(Ext.Utils.GetGameState())
    local loadedId, dropped, chars = nil, nil, {}
    local function request(action, id, extra)
        seq = seq + 1
        local body = {RunId = runId, Session = Hero.SESSION, Seq = seq, Action = action, Id = id,
            Time = Ext.Utils.MonotonicTime()}
        for k, v in pairs(extra or {}) do body[k] = v end
        Ext.IO.SaveFile("wow-bg3/wowsave-request.json", Ext.Json.Stringify(body))
        Ext.Log.Print("WOW-BG3 wowsave: " .. action .. " " .. id)
    end
    local function status()
        local live = LIVE[state] == true
        local body = {RunId = runId, Session = Hero.SESSION, State = state, Loading = not live,
            Time = Ext.Utils.MonotonicTime(), SaveId = loadedId, NewGame = Ext.Require("NewGame.lua").Enabled(),
            StandInsDropped = dropped and #dropped or nil,
            -- The loaded save's id has been looked up (SaveId holds it, or the save has none): the WoW side waits
            -- for this before it starts, or it would start without the save's snapshot (lifecycle.py).
            SaveLooked = M.SaveLooked == true}
        if state == "Running" then
            body.Members = members()
            local h = Hero.Uuid()
            body.Region = h and q(Osi.GetRegion, h) or nil
        end
        Ext.IO.SaveFile("wow-bg3/lifecycle.json", Ext.Json.Stringify(body))
    end
    Ext.Events.GameStateChanged:Subscribe(function(e)
        state = tostring(e.ToState)
        -- A load in this same Lua state: the session's knowledge starts over (Hero.lua makes a new token).
        if state == "LoadSession" then known, loadedId, dropped, chars = nil, nil, nil, {}; M.SaveLooked = false end
        if state == "Save" then
            local id = string.format("%x%04x", math.floor(Ext.Utils.MonotonicTime()), math.random(0, 0xffff))
            for _, u in ipairs(players()) do setVar(u, VAR, id) end
            local host = uuidOf(q(Osi.GetHostCharacter) or "")
            if host then setVar(host, SIVAR, listStandIns()) end
            known = id
            request("snapshot", id, {Members = members()})
        end
        status()
    end)
    local ticks = 0
    local crashTold, serverTold = nil, nil
    Ext.Events.Tick:Subscribe(function()
        ticks = ticks + 1
        -- Every 5 ticks until the loaded save's id has been looked up (the WoW side's start waits for it, under the
        -- loading screen), every 30 after.
        if ticks % (M.SaveLooked and 30 or 5) ~= 0 then return end
        state = tostring(Ext.Utils.GetGameState())
        if state == "Running" then
            -- The loaded save's id (the host character's variable), once per session.
            local host = uuidOf(q(Osi.GetHostCharacter) or "")
            local id = host and getVar(host, VAR)
            if id and id ~= known then
                known, loadedId = id, id
                request("restore", id)
                M.SaveLooked = true
                status()
            elseif host and not M.SaveLooked then
                M.SaveLooked = true
                status()
            end
            -- Stand-ins a mid-fight save carried: once per session, before world mode starts.
            if not dropped and host then dropped = dropSavedStandIns(host) end
            -- WoW character names from the watcher, kept on the members for the next save.
            local w = readJson("wow-bg3/wowchars.json")
            -- Only this session's names (an origin keeps its uuid across
            -- playthroughs, so another session's file named the wrong character).
            if w and w.RunId == runId and w.Session == Hero.SESSION and type(w.Chars) == "table" then
                for u, name in pairs(w.Chars) do
                    if type(name) == "string" and name:find("^%a+$") and chars[u] ~= name and getVar(u, CHARVAR) ~= name then
                        if setVar(u, CHARVAR, name) then
                            chars[u] = name
                            Ext.Log.Print("WOW-BG3 wowsave: " .. tostring(nameOf(u)) .. " is WoW character " .. name)
                        end
                    end
                end
            end
            if not firstSave and host and Ext.Require("NewGame.lua").Enabled() then
                calm = readyForFirstSave(host, runId) and calm + 1 or 0
                if calm >= CALM_CHECKS then
                    firstSave = true
                    local ok, err = pcall(Osi.AutoSave)
                    Ext.Log.Print("WOW-BG3 wowsave: the new game's first autosave " .. (ok and "asked" or ("failed: " .. tostring(err))))
                end
            end
        end
        -- The WoW side crashed: lifecycle.py made a report, the player is told the one file to send.
        if state == "Running" and ticks % 300 == 0 then
            local c = readJson("wow-bg3/crash-notice.json")
            if c and c.RunId == runId and type(c.Path) == "string" and c.Path ~= crashTold then
                crashTold = c.Path
                local host = q(Osi.GetHostCharacter)
                if host then
                    pcall(Osi.OpenMessageBox, host, "WOW-BG3's WoW side crashed. To help fix it, send this one file on GitHub:\n" .. c.Path)
                end
            end
            -- The WoW server's first start failed (no WoW files where the release expects them, say): wowbg3-coord.py says why.
            local e = readJson("wow-bg3/server-error.json")
            if e and e.RunId == runId and type(e.Text) == "string" and e.Text ~= serverTold then
                serverTold = e.Text
                local host = q(Osi.GetHostCharacter)
                if host then
                    pcall(Osi.OpenMessageBox, host, "WOW-BG3's WoW server could not start:\n" .. e.Text)
                end
            end
        end
        if ticks % 30 == 0 and (ticks % 60 == 0 or not LIVE[state]) then status() end
    end)
    status()
    -- Death, BG3 rules (Death.lua): started with save sync, its watcher is the same tool.
    local okD, errD = pcall(function() Ext.Require("Death.lua").Start(runId) end)
    if not okD then Ext.Log.Print("WOW-BG3 death unavailable: " .. tostring(errD)) end
end

return M
