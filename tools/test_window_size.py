#!/usr/bin/env python3
"""test_window_size.py: the coordinator's BG3 window size (WOW_WIN for benilla, window.json for the mod's Lua) is
BG3's size now: link/bg3size.txt (the render plugin's, rewritten when a resolution or aspect ratio is changed in BG3's
options while playing) before graphicSettings.lsx, and asked again at every benilla start. Before, graphicSettings.lsx
was read once at the coordinator's start, so after a change every later benilla start and the Lua's cursor had the old
size. bg3_size and window are lifted out of wowbg3-coord.py, so none of its imports are needed.

  python3 tools/test_window_size.py
"""
import ast, json, re, tempfile, unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
LSX = ('<node id="ConfigEntry"><attribute id="Key" type="FixedString" value="%s"/>\n'
       '<attribute id="Type" type="int32" value="0"/>\n<attribute id="Value" type="int32" value="%d"/></node>\n')


def lift(link, io, profile, logs):
    tree = ast.parse((HERE / 'wowbg3-coord.py').read_text())
    keep = [n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name in ('bg3_size', 'window')]
    ns = {'re': re, 'json': json, 'LINK': link, 'IO': io, 'PROFILE': profile, 'log': logs.append,
          'write_json': lambda p, body: p.write_text(json.dumps(body))}
    exec(compile(ast.Module(body=keep, type_ignores=[]), 'wowbg3-coord.py', 'exec'), ns)
    return ns['window']


class WindowSize(unittest.TestCase):
    def setUp(self):
        d = Path(tempfile.mkdtemp())
        self.link, self.io, self.profile = d / 'io/link', d / 'io', d / 'profile'
        for p in (self.link, self.profile):
            p.mkdir(parents=True)
        (self.profile / 'graphicSettings.lsx').write_text(LSX % ('ScreenWidth', 1280) + LSX % ('ScreenHeight', 720))
        self.logs = []
        self.window = lift(self.link, self.io, self.profile, self.logs)

    def saved(self):
        return json.loads((self.io / 'window.json').read_text())

    def test_settings_file_without_the_plugins_size(self):
        self.assertEqual(self.window(), (1280, 720))
        self.assertEqual(self.saved()['Width'], 1280)

    def test_the_plugins_size_wins(self):
        (self.link / 'bg3size.txt').write_text('2560 1080\n')
        self.assertEqual(self.window(), (2560, 1080))
        self.assertEqual((self.saved()['Width'], self.saved()['Height']), (2560, 1080))

    def test_a_change_while_playing_is_followed(self):
        (self.link / 'bg3size.txt').write_text('1920 1080\n')
        self.assertEqual(self.window(), (1920, 1080))
        (self.link / 'bg3size.txt').write_text('3440 1440\n')
        self.assertEqual(self.window(), (3440, 1440))
        self.assertEqual(self.saved()['Width'], 3440)
        self.assertEqual(len(self.logs), 2)
        self.window()
        self.assertEqual(len(self.logs), 2)  # unchanged: window.json is not written again

    def test_a_torn_or_odd_file_is_not_taken(self):
        for text in ('', '2560', 'x y', '0 1080', '99999 1080'):
            (self.link / 'bg3size.txt').write_text(text)
            self.assertEqual(self.window(), (1280, 720), text)

    def test_every_benilla_start_asks(self):
        src = (HERE / 'wowbg3-coord.py').read_text()
        body = src[src.index('    def benilla_env('):]
        body = body[:body.index('\n    def ', 10)]
        self.assertIn('self.size = window()', body)


if __name__ == '__main__':
    unittest.main()
