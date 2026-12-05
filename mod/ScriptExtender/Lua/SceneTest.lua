-- SceneTest: the test bench's scenes run inside the mod (harness only, Harness.lua), so every run sets a scene up the
-- same way and the build is the only thing that changes. No pointer or key from outside the game: each step goes
-- through what BG3 or the mod already does for that thing.
--   reset      BG3's quickload (F8 through bg3le's in-game key event) of the run's base quicksave: the same hero,
--              party, items and BG3 world at every scene; save sync puts WoW's character back where that save stood
--   chat       the mod's own /wowbg3 commands (faction, add, remove, tp, time) through the chat helper's request file,
--              the same line benilla's chat box writes
--   camera     BG3's game camera behaviour: Zoom and DistanceDestination (what the wheel sets; BG3 clamps them to its
--              own near and far), RotationY (what the middle-button turn sets); BG3 eases to them itself
--   hold       Shift held as an in-game key event (Ext.Input.InjectKeyDown/Up)
--   cast/fight/trade   the server half below: the hero's spell at a point beside it, Fire Bolt on the nearest live
--              stand-in, BG3's trade with the nearest vendor stand-in (the mod's own route, PROC_StartTrade)
--   arm        the hotbar's own UseSlotCommand on the slot holding the spell (what a click on it runs), the pointer
--              moved in-game to the scene's spot; put away by an in-game right click
--   boxes      a message box's own button command (what its button runs), by the button's name
-- The bench's driver (wbtest-driver.py) writes scenetest/request.json {Seq, Scene}, follows status.json and does the
-- recording: the plugin's own frame capture, outside the game's input. Phases in status.json:
--   loading (quickload sent) -> setup -> settle (driver opens the log window, waits) -> driver writes go.json
--   {Seq, Step = "act"} -> acted (driver records) -> driver writes {Step = "undo"} -> done; or failed with Error.
-- bg3le rebuilds the Lua states at every load, so the phase lives in status.json and a fresh start carries on.
local M = {}
local Harness = Ext.Require("Harness.lua")

