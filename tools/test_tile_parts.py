#!/usr/bin/env python3
"""test_tile_parts.py: movement tiles built ahead of the party (tile_parts.Whole, world_bridge.py prefetch) and, behind
WOWBG3_TILE_PARTS=1, in parts (patches/vmangos 0037): the ground round the player as a part of its tile, the whole
tile behind it, and the bridge cuts a square again from the whole tile once it is there. Without a game, the server or WoW's data: a stand-in server script writes the files the real
`wowbg3-server.sh mmtile MAP X Y [WINDOW]` would.

  python3 tools/test_tile_parts.py
"""
import json
import os
import stat
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import tile_parts as T  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]

# The stand-in server: `mmtile MAP X Y [WINDOW]` as wowbg3-server.sh takes it (X is the generator's tile X, our ty).
# It writes MMMYYXX(.part).mmtile into $MMAPS after $DELAY s and logs every call to $MMAPS/calls.
FAKE = r'''#!/bin/bash
set -eu
[ "$1" = mmtile ] || exit 2
map=$2; x=$3; y=$4; win=${5:-}
echo "$map $x $y $win ${WOWBG3_MMTILE_LOW:-0}" >> "$MMAPS/calls"
sleep "${DELAY:-0}"
f=$(printf '%s/%03d%02d%02d' "$MMAPS" "$map" "$y" "$x")
[ -e "$f.empty" ] && exit 0
if [ -n "$win" ]; then echo "$win" > "$f.part.mmtile"; else echo whole > "$f.mmtile"; fi
'''


