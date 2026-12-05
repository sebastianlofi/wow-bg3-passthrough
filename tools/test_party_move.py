#!/usr/bin/env python3
"""Party.lua's Move in a BG3 fight: the fight ends for those it takes, as a flee does, then they move (the
maintainer's choice: travel always works). And fleeing itself, which is BG3's own and goes through none of this. The
real Lua text under a fake Osiris (lupa).

Mac 0.2.0.4 bench, what this replaced: a `tp` 1.2 s after a fight with a guard began passed the callers' guard
(tav.bin's flag 1, the client's view of the fight, read from a file); Move told BG3's teleport to stay in combat,
the hero was moved inside the fight and downed 2 s later, and the game was over."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import lupa
except ImportError:
    lupa = None

LUA = Path(__file__).resolve().parents[1] / 'mod/ScriptExtender/Lua'


def section(text, start, end):
    return text[text.index(start):text.index(end)]


@unittest.skipIf(lupa is None, 'needs the lupa module')
class PartyMove(unittest.TestCase):
    def setUp(self):
        self.L = L = lupa.LuaRuntime(unpack_returned_tuples=True)
        L.execute(r"""
          fighting, did, said, tick, leaves = {}, {}, {}, 0, true
          Osi = {IsInCombat = function(u) return fighting[u] and 1 or 0 end,
                 GetHostCharacter = function() return "S_Player_hero" end,
                 IsOnStage = function() return 1 end, InSamePartyGroup = function(u) return u ~= "astarion" and 1 or 0 end,
                 LeaveCombat = function(u) did[#did + 1] = "leave " .. u; if leaves then fighting[u] = nil end end,
                 TeleportToPosition = function(u, x, y, z, ev, linked, followers, summons, leave, snap)
                     did[#did + 1] = string.format("teleport %s leave=%d%s", u, leave, fighting[u] and " IN A FIGHT" or "") end}
          Ext = {Utils = {Print = function(s) said[#said + 1] = s end}}
          M = {Party = function() return {"hero", "shadowheart", "astarion"} end}
          function q(fn, ...) local ok, v = pcall(fn, ...) if ok then return v end return nil end
          function uuidOf(s) return (s:gsub("^S_Player_", "")) end
          function nameOf(u) return u end
          function heroOrFail() return "hero" end
          function waitFor(fn, n, what)   -- Party.lua's, with the server's ticks passing
            local due = tick + n
            while not fn() do if tick > due then error(what, 0) end tick = tick + 1 end
          end
        """)
        text = (LUA / 'Party.lua').read_text()
        L.execute(section(text, 'local function placeNear(u, at, i, leave)', 'local function saveHomes') if False else
                  text[text.index('local function placeNear(u, at, i, leave)'):text.index('\nend\n', text.index('local function placeNear(u, at, i, leave)')) + 5]
                  .replace('local function placeNear', 'function placeNear'))
        body = section(text, '    -- Who a Move takes', '    -- Every companion next to the hero')
        L.execute('function make()\n' + body + '\nreturn move, leaveFightAll end\nmove, leaveFightAll = make()')

    def call(self, code):
        self.L.execute('ok, value = pcall(function() return ' + code + ' end)')
        return self.L.eval('ok'), self.L.eval('value')

    def did(self):
        return list(self.L.globals().did.values())

    def said(self):
        return list(self.L.globals().said.values())

    def test_a_move_out_of_no_fight_is_as_ever(self):
        ok, value = self.call('move({Position = {1, 2, 3}})')
        self.assertTrue(ok, value)
        self.assertEqual(self.did(), ['teleport hero leave=0', 'teleport shadowheart leave=0'])   # astarion is not chained
        self.assertEqual(self.said(), ['WOW-BG3 party: Move hero and 1 chained to 1.0 2.0 3.0'])

    def test_a_move_asked_for_in_a_fight_ends_it_then_moves(self):
        self.L.execute('fighting.hero = true; fighting.shadowheart = true; fighting.astarion = true')
        ok, value = self.call('move({Position = {1, 2, 3}})')
        self.assertTrue(ok, value)
        # BG3's own LeaveCombat for each one taken, then its teleport, told to leave combat too; nobody moved inside
        # a fight. Astarion, not chained, is not taken and fights on, as when one of a party flees.
        self.assertEqual(self.did(), ['leave hero', 'leave shadowheart', 'teleport hero leave=1', 'teleport shadowheart leave=1'])
        self.assertTrue(self.L.eval('fighting.astarion'))
        self.assertEqual(self.said(), [
            'WOW-BG3 party: Move asked in a fight (hero, shadowheart): the fight ends as fled, then the move',
            'WOW-BG3 party: Move hero and 1 chained to 1.0 2.0 3.0',
            'WOW-BG3 party: Move: out of the fight 0 ticks after the move'])
        self.assertEqual(list(value['LeftFight'].values()), ['hero', 'shadowheart'])

    def test_one_still_in_the_fight_after_the_move_is_said_and_fails_the_report(self):
        self.L.execute('fighting.hero = true; leaves = false')   # a BG3 whose LeaveCombat does not take
        ok, why = self.call('move({Position = {1, 2, 3}})')
        self.assertFalse(ok)
        self.assertEqual(why, 'still in a BG3 fight after the move (hero)')
        self.assertIn('WOW-BG3 party: Move: hero is still in a BG3 fight 61 ticks after leaving it and moving', self.said())

    def test_the_stop_of_a_move_takes_the_whole_party_out(self):
        self.L.execute('fighting.hero = true; fighting.astarion = true')
        ok, value = self.call('leaveFightAll()')
        self.assertTrue(ok, value)
        self.assertEqual(self.did(), ['leave hero', 'leave astarion'])
        self.assertEqual(self.said(), ['WOW-BG3 party: LeaveFight asked in a fight (hero, astarion): the fight ends as fled, then the move'])


@unittest.skipIf(lupa is None, 'needs the lupa module')
class Jump(unittest.TestCase):
    """WorldMode.lua's jump() and the Stop of a move: who is asked what, in which order."""
    def setUp(self):
        self.L = L = lupa.LuaRuntime(unpack_returned_tuples=True)
        L.execute(r"""
          did, fail = {}, false
          state, camp, ticks = {Started = true}, {}, 0
          Ext = {Log = {Print = function() end}, Json = {Stringify = function() return "" end}}
          function party(c)
            did[#did + 1] = c.Action
            if c.Action == "Move" and fail then error("Move failed: still in a BG3 fight after the move (hero)", 0) end
          end
          function stream(c) did[#did + 1] = "stream" end
          function waitAt() did[#did + 1] = "waitAt" end
        """)
        text = (LUA / 'WorldMode.lua').read_text()
        self.world = text
        body = section(text, '    local function jump(c)', '    -- c.LeaveFight (the bridge\'s Stop of a move asked for')
        L.execute('function make()\n' + body + '\nreturn jump end\njump = make()')

    def did(self):
        return list(self.L.globals().did.values())

    def test_a_jump_asks_nothing_first(self):
        self.L.execute('jump({Spot = {1, 2, 3}})')
        self.assertEqual(self.did(), ['stream', 'Move', 'waitAt'])   # the Move itself ends a fight (Party.lua)

    def test_a_move_that_fails_names_no_spot(self):
        """A Move whose party is still in a fight afterwards fails the jump's report, and the jump's spot is no
        longer named: a jump of BG3's own after it (a flee to camp) is held and read as any other."""
        self.L.execute('fail = true; ok, why = pcall(jump, {Spot = {1, 2, 3}})')
        self.assertFalse(self.L.eval('ok'))
        self.assertEqual(self.L.eval('why'), 'Move failed: still in a BG3 fight after the move (hero)')
        self.assertIsNone(self.L.eval('camp.Own'))

    def test_the_stop_of_a_move_leaves_the_fight_right_before_the_heros_teleport(self):
        stop = section(self.world, '    stop = function(c)', '            function() wait(30) end,')
        steps = [l.strip() for l in stop.splitlines() if l.strip().startswith('function()')]
        self.assertEqual(steps[-2:], [
            'function() if leave then party({Action = "LeaveFight"}) end end,',
            'function() standIn({Action = "Return", Target = state.Hero or Hero.Uuid(), LeaveCombat = leave or nil}) end,'])
        self.assertIn('local leave = type(c) == "table" and c.LeaveFight == true', stop)
        standins = (LUA / 'StandIns.lua').read_text()
        self.assertIn('summons, c.LeaveCombat == true and 1 or 0, c.Snap == false and 0 or 1)', standins)


CAMP_ENTRY = [-14012.9, 1004.7, -13938.5]


@unittest.skipIf(lupa is None, 'needs the lupa module')
class Flee(unittest.TestCase):
    """Fleeing a fight is BG3's own: its Flee action teleports the character (to camp's entry point in our level), and
    the mod's part is Camp.lua's trip and its return. Neither goes through Party.lua's Move or CanMove, the only
    things that refuse in a fight. These fail if a flee, or any other move the mod makes itself, is ever refused or
    routed through the refused path."""

    def setUp(self):
        import test_camp
        self.T = test_camp
        self.L = L = test_camp.runtime()
        L.execute('''
          files["wow-bg3/camp.json"] = '{"On": true}'
          files["wow-bg3/link/world.json"] = '{"Active": true}'
          asked_fight = 0
          Osi.IsInCombat = function() asked_fight = asked_fight + 1; return 1 end   -- Osiris still says so as the flee lands
          Osi.PROC_Camp_AllPlayersLeave = function() end
          Ext.Require = function(n) return {Uuid = function() return "%s" end, Hopping = function() return false end} end
        ''' % test_camp.HERO_ID)
        L.execute((LUA / 'Camp.lua').read_text().replace('local M = {}', 'local M = {}; Camp = M', 1))
        L.execute('Camp.Start("run")')

    def state(self):
        import json
        return json.loads(self.L.globals().files['wow-bg3/camp-state.json'])

    def flee(self, frm, to):
        self.L.globals().position = self.L.table_from(to)
        self.L.globals().listeners['Teleported'](self.T.HERO, 'x', *frm, *to, 'Invalid')

    def test_a_flee_out_of_a_fight_is_a_trip_to_camp_and_nothing_refuses_it(self):
        L, frm = self.L, [-108.9, 1075.2, 8157.4]
        self.flee(frm, CAMP_ENTRY)
        L.globals().in_camp = True
        L.eval('tick(10)')
        s = self.state()
        self.assertTrue(s['InCamp'])            # the WoW side waits at the spot fled from
        self.assertEqual(s['From'], frm)
        self.assertEqual(len(L.globals().teleports), 0)             # the hero stays where BG3's flee put her
        self.assertIsNone(L.globals().files['wow-bg3/party-command.json'])   # nobody asked Party.lua to move or to judge
        self.assertEqual(L.eval('asked_fight'), 0)                  # and nothing on this path asks about the fight
        self.assertFalse([s for s in L.globals().printed.values() if 'refused' in s])
        # Leaving camp far from the spot: the return is Camp.lua's own teleport, fight or no fight.
        L.globals().in_camp = False
        L.eval('tick(40)')
        self.assertEqual(list(L.globals().teleports[1].values()), frm)
        self.assertFalse(self.state()['InCamp'])
        self.assertFalse([s for s in L.globals().printed.values() if 'refused' in s])

    def test_only_a_move_asked_for_ends_a_fight(self):
        """By the source: Party.lua ends a fight in move and in LeaveFight alone (leaveFight); only WorldMode.lua's
        jump and stop send those actions; only the bridge's move (a tp, a waypoint or a crossing asked for:
        wowbg3cmd.py tele) sends Jump, and a Stop with LeaveFight. Camp trips, the flee's return, stand-ins,
        waypoints' own teleport, lifts, the fight's end and a death never name them, and nothing refuses a move
        for a fight any more."""
        import re
        lua = {f.name: f.read_text() for f in LUA.glob('*.lua')}
        party = lua['Party.lua']
        self.assertEqual(sorted(re.findall(r'leaveFight\((?:moved|M\.Party\(\)), "(\w+)"\)', party)), ['LeaveFight', 'Move'])
        self.assertEqual(party.count('leaveFight('), 3)             # its definition and those two
        self.assertEqual(party.count('Osi.LeaveCombat('), 1)        # in leaveFight
        gather = party[party.index('local function gather('):]
        gather = gather[:gather.index('\n    end\n')]
        self.assertNotIn('leaveFight', gather)
        self.assertNotIn('IsInCombat', gather)
        senders = sorted(n for n, text in lua.items() if re.search(r'Action = "(Move|LeaveFight)"', text))
        self.assertEqual(senders, ['WorldMode.lua'])
        world = lua['WorldMode.lua']
        self.assertEqual(len(re.findall(r'Action = "Move"', world)), 1)
        self.assertEqual(len(re.findall(r'Action = "LeaveFight"', world)), 1)
        for name, text in lua.items():
            self.assertNotIn('CanMove', text, name)
            self.assertNotIn('not during a fight', text.replace('error("not during a fight", 0)', '').replace('"not during a fight")', ''), name)
        for name in ('Camp.lua', 'Waypoints.lua', 'LinkLive.lua', 'Mirrors.lua', 'Death.lua', 'Lifts.lua',
                     'DockGuide.lua', 'TurnHold.lua', 'Link.lua'):
            self.assertNotIn('LeaveFight', lua[name], name)
        # StandIns.lua's teleport leaves combat only when told to (the Stop of a move), never on its own.
        self.assertEqual(lua['StandIns.lua'].count('c.LeaveCombat == true and 1 or 0'), 1)
        self.assertEqual(world.count('LeaveCombat = leave or nil'), 1)
        tools = LUA.parents[2] / 'tools'
        bridge = (tools / 'world_bridge.py').read_text()
        move = bridge[bridge.index('    def move(self, m):'):bridge.index('    def under_terrain(self, at):')]
        jump_py = bridge[bridge.index('    def jump(self, at):'):bridge.index('    def again(self):')]
        self.assertEqual(bridge.count("command('Jump'"), 1)
        self.assertIn("command('Jump'", jump_py)
        self.assertEqual(bridge.count('self.jump('), 1)
        self.assertIn('self.jump(', move)
        self.assertEqual(bridge.count('LeaveFight=True'), 1)
        self.assertIn("command('Stop', LeaveFight=True)", move)
        self.assertNotIn('BG3 fight\')', bridge)                    # no answer refuses a move for a fight
        cmd = (tools / 'wowbg3cmd.py').read_text()
        tele = cmd[cmd.index('def tele(ctx, args, at=None):'):]
        tele = tele[:tele.index('\ndef ', 10)]
        self.assertEqual(cmd.count("'world-move.json'"), 1)         # one writer of a move for the bridge: tele
        self.assertIn("'world-move.json'", tele)
        self.assertNotIn('not during a BG3 fight', cmd)

if __name__ == '__main__':
    unittest.main()
