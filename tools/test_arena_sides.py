#!/usr/bin/env python3
"""test_arena_sides.py: Arena.lua's server and client over one data/io folder, without a game.

Two Arena.lua instances (needs the `lupa` module) share a fake io folder and a fake wowbg3 plugin that reads
the files plugins/wowbg3_plugin.cpp names. Covers:
- Pool: both sides take the same command in the same tick. With one shared pool-layers.txt a side's plugin
  could read it while the other side's SaveFile had just emptied it ("pool-layers.txt lists no layers").
  The fake plugin emulates that window: while a side's plugin reads, every file the other side writes is
  being rewritten (empty). Each side must read only what it wrote.
- Camera: a Follow whose plugin call fails after the camera hook went in must leave a camera state with its
  time limit; without one the tick's time-limit check threw "attempt to compare nil with number" every tick
  and no later command was read.
Also compiles Arena.lua."""
import json
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LUA_DIR = ROOT / 'mod/ScriptExtender/Lua'
PLUGIN = ROOT / 'plugins/wowbg3_plugin.cpp'
try:
    from lupa.lua54 import LuaRuntime
except ImportError:
    try:
        from lupa import LuaRuntime
    except ImportError:
        LuaRuntime = None

RUN = 'run-1'
OP = {'CamInstall': 7, 'Basis': 14, 'Pool': 23}


def plugin_layer_files():
    """{side: file} the plugin's Pool reads its layers from, as the C++ source names them."""
    src = PLUGIN.read_text()
    block = src[src.index('case kPool: {'):]
    block = block[:block.index('pool_init(')]
    m = re.search(r'client \? "(pool-layers[^"]*)" : "(pool-layers[^"]*)"', block)
    if m:
        return {'client': m.group(1), 'server': m.group(2)}
    m = re.search(r'read_file\("(pool-layers[^"]*)"', block)
    assert m, 'the plugin Pool reads no pool-layers file'
    return {'client': m.group(1), 'server': m.group(1)}


STUBS = r'''
local side, py = ...
local subs = {}
local modules = {}
Ext = {
    IsClient = function() return side == "client" end,
    IO = {
        SaveFile = function(path, text) return py.save(side, path, text) end,
        LoadFile = function(path) return py.load(path) end,
    },
    Json = {Parse = function(s) return py.parse(s) end, Stringify = function(v) return py.stringify(v) end},
    Log = {Print = function(s) py.log(side, s) end},
    Utils = {MonotonicTime = function() return py.clock() end, GetGameState = function() return "Running" end},
    Events = {Tick = {Subscribe = function(_, fn) subs[#subs + 1] = fn end}},
    _Internal = {},
}
local host = {Transform = {Transform = {Translate = {0, 0, 0}}}}
modules["Hero.lua"] = {REGION = "TEST", Entity = function() return host end, Uuid = function() return "hero" end}
modules["Session.lua"] = {Live = function() return true end, Held = function() return false end}
Ext.Require = function(name)
    if modules[name] == nil then
        modules[name] = assert(load(py.source(name), name))()
    end
    return modules[name]
end
local N = Ext.Require("WowNative.lua")
N.Call = function(op, a1, a2, a3, b1, b2, b3)
    local r = py.plugin(side, op, a1 or 0, a2 or 0, a3 or 0, b1 or 0, b2 or 0, b3 or 0)
    return {Err = r.Err, R = {r.R1, r.R2, r.R3, r.R4}, F = {r.F1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        Why = r.Why}
end
local M = Ext.Require("Arena.lua")
M.ControllerAddress = function() return 0x10000 end
M.Start("''' + RUN + r'''")
return function() for _, fn in ipairs(subs) do fn() end end
'''