class Windows(unittest.TestCase):
    def test_point_in_its_own_subtile(self):
        # Northshire Abbey's start, WoW (-8949.95, -132.493): tile tx 32 (from x), ty 48 (from y), as the server's
        # `--tile 32,48` names it in its X, Y = (ty, tx) order... both are 32 and 48 here by chance of the numbers:
        # tx = int(32 + 8949.95 / 533.33) = 48, ty = int(32 + 132.493 / 533.33) = 32.
        x, y = -8949.95, -132.493
        tx, ty = T.adt(x, y)
        self.assertEqual((tx, ty), (48, 32))   # file 0004832, the generator's --tile 32,48
        w = T.window(tx, ty, x, x, y, y, margin=0)
        bx, by = (31 - tx) * T.GRID, (31 - ty) * T.GRID
        # sub-tile x counts along WoW y, sub-tile y along WoW x, from the tile's low corner
        self.assertEqual(w, (int((y - by) // T.SUB), int((x - bx) // T.SUB)) * 2)

    def test_margin_and_clamp(self):
        tx, ty = 40, 40
        bx, by = (31 - tx) * T.GRID, (31 - ty) * T.GRID
        # a point in the tile's first sub-tile: the margin cannot go below 0
        self.assertEqual(T.window(tx, ty, bx + 1, bx + 1, by + 1, by + 1), (0, 0, 1, 1))
        # the last sub-tile: not past 24
        self.assertEqual(T.window(tx, ty, bx + T.GRID - 1, bx + T.GRID - 1, by + T.GRID - 1, by + T.GRID - 1),
                         (23, 23, 24, 24))
        # a rectangle over the whole tile and more: the whole window
        self.assertEqual(T.window(tx, ty, bx - 50, bx + T.GRID + 50, by - 50, by + T.GRID + 50), T.FULL_WINDOW)
        # one that misses the tile
        self.assertIsNone(T.window(tx, ty, bx - 100, bx - 10, by, by + 10))

    def test_start_squares_are_a_fraction_of_the_tile(self):
        # The bridge's square: 64 m = 70 yd, cut with 3 yd past it; the first load's four squares: 110 yd round.
        tx, ty = 40, 40
        cx, cy = (31 - tx) * T.GRID + T.GRID / 2, (31 - ty) * T.GRID + T.GRID / 2
        sq = T.window(tx, ty, cx - 38, cx + 38, cy - 38, cy + 38)
        start = T.window(tx, ty, cx - 110, cx + 110, cy - 110, cy + 110)
        area = lambda w: (w[2] - w[0] + 1) * (w[3] - w[1] + 1)   # noqa: E731
        block = T.window(tx, ty, cx - 73, cx + 73, cy - 73, cy + 73)   # a Start's 2 x 2 squares, cut at once (precut)
        self.assertLessEqual(area(sq), 49)         # 7 x 7 of 625 sub-tiles: 8 % of the tile's work
        self.assertLessEqual(area(block), 100)     # 10 x 10: 16 %
        self.assertLessEqual(area(start), 196)     # 14 x 14 for the early start's 110 yd: 31 %

    def test_covers_union(self):
        self.assertTrue(T.covers((2, 2, 10, 10), (3, 3, 9, 10)))
        self.assertFalse(T.covers((2, 2, 10, 10), (1, 3, 9, 10)))
        self.assertFalse(T.covers(None, (1, 1, 1, 1)))
        self.assertEqual(T.union(None, (1, 2, 3, 4)), (1, 2, 3, 4))
        self.assertEqual(T.union((5, 5, 6, 6), (1, 7, 3, 8)), (1, 5, 6, 8))


class Files(unittest.TestCase):
    def setUp(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        self.dir = Path(d.name)
        self.tiles = T.Tiles(self.dir)

    def test_whole_before_part(self):
        self.assertIsNone(self.tiles.path(0, 48, 32))
        (self.dir / '0004832.part.mmtile').write_text('p')
        self.assertEqual(self.tiles.path(0, 48, 32).name, '0004832.part.mmtile')
        self.assertTrue(self.tiles.partial(0, 48, 32))
        (self.dir / '0004832.mmtile').write_text('w')
        self.assertEqual(self.tiles.path(0, 48, 32).name, '0004832.mmtile')
        self.assertFalse(self.tiles.partial(0, 48, 32))

    def test_tidy_and_window_note(self):
        self.tiles.note_window('0004832', (1, 2, 3, 4))
        self.assertEqual(self.tiles.built_window('0004832'), (1, 2, 3, 4))
        (self.dir / '0004832.part.mmtile').write_text('p')
        self.tiles.tidy('0004832')
        self.assertFalse((self.dir / '0004832.part.mmtile').exists())
        self.assertIsNone(self.tiles.built_window('0004832'))

    def test_stale_mark_is_taken_over(self):
        m = self.dir / 'x.building'
        self.assertTrue(T.mark(m))
        self.assertFalse(T.mark(m))
        old = time.time() - T.STALE_S - 5
        os.utime(m, (old, old))
        self.assertTrue(T.mark(m))


class Builds(unittest.TestCase):
    """ensure_parts and Whole against the stand-in server."""

    def setUp(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        self.dir = Path(d.name)
        self.mmaps = self.dir / 'mmaps'
        self.mmaps.mkdir()
        server = self.dir / 'server'
        server.mkdir()
        script = server / 'wowbg3-server.sh'
        script.write_text(FAKE)
        script.chmod(script.stat().st_mode | stat.S_IEXEC)
        env = {'WOW_BG3_SERVER': str(server), 'MMAPS': str(self.mmaps), 'DELAY': '0'}
        p = mock.patch.dict(os.environ, env)
        p.start()
        self.addCleanup(p.stop)
        self.tx, self.ty = 48, 32
        self.bx, self.by = (31 - self.tx) * T.GRID, (31 - self.ty) * T.GRID
        self.cx, self.cy = self.bx + T.GRID / 2, self.by + T.GRID / 2

    def calls(self):
        f = self.mmaps / 'calls'
        return f.read_text().split('\n')[:-1] if f.exists() else []

    def rect(self, r, dx=0.0):
        return self.cx + dx - r, self.cx + dx + r, self.cy - r, self.cy + r

    @unittest.skipIf(os.name == 'nt', 'the stand-in server is a bash script')
    def test_part_built_then_reused_then_widened(self):
        waits = []
        part = T.ensure_parts(self.mmaps, 0, self.rect(38), lambda tx, ty: True, on_wait=lambda: waits.append(1))
        self.assertEqual(part, [(self.tx, self.ty)])
        n = '0004832'
        w1 = T.Tiles(self.mmaps).built_window(n)
        self.assertEqual(self.calls(), ['0 32 48 %s 0' % T.wins(w1)])   # server X = ty, Y = tx; not low priority
        self.assertTrue((self.mmaps / (n + '.part.mmtile')).exists())
        self.assertFalse((self.mmaps / (n + '.part.building')).exists())
        # the same ground again: nothing built
        T.ensure_parts(self.mmaps, 0, self.rect(30), lambda tx, ty: True)
        self.assertEqual(len(self.calls()), 1)
        # ground past the part's edge: the part is rebuilt over both windows
        T.ensure_parts(self.mmaps, 0, self.rect(38, dx=120), lambda tx, ty: True)
        w2 = T.Tiles(self.mmaps).built_window(n)
        self.assertEqual(len(self.calls()), 2)
        self.assertTrue(T.covers(w2, w1) and w2 != w1)
        self.assertEqual(self.calls()[1], '0 32 48 %s 0' % T.wins(w2))

    @unittest.skipIf(os.name == 'nt', 'the stand-in server is a bash script')
    def test_no_adt_no_build_and_whole_tile_is_enough(self):
        self.assertEqual(T.ensure_parts(self.mmaps, 0, self.rect(38), lambda tx, ty: False), [])
        self.assertEqual(self.calls(), [])
        (self.mmaps / '0004832.mmtile').write_text('w')
        self.assertEqual(T.ensure_parts(self.mmaps, 0, self.rect(38), lambda tx, ty: True), [])
        self.assertEqual(self.calls(), [])

    @unittest.skipIf(os.name == 'nt', 'the stand-in server is a bash script')
    def test_empty_window_is_noted_not_rebuilt(self):
        (self.mmaps / '0004832.empty').write_text('')
        T.ensure_parts(self.mmaps, 0, self.rect(38), lambda tx, ty: True)
        T.ensure_parts(self.mmaps, 0, self.rect(20), lambda tx, ty: True)
        self.assertEqual(len(self.calls()), 1)
        self.assertIsNotNone(T.Tiles(self.mmaps).built_window('0004832'))

    @unittest.skipIf(os.name == 'nt', 'the stand-in server is a bash script')
    def test_waits_for_another_builder_of_the_part(self):
        m = self.mmaps / '0004832.part.building'
        m.write_text('')
        done = []
        t = threading.Thread(target=lambda: done.append(T.ensure_parts(self.mmaps, 0, self.rect(38), lambda tx, ty: True)))
        t.start()
        time.sleep(0.4)
        self.assertFalse(done)   # waits on the other builder's mark
        # the other builder finishes: its part covers this ground
        T.Tiles(self.mmaps).note_window('0004832', T.FULL_WINDOW)
        (self.mmaps / '0004832.part.mmtile').write_text('theirs')
        m.unlink()
        t.join(5)
        self.assertEqual(done, [[(self.tx, self.ty)]])
        self.assertEqual(self.calls(), [])

    @unittest.skipIf(os.name == 'nt', 'the stand-in server is a bash script')
    def test_whole_tile_behind_the_part(self):
        T.ensure_parts(self.mmaps, 0, self.rect(38), lambda tx, ty: True)
        whole = T.Whole(self.mmaps, cores=1)
        got = []
        whole.on_done(lambda *t: got.append(t))
        self.assertTrue(whole.start(0, self.tx, self.ty))
        self.assertFalse(whole.start(0, self.tx, self.ty))   # asked once
        for _ in range(100):
            if got:
                break
            time.sleep(0.1)
        self.assertEqual(got, [(0, self.tx, self.ty)])
        n = '0004832'
        self.assertTrue((self.mmaps / (n + '.mmtile')).exists())
        self.assertFalse((self.mmaps / (n + '.part.mmtile')).exists())   # tidied: the server swapped it
        self.assertFalse((self.mmaps / (n + '.part.json')).exists())
        self.assertFalse((self.mmaps / (n + '.building')).exists())
        self.assertEqual(self.calls()[-1], '0 32 48  1')   # no window, low priority

    @unittest.skipIf(os.name == 'nt', 'the stand-in server is a bash script')
    def test_whole_left_to_another_process(self):
        (self.mmaps / '0004832.building').write_text('')
        whole = T.Whole(self.mmaps, cores=1)
        whole.start(0, self.tx, self.ty)
        time.sleep(0.5)
        self.assertEqual(self.calls(), [])


class Defaults(unittest.TestCase):
    """Parts are off by default: a cut builds whole tiles, as before; the bridge builds the tiles round the party ahead."""

    def test_whole_tiles_by_default(self):
        import wow_arena as A
        self.assertFalse(T.PARTS)
        with mock.patch.object(A, 'ensure_whole_tiles') as whole, mock.patch.object(T, 'ensure_parts') as parts:
            self.assertEqual(A.ensure_mmtiles('/mm', '/maps', 0, -8949.95, -132.49, 38.0), [])
        whole.assert_called_once_with('/mm', '/maps', 0, -8949.95, -132.49, 38.0, busy=True)
        parts.assert_not_called()

    def test_parts_when_switched_on(self):
        import wow_arena as A
        with mock.patch.object(T, 'PARTS', True), mock.patch.object(A, 'ensure_whole_tiles') as whole, \
                mock.patch.object(T, 'ensure_parts', return_value=[(48, 32)]) as parts:
            self.assertEqual(A.ensure_mmtiles('/mm', '/maps', 0, -8949.95, -132.49, 38.0), [(48, 32)])
            A.ensure_mmtiles('/mm', '/maps', 0, -8949.95, -132.49, 38.0, busy=False)   # ahead of need: whole
        parts.assert_called_once()
        whole.assert_called_once_with('/mm', '/maps', 0, -8949.95, -132.49, 38.0, busy=False)

    def test_prefetch_starts_the_tiles_round_each_member(self):
        import world_bridge as B
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        maps = Path(d.name)
        for n in ('0004832', '0004932', '0004831', '0004732'):   # 47 32 is out of reach; 49 31 has no map
            (maps / (n + '.map')).write_text('')
        started = []
        fake = mock.Mock()
        fake.start.side_effect = lambda *t: started.append(t)
        w = B.World.__new__(B.World)
        w.map = 0
        w.origin, w.centre = (-8949.95, -132.49, 0.0), (0.0, 0.0, 0.0)
        with mock.patch.dict(os.environ, {'WOW_BG3_MAPS': d.name}), mock.patch.object(B, 'WHOLE', fake):
            # a member at Northshire's start: 320 yd round reaches tiles 48-49 x 31-32; only those with a map count
            w.prefetch([(None, (0.0, 0.0, 0.0), False)])
        self.assertEqual(sorted(started), [(0, 48, 31), (0, 48, 32), (0, 49, 32)])


class ServerScripts(unittest.TestCase):
    """Both server scripts pass the window to the generator, and swap a part the server holds for the whole tile."""

    def test_bash(self):
        s = (ROOT / 'server/wowbg3-server.sh').read_text()
        self.assertIn('${win:+--window "$win"}', s)
        self.assertIn('[ -f "$part" ] && swap=" reload"', s)
        self.assertIn('mmtile "${2:?MAP}" "${3:?X}" "${4:?Y}" "${5:-}"', s)

    def test_python(self):
        s = (ROOT / 'server/wowbg3_server.py').read_text()
        self.assertIn("(['--window', win] if win else [])", s)
        self.assertIn("swap = ' reload' if part.exists() else ''", s)

    def test_patch_listed(self):
        sums = (ROOT / 'patches/vmangos/SHA256SUMS').read_text()
        self.assertIn('0037-wowbg3-tile-parts.patch', sums)
        p = (ROOT / 'patches/vmangos/0037-wowbg3-tile-parts.patch').read_text()
        for needle in ('--window', '.part.mmtile', 'm_mapBuilder->inWindow(x, y)', 'std::rename(tmpName, fileName)',
                       'iv.polyMesh->bmin[0] - bmin[0]'):
            self.assertIn(needle, p)

    def test_shipped(self):
        sys.path.insert(0, str(ROOT / 'release'))
        import importlib.util
        spec = importlib.util.spec_from_file_location('br', ROOT / 'release/build-release.py')
        src = spec.loader.get_source('br')
        self.assertIn('"tile_parts.py"', src)


class BridgeRecut(unittest.TestCase):
    """world_bridge.World.recut_whole: a square cut from a part goes out of the cache once its whole tile is there,
    and a placed one is restamped in place."""

    def test_recut(self):
        import world_bridge as B
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        with mock.patch.dict(os.environ, {'WOW_BG3_MMAPS': d.name}):
            w = B.World.__new__(B.World)
            w.cells = {(0, 0): {'partial': ['0004832']}, (1, 0): {'partial': []}, (2, 0): {'partial': ['0004832']}}
            w.placed = {3: (0, 0), 4: (0, 0, 1), 5: (1, 0)}
            w.ready, w.restamp = {(0, 0)}, set()
            w.recut_whole()
            self.assertEqual(set(w.cells), {(0, 0), (1, 0), (2, 0)})   # no whole tile yet: nothing changes
            (Path(d.name) / '0004832.mmtile').write_text('w')
            w.recut_whole()
            self.assertEqual(set(w.cells), {(1, 0)})
            self.assertEqual(w.restamp, {(0, 0), (0, 0, 1)})   # the square and its level; (2, 0) is not placed
            self.assertEqual(w.ready, set())

    def test_partial_tiles_read(self):
        import world_bridge as B
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        (Path(d.name) / 'arena.json').write_text(json.dumps({'partial_tiles': [[48, 32]]}))
        self.assertEqual(B.partial_tiles(d.name, 0), ['0004832'])
        self.assertEqual(B.partial_tiles(Path(d.name) / 'none', 0), [])


if __name__ == '__main__':
    unittest.main()
