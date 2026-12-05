#!/usr/bin/env python3
"""test_atlas_boot.py: WoW's icon atlas through BG3's own boot load, the same on every system.

The pak carries a placeholder atlas (tools/wow_icons.py placeholder, release/build-release.py atlas_files); the
coordinator's boot overrides point BG3's reads of its two files at the atlas made from the player's WoW files, once
that exists, and say for the mod's Lua whether this start's boot had them (wowbg3-coord.py boot_overrides).

  python3 tools/test_atlas_boot.py
"""
import ast, importlib.util, json, os, struct, sys, tempfile, unittest
import xml.dom.minidom
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
import wow_icons  # noqa: E402

spec = importlib.util.spec_from_file_location('build_release', str(ROOT / 'release/build-release.py'))
br = importlib.util.module_from_spec(spec)
spec.loader.exec_module(br)


class Placeholder(unittest.TestCase):
    def test_an_atlas_of_one_blank_icon(self):
        lsx, dds = wow_icons.placeholder()
        doc = xml.dom.minidom.parseString(lsx)
        keys = [a.getAttribute('value') for a in doc.getElementsByTagName('attribute') if a.getAttribute('id') == 'MapKey']
        self.assertEqual(keys, [wow_icons.PLACEHOLDER])
        attrs = {a.getAttribute('id'): a.getAttribute('value') for a in doc.getElementsByTagName('attribute')}
        self.assertEqual(attrs['Path'], wow_icons.PAK_DDS)  # the texture the .lsx names, from the mod's Public folder
        self.assertEqual(attrs['UUID'], wow_icons.ATLAS_UUID)

    def test_a_whole_transparent_dxt5(self):
        _, dds = wow_icons.placeholder()
        magic, size, _, h, w, top, _, levels = struct.unpack_from('<4s7I', dds, 0)
        self.assertEqual((magic, size, w, h), (b'DDS ', 124, wow_icons.CELL, wow_icons.CELL))
        self.assertEqual(dds[84:88], b'DXT5')
        want = sum(max(1, (wow_icons.CELL >> i) // 4) ** 2 * 16 for i in range(levels))
        self.assertEqual(len(dds) - 128, want)
        self.assertEqual(top, (wow_icons.CELL // 4) ** 2 * 16)
        self.assertFalse(any(dds[128:]))

    def test_the_made_atlas_keeps_its_layout(self):
        """The .lsx writer both use: the made atlas's list as wow_icons.py wrote it before the placeholder."""
        lsx = wow_icons.atlas_lsx({'WowBg3_a': (1, 0)}, 512)
        self.assertIn('<attribute id="MapKey" type="FixedString" value="WowBg3_a"/>', lsx)
        self.assertIn('<attribute id="U1" type="float" value="%.9g"/>' % ((64 + 0.5) / 512), lsx)
        self.assertIn('value="Assets/Textures/Icons/Icons_WowBg3.dds"', lsx)


class Pak(unittest.TestCase):
    def test_the_pak_carries_the_placeholder(self):
        files = dict(br.atlas_files())
        self.assertEqual(sorted(files), sorted(['Public/WOWBG3/GUI/Icons_WowBg3.lsx',
                                                'Public/WOWBG3/Assets/Textures/Icons/Icons_WowBg3.dds']))
        self.assertEqual(files['Public/WOWBG3/GUI/Icons_WowBg3.lsx'], wow_icons.placeholder()[0])

    def test_the_lua_names_the_same_game_paths(self):
        lua = (ROOT / 'mod/ScriptExtender/Lua/InventoryClient.lua').read_text()
        self.assertIn('"Public/WOWBG3/%s"' % wow_icons.PAK_LSX, lua)
        self.assertIn('"Public/WOWBG3/%s"' % wow_icons.PAK_DDS, lua)


def coordinator(io, icons, camp=None):
    """The coordinator's atlas functions, lifted from its source, over an IO folder of a test."""
    src = (HERE / 'wowbg3-coord.py').read_text()
    tree = ast.parse(src)
    want = {'atlas_lines', 'boot_write', 'boot_overrides', 'boot_atlas_refresh'}
    body = [n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name in want]
    assert {n.name for n in body} == want
    logged = []
    ns = {'IO': io, 'BOOT_OVERRIDES': io / 'boot-path-overrides.txt', 'ATLAS_BOOT': io / 'gui/wow-icons-boot.json',
          'os': os, 'icons_current': lambda: icons, 'camp_grid': lambda: camp, 'log': logged.append,
          'write_json': lambda p, b: (p.parent.mkdir(parents=True, exist_ok=True), p.write_text(json.dumps(b)))}
    exec(compile(ast.Module(body=body, type_ignores=[]), 'wowbg3-coord.py', 'exec'), ns)
    ns['logged'] = logged
    return ns


class Coordinator(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.io = Path(self.tmp.name)
        (self.io / 'gui').mkdir()
        os.environ['WOW_BG3_RUN_ID'] = 'run-2'

    def tearDown(self):
        self.tmp.cleanup()

    def made(self):
        (self.io / 'gui/Icons_WowBg3.lsx').write_text('x')
        (self.io / 'gui/Icons_WowBg3.dds').write_text('x')

    def lines(self):
        return (self.io / 'boot-path-overrides.txt').read_text().splitlines()

    def marker(self):
        return json.loads((self.io / 'gui/wow-icons-boot.json').read_text())

    def test_no_atlas_no_lines(self):
        c = coordinator(self.io, icons=False, camp='camp\tC:/grid')
        c['boot_overrides']()
        self.assertEqual(self.lines(), ['camp\tC:/grid'])
        self.assertEqual(self.marker(), {'RunId': 'run-2', 'Atlas': None})

    def test_datagen_puts_the_lines_in_and_the_next_start_says_the_boot_had_them(self):
        c = coordinator(self.io, icons=False, camp='camp\tC:/grid')
        c['boot_overrides']()  # a first start: no atlas yet
        self.made()
        c = coordinator(self.io, icons=True, camp='camp\tC:/grid')
        c['boot_atlas_refresh']()  # datagen made it during that session
        lines = self.lines()
        self.assertEqual(lines[0], 'camp\tC:/grid')  # the other lines kept
        self.assertEqual([l.split('\t')[0] for l in lines[1:]],
                         ['Public/WOWBG3/GUI/Icons_WowBg3.lsx', 'Public/WOWBG3/Assets/Textures/Icons/Icons_WowBg3.dds'])
        self.assertEqual(lines[1].split('\t')[1], str(self.io / 'gui/Icons_WowBg3.lsx'))
        c['boot_overrides']()  # the next start: the file held them before BG3's boot
        self.assertEqual(self.marker(), {'RunId': 'run-2', 'Atlas': 'Icons_WowBg3'})

    def test_lines_new_at_this_start_are_not_claimed_for_its_boot(self):
        """Made but not yet in the file before this start (no datagen refresh, e.g. an older install): the lines go
        in now, and the mod's Lua is told this boot did not have them."""
        self.made()
        c = coordinator(self.io, icons=True)
        c['boot_overrides']()
        self.assertEqual(len(self.lines()), 2)
        self.assertEqual(self.marker()['Atlas'], None)
        c['boot_overrides']()
        self.assertEqual(self.marker()['Atlas'], 'Icons_WowBg3')

    def test_refresh_twice_keeps_one_pair(self):
        self.made()
        c = coordinator(self.io, icons=True)
        c['boot_atlas_refresh']()
        c['boot_atlas_refresh']()
        self.assertEqual(len(self.lines()), 2)


if __name__ == '__main__':
    unittest.main()
