-- Results: waiting for the answers to a command file (arena-command.json, stand-in-command.json), for WorldMode.lua
-- and LinkLive.lua.
--
-- The wait is wall time, never the caller's ticks. Each side answers on its own tick: the client's ticks say nothing
-- about when the server's next one comes. The wait used to be 300 ticks of the caller, which was 2 s under BG3's
-- loading screen (the client renders it at the display's rate) and 10 s on a loaded machine. Meanwhile the server's
-- tick stopped for 6.0 s (Inventory.lua) after 2.1 s (Mirrors.lua) on a new game's first seconds (Mac, 0.2.0.4).
-- World mode's Start then failed "Limits: no result" and BG3 was let in without WoW's world. In 0.1.3013.59 the
-- server ran no tick for 8 to 13 s after a move's teleport (Arena.lua).
--
-- An answer that comes late is logged, with whose and how late, so a stalled side shows in the log instead of only
-- in a wait. An answer that never comes fails after WAIT_MS, naming the sides that did not answer and the last
-- answer each one wrote.
local M = {}

M.WAIT_MS = 30000 -- a side that has not answered in this long is not answering (longest stall seen: 13 s)
M.LATE_MS = 2000  -- an answer later than this is logged

local function nowMs()
    local ok, ms = pcall(Ext.Utils.MonotonicTime)
    return ok and type(ms) == "number" and ms or os.clock() * 1000.0
end
M.NowMs = nowMs

-- "arena-server-result.json" -> "the server's"; a name without a side keeps the file's name.
local function whose(name)
    local side = name:match("%-(%a+)%-result%.json$")
    return side and ("the " .. side .. "'s") or name
end

-- Waits until every file in `results` holds this command's answer (RunId, Sequence), yielding the calling coroutine
-- once per tick. readJson(name) reads a file of wow-bg3/; ticks() is the caller's tick count, only for the log.
-- Returns the answers by file name; raises "<Action>: no result: ..." when one has not come in WAIT_MS.
function M.Wait(readJson, runId, seq, action, results, ticks)
    local t0, k0 = nowMs(), ticks()
    local got, after = {}, {}
    while true do
        local all = true
        for _, name in ipairs(results) do
            if not got[name] then
                local r = readJson(name)
                if type(r) == "table" and r.RunId == runId and r.Sequence == seq then
                    got[name], after[name] = r, nowMs() - t0
                else
                    all = false
                end
            end
        end
        local waited = nowMs() - t0
        if all or waited > M.WAIT_MS then
            local parts, late = {}, false
            for _, name in ipairs(results) do
                if got[name] then
                    parts[#parts + 1] = string.format("%s after %.2f s", whose(name), after[name] / 1000.0)
                    late = late or after[name] > M.LATE_MS
                else
                    local r = readJson(name)
                    local last = type(r) == "table" and r.RunId == runId and math.type(r.Sequence) == "integer"
                        and ("its last answer is #" .. r.Sequence) or "no answer of this run in its file"
                    parts[#parts + 1] = string.format("%s never came (%s)", whose(name), last)
                end
            end
            local said = string.format("%s #%d: %s; %.1f s and %d ticks of this side waited", action, seq,
                table.concat(parts, ", "), waited / 1000.0, ticks() - k0)
            if not all then error(action .. ": no result: " .. said, 0) end
            if late then Ext.Log.Print("WOW-BG3 results: late answer, " .. said) end
            return got
        end
        coroutine.yield()
    end
end

return M
