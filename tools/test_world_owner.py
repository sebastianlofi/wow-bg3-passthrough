#!/usr/bin/env python3
"""test_world_owner.py: world mode's session belongs to the bridge that started it, without a game.

A world bridge ended by force (its coordinator killed) sends no Stop. Its session stayed in BG3 with the pool placed,
and the next bridge's Start failed "the pool is in use (restore it first)", so world mode never came back in that
BG3 session.
- WorldMode.lua (needs the `lupa` module): a Start while a session runs is refused, names that session's bridge
  (world-status.json Owner) and leaves it alone; Stop then Start works. The old code replaced the running session.
- world_bridge.py: before its Start a bridge stops a session whose bridge is gone (the Stop that bridge never sent),
  never one whose bridge still runs, and never its own.
"""
import json
import os
import sys
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import world_bridge as B  # noqa: E402
import test_world_move as TWM  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LUA_DIR = ROOT / 'mod/ScriptExtender/Lua'
try:
    from lupa.lua54 import LuaRuntime
except ImportError:
    try:
        from lupa import LuaRuntime
    except ImportError:
        LuaRuntime = None

RUN = 'run-1'
GONE = '999999 gone'  # no process 999999 with that start time

STUBS = r'''
local py = ...
local subs = {}
local function loose(t)
    return setmetatable(t or {}, {__index = function() return function() return nil end end})
end
Ext = {
    IsClient = function() return true end,
    IO = {SaveFile = function(path, text) return py.save(path, text) end, LoadFile = function(path) return py.load(path) end},
    Json = {Parse = function(s) return py.parse(s) end, Stringify = function(v) return py.stringify(v) end},
    Log = {Print = function(s) py.log(s) end},
    Utils = {MonotonicTime = function() return 0 end, GetGameState = function() return "Running" end},
    Events = setmetatable({}, {__index = function(t, k)
        local e = {Subscribe = function(_, fn) if k == "Tick" then subs[#subs + 1] = fn end end}
        rawset(t, k, e)
        return e
    end}),
    UI = {GetRoot = function() return nil end},
    _Internal = {},
}
local modules = {
    ["Harness.lua"] = {On = false},
    ["ActionProbe.lua"] = loose({HostPosition = function() return py.spot() end}),
    ["TavPlan.lua"] = loose({Every = 10, LastMs = 0, Plans = 0}),
    ["Session.lua"] = {Live = function() return true end, Held = function() return false end},
    ["Hero.lua"] = loose({OWN = false, REGION = "TEST", Assert = function() return "hero" end, Uuid = function() return "hero" end}),
    ["Camp.lua"] = loose({On = function() return false end, JUMP = 100, PENDING = 60}),
    ["MusicRule.lua"] = loose({}),
    ["Arena.lua"] = {ClientOnly = {Lead = true, PickRegionOff = true}},
    ["WorldFlag.lua"] = {On = function() return true end},
    ["LuaProf.lua"] = {Section = function(_, fn, ...) return pcall(fn, ...) end},
    ["DockGuide.lua"] = loose({}),
}
modules["Results.lua"] = assert(load(py.source("Results.lua"), "Results.lua"))()
Ext.Require = function(name) return assert(modules[name], "no stub for " .. name) end
local M = assert(load(py.source("WorldMode.lua"), "WorldMode.lua"))()
M.Start("''' + RUN + r'''")
return function() for _, fn in ipairs(subs) do fn() end end
'''