local DIR = "wow-bg3/scenetest/"
-- This Lua state (bg3le builds new ones at every load; the RunId is the process's).
local STATE = string.format("%x-%x", math.floor(Ext.Utils.MonotonicTime()), math.random(0, 0xffffff))
local function readJson(name)
    local raw = Ext.IO.LoadFile(DIR .. name)
    if not raw or raw == "" then return nil end
    local ok, v = pcall(Ext.Json.Parse, raw)
    return ok and v or nil
end
local function writeJson(name, v) Ext.IO.SaveFile(DIR .. name, Ext.Json.Stringify(v)) end
local function now() return Ext.Utils.MonotonicTime() / 1000.0 end
-- Unix time for the chat helper's request lines (it drops stale ones): BG3's Lua has no os library, so the driver
-- puts its clock in request.json (Clock) and this counts on from it.
local clockBase, clockSeq = nil, nil
local function unixTime() return math.floor((clockBase or 0) + now()) end

---------------------------------------------------------------------------------------------------- server half
-- The party handed to BG3's AI (aiparty): {Host, List}. With all four NPCs BG3 has no host character
-- (GetHostCharacter is nil), so the server half asks hostChar().
local AIP = nil
local function hostChar() return Osi.GetHostCharacter() or (AIP and AIP.Host) end
local function nameOfChar(u) return tostring(Osi.ResolveTranslatedString(Osi.GetDisplayName(u)) or u) end
-- Server Lua (Osi): scenetest/server-cmd.json {Seq, Kind, Spell, DX, DZ} -> server-result.json {Seq, OK, Value}.
-- pred(guid, status, bridge's mob): mirror-status.json's record and mirror.json's (its WoW name and reaction).
local function nearestStandIn(pred, from)
    local hero = from or hostChar()
    local hx, _, hz = Osi.GetPosition(hero)
    local st = Ext.Json.Parse(Ext.IO.LoadFile("wow-bg3/link/mirror-status.json") or "{}")
    local mj = Ext.Json.Parse(Ext.IO.LoadFile("wow-bg3/link/mirror.json") or "{}")
    local wow = {}
    for _, w in ipairs(mj.Mobs or {}) do if w.Guid then wow[w.Guid] = w end end
    local best, bd, seen = nil, nil, 0
    for g, m in pairs(st.Mobs or {}) do
        if m.Uuid and not m.Dead and m.Pos and pred(g, m, wow[g] or {}) then
            seen = seen + 1
            local d = math.sqrt((m.Pos[1] - hx) ^ 2 + (m.Pos[3] - hz) ^ 2)
            if not bd or d < bd then best, bd = m.Uuid, d end
        end
    end
    return best, bd, seen
end

-- BG3's own word on what happened (Osiris events, the hero's only for casts): a scene waits on these, never on a
-- fixed time. EV[i] = {Name, Who, Spell, T}; Mark = #EV when an order was given, so a reply counts only later events.
local EV = {}
local function uuid(s) return tostring(s or ""):match("(%x+%-%x+%-%x+%-%x+%-%x+)$") or tostring(s) end
local function isHero(who) return uuid(who) == uuid(hostChar()) end
-- A party member as BG3's player list has it (fight-party plays every member's turn, so their casts count too)
local function partyList()
    local out = {}
    for _, r in ipairs(Osi.DB_Players:Get(nil) or {}) do out[#out + 1] = r[1] end
    return out
end
local function isParty(who)
    local u = uuid(who)
    for _, m in ipairs(partyList()) do if uuid(m) == u then return true end end
    return false
end
-- The hero as BG3's avatar list has it: GetHostCharacter is the character the player has selected, which in a
-- party's fight is whoever's turn it is (Astarion's turn once took the hero's Fire Bolt).
local function heroChar()
    local ok, rows = pcall(function() return Osi.DB_Avatars:Get(nil) end)
    for _, r in ipairs(ok and rows or {}) do if isParty(r[1]) then return r[1] end end
    return hostChar()
end
local function listen()
    local function rec(name, who, spell) EV[#EV + 1] = {Name = name, Who = uuid(who), Spell = spell, T = now()} end
    for name, arity in pairs({CastedSpell = 5, CastSpellFailed = 5}) do
        Ext.Osiris.RegisterListener(name, arity, "after", function(caster, spell)
            if isHero(caster) or isParty(caster) then rec(name, caster, spell) end
        end)
    end
    Ext.Osiris.RegisterListener("TurnStarted", 1, "after", function(who) rec("TurnStarted", who) end)
    Ext.Osiris.RegisterListener("TurnEnded", 1, "after", function(who) rec("TurnEnded", who) end)
    Ext.Osiris.RegisterListener("CombatEnded", 1, "after", function(combat) rec("CombatEnded", combat) end)
    Ext.Osiris.RegisterListener("Died", 1, "after", function(who) rec("Died", who) end)
    -- what happens to the hero besides its casts: statuses with their cause, BG3's reaction (interrupt) questions; a
    -- refused cast or a stalled fight logs these (Spell holds the status or the reaction, Cause the one behind it)
    pcall(Ext.Osiris.RegisterListener, "StatusApplied", 4, "after", function(who, status, cause)
        if isHero(who) then rec("StatusApplied", who, status); EV[#EV].Cause = uuid(cause) end
    end)
    pcall(Ext.Osiris.RegisterListener, "StatusRemoved", 4, "after", function(who, status, cause)
        if isHero(who) then rec("StatusRemoved", who, status); EV[#EV].Cause = uuid(cause) end
    end)
    pcall(Ext.Osiris.RegisterListener, "ReactionInterruptActionNeeded", 1, "after", function(who)
        rec("ReactionInterruptActionNeeded", who)
    end)
    pcall(Ext.Osiris.RegisterListener, "ReactionInterruptUsed", 3, "after", function(who, proto, auto)
        rec("ReactionInterruptUsed", who, tostring(proto) .. (auto == 1 and " auto" or ""))
    end)
    -- any hit (Who the one hit, Cause the attacker): the hero's, and the opening bolt's on the mob it should pull
    pcall(Ext.Osiris.RegisterListener, "AttackedBy", 7, "after", function(def, att, _, dtype, amount)
        rec("AttackedBy", def, tostring(dtype) .. " " .. tostring(amount)); EV[#EV].Cause = uuid(att)
    end)
end
-- EV from i on as text, the newest n at most (who by its last 4 hex digits, the hero as "hero")
local function evText(i, n)
    local out, hero = {}, uuid(hostChar())
    for j = math.max(i, #EV - (n or 12) + 1), #EV do
        local e = EV[j]
        local who = e.Who == hero and "hero" or tostring(e.Who):sub(-4)
        out[#out + 1] = string.format("%.1f %s %s%s%s", e.T, e.Name, who, e.Spell and (" " .. tostring(e.Spell)) or "",
            e.Cause and e.Cause ~= "" and (" by " .. (e.Cause == hero and "hero" or e.Cause:sub(-4))) or "")
    end
    return table.concat(out, "; ")
end

-- The hero's path for 3 s after an order (every server tick), and the target's place at the order: a refused cast
-- says whether BG3 walked the hero first (an Attack of Opportunity fires only on leaving a foe's reach).
local TRAIL = nil
local function trailText()
    if not TRAIL or #TRAIL.P == 0 then return "no path" end
    local p0, far, fd = TRAIL.P[1], TRAIL.P[1], 0
    for _, p in ipairs(TRAIL.P) do
        local d = math.sqrt((p[1] - p0[1]) ^ 2 + (p[3] - p0[3]) ^ 2)
        if d > fd then far, fd = p, d end
    end
    local tg = TRAIL.Target
    local function dist(p) return tg and math.sqrt((p[1] - tg[1]) ^ 2 + (p[3] - tg[3]) ^ 2) or -1 end
    return string.format("hero at %.2f %.2f %.2f, %.2f m from the target (at %.2f %.2f %.2f, height %+.2f); moved up to %.2f m in %d samples, to %.2f m from the target",
        p0[1], p0[2], p0[3], dist(p0), tg and tg[1] or 0, tg and tg[2] or 0, tg and tg[3] or 0, tg and (tg[2] - p0[2]) or 0,
        fd, #TRAIL.P, dist(far))
end
local SERVER = {}
function SERVER.cast(c)
    local hero = hostChar()
    local x, y, z = Osi.GetPosition(hero)
    Osi.AddSpell(hero, c.Spell, 0, 0)
    local tx, tz = x + (c.DX or 4), z + (c.DZ or 1)
    -- The point on the ground, as BG3's cursor picks it: its own physics ray down through the target. The hero's foot
    -- height is not the ground 4 m away; on a slope it lies under the ground, and BG3 refuses a projectile aimed
    -- into the ground (CastSpellFailed for Fire Bolt 0.1 m below, the cause of the grease-only fire videos).
    local hit = Ext.Level.RaycastClosest({tx, y + 10, tz}, {tx, y - 10, tz}, 3, -1, 0, 0, 0)
    assert(hit and hit.Position, string.format("no ground under %.1f %.1f", tx, tz))
    local ty = hit.Position[2]
    local mark = #EV
    local ok, e = pcall(Osi.UseSpellAtPosition, hero, c.Spell, tx, ty, tz)
    assert(ok, "UseSpellAtPosition: " .. tostring(e))
    return {Text = string.format("%s at %.1f %.2f %.1f (hero's foot %.2f)", c.Spell, tx, ty, tz, y), Mark = mark}
end
-- The hero as BG3 has it: HP and active statuses (a refused cast says why a player could not act).
local function heroState(who)
    local hero = who or hostChar()
    local st = {}
    local ok, list = pcall(function() return Ext.Entity.Get(hero).StatusContainer.Statuses end)
    if ok and list then for _, name in pairs(list) do st[#st + 1] = tostring(name) end end
    table.sort(st)
    return string.format("HP %s/%s, statuses %s", tostring(Osi.GetHitpoints(hero)), tostring(Osi.GetMaxHitpoints(hero)),
        #st > 0 and table.concat(st, " ") or "none")
end
-- Has BG3 cast c.Spell for the hero since c.Mark? {Done = true} on CastedSpell; on CastSpellFailed an error, or with
-- c.Soft {Failed = true, State = the hero's state} (a turn in a fight: the player then ends the turn).
function SERVER.casted(c)
    local who = uuid(c.Who or hostChar())
    for i = (c.Mark or 0) + 1, #EV do
        local e = EV[i]
        if e.Who ~= who then goto continue end
        if e.Spell == c.Spell and e.Name == "CastSpellFailed" then
            if c.Soft then return {Done = false, Failed = true, State = heroState(c.Who) .. "; " .. trailText() .. "; since the order: " .. evText((c.Mark or 0) + 1, 20)} end
            error("BG3 failed to cast " .. c.Spell .. " (" .. heroState() .. ")")
        end
        if e.Spell == c.Spell and e.Name == "CastedSpell" then return {Done = true, T = e.T, Trail = c.Soft and trailText() or nil} end
        ::continue::
    end
    return {Done = false}
end
-- BG3's UseSpell(caster, spell, target, target2, withoutMove). withoutMove 0 walks the caster to a place it likes
-- first: the opening shot from 54 m needs that. In a turn next to a foe that walk (0.1-0.2 m, away from the wolf at
-- 2.1 m) left the wolf's reach, its Attack of Opportunity fired and BG3 dropped the cast (CastSpellFailed), every
-- turn until the hero went down. A player's click casts from where the hero stands: withoutMove 1 (stay). With
-- target2 "00000000-..." (no NULL_) BG3 cast nothing in 20 s; the opening shot keeps the three-argument call.
local NULL_GUID = "NULL_00000000-0000-0000-0000-000000000000"
local function castOn(who, spell, target, stay)
    local tx, ty, tz = Osi.GetPosition(target)
    TRAIL = {T0 = now(), P = {}, Target = tx and {tx, ty, tz} or nil, Who = who}
    local mark = #EV
    local ok, e
    if stay then ok, e = pcall(Osi.UseSpell, who, spell, target, NULL_GUID, 1)
    else ok, e = pcall(Osi.UseSpell, who, spell, target) end
    assert(ok, "UseSpell: " .. tostring(e))
    return mark
end
local function fireBolt(target, stay) return castOn(hostChar(), "Projectile_FireBolt", target, stay) end
-- The opening Fire Bolt on the nearest mob the scene names (c.Target, its WoW name). A fight starts the way a player
-- starts one: a hit on a WoW mob that fights back (the strike reaches WoW, the mob turns on the hero, the bridge hands
-- the fight to BG3). The nearest non-friendly mob was a Rabbit, a critter: Fire Bolt on it pulled nothing.
function SERVER.fight(c)
    local best, bd, seen = nearestStandIn(function(_, m, w) return not m.Friendly and (not c.Target or w.Name == c.Target) end)
    assert(best, "no live stand-in of a " .. tostring(c.Target or "non-friendly mob"))
    local mark = fireBolt(best)
    return {Text = string.format("Fire Bolt on %s (%s) at %.1f m, %d of them", best, tostring(c.Target or "nearest"), bd, seen), Mark = mark, Target = best}
end
-- The pull's target as BG3, the stand-ins' status and the bridge's mirror have it, and BG3's hits on it since Mark:
-- a bolt that brings no fight says whether it hit and what WoW's side shows.
function SERVER.pullstate(c)
    local st = Ext.Json.Parse(Ext.IO.LoadFile("wow-bg3/link/mirror-status.json") or "{}")
    local mj = Ext.Json.Parse(Ext.IO.LoadFile("wow-bg3/link/mirror.json") or "{}")
    local row, guid = nil, nil
    for g, m in pairs(st.Mobs or {}) do if m.Uuid and uuid(m.Uuid) == uuid(c.Target) then row, guid = m, g end end
    local function flat(t, keys)
        local out = {}
        for _, k in ipairs(keys) do if t and t[k] ~= nil then out[#out + 1] = k .. "=" .. tostring(t[k]) end end
        return table.concat(out, " ")
    end
    local w = nil
    for _, m in ipairs(mj.Mobs or {}) do if m.Guid == guid then w = m end end
    local wkeys = {}
    if w then for k, v in pairs(w) do if type(v) ~= "table" then wkeys[#wkeys + 1] = k end end; table.sort(wkeys) end
    local hits = {}
    for i = (c.Mark or 0) + 1, #EV do
        local e = EV[i]
        if e.Name == "AttackedBy" and e.Who == uuid(c.Target) then hits[#hits + 1] = tostring(e.Spell) end
    end
    return string.format("BG3 HP %s/%s, hits on it %s; status: %s; mirror: %s", tostring(Osi.GetHitpoints(c.Target)),
        tostring(Osi.GetMaxHitpoints(c.Target)), #hits > 0 and table.concat(hits, ", ") or "none",
        row and flat(row, {"Hp", "MaxHp", "InCombat", "HitByTav", "Provoked", "Stage", "Hostile", "Friendly", "LeftCombat", "Dead"}) or "no row",
        w and flat(w, wkeys) or "no row")
end
-- A fight played to its end: the state the client's turn loop reads. HeroTurn: the hero's TurnStarted is the newest
-- turn event about the hero. Ended: CombatEnded since Mark, or the hero out of combat after it was in.
function SERVER.fightstate(c)
    local hero = hostChar()
    local inCombat = Osi.IsInCombat(hero) == 1
    local heroTurn, ended, died = false, false, 0
    for i = (c.Mark or 0) + 1, #EV do
        local e = EV[i]
        if e.Who == uuid(hero) and e.Name == "TurnStarted" then heroTurn = true end
        if e.Who == uuid(hero) and e.Name == "TurnEnded" then heroTurn = false end
        if e.Name == "CombatEnded" then ended = true end
        if e.Name == "Died" then died = died + 1 end
    end
    -- the party members whose turn it is: a TurnStarted newer than any TurnEnded about them. BG3 gives party members
    -- side by side in the order one shared turn (several TurnStarted at once) and ends it only once each has ended its
    -- part, so Open lists each with its TurnStarted's index: the client plays each start once.
    -- Whose turn it is comes from BG3's own TurnBased (IsActiveCombatTurn): the events alone listed a member whose
    -- turn BG3 had not given (Astarion at a fight's start). Start, the member's newest TurnStarted,
    -- tells one turn of it from the next.
    local start, evOpen = {}, {}
    for i = (c.Mark or 0) + 1, #EV do
        local e = EV[i]
        if e.Name == "TurnStarted" then start[e.Who], evOpen[e.Who] = i, true
        elseif e.Name == "TurnEnded" then evOpen[e.Who] = nil end
    end
    local function activeTurn(m)
        local ok, tb = pcall(function() return Ext.Entity.Get(m).TurnBased end)
        return ok and tb and tb.IsActiveCombatTurn == true
    end
    local active, alive, rows, openList = nil, 0, {}, {}
    local open = {}
    -- either word counts (at one fight's start TurnBased named Astarion, whose turn the HotBar never gave,
    -- and the events named the hero alone); the client moves on from one that cannot act in 10 s
    for _, m in ipairs(partyList()) do
        if activeTurn(m) or evOpen[uuid(m)] then open[uuid(m)] = start[uuid(m)] or 0 end
    end
    for _, m in ipairs(partyList()) do
        if open[uuid(m)] then
            active = m
            openList[#openList + 1] = {Who = m, Name = nameOfChar(m), Start = open[uuid(m)]}
        end
        local hp = Osi.GetHitpoints(m) or 0
        if hp > 0 then alive = alive + 1 end
        rows[#rows + 1] = string.format("%s %d/%d HP", nameOfChar(m), hp, Osi.GetMaxHitpoints(m) or 0)
    end
    local best, bd, seen = nearestStandIn(function(_, m) return m.InCombat end, active)
    return {InCombat = inCombat, HeroTurn = heroTurn, Active = active, ActiveName = active and nameOfChar(active), Open = openList,
        PartyAlive = alive, Party = table.concat(rows, "; "), Ended = ended, Died = died, Target = best,
        Distance = bd, Hostiles = seen, Events = #EV, HeroHp = Osi.GetHitpoints(hero), State = heroState(), Recent = evText((c.Mark or 0) + 1, 10)}
end
-- The hero's attack on its turn: Fire Bolt on the nearest live hostile stand-in, BG3's own order (UseSpell, as its AI
-- gives orders); the client waits for CastedSpell.
-- fight-party (c.Who, the member whose turn it is): the hero's Fire Bolt from where it stands, the others' main-hand
-- weapon attack (Target_MainHandAttack, BG3 walks them into reach first, as a player's click on a foe does).
function SERVER.attack(c)
    local who = c.Who or hostChar()
    local best, bd = nearestStandIn(function(_, m) return m.InCombat end, who)  -- the stand-ins in BG3's combat
    if not best and c.Target and (Osi.GetHitpoints(c.Target) or 0) > 0 then    -- the status file a step behind: the pulled mob
        local x, _, z = Osi.GetPosition(who)
        local tx, _, tz = Osi.GetPosition(c.Target)
        best, bd = c.Target, (x and tx) and math.sqrt((tx - x) ^ 2 + (tz - z) ^ 2) or -1
    end
    assert(best, "no live stand-in in the combat")
    -- BG3's own word on the member's turn at the order, so a refused cast says what BG3's turn state was
    local tb = Ext.Entity.Get(who).TurnBased
    local state = (tb and string.format("active turn %s, can act %s, end asked %s", tostring(tb.IsActiveCombatTurn),
        tostring(tb.CanActInCombat), tostring(tb.RequestedEndTurn)) or "no TurnBased") .. "; " .. heroState(who)
    local spell, stay = "Projectile_FireBolt", true
    if uuid(who) ~= uuid(heroChar()) then spell, stay = "Target_MainHandAttack", false end
    local mark = castOn(who, spell, best, stay)
    return {Text = string.format("%s: %s on %s at %.1f m (%s)", nameOfChar(who), spell, best, bd, state), Mark = mark,
        Spell = spell, Who = who}
end
function SERVER.trade()
    local best, bd, seen = nearestStandIn(function(g, m)
        if not m.Friendly then return false end
        local body = Ext.IO.LoadFile("wow-bg3/link/wowbody/" .. tostring(g) .. ".txt") or ""
        local flags = tonumber(body:match("[Nn][Pp][Cc]%s*[_%s]*[Ff][Ll][Aa][Gg][Ss]%D+(%d+)") or "0") or 0
        return flags & 4 ~= 0     -- UNIT_NPC_FLAG_VENDOR
    end)
    assert(best, string.format("no vendor among %d friendly stand-ins", seen))
    local ok, e = pcall(Osi.PROC_StartTrade, hostChar(), best)
    assert(ok, "PROC_StartTrade: " .. tostring(e))
    return string.format("trade with %s at %.1f m", best, bd)
end
function SERVER.addspell(c)
    Osi.AddSpell(hostChar(), c.Spell, 0, 0)
    return "added " .. c.Spell
end
-- BG3 levels the party itself: RequestAutoLevel (BG3's own automatic level-up, its default picks, no Level Up screen)
-- on the lowest member that has a level-up waiting (the mod's pool offers one by its XP: AvailableLevel above the
-- level). One member at a time: the next only once that one's level rose (or after 10 s). {Asked}, {Waiting} or
-- {None, Levels}.
local AL = nil
function SERVER.autolevel()
    if AL and Osi.GetLevel(AL.U) <= AL.L and now() - AL.T < 10 then return {Waiting = true} end
    AL = nil
    local best, bl
    local levels = {}
    for _, r in ipairs(Osi.DB_Players:Get(nil) or {}) do
        local u = r[1]
        local l = Osi.GetLevel(u)
        local ok, al = pcall(function() return Ext.Entity.Get(u).AvailableLevel.Level end)
        levels[#levels + 1] = string.format("%s %d", nameOfChar(u), l)
        if ok and al and al > l and (not bl or l < bl) then best, bl = u, l end
    end
    table.sort(levels)
    if not best then return {None = true, Levels = table.concat(levels, ", ")} end
    local ok, e = pcall(Osi.RequestAutoLevel, best)
    assert(ok, "RequestAutoLevel: " .. tostring(e))
    AL = {U = best, L = bl, T = now()}
    return {Asked = string.format("%s from level %d", nameOfChar(best), bl)}
end
-- The whole party to BG3's AI (Osiris MakeNPC: still in the party, its turns played by BG3's AI as an NPC's) or back
-- (MakePlayer, the host first, then the others with the host as their player). Measured 2026-12-03: after MakeNPC BG3
-- played every turn of all four (spells, Action Surge, Sneak Attack) and ended the fight; MakePlayer gave the party back.
function SERVER.aiparty(c)
    local out = {}
    if c.Mode == "npc" then
        AIP = {Host = Osi.GetHostCharacter(), List = {}}
        assert(AIP.Host, "no host character to hand over")
        for _, r in ipairs(Osi.DB_Players:Get(nil) or {}) do AIP.List[#AIP.List + 1] = r[1] end
        for _, u in ipairs(AIP.List) do
            local ok, e = pcall(Osi.MakeNPC, u)
            assert(ok, "MakeNPC " .. nameOfChar(u) .. ": " .. tostring(e))
            out[#out + 1] = nameOfChar(u)
        end
        return "BG3's AI plays " .. table.concat(out, ", ")
    end
    assert(AIP, "no party was handed to BG3's AI")
    local list = {AIP.Host}
    for _, u in ipairs(AIP.List) do if uuid(u) ~= uuid(AIP.Host) then list[#list + 1] = u end end   -- the forms differ
    for _, u in ipairs(list) do
        local ok, e = pcall(Osi.MakePlayer, u, AIP.Host, 1)
        assert(ok, "MakePlayer " .. nameOfChar(u) .. ": " .. tostring(e))
        out[#out + 1] = nameOfChar(u)
    end
    AIP = nil
    return "the player has " .. table.concat(out, ", ") .. " again"
end
-- The party in a fight: each member's HP, whether BG3 has it in combat, and its turns since Mark.
function SERVER.partystate(c)
    local list = AIP and AIP.List or {}
    if #list == 0 then for _, r in ipairs(Osi.DB_Players:Get(nil) or {}) do list[#list + 1] = r[1] end end
    local inCombat, alive, rows = false, 0, {}
    for _, u in ipairs(list) do
        local turns = 0
        for i = (c.Mark or 0) + 1, #EV do
            if EV[i].Name == "TurnStarted" and EV[i].Who == uuid(u) then turns = turns + 1 end
        end
        local hp = Osi.GetHitpoints(u) or 0
        if hp > 0 then alive = alive + 1 end
        if Osi.IsInCombat(u) == 1 then inCombat = true end
        rows[#rows + 1] = string.format("%s %d/%d HP, %d turns", nameOfChar(u), hp, Osi.GetMaxHitpoints(u) or 0, turns)
    end
    local ended, died = false, 0
    for i = (c.Mark or 0) + 1, #EV do
        if EV[i].Name == "CombatEnded" then ended = true end
        if EV[i].Name == "Died" then died = died + 1 end
    end
    return {InCombat = inCombat, Alive = alive, Ended = ended, Died = died, Rows = table.concat(rows, "; "), Events = #EV}
end
function SERVER.combat()
    local hero = hostChar()
    return {InCombat = Osi.IsInCombat(hero) == 1}
end

function M.StartServer(runId)
    if not Harness.On then return end
    listen()
    local done, ticks = 0, 0
    local old = readJson("server-result.json")
    if old and math.type(old.Seq) == "integer" then done = old.Seq end
    Ext.Events.Tick:Subscribe(function()
        ticks = ticks + 1
        if TRAIL and now() - TRAIL.T0 < 3 then
            local x, y, z = Osi.GetPosition(TRAIL.Who or hostChar())
            if x then TRAIL.P[#TRAIL.P + 1] = {x, y, z} end
        end
        if ticks % 6 ~= 0 then return end
        local c = readJson("server-cmd.json")
        if not c or math.type(c.Seq) ~= "integer" or c.Seq <= done then return end
        done = c.Seq
        local fn = SERVER[c.Kind]
        local ok, v = pcall(function() return assert(fn, "unknown kind " .. tostring(c.Kind))(c) end)
        writeJson("server-result.json", {Seq = c.Seq, Kind = c.Kind, OK = ok, Value = ok and v or tostring(v)})
    end)
end

---------------------------------------------------------------------------------------------------- client half
local function camera()
    for _, e in ipairs(Ext.Entity.GetAllEntitiesWithComponent("GameCameraBehavior")) do
        local ok, c = pcall(function() return e.Camera end)
        if ok and c and c.Active == true and c.AcceptsInput == true then return e.GameCameraBehavior end
    end
end
local function camSnap()
    local b = camera()
    if not b then return nil end
    local d = b.Direction
    return {Distance = b.DistanceCurrent, Zoom = b.Zoom, Pitch = b.PitchDegrees, RotationY = b.RotationY,
        Yaw = math.deg(math.atan(d[1], d[3]))}
end

-- Message boxes: BG3's message box (Dialog_box: Osi.OpenMessageBox, the mod's popups among them) and MessageBox. A
-- box is answered by the action a player's Accept runs: the widget's DataContext.Actions entry whose label is one of
-- ACCEPT, through its own ActionCommand with its ActionCommandParameter (the button's binding; the button node's
-- CommandParameter reads nil, and its Command run without the parameter leaves the box open, measured 2026-12-03).
-- The widget is in the UI tree only while a box is open. A box with no such action fails the scene naming its
-- labels and text, so a new box is looked at and added here, never answered blind.
local BOX_WIDGETS = {Dialog_box = true, MessageBox = true}
local ACCEPT = {Accept = true, OK = true, Ok = true, Continue = true, Confirm = true, Yes = true, ["Start Game"] = true,
    ["Don't Reset"] = true}
local function boxes(log)
    local opened = {}
    local function walk(node, depth)
        if not node or depth > 40 then return end
        local okn, name = pcall(function() return node.Name end)
        if node.Type == "ls.UIWidget" and okn and BOX_WIDGETS[name] then opened[#opened + 1] = {name, node}; return end
        for i = 1, math.min(node.VisualChildrenCount or 0, 256) do walk(node:VisualChild(i), depth + 1) end
    end
    walk(Ext.UI.GetRoot(), 0)
    local answered = 0
    for _, o in ipairs(opened) do
        local dc = o[2].DataContext
        local okT, text = pcall(function() return tostring(dc.UUIDProperty) end)
        local labels, done = {}, false
        local okA, acts = pcall(function() return dc.Actions end)
        for i = 1, 8 do
            if not okA or not acts then break end
            local ok, a = pcall(function() return acts[i] end)
            if not ok or a == nil then break end
            local label = Ext.Loca.GetTranslatedString(tostring(a.Name))
            labels[#labels + 1] = label
            if not done and ACCEPT[label] then
                local p = a.ActionCommandParameter
                assert(a.ActionCommand:CanExecute(p), "box " .. o[1] .. ": " .. label .. " cannot run")
                a.ActionCommand:Execute(p)
                log("box " .. o[1] .. " (" .. (okT and text or "?"):sub(1, 120) .. "): " .. label)
                done, answered = true, answered + 1
            end
        end
        if not done then
            error("a message box (" .. o[1] .. ": " .. (okT and text or "?"):sub(1, 120) .. ") with no known answer; its actions: "
                .. table.concat(labels, ", "))
        end
    end
    return answered
end

-- The chat helper's request file, as benilla's chat box writes it (patch 0053, tools/wowbg3-chatcmd.py).
local REQ, REP = "wow-bg3/link/chatcmd-request.txt", "wow-bg3/link/chatcmd-reply.txt"
local function chatSend(text)
    local lines, top = {}, 9000
    for l in (Ext.IO.LoadFile(REQ) or ""):gmatch("[^\n]+") do lines[#lines + 1] = l end
    if not lines[1] or not lines[1]:match("^WCC1") then lines = {"WCC1 0"} end
    for _, f in ipairs({REQ, REP}) do
        for l in (Ext.IO.LoadFile(f) or ""):gmatch("[^\n]+") do
            local n = tonumber(l:match("^(%d+)\t") or "")
            if n and n > top then top = n end
        end
    end
    local seq = top + 1
    assert(clockBase, "no Clock in request.json: the chat helper would drop the line as stale")
    lines[#lines + 1] = string.format("%d\t%d\t\t%s", seq, unixTime(), text)
    while #lines > 51 do table.remove(lines, 2) end
    Ext.IO.SaveFile(REQ, table.concat(lines, "\n") .. "\n")
    return seq
end
-- The reply to request seq: nil while it runs, else {done, error, lines}.
local function chatReply(seq)
    local out, err, done = {}, false, false
    for l in (Ext.IO.LoadFile(REP) or ""):gmatch("[^\n]+") do
        local n, kind, text = l:match("^(%d+)\t([%.%+!])\t?(.*)$")
        if tonumber(n) == seq then
            if kind == "." then done = true elseif kind == "!" then err = true; out[#out + 1] = text else out[#out + 1] = text end
        end
    end
    if not done then return nil end
    return {Error = err, Lines = out}
end

local function serverCall(ctx, body)
    if not ctx.server then
        local last = readJson("server-result.json")
        body.Seq = ((last and math.type(last.Seq) == "integer") and last.Seq or 0) + 1
        writeJson("server-cmd.json", body)
        ctx.server, ctx.t0 = body.Seq, now()
        return nil
    end
    local r = readJson("server-result.json")
    if not r or r.Seq ~= ctx.server then
        assert(now() - ctx.t0 < 30, "the server half did not answer " .. tostring(body.Kind) .. " in 30 s")
        return nil
    end
    ctx.server = nil
    assert(r.OK, tostring(body.Kind) .. ": " .. tostring(r.Value))
    return r.Value
end

local FOLLOWERS = {follower1 = "Shadowheart", follower2 = "Astarion", follower3 = "Laezel"}
local CURSOR = {["ground-ahead"] = {760, 330}, far = {150, 100}}   -- at 1280x720, scaled to the window

-- One scene's steps as a list of {name, fn}; fn(ctx) returns true when done, false to be called again next tick,
-- or raises. ctx: the scene, the status record, log().
local function steps(scene)
    local setup = scene.setup or {}
    local list = {}
    local function add(name, fn) list[#list + 1] = {name, fn} end
    local function chat(text, allow)
        local seq
        add("chat " .. text, function(ctx)
            if not seq then seq = chatSend(text); ctx.t0 = now(); return false end
            local r = chatReply(seq)
            if not r then
                assert(now() - ctx.t0 < 240, "no answer to /wowbg3 " .. text .. " in 240 s")
                return false
            end
            local said = table.concat(r.Lines, " | ")
            ctx.log("/wowbg3 " .. text .. ": " .. said)
            if r.Error and not (allow and said:find(allow, 1, true)) then error("/wowbg3 " .. text .. " refused: " .. said) end
            return true
        end)
    end
    local function wait(s, why)
        add("wait " .. s .. " s" .. (why and (" (" .. why .. ")") or ""), function(ctx)
            ctx.t0 = ctx.t0 or now()
            if now() - ctx.t0 < s then return false end
            ctx.t0 = nil
            return true
        end)
    end
    add("boxes", function(ctx) boxes(ctx.log); return true end)
    chat("faction " .. (setup.faction or "own"))
    local party = setup.party or {"hero"}
    local want = {}
    for _, f in ipairs(party) do want[f] = true end
    for f, name in pairs(FOLLOWERS) do
        if want[f] then chat("add " .. name, "already"); wait(9, "the follower arrives") end
    end
    if setup.wow_level then
        -- The WoW level (the mod's one level: its pool of level-ups, Progression.lua), then BG3 spends the pool on the
        -- party itself (RequestAutoLevel, BG3's default picks), the lowest member first, so the members stay level.
        chat("level " .. setup.wow_level)
        add("BG3 levels the party", function(ctx)
            ctx.t0 = ctx.t0 or now()
            assert(now() - ctx.t0 < 300, "the party's level-ups were not spent in 300 s")
            if ctx.ask and now() - ctx.ask < 0.5 then return false end
            local v = serverCall(ctx, {Kind = "autolevel"})
            if v == nil then return false end
            ctx.ask = now()
            if v.Asked then ctx.ups, ctx.none = (ctx.ups or 0) + 1, nil; return false end
            if not v.None then ctx.none = nil; return false end
            ctx.none = ctx.none or now()          -- none waiting for 3 s: the pool is spent (its offers come by tick)
            if now() - ctx.none < 3 then return false end
            ctx.log(string.format("BG3 levelled the party %d times: %s", ctx.ups or 0, v.Levels))
            return true
        end)
    end
    chat("tp " .. setup.place, nil)
    wait(14, "the place streams in")
    chat("time " .. (setup.time or "12:00"))
    wait(16, "the light settles")
    add("boxes", function(ctx) boxes(ctx.log); return true end)
    local cam = setup.camera or {}
    if cam.zoom and cam.zoom ~= "default" then
        -- BG3 clamps the zoom to its own near and far: the wheel run all the way, as the old driver's 9 notches did.
        local target = ({near = 0.0, far = 999.0})[cam.zoom]
        assert(target, "camera zoom " .. tostring(cam.zoom))
        local set = false
        add("zoom " .. cam.zoom, function(ctx)
            local b = assert(camera(), "no active game camera")
            if not set then b.Zoom, b.DistanceDestination, set = target, target, true; ctx.t0 = now(); return false end
            if now() - ctx.t0 < 0.5 then return false end
            b.Zoom = b.DistanceDestination     -- the wheel leaves Zoom where BG3 clamped it
            if now() - ctx.t0 < 2.0 then return false end
            ctx.status.Camera.AfterZoom = camSnap()
            return true
        end)
    end
    if (cam.yaw or 0) ~= 0 then
        local set = false
        add("turn " .. cam.yaw, function(ctx)
            local b = assert(camera(), "no active game camera")
            if not set then
                ctx.status.Camera.BeforeTurn = camSnap()
                b.RotationY, set = b.RotationY + cam.yaw, true
                ctx.t0 = now()
                return false
            end
            if now() - ctx.t0 < 2.5 then return false end
            ctx.status.Camera.AfterTurn = camSnap()
            return true
        end)
    end
    if cam.face_wow then
        -- Turn the camera to look at a WoW point (x, y). World mode puts WoW (x, y) at BG3 (0.9144 y, -0.9144 x)
        -- (link/world.json's Centre and origin; the yard is 0.9144 m). GameCameraBehavior.Direction points from the
        -- hero back to the camera, so the camera looks along -Direction, and RotationY turns it the same way as
        -- Direction's yaw (measured 2026-12-03: RotationY 45 looks along BG3 +z, +90 turns it 90 degrees).
        local set = false
        add("face WoW " .. cam.face_wow[1] .. " " .. cam.face_wow[2], function(ctx)
            local b = assert(camera(), "no active game camera")
            if not set then
                local hp
                for _, h in ipairs(Ext.Entity.GetAllEntitiesWithComponent("ClientControl")) do
                    local t = h.Transform.Transform.Translate; hp = {t[1], t[2], t[3]}; break
                end
                assert(hp, "no hero position (ClientControl)")
                local tx, tz = 0.9144 * cam.face_wow[2], -0.9144 * cam.face_wow[1]
                local want = math.deg(math.atan(tx - hp[1], tz - hp[3]))
                local d = b.Direction
                local look = math.deg(math.atan(-d[1], -d[3]))
                local delta = (want - look + 540) % 360 - 180
                ctx.status.Camera.BeforeFace = camSnap()
                b.RotationY, set = b.RotationY + delta, true
                ctx.log(string.format("face: the camera turned %.0f degrees to look at WoW %.1f %.1f (%.1f m away)",
                    delta, cam.face_wow[1], cam.face_wow[2], math.sqrt((tx - hp[1]) ^ 2 + (tz - hp[3]) ^ 2)))
                ctx.t0 = now()
                return false
            end
            if now() - ctx.t0 < 2.5 then return false end
            ctx.status.Camera.AfterFace = camSnap()
            return true
        end)
    end
    local hold = setup.hold or {}
    for _, k in ipairs(hold) do
        assert(k == "shift", "hold " .. tostring(k) .. ": no step")
        add("hold shift", function(ctx) Ext.Input.InjectKeyDown("LSHIFT"); ctx.status.Held = {"LSHIFT"}; return true end)
    end
    return list
end


-- The scene's action, at the driver's word (inside its recording); fn(ctx) as above.
local function actSteps(scene)
    local a = (scene.setup or {}).action or {kind = "none"}
    local list = {}
    local function add(name, fn) list[#list + 1] = {name, fn} end
    local k = a.kind or "none"
    if k == "none" or k == "after-move" then return list end
    -- BG3's CastedSpell for the hero's spell since the order (Mark), asked every 0.3 s; CastSpellFailed fails the scene.
    local function untilCasted(sp, limit)
        add("until BG3 cast " .. sp, function(ctx)
            ctx.c0 = ctx.c0 or now()
            if ctx.ask and now() - ctx.ask < 0.3 then return false end
            local v = serverCall(ctx, {Kind = "casted", Spell = sp, Mark = ctx.mark})
            if v == nil then return false end
            ctx.ask = now()
            if v.Done then
                ctx.log(string.format("BG3 cast %s (%.1f s after the order)", sp, now() - ctx.c0))
                ctx.c0, ctx.ask = nil, nil
                return true
            end
            assert(now() - ctx.c0 < limit, string.format("BG3 did not cast %s in %d s", sp, limit))
            return false
        end)
    end
    if k == "cast" or k == "cast-seq" or k == "water" then
        -- each spell after BG3 has cast the one before (a cast ordered while the hero still casts is dropped)
        for _, sp in ipairs(a.spells or {a.spell}) do
            add("cast " .. sp, function(ctx)
                local v = serverCall(ctx, {Kind = "cast", Spell = sp, DX = 4, DZ = 1})
                if v == nil then return false end
                ctx.log(v.Text)
                ctx.mark = v.Mark
                return true
            end)
            untilCasted(sp, 20)
        end
    elseif k == "fight" or k == "fight-full" or k == "fight-ai" or k == "fight-party" then
        -- The pull: Fire Bolt on the mob the scene names (a.target), as a player opens a fight, until BG3's combat
        -- begins. A Fire Bolt that misses lands no strike in WoW and pulls nothing; the player then casts again (up
        -- to a.tries, default 5). BG3's CastedSpell ends each cast; the combat must begin within PULL_S after it.
        local PULL_S, tries = 8, a.tries or 5
        add("pull " .. tostring(a.target or "the nearest mob"), function(ctx)
            ctx.f0 = ctx.f0 or now()
            if ctx.ask and now() - ctx.ask < 0.3 then return false end
            if not ctx.pull then
                local v = serverCall(ctx, {Kind = "fight", Target = a.target})
                if v == nil then return false end
                ctx.log(v.Text)
                ctx.fightMark = ctx.fightMark or v.Mark
                ctx.mark, ctx.tries, ctx.pull, ctx.c0, ctx.target = v.Mark, (ctx.tries or 0) + 1, "ordered", now(), v.Target
                return false
            end
            if ctx.pull == "ordered" then
                local v = serverCall(ctx, {Kind = "casted", Spell = "Projectile_FireBolt", Mark = ctx.mark, Soft = true})
                if v == nil then return false end
                ctx.ask = now()
                if v.Failed then
                    -- BG3 dropped the opening bolt on the way (a hostile mob coming at the hero during the walk-up begins
                    -- the fight itself): logged with the hero's state and BG3's events; then, as after a cast, the fight
                    -- or another bolt
                    ctx.log(string.format("BG3 refused Fire Bolt %d (%s)", ctx.tries, v.State))
                    ctx.pull, ctx.c0 = "cast", now()
                    return false
                end
                if not v.Done then
                    -- the hero walks into range first: 14-16 s from 63-67 m; a refusal comes as CastSpellFailed. Some
                    -- orders BG3 neither cast nor refused (no CastedSpell, no CastSpellFailed in 60 s, about every third
                    -- run): after 30 s the player orders again (a second click; the order's distance
                    -- in the log says whether the hero walked)
                    if now() - ctx.c0 < 30 then return false end
                    assert(ctx.tries < tries, string.format("BG3 did not cast Fire Bolt after %d orders, 30 s each", ctx.tries))
                    ctx.log(string.format("BG3 has not cast Fire Bolt 30 s after order %d; ordering again", ctx.tries))
                    ctx.pull = nil
                    return false
                end
                ctx.log(string.format("BG3 cast Projectile_FireBolt (%.1f s after the order)", now() - ctx.c0))
                ctx.pull, ctx.c0 = "cast", now()
                return false
            end
            if ctx.pull == "looking" then        -- what became of the bolt, before the next one or the failure
                local p = serverCall(ctx, {Kind = "pullstate", Target = ctx.target, Mark = ctx.mark})
                if p == nil then return false end
                ctx.pullText, ctx.pull, ctx.ask = p, "looked", now()
                return false
            end
            local v = serverCall(ctx, {Kind = "fightstate", Mark = ctx.fightMark})
            if v == nil then return false end
            ctx.ask = now()
            if v.InCombat then
                ctx.began, ctx.turns, ctx.ask = now(), 0, nil
                ctx.log(string.format("BG3's combat began %.1f s after the first order (Fire Bolt %d), %d stand-ins in it",
                    now() - ctx.f0, ctx.tries, v.Hostiles or 0))
                return true
            end
            if now() - ctx.c0 < PULL_S then return false end
            if ctx.pull == "cast" then ctx.pull = "looking"; return false end
            assert(ctx.tries < tries, string.format("BG3 began no combat after %d Fire Bolts on %s (%s)", ctx.tries,
                tostring(a.target), tostring(ctx.pullText)))
            ctx.log(string.format("no combat %d s after Fire Bolt %d (%s); casting again", PULL_S, ctx.tries, tostring(ctx.pullText)))
            ctx.pull = nil
            return false
        end)
        if k == "fight-ai" then
            -- The whole party to BG3's AI once BG3's combat began (MakeNPC), the fight played by BG3 alone on both sides
            -- to its end (BG3's CombatEnded, or no party member alive: a lost fight is a fight too), then the party back
            -- to the player (MakePlayer). a.limit_s (default 600) fails a fight that never ends.
            local limit = a.limit_s or 600
            add("BG3's AI plays the party", function(ctx)
                if not ctx.handed then
                    local v = serverCall(ctx, {Kind = "aiparty", Mode = "npc"})
                    if v == nil then return false end
                    ctx.log(v)
                    ctx.handed, ctx.aiMark, ctx.f1 = true, ctx.fightMark, now()
                    return false
                end
                assert(now() - ctx.f1 < limit, string.format("the fight did not end in %d s (%s)", limit, tostring(ctx.rows)))
                if ctx.ask and now() - ctx.ask < 1 then return false end
                local v = serverCall(ctx, {Kind = "partystate", Mark = ctx.aiMark})
                if v == nil then return false end
                ctx.ask, ctx.rows = now(), v.Rows
                if now() - (ctx.said or 0) > 30 then ctx.said = now(); ctx.log("the fight: " .. v.Rows) end
                if v.Ended or not v.InCombat or v.Alive == 0 then
                    ctx.log(string.format("the fight ended after %.0f s (%s, %d deaths): %s", now() - ctx.f1,
                        v.Alive == 0 and "no party member standing" or (v.Ended and "BG3 ended the combat" or "the party out of combat"),
                        v.Died, v.Rows))
                    return true
                end
                return false
            end)
            add("the party back to the player", function(ctx)
                local v = serverCall(ctx, {Kind = "aiparty", Mode = "player"})
                if v == nil then return false end
                ctx.log(v)
                return true
            end)
        end
        if k == "fight-full" or k == "fight-party" then
            -- fight-party: the same on every party member's turn (each member's own attack, SERVER.attack), no AI anywhere
            -- on the party's side: a player's party played by clicks. BG3's AI (MakeNPC) takes members off its player
            -- list, so the mod counts them out of the party and their WoW characters log out.
            local party = k == "fight-party"
            -- A whole fight: on each of the hero's turns Fire Bolt on the nearest stand-in in BG3's combat (BG3's UseSpell
            -- order) and, once BG3 has cast it, the HotBar view model's EndTurn (the End Turn button's command), until BG3
            -- ends the combat. a.limit_s (default 600) fails a fight that never ends.
            local limit = a.limit_s or 600
            -- the selected character's turn as the player sees it: the HotBar's IsCurrentTurn, or (fight-party) the End
            -- Turn button usable for the selected member. At a fight's start BG3 gave Astarion his turn (TurnStarted,
            -- End Turn usable) and IsCurrentTurn never came, so the turn waited out the fight's 600 s (Shadowheart's
            -- once waited 500 s the same way).
            local function myTurn(dc)
                if dc.CurrentPlayer.IsCurrentTurn == true then return true end
                if not party then return false end
                local ok, can = pcall(function()
                    return dc.CurrentPlayer.CanEndTurn == true and dc.CurrentPlayer.SelectedCharacter.PlayerCharacterProperties.CanEndTurn == true
                end)
                return ok and can
            end
            add("play the fight", function(ctx)
                assert(now() - ctx.f0 < limit, string.format("the fight did not end in %d s (%d hero turns)", limit, ctx.turns))
                if ctx.ask and now() - ctx.ask < 0.3 then return false end
                if ctx.turn == "ordered" then
                    local sp = ctx.spell or "Projectile_FireBolt"
                    local v = serverCall(ctx, {Kind = "casted", Spell = sp, Mark = ctx.mark, Soft = true, Who = ctx.who})
                    if v == nil then return false end
                    ctx.ask = now()
                    if v.Failed then        -- BG3 would not cast it (the player sees the spell refused): End Turn
                        ctx.log(string.format("turn %d: BG3 refused %s (%s); ending the turn", ctx.turns, sp, v.State))
                        ctx.refused = (ctx.refused or 0) + 1
                    elseif v.Done then
                        ctx.log(string.format("turn %d: BG3 cast %s (%s)", ctx.turns, sp, tostring(v.Trail)))
                    else
                        -- a melee attack walks first: up to a turn's movement
                        if now() - ctx.t1 < (party and 25 or 15) then return false end
                        ctx.log(string.format("turn %d: BG3 did not cast %s in %d s; ending the turn", ctx.turns, sp, party and 25 or 15))
                    end
                    ctx.turn = "end"
                    return false
                end
                if ctx.turn == "end" then
                    local AP = Ext.Require("ActionProbe.lua")
                    local dc = AP.FindUnique("HotBar", "HotBar").DataContext
                    if not myTurn(dc) then ctx.turn = "ended"; return false end
                    if dc.CurrentPlayer.CanEndTurn == true and dc.EndTurn:CanExecute(nil) then
                        dc.EndTurn:Execute(nil)
                        ctx.log(string.format("turn %d: End Turn", ctx.turns))
                        ctx.turn = "ended"
                    end
                    return false
                end
                if ctx.turn == "attack" then          -- one server call at a time: serverCall keeps one pending Seq
                    -- once BG3's HotBar says it is the hero's turn, what the player sees before clicking: ordered at
                    -- the hero's TurnStarted alone, BG3 refused the Fire Bolt (CastSpellFailed) that it cast later
                    -- in the same turn
                    if not ctx.r then
                        local AP = Ext.Require("ActionProbe.lua")
                        local dc = AP.FindUnique("HotBar", "HotBar").DataContext
                        if party then
                            -- the member whose turn it is, selected as a player does: its portrait's SelectCharacter
                            -- (BG3 selects it itself only sometimes: with party turns side by side it kept the last one)
                            ctx.ts = ctx.ts or now()
                            local okS, sel = pcall(function() return dc.CurrentPlayer.SelectedCharacter.EntityUUID end)
                            if not (okS and sel and uuid(sel) == uuid(ctx.who)) then
                                assert(now() - ctx.ts < 20, string.format("turn %d: %s could not be selected in 20 s (selected %s)",
                                    ctx.turns, tostring(ctx.whoName), tostring(sel)))
                                if not ctx.sel or now() - ctx.sel > 2 then
                                    local pp = AP.FindUnique("PlayerPortraits", "PlayerPortraits").DataContext
                                    local found
                                    for i = 1, 16 do
                                        local c = pp.CurrentPlayer.AssignedCharacters[i]
                                        if c == nil then break end
                                        if uuid(c.EntityUUID) == uuid(ctx.who) then found = c end
                                    end
                                    assert(found, tostring(ctx.whoName) .. " is not among the player's characters")
                                    if pp.SelectCharacter:CanExecute(found) then
                                        pp.SelectCharacter:Execute(found)
                                        ctx.log(string.format("turn %d: %s selected (its portrait)", ctx.turns, tostring(ctx.whoName)))
                                    end
                                    ctx.sel = now()
                                end
                                return false
                            end
                            ctx.ts, ctx.sel = nil, nil
                        end
                        if not myTurn(dc) then
                            if party then
                                -- selected, its TurnStarted newest, yet the HotBar says not its turn (Shadowheart's
                                -- turn once waited 500 s here): what BG3 shows, then the next member
                                ctx.tc = ctx.tc or now()
                                if now() - ctx.tc > 10 then
                                    local function g(f) local ok, x = pcall(f); return ok and tostring(x) or "?" end
                                    ctx.log(string.format("turn %d: %s selected, but BG3's HotBar has not said its turn for 10 s " ..
                                        "(can end %s, character can end %s); BG3's last events: %s; on to the next member",
                                        ctx.turns, tostring(ctx.whoName), g(function() return dc.CurrentPlayer.CanEndTurn end),
                                        g(function() return dc.CurrentPlayer.SelectedCharacter.PlayerCharacterProperties.CanEndTurn end),
                                        tostring(ctx.lastRecent)))
                                    ctx.played = ctx.played or {}
                                    ctx.played[uuid(ctx.who)] = ctx.whoStart
                                    ctx.turn, ctx.tc = nil, nil
                                end
                            end
                            return false
                        end
                        ctx.tc = nil
                    end
                    ctx.r = true
                    local r = serverCall(ctx, {Kind = "attack", Who = party and ctx.who or nil, Target = party and ctx.target or nil})
                    if r == nil then return false end
                    ctx.log(string.format("turn %d: %s", ctx.turns, r.Text))
                    ctx.mark, ctx.t1, ctx.turn, ctx.r, ctx.spell = r.Mark, now(), "ordered", nil, r.Spell
                    return false
                end
                local v = serverCall(ctx, {Kind = "fightstate", Mark = ctx.fightMark})
                if v == nil then return false end
                ctx.ask, ctx.lastRecent = now(), v.Recent
                if v.Ended or not v.InCombat then
                    ctx.log(string.format("the fight ended after %.0f s, %d %s turns (%d attacks refused by BG3), %d deaths%s",
                        now() - ctx.f0, ctx.turns, party and "party" or "hero", ctx.refused or 0, v.Died,
                        party and (": " .. tostring(v.Party)) or ""))
                    return true
                end
                if party then
                    if now() - (ctx.said or 0) > 30 then ctx.said = now(); ctx.log("the fight: " .. tostring(v.Party)) end
                    assert((v.PartyAlive or 1) > 0, string.format("no party member standing after %d turns; last: %s", ctx.turns, v.Recent))
                end
                -- the hero down and alone: the fight is lost (BG3 holds the fight with no living party member's turn)
                assert(party or (v.HeroHp or 1) > 0, string.format("the hero went down after %d turns (%d Fire Bolts refused by BG3); last: %s",
                    ctx.turns, ctx.refused or 0, v.Recent))
                if v.Events ~= ctx.lastEv then ctx.lastEv, ctx.quiet = v.Events, now()
                elseif now() - (ctx.quiet or now()) > 30 then   -- nothing from BG3 for 30 s: say where the fight is
                    local names = {}
                    for _, o in ipairs(v.Open or {}) do
                        names[#names + 1] = string.format("%s (start %s, played %s)", o.Name, tostring(o.Start), tostring((ctx.played or {})[uuid(o.Who)]))
                    end
                    ctx.log(string.format("no BG3 event for 30 s (hero's turn %s, step %s, in combat %s, target %s, open: %s; %s); last: %s",
                        tostring(v.HeroTurn), tostring(ctx.turn), tostring(v.InCombat), tostring(v.Target),
                        #names > 0 and table.concat(names, ", ") or "none", v.State, v.Recent))
                    ctx.quiet = now()
                end
                if ctx.turn == "ended" then              -- until BG3's TurnEnded for the hero (the member)
                    if party then
                        ctx.played = ctx.played or {}
                        ctx.played[uuid(ctx.who)] = ctx.whoStart    -- its part of the shared turn is played
                        ctx.turn = nil
                    elseif not v.HeroTurn then ctx.turn = nil end
                    return false
                end
                local nextUp = nil
                for _, o in ipairs(party and v.Open or {}) do
                    if (ctx.played or {})[uuid(o.Who)] ~= o.Start then nextUp = o; break end
                end
                if party and nextUp and (v.Target or ctx.target) then
                    ctx.turns, ctx.turn, ctx.who, ctx.whoName, ctx.whoStart = ctx.turns + 1, "attack", nextUp.Who, nextUp.Name, nextUp.Start
                elseif not party and v.HeroTurn and v.Target then
                    ctx.turns = ctx.turns + 1
                    ctx.turn = "attack"
                end
                return false
            end)
        end
    elseif k == "trade" then
        add("trade", function(ctx)
            local v = serverCall(ctx, {Kind = "trade"})
            if v == nil then return false end
            ctx.log(v)
            ctx.status.Undo = "escape"
            return true
        end)
    elseif k == "arm" then
        local AP = Ext.Require("ActionProbe.lua")
        add("arm " .. a.spell, function(ctx)
            local hb = AP.FindUnique("HotBar", "HotBar")
            local dc = hb.DataContext
            local pcp = dc.CurrentPlayer.SelectedCharacter.PlayerCharacterProperties
            local slot
            for _, bar in ipairs({"ClassHotBar", "CustomHotBar", "CommonHotBar"}) do
                local okL, list = pcall(function() return pcp[bar].SlotList end)
                for i = 1, 200 do
                    if not okL or not list then break end
                    local okS, s = pcall(function() return list[i] end)
                    if not okS or s == nil then break end
                    local okC, id = pcall(function() return s.Content and s.Content.PrototypeID end)
                    if okC and id == a.spell then slot = s; break end
                end
                if slot then break end
            end
            assert(slot, a.spell .. " is on none of the hero's hotbars")
            assert(slot.CanUse == true, a.spell .. ": its slot cannot be used now")
            assert(dc.UseSlotCommand:CanExecute(slot), a.spell .. ": UseSlotCommand cannot run")
            dc.UseSlotCommand:Execute(slot)
            local w, h = AP.ScreenSize(dc)
            local spot = assert(CURSOR[a.cursor or "ground-ahead"], "cursor " .. tostring(a.cursor))
            local x, y = math.floor(spot[1] * w / 1280 + 0.5), math.floor(spot[2] * h / 720 + 0.5)
            ctx.arm = {x, y}
            Ext._Internal.InjectMouse(0, 0, false, x + 10, y + 10)
            ctx.log(string.format("armed %s, pointer to %d,%d of %dx%d", a.spell, x, y, w, h))
            ctx.status.Undo = "rightclick"
            return true
        end)
        add("pointer", function(ctx)
            ctx.t0 = ctx.t0 or now()
            if now() - ctx.t0 < 0.3 then return false end
            Ext._Internal.InjectMouse(0, 0, false, ctx.arm[1], ctx.arm[2])
            ctx.t0 = nil
            return true
        end)
    else
        error("action " .. tostring(k) .. ": no step yet")
    end
    return list
end

function M.Start(runId)
    if not Harness.On then return end
    local ticks, ctx, plan, pos = 0, nil, nil, 1
    local function status() return readJson("status.json") or {} end
    local function save() writeJson("status.json", ctx.status) end
    local function fail(err)
        ctx.status.Phase, ctx.status.Error = "failed", tostring(err)
        if ctx.status.Held then pcall(Ext.Input.InjectKeyUp, "LSHIFT"); ctx.status.Held = nil end
        save()
        plan = nil
    end
    Ext.Events.Tick:Subscribe(function()
        ticks = ticks + 1
        if ticks % 3 ~= 0 then return end
        if Ext.Utils.GetGameState() ~= "Running" then return end
        local req = readJson("request.json")
        if not req or math.type(req.Seq) ~= "integer" then return end
        -- Anchored when this Lua state first sees the request (late by a load at most; the helper's staleness is minutes).
        if type(req.Clock) == "number" and clockSeq ~= req.Seq then clockBase, clockSeq = req.Clock - now(), req.Seq end
        local st = status()
        if req.Op == "boxes" then     -- the driver's start: open boxes answered, nothing else
            if st.Seq == req.Seq then return end
            ctx, plan = {status = {Seq = req.Seq, Op = "boxes", Phase = "done", Log = {}}}, nil
            local ok, err = pcall(boxes, function(s) ctx.status.Log[#ctx.status.Log + 1] = s end)
            if not ok then ctx.status.Phase, ctx.status.Error = "failed", tostring(err) end
            save()
            ctx = nil
            return
        end
        if st.Seq ~= req.Seq then
            -- A new scene: quickload the run's base save first (unless the scene says reset false), then set it up.
            ctx = {status = {Seq = req.Seq, Scene = req.Scene and req.Scene.name, Phase = "loading", Log = {}, Camera = {},
                Started = now()}}
            ctx.log = function(s) ctx.status.Log[#ctx.status.Log + 1] = string.format("%.1f %s", now(), s); save() end
            if req.Reset == false then
                ctx.status.Phase = "setup"
                save()
            else
                ctx.status.LoadFrom = STATE
                save()
                Ext.Input.InjectKeyPress("F8")      -- BG3's quickload; the next Lua state carries on below
                ctx.log("quickload (F8)")
            end
            plan, pos = nil, 1
            return
        end
        if not ctx then   -- a fresh Lua state (after the quickload): carry on from status.json
            ctx = {status = st}
            ctx.log = function(s) ctx.status.Log[#ctx.status.Log + 1] = string.format("%.1f %s", now(), s); save() end
            ctx.status.Camera = ctx.status.Camera or {}
        end
        local phase = ctx.status.Phase
        if phase == "loading" then
            -- The Lua state that sent F8 waits for its end; the load's own state goes on once world mode is up
            -- again in it. The RunId is the BG3 process's, the same after a load, so neither it nor the file's
            -- Active tells the states apart: WorldMode.lua's status is taken as this state's once its Tick has
            -- moved since this state first read it (only the live state writes it).
            if ctx.status.LoadFrom == STATE then return end
            local ws = Ext.Json.Parse(Ext.IO.LoadFile("wow-bg3/world-status.json") or "{}")
            if ctx.ws0 == nil then ctx.ws0 = ws.Tick or -1; return end
            if ws.Active ~= true or ws.Tick == ctx.ws0 then return end
            ctx.loaded = ctx.loaded or now()
            if now() - ctx.loaded < 8 then return end
            ctx.log("loaded; world mode up")
            ctx.status.Phase = "setup"
            save()
            return
        end
        if phase == "setup" or phase == "acting" then
            if not plan then
                local ok, p = pcall(phase == "setup" and steps or actSteps, req.Scene)
                if not ok then return fail(p) end
                plan, pos = p, 1
                ctx.status.Camera.Start = ctx.status.Camera.Start or camSnap()
            end
            local step = plan[pos]
            if not step then
                plan = nil
                if phase == "setup" then
                    ctx.status.Phase = "settle"; ctx.status.Camera.Settled = camSnap()
                else
                    ctx.status.Phase = "acted"; ctx.status.ActedAt = now()
                end
                ctx.log(ctx.status.Phase)
                return
            end
            if ctx.stepName ~= step[1] then ctx.stepName = step[1]; ctx.status.Step = step[1]; save() end
            local ok, done = pcall(step[2], ctx)
            if not ok then return fail(step[1] .. ": " .. tostring(done)) end
            if done then pos = pos + 1 end
            return
        end
        local go = readJson("go.json")
        if not go or go.Seq ~= req.Seq then return end
        if phase == "settle" and go.Step == "act" then
            ctx.status.Phase, ctx.status.ActAsked = "acting", now()
            save()
        elseif phase == "acted" and go.Step == "undo" then
            if ctx.status.Held then Ext.Input.InjectKeyUp("LSHIFT"); ctx.status.Held = nil end
            if ctx.status.Undo == "escape" then Ext.Input.InjectKeyPress("ESCAPE") end
            if ctx.status.Undo == "rightclick" and ctx.arm then
                local x, y = ctx.arm[1], ctx.arm[2]
                Ext._Internal.InjectMouse(1, 3, true, x, y)
                Ext._Internal.InjectMouse(1, 3, false, x, y)
            end
            ctx.status.Phase, ctx.status.Camera.End = "done", camSnap()
            ctx.log("done")
        end
    end)
end

return M
