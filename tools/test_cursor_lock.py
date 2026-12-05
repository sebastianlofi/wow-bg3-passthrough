#!/usr/bin/env python3
"""test_cursor_lock.py: WowCursor.lua's use of BG3's cursor lock, without a game (needs the `lupa` module).

BG3 shows ecl::CursorControl's RequestedCursor alone, and its character tasks write RequestedCursor only while
CursorOverrides is empty (CharacterTask::SetCursor and the rest, macOS binary 2026-11-26): CursorOverrides is a
lock, not a cursor. The model below runs that rule each frame after the mod's tick, the order the harness saw
(BG3 rewrites RequestedCursor after the tick over a stand-in it picks)."""
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LUA = ROOT / 'mod/ScriptExtender/Lua/WowCursor.lua'
try:
    from lupa import LuaRuntime
except ImportError:
    LuaRuntime = None

STUB = '''
Ext = {Require = function() return {} end, IO = {SaveFile = function() end, LoadFile = function() return nil end}, Log = {Print = function() end}, Json = {}, Plugins = {}, UI = {},
       Entity = {}, Events = {}, Enums = {}}
'''


@unittest.skipIf(LuaRuntime is None, 'needs the lupa module (pip install lupa)')
class CursorLock(unittest.TestCase):
    def setUp(self):
        self.lua = LuaRuntime(unpack_returned_tuples=True)
        self.lua.execute(STUB)
        self.M = self.lua.execute(LUA.read_text())
        self.c = self.lua.table_from({'RequestedCursor': 'Arrow', 'CursorOverrides': self.lua.table()})
        self.st = self.lua.table_from({'Locked': False})

    def overrides(self):
        return list(self.c.CursorOverrides.values())

    def apply(self, want, mode, cid=None, window=False):
        return self.M.Apply(self.c, want, mode, cid, self.st, window)

    def bg3_frame(self, task_cursor='Arrow'):
        """BG3 after the tick: its task writes its own cursor unless the lock holds; the cursor shown."""
        if len(self.overrides()) == 0:
            self.c.RequestedCursor = task_cursor
        return self.c.RequestedCursor

    def test_override_takes_the_lock_and_writes_the_cursor(self):
        line = self.apply('Melee', 'Override', 28)
        self.assertEqual(self.overrides(), [28])
        self.assertEqual(self.c.RequestedCursor, 'Melee')
        self.assertEqual(line, "BG3's cursor lock on: Melee")
        self.assertTrue(self.st.Locked)
        self.assertEqual(self.st.Written, 'Melee')
        self.assertIsNone(self.apply('Melee', 'Override', 28))  # held: no second line

    def test_shown_through_bg3s_rewrite(self):
        # The bug: overrides alone left BG3's Arrow shown. With the lock and the write the sword stays.
        for _ in range(5):
            self.apply('Melee', 'Override', 28)
            self.assertEqual(self.bg3_frame('Arrow'), 'Melee')

    def test_overrides_alone_would_not_show(self):
        # BG3's rule, as the binary has it: a lock without a RequestedCursor write shows BG3's last choice.
        self.c.CursorOverrides = self.lua.table(28)
        self.assertEqual(self.bg3_frame('Arrow'), 'Arrow')

    def test_release_gives_the_arrow_back_once(self):
        self.apply('Talk', 'Override', 23)
        line = self.apply(None, 'Override')
        self.assertEqual(self.overrides(), [])
        self.assertEqual(self.c.RequestedCursor, 'Arrow')
        self.assertEqual(line, "BG3's cursor lock off (Talk was ours)")
        self.assertFalse(self.st.Locked)
        self.assertIsNone(self.st.Written)
        self.assertEqual(self.bg3_frame('Melee'), 'Melee')  # BG3 writes again

    def test_release_keeps_a_cursor_that_is_not_ours(self):
        self.apply('Talk', 'Override', 23)
        self.c.RequestedCursor = 'Cast'
        self.apply(None, 'Override')
        self.assertEqual(self.c.RequestedCursor, 'Cast')

    def test_requested_mode_needs_no_lock(self):
        self.apply('Melee', 'Override', 28)
        line = self.apply('Talk', 'Requested', 23)
        self.assertEqual(self.overrides(), [])
        self.assertEqual(self.c.RequestedCursor, 'Talk')
        self.assertEqual(line, "BG3's cursor lock off (Melee was ours)")
        self.assertEqual(self.st.Written, 'Talk')

    def test_no_cursortype_number_writes_without_the_lock(self):
        self.apply('Listen', 'Override', None)
        self.assertEqual(self.overrides(), [])
        self.assertEqual(self.c.RequestedCursor, 'Listen')

    def test_window_gives_the_arrow_back(self):
        self.apply('Talk', 'Requested', 23)
        self.apply(None, 'Requested', None, True)
        self.assertEqual(self.c.RequestedCursor, 'Arrow')
        self.assertIsNone(self.st.Written)

    def test_task_cursor(self):
        T = self.M.TaskCursor
        self.assertEqual(T('Spell'), 'Attack')
        self.assertEqual(T('Pickpocket'), 'PickPocket')
        self.assertEqual(T('Dialog'), 'Talk')
        self.assertEqual(T('MoveTo'), 'Arrow')
        self.assertEqual(T(None), 'Arrow')

    def test_mirrored_mob_under_the_lock(self):
        # Flag 4 (a mirrored mob under WoW's pointer): the sword while BG3's task is a walk, BG3's own cursor
        # once it aims a spell (the lock lets go, BG3 writes its cursor the next frame).
        D = self.M.Decide
        want, mode, _ = D(4, 'Attack', False, 0, self.M.TaskCursor('MoveTo'), None, False, None)
        self.assertEqual((want, mode), ('Melee', 'Override'))
        self.apply(want, mode, 28)
        want, mode, _ = D(4, 'Attack', False, 0, self.M.TaskCursor('MoveTo'), None, False, self.st.Written)
        self.assertEqual(want, 'Melee')
        want, mode, _ = D(4, 'Attack', False, 0, self.M.TaskCursor('Spell'), None, False, self.st.Written)
        self.assertIsNone(want)
        self.apply(want, mode)
        self.assertEqual(self.bg3_frame('Cast'), 'Cast')

    def test_friendly_attack_is_bg3s_under_the_lock(self):
        tgt = self.lua.table_from({'Uuid': 'u', 'Guid': 'g', 'Wow': True, 'Bg3': True})
        want, mode, takes, click = self.M.DecideFriendly(2, 'Speak', False, 0, self.M.TaskCursor('Spell'), tgt, False, True)
        self.assertIsNone(want)
        self.assertTrue(takes)
        self.assertEqual(click, 'bg3')
        want, mode, takes, click = self.M.DecideFriendly(2, 'Speak', False, 0, self.M.TaskCursor('MoveTo'), tgt, False, True)
        self.assertEqual((want, mode, takes, click), ('Talk', 'Override', False, 'talk'))


if __name__ == '__main__':
    unittest.main()