@unittest.skipIf(LuaRuntime is None, 'needs the lupa module (pip install lupa)')
class WorldModeOwner(unittest.TestCase):
    """WorldMode.lua with a fake game that answers every arena, stand-in and party command at once."""

    def setUp(self):
        pool = json.dumps([{'Id': i} for i in range(1, 9)])
        self.io = {'native-server-pool.json': pool, 'native-client-pool.json': pool}
        self.sent = []   # (command file, Action), in order
        self.logs = []
        self.seq = 0
        lua = LuaRuntime(unpack_returned_tuples=True)
        test = self

        def to_lua(v):
            if isinstance(v, dict):
                return lua.table_from({k: to_lua(x) for k, x in v.items()})
            if isinstance(v, list):
                return lua.table_from([to_lua(x) for x in v])
            return v

        def to_py(v, depth=0):
            if depth > 20:
                return '<deep>'
            if hasattr(v, 'items'):
                d = dict(v.items())
                if d and all(isinstance(k, int) for k in d) and sorted(d) == list(range(1, len(d) + 1)):
                    return [to_py(d[i], depth + 1) for i in range(1, len(d) + 1)]
                return {str(k): to_py(x, depth + 1) for k, x in d.items()}
            return v if isinstance(v, (str, int, float, bool, type(None))) else str(v)

        def answer(stem, c):
            action = c['Action']
            value = {'Left': 0} if action == 'Clear' else {'Span': 1024} if action == 'Limits' else {}
            body = lambda: json.dumps({'RunId': c['RunId'], 'Sequence': c['Sequence'], 'OK': True, 'Value': value})  # noqa: E731
            if stem == 'arena-command':
                test.io['arena-client-result.json'] = body()
                test.io['arena-server-result.json'] = body()
            else:
                test.io[stem.replace('command', 'result') + '.json'] = body()

        def save(path, text):
            name = path[len('wow-bg3/'):]
            test.io[name] = text
            if name in ('arena-command.json', 'stand-in-command.json', 'party-command.json'):
                c = json.loads(text)
                test.sent.append((name[:-len('.json')], c['Action']))
                answer(name[:-len('.json')], c)
            return True

        py = lua.table_from({
            'save': save,
            'load': lambda path: test.io.get(path[len('wow-bg3/'):]),
            'parse': lambda s: to_lua(json.loads(s)),
            'stringify': lambda v: json.dumps(to_py(v)),
            'log': lambda line: test.logs.append(line),
            'source': lambda name: (LUA_DIR / name).read_text(),
            'spot': lambda: lua.table(10.0, 0.0, 20.0),
        })
        self.tick = lua.execute(STUBS, py)

    def world(self, action, **c):
        self.seq += 1
        c.update(RunId=RUN, Sequence=self.seq, Action=action)
        self.io['world-command.json'] = json.dumps(c)
        for _ in range(400):
            self.tick()
            s = json.loads(self.io.get('world-status.json') or '{}')
            if s.get('Seq') == self.seq:
                return s
        self.fail('%s: no answer in 400 ticks; log: %s' % (action, self.logs[-5:]))

    def start(self, bridge):
        return self.world('Start', Centre=[10.0, 0.0, 20.0], WowOrigin=[1.0, 2.0, 3.0], Spot=[10.0, 0.0, 20.0],
                          Cells=[[0, 0.0, 0.0, 0.0, 0]], PoolSize=6, Layer=-15.262, Layers=[-15.262], Bridge=bridge)

    def test_a_start_while_a_session_runs_is_refused_and_leaves_it(self):
        s = self.start('111 a')
        self.assertTrue(s['OK'], s.get('Error'))
        self.assertEqual((s['Active'], s.get('Owner')), (True, '111 a'))
        before = list(self.sent)
        s = self.start('222 b')
        self.assertFalse(s['OK'])
        self.assertIn('111 a', s['Error'])
        self.assertEqual(self.sent, before, 'the refused Start sent commands of its own')
        self.assertEqual((s['Active'], s.get('Owner')), (True, '111 a'))
        # The Stop the first bridge never sent puts the pool back; then the second bridge's Start takes it.
        s = self.world('Stop')
        self.assertTrue(s['OK'], s.get('Error'))
        self.assertIn(('arena-command', 'Restore'), self.sent[len(before):])
        self.assertFalse(s['Active'])
        s = self.start('222 b')
        self.assertTrue(s['OK'], s.get('Error'))
        self.assertEqual(s.get('Owner'), '222 b')

    def test_worldmode_compiles(self):
        lua = LuaRuntime(unpack_returned_tuples=True)
        ok, err = lua.execute('local f, e = load(...); return f ~= nil, tostring(e)',
                              (LUA_DIR / 'WorldMode.lua').read_text())
        self.assertTrue(ok, err)


class BridgeTakesOver(TWM.Base):
    """world_bridge.py World.start with the mod faked (test_world_move.Fake): what it sends before its Start."""

    def status(self, active, owner=None, run='r1'):
        s = {'RunId': run, 'Active': active, 'Seq': 0}
        if owner is not None:
            s['Owner'] = owner
        (self.tmp / 'world-status.json').write_text(json.dumps(s))

    def start(self):
        self.camera(0.0, 0.0)
        self.w.start(at=(0.0, 0.0, 100.0))
        return [a for a, _ in self.w.sent]

    def test_the_bridge_names_itself_in_its_start(self):
        self.assertEqual(self.start(), ['Start'])
        self.assertEqual(self.w.sent[0][1]['Bridge'], B.bridge_id())
        self.assertTrue(B.owner_alive(B.bridge_id()))

    def test_a_session_left_by_a_bridge_that_is_gone_is_stopped_first(self):
        self.status(True, GONE)
        self.assertFalse(B.owner_alive(GONE))
        self.assertEqual(self.start(), ['Stop', 'Start'])

    def test_a_session_without_an_owner_is_stopped_first(self):
        self.status(True)
        self.assertEqual(self.start(), ['Stop', 'Start'])

    def test_a_session_whose_bridge_still_runs_is_never_touched(self):
        other = B.bridge_id(os.getppid())
        self.assertTrue(B.owner_alive(other))
        self.status(True, other)
        with self.assertRaisesRegex(AssertionError, 'still runs'):
            self.start()
        self.assertEqual(self.w.sent, [])

    def test_no_session_or_another_runs_or_its_own_is_left_alone(self):
        for status in ((False, GONE, 'r1'), (True, GONE, 'r0'), (True, B.bridge_id(), 'r1')):
            with self.subTest(status=status):
                self.w.sent = []
                self.status(*status)
                self.assertEqual(self.start(), ['Start'])

    def test_a_start_refused_for_a_session_still_starting_stops_it_then_starts(self):
        # The status read before the Start said nothing ran (the gone bridge's Start was still running); the mod
        # refuses this Start and its status now names that session's bridge.
        first = self.w.command

        def command(action, **fields):
            if action == 'Start' and not any(a == 'Start' for a, _ in self.w.sent):
                self.status(True, GONE)
                self.w.answers.insert(0, (False, 'world mode is running for bridge %s: Stop it first' % GONE))
            return first(action, **fields)
        self.w.command = command
        self.assertEqual(self.start(), ['Start', 'Stop', 'Start'])


if __name__ == '__main__':
    unittest.main()
