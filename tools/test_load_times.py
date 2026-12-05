#!/usr/bin/env python3
"""test_load_times.py: the waits a load and a move must not get back (measured on a player install: a load's hold
went from 17 s to under 10 s when they went).

  the mod reads its command files every tick (a 15-tick poll cost up to half a second a command and a side);
  the server console finds `bot list`'s reply, which is `WOWBG3 bots` (looked for as `WOWBG3 bot ` it waited 3 s);
  no flight point is prepared ahead at a session's start.

Run: python3 tools/test_load_times.py
"""
import re
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LUA = ROOT / 'mod/ScriptExtender/Lua'


class LoadTimes(unittest.TestCase):
    def test_command_files_are_read_every_tick(self):
        for name, command in (('WorldMode.lua', 'world-command.json'), ('Arena.lua', 'arena-command.json'),
                              ('StandIns.lua', 'stand-in-command.json'), ('Party.lua', 'party-command.json')):
            text = (LUA / name).read_text()
            at = text.rindex('LoadFile("wow-bg3/%s")' % command)
            before = text[max(0, at - 700):at]
            self.assertIsNone(re.search(r'ticks? % \d+ ~= \d+[^\n]*then return end\s*(--[^\n]*\n\s*)*[^\n]*$', before),
                              '%s reads %s on a tick interval again' % (name, command))
            self.assertIn('LastCommandText', text[at:at + 300], name)

    def test_console_finds_the_bot_list_reply(self):
        script = (ROOT / 'server/wowbg3-server.sh').read_text()
        line = next(l for l in script.splitlines() if 'want="WOWBG3 ${w2}' in l)
        want = re.search(r'\*\) want="([^"]*)"', line).group(1).replace('${w2}', 'bot')
        for reply, found in (('12:00 WOWBG3 bots Tav 0', True), ('WOWBG3 bots', True), ('WOWBG3 bot added Gale', True),
                             ('WOWBG3 botany', False)):
            r = subprocess.run(['grep', '-q', want], input=reply + '\n', text=True)
            self.assertEqual(r.returncode == 0, found, reply)

    def test_wow_is_quiet_under_bg3s_loading_screen(self):
        """benilla patch 0146: an offscreen run's sound opens only while BG3 publishes (a stream of tav.bin records),
        and the title theme is never started there. Measured: output on 0.14 s after world mode started."""
        p = next((ROOT / 'patches/benilla').glob('*-wowbg3-quiet-until-bg3-shows-the-world.patch')).read_text()
        self.assertIn('TAV_STREAM_MS', p)
        self.assertRegex(p, r'\+\s+if crate::wowbg3_offscreen::enabled\(\) \{\n\+\s+let stream')
        self.assertIn('sound/glue.rs', p)
        self.assertRegex(p, r'\+\s+if crate::wowbg3_offscreen::enabled\(\) \{\n\+\s+return;')

    def test_the_python_server_finds_the_bot_list_reply_too(self):
        import importlib.util
        spec = importlib.util.spec_from_file_location('wowbg3_server', str(ROOT / 'server/wowbg3_server.py'))
        srv = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(srv)
        bots = srv.reply_pattern('wowbg3 Tav bot list')
        for reply, found in (('12:00 WOWBG3 bots Tav 0', True), ('WOWBG3 bots', True), ('WOWBG3 bot added Gale', True),
                             ('WOWBG3 botany', False)):
            self.assertEqual(bool(bots.search(reply)), found, reply)
        self.assertTrue(srv.reply_pattern('wowbg3 vendor list Tav').search('WOWBG3 vendor 3 items'))
        self.assertTrue(srv.reply_pattern('account create A b').search('Account created: A'))
        self.assertIsNone(srv.reply_pattern('server info'))

    def test_nothing_is_prepared_ahead_at_a_session_start(self):
        text = (ROOT / 'tools/world_bridge.py').read_text()
        self.assertNotRegex(text, r"Popen\([^)]*prewarm")


if __name__ == '__main__':
    unittest.main()