@unittest.skipIf(LuaRuntime is None, 'needs the lupa module (pip install lupa)')
class ArenaSides(unittest.TestCase):
    def setUp(self):
        self.io = {}           # data/io/<name> -> text
        self.written = {'server': set(), 'client': set()}  # the files each side's SaveFile writes
        self.logs = []
        self.ms = 1000.0
        self.layer_files = plugin_layer_files()
        self.reading_side = None
        self.sides = {s: self.make(s) for s in ('server', 'client')}

    # The fake game.
    def make(self, side):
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
            return v

        def save(s, path, text):
            assert path.startswith('wow-bg3/'), path
            name = path[len('wow-bg3/'):]
            test.io[name] = text
            test.written[s].add(name)
            return True

        def load(path):
            return test.io.get(path[len('wow-bg3/'):]) if path.startswith('wow-bg3/') else None

        def plugin(s, op, a1, a2, a3, b1, b2, b3):
            def out(err=0, why=None, r=(0, 0, 0, 0), f1=0.0):
                return lua.table_from({'Err': err, 'Why': why, 'R1': r[0], 'R2': r[1], 'R3': r[2], 'R4': r[3],
                                       'F1': f1})
            if op == OP['Pool']:
                if b1 == 1:
                    # The other side takes the same Pool in this tick on its own thread: a file it writes too
                    # can be mid-rewrite (emptied first, its text back once that write ends) while this side's
                    # plugin reads it.
                    other = 'client' if s == 'server' else 'server'
                    name = test.layer_files[s]
                    text = '' if name in test.written[other] else test.io.get(name)
                    if text is None:
                        return out(17, 'no ' + name)
                    if not text.split():
                        return out(17, name + ' lists no layers')
                return out(0, r=(6, 0, 0, 0))
            if op == OP['CamInstall']:
                return out(0, f1=60.0)
            if op == OP['Basis']:
                return out(9, 'no basis on this build')
            return out(0)

        def source(name):
            return (LUA_DIR / name).read_text()

        def clock():
            return test.ms

        py = lua.table_from({
            'save': save, 'load': load, 'plugin': plugin, 'source': source, 'clock': clock,
            'parse': lambda s: to_lua(json.loads(s)),
            'stringify': lambda v: json.dumps(to_py(v)),
            'log': lambda s, line: test.logs.append((s, line)),
        })
        return lua.execute(STUBS, side, py)

    def command(self, seq, **c):
        c.update(RunId=RUN, Sequence=seq)
        self.io['arena-command.json'] = json.dumps(c)

    def tick(self, order=('client', 'server')):
        self.ms += 16.0
        for s in order:
            self.sides[s]()

    def result(self, side):
        return json.loads(self.io['arena-%s-result.json' % side])

    # The tests.
    def test_pool_layers_each_side_reads_its_own(self):
        layers = [-15.262, -40.5, -66.0]
        for order in (('client', 'server'), ('server', 'client')):
            with self.subTest(order=order):
                self.setUp()
                self.command(1, Action='Pool', Layer=-15.262, Layers=layers, Count=6)
                self.tick(order)
                for s in ('server', 'client'):
                    r = self.result(s)
                    self.assertTrue(r['OK'], '%s: %s' % (s, r['Value']))
                    text = self.io[self.layer_files[s]]
                    self.assertEqual([float(x) for x in text.split()], layers)

    def test_no_file_both_sides_write_is_read_by_a_plugin(self):
        names = set(self.layer_files.values())
        self.assertEqual(len(names), 2, 'one pool-layers file for both sides: %s' % names)

    def test_failed_follow_leaves_a_camera_with_a_time_limit(self):
        self.command(1, Action='Follow', Wow=[1, 2, 3], Bg3=[0, 0, 0], Seconds=30)
        self.tick()
        r = self.result('client')
        self.assertFalse(r['OK'])
        self.assertIn('no basis', r['Value'])
        # Later ticks: no error, and the next command is still read.
        for _ in range(3):
            self.tick()
        self.command(2, Action='CameraStats')
        self.tick()
        r = self.result('client')
        self.assertTrue(r['OK'], r['Value'])
        self.assertIsInstance(r['Value']['Camera']['Until'], float)
        self.assertEqual(r['Value']['Camera']['Until'], r['Value']['Camera']['At'] + 30)

    def test_the_camera_time_limit_restores_it(self):
        self.command(1, Action='Follow', Wow=[1, 2, 3], Bg3=[0, 0, 0], Seconds=1)
        self.tick()
        self.ms += 2000.0
        self.tick()
        self.assertTrue(any('camera off' in line and 'time limit' in line for _, line in self.logs), self.logs)

    def test_arena_compiles(self):
        lua = LuaRuntime(unpack_returned_tuples=True)
        ok, err = lua.execute('local f, e = load(...); return f ~= nil, tostring(e)', (LUA_DIR / 'Arena.lua').read_text())
        self.assertTrue(ok, err)


if __name__ == '__main__':
    unittest.main()
