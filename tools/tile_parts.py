#!/usr/bin/env python3
"""Movement tiles built ahead of the party, and (WOWBG3_TILE_PARTS=1) in parts: the ground round the player first.

By default (PARTS below says why) this module builds whole tiles ahead: Whole, on spare cores at low priority, for the
tiles within reach of the party (world_bridge.py prefetch), so a square is never held back for its tile's build. The
rest of this text is the parts route, kept for slower generators.

A movement tile (mmaps/MMMXXYY.mmtile, one 533-yard ADT) took 9 s to build at Shadowglen and 77 to 83 s at
Northshire, on one core, and a new game was held under BG3's loading screen until it existed. MoveMapGenerator
already builds a tile as 25 x 25 sub-tiles of 21.3 yd and merges them; with --window (patches/vmangos 0036) it
builds only the sub-tiles of a rectangle and writes MMMXXYY.part.mmtile: the whole tile's polygons inside the
window, nothing outside it. So:

- what needs ground now (a square's cut, a stand height) builds the part that covers its reach, a fraction of the
  tile's time (ensure_parts); a part that already covers it is used as it is, a narrower one is rebuilt wider;
- the whole tile is built behind it on a spare core at low priority (Whole, owned by a long-lived process: the
  world bridge, the coordinator's early start), and the server swaps the part for it (`mmtile ... reload`);
- the ground outside a part is not there yet, in BG3 as in WoW: a square cut from a part has no walkable tiles past
  the window's edge, and the server's paths stop there. That is the real state of the movement map, not a wall of
  our own: the bridge cuts the square again from the whole tile once it exists (world_bridge.py, re-cut).

Files beside the tiles, all made here:
  MMMXXYY.part.mmtile   the part (the generator writes it whole: .tmp, then renamed)
  MMMXXYY.part.json     {"window": [x0, y0, x1, y1]}: the sub-tiles the part was built for. Written after the build,
                        also when the window held nothing to walk on (then there is no .part.mmtile)
  MMMXXYY.part.building one builder of a part at a time (O_EXCL); older than STALE_S is a dead builder's
  MMMXXYY.building      one builder of the whole tile at a time, as before (kept fresh while it builds)
  MMMXXYY.none          the generator made nothing for the whole tile: not tried again, as before

Sub-tile coordinates are the generator's: x runs with its tile X (our ty, WoW y), y with its tile Y (our tx,
WoW x), each 0..24 from the tile's low corner.

  tile_parts.py window TX TY X0 X1 Y0 Y1   the generator window for WoW rectangle X0..X1, Y0..Y1 in tile TX TY
"""
import json
import os
import subprocess
import sys
import threading
import time
from pathlib import Path

# Parts are off unless WOWBG3_TILE_PARTS=1. Measured with vmangos 0036 (the generator's own speed-up) on an Apple M5,
# Northshire's tile: whole 2.40 s of CPU, the part for a Start's four squares 1.76 s, for one square 1.68 s. About 1.6 s
# is the tile's fixed cost (loading its terrain and models, the cover test), so a part saves ~0.6 s and then costs the
# re-cut of the same squares from the whole tile. Before 0036 (83 s a tile) they were the way to a fast first load.
# What stays on by default: Whole, the whole tiles round the party built ahead on spare cores (world_bridge.py
# prefetch), and the generator's whole-file write (0037), which that needs.
PARTS = os.environ.get('WOWBG3_TILE_PARTS') == '1'

GRID = 533.33333
SUBS = 25                  # MoveMapGenerator's TILES_PER_MAP: VERTEX_PER_MAP 2000 / VERTEX_PER_TILE 80
SUB = GRID / SUBS          # 21.33 yd
MARGIN = 1                 # sub-tiles past the reach: the generator's sub-tile border, a polygon's edge, the cut's 4 yd
STALE_S = 180.0            # a mark not refreshed for this long is a dead builder's
FULL_WINDOW = (0, 0, SUBS - 1, SUBS - 1)


def name(map_id, tx, ty):
    return '%03d%02d%02d' % (map_id, tx, ty)


def adt(wx, wy):
    """The tile (tx, ty) WoW point (wx, wy) lies in, as wow_arena.py names them."""
    return int(32 - wx / GRID), int(32 - wy / GRID)


def window(tx, ty, x0, x1, y0, y1, margin=MARGIN):
    """The generator window (sx0, sy0, sx1, sy1) of tile tx, ty that holds WoW rectangle x0..x1, y0..y1 with
    `margin` sub-tiles round it, or None when the rectangle misses the tile. The tile spans WoW x
    (31 - tx) * GRID .. (32 - tx) * GRID and y likewise with ty; the generator's sub-tile x counts along WoW y."""
    bx, by = (31 - tx) * GRID, (31 - ty) * GRID
    if x1 < bx or x0 > bx + GRID or y1 < by or y0 > by + GRID:
        return None

    def clamp(v):
        return max(0, min(SUBS - 1, v))
    import math
    sx0, sx1 = clamp(math.floor((y0 - by) / SUB) - margin), clamp(math.floor((y1 - by) / SUB) + margin)
    sy0, sy1 = clamp(math.floor((x0 - bx) / SUB) - margin), clamp(math.floor((x1 - bx) / SUB) + margin)
    return sx0, sy0, sx1, sy1


def covers(have, need):
    return have is not None and have[0] <= need[0] and have[1] <= need[1] and have[2] >= need[2] and have[3] >= need[3]


def union(a, b):
    if a is None:
        return tuple(b)
    return min(a[0], b[0]), min(a[1], b[1]), max(a[2], b[2]), max(a[3], b[3])


def wins(w):
    return '%d,%d,%d,%d' % tuple(w)


class Tiles:
    """The tile files of one mmaps folder."""

    def __init__(self, mmaps):
        self.dir = Path(mmaps)

    def whole(self, n):
        return self.dir / (n + '.mmtile')

    def part(self, n):
        return self.dir / (n + '.part.mmtile')

    def path(self, map_id, tx, ty):
        """The file to read tile tx, ty's polygons from: the whole tile, else its part, else None."""
        n = name(map_id, tx, ty)
        for p in (self.whole(n), self.part(n)):
            if p.exists():
                return p
        return None

    def partial(self, map_id, tx, ty):
        """True while only the part of tile tx, ty is there (or a part was built and held no ground)."""
        n = name(map_id, tx, ty)
        return not self.whole(n).exists() and (self.part(n).exists() or (self.dir / (n + '.part.json')).exists())

    def done(self, n):
        """Nothing left to build for this tile: whole, or known to have nothing."""
        return self.whole(n).exists() or (self.dir / (n + '.none')).exists()

    def built_window(self, n):
        try:
            w = json.loads((self.dir / (n + '.part.json')).read_text()).get('window')
            return tuple(int(v) for v in w) if w and len(w) == 4 else None
        except (OSError, ValueError, TypeError):
            return None

    def note_window(self, n, w):
        tmp = self.dir / (n + '.part.json.tmp')
        tmp.write_text(json.dumps({'window': list(w)}))
        os.replace(tmp, self.dir / (n + '.part.json'))

    def tidy(self, n):
        """The whole tile is there: its part and the part's note are not needed any more (they are the server's and
        this module's own files, rebuilt from the player's data whenever needed)."""
        for p in (self.part(n), self.dir / (n + '.part.json')):
            try:
                p.unlink()
            except OSError:
                pass


def mark(path):
    """Takes the builder's mark `path` (O_EXCL): True if taken; False when a live builder holds it. A mark older than
    STALE_S is a dead builder's and is taken over. None when no mark can be made (built anyway, as before)."""
    try:
        if path.exists() and time.time() - path.stat().st_mtime > STALE_S:
            path.unlink()
        os.close(os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY))
        return True
    except FileExistsError:
        return False
    except OSError:
        return None


def fresh(path):
    try:
        return time.time() - path.stat().st_mtime <= STALE_S
    except OSError:
        return False


def log(msg):
    print(time.strftime('%H:%M:%S'), 'tiles:', msg, file=sys.stderr, flush=True)


def server_argv(*args):
    """The portable server's mmtile command, or None without one (the Docker test server has every tile)."""
    server = os.environ.get('WOW_BG3_SERVER')
    script = (Path(server) / ('wowbg3_server.py' if os.name == 'nt' else 'wowbg3-server.sh')) if server else None
    if script is None or not script.is_file():
        return None
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import wowserver   # beside this file
    return wowserver.server_command(server, 'mmtile', *args)


def ensure_parts(mmaps, map_id, rect, have_adt, on_wait=None):
    """Every tile WoW rectangle `rect` (x0, x1, y0, y1) touches gets ground over the rectangle: its whole tile, or a part
    whose window covers it (built here if missing or too narrow: the window grown to hold both). `have_adt(tx, ty)`:
    False for a tile with no ADT (nothing to walk on there). `on_wait()` is called about ten times a second while
    parts build (the caller keeps run/tiles.busy fresh). Returns [(tx, ty)] of the tiles that are still parts."""
    argv = server_argv
    tiles = Tiles(mmaps)
    x0, x1, y0, y1 = rect
    want = sorted({adt(x, y) for x in (x0, x1) for y in (y0, y1)} |
                  {adt(x, y) for x in (x0, (x0 + x1) / 2, x1) for y in (y0, (y0 + y1) / 2, y1)})
    todo = []
    for tx, ty in want:
        n = name(map_id, tx, ty)
        if tiles.done(n) or not have_adt(tx, ty):
            continue
        need = window(tx, ty, x0, x1, y0, y1)
        if need is not None:
            todo.append((tx, ty, n, need))
    partial = []
    pending = list(todo)
    jobs = []   # (tx, ty, n, window, Popen, mark)
    t0 = time.time()
    while pending or jobs:
        for item in list(pending):
            tx, ty, n, need = item
            if tiles.done(n) or covers(tiles.built_window(n), need):
                pending.remove(item)
                continue
            m = tiles.dir / (n + '.part.building')
            got = mark(m)
            if got is False:
                continue   # another builder's part: looked at again when it is done
            pending.remove(item)
            w = union(tiles.built_window(n), need)
            cmd = argv(map_id, ty, tx, wins(w))   # the server's X is our ty, its Y our tx
            if cmd is None:
                if got:
                    m.unlink(missing_ok=True)
                continue
            log('part %s window %s: building' % (n, wins(w)))
            jobs.append((tx, ty, n, w, subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL),
                         m if got else None, time.time()))
        for job in list(jobs):
            tx, ty, n, w, p, m, started = job
            if p.poll() is None:
                continue
            jobs.remove(job)
            if tiles.whole(n).exists():
                tiles.tidy(n)   # the whole tile came while this part built: the part is not needed
                log('part %s: whole tile there (%.1f s)' % (n, time.time() - started))
            elif tiles.part(n).exists():
                tiles.note_window(n, w)
                log('part %s window %s: ready in %.1f s' % (n, wins(w), time.time() - started))
            else:
                # Built and nothing to walk on in it (sea, a cliff): noted, so it is not built again for this window.
                tiles.note_window(n, w)
                log('part %s window %s: nothing to walk on (%.1f s, exit %s)' % (n, wins(w), time.time() - started,
                                                                                 p.returncode))
            if m is not None:
                m.unlink(missing_ok=True)
        others = [it for it in pending if fresh(tiles.dir / (it[2] + '.part.building'))]
        if not jobs and pending and not others:
            continue   # a builder's mark went stale or away: take it over at once
        if jobs or pending:
            if on_wait:
                on_wait()
            time.sleep(0.1)
    for tx, ty, n, need in todo:
        if tiles.partial(map_id, tx, ty):
            partial.append((tx, ty))
    if todo:
        log('ground over %.0f..%.0f %.0f..%.0f: %d tile(s), %d still parts, %.1f s' % (
            x0, x1, y0, y1, len(todo), len(partial), time.time() - t0))
    return partial


class Whole:
    """Builds whole tiles behind their parts, at most `cores` at once, on low priority, in threads of a long-lived
    process. A tile another process builds whole (its .building mark is fresh) is left to it."""

    def __init__(self, mmaps, cores=None):
        self.tiles = Tiles(mmaps)
        self.cores = cores or max(1, min(3, (os.cpu_count() or 4) // 4))
        self.slots = threading.Semaphore(self.cores)
        self.lock = threading.Lock()
        self.asked = set()
        self.done_cb = []

    def on_done(self, fn):
        """fn(map_id, tx, ty) once a whole tile is written (in the builder's thread)."""
        self.done_cb.append(fn)

    def start(self, map_id, tx, ty):
        n = name(map_id, tx, ty)
        with self.lock:
            if n in self.asked or self.tiles.done(n):
                return False
            self.asked.add(n)
        threading.Thread(target=self._build, args=(map_id, tx, ty, n), daemon=True, name='whole-' + n).start()
        return True

    def _build(self, map_id, tx, ty, n):
        with self.slots:
            m = self.tiles.dir / (n + '.building')
            got = mark(m)
            if got is False:
                log('whole %s: built by another process' % n)
                return
            cmd = server_argv(map_id, ty, tx)
            if cmd is None:
                return
            t0 = time.time()
            log('whole %s: building ahead (%s; %d core(s) for this, low priority)' % (
                n, 'its part is the ground meanwhile' if self.tiles.part(n).exists() else 'no part', self.cores))
            env = dict(os.environ, WOWBG3_MMTILE_LOW='1')
            sys.path.insert(0, str(Path(__file__).resolve().parent))
            import osproc   # beside this file: the builder goes with this process
            p = osproc.start(cmd, subprocess.DEVNULL, env=env)
            while p.poll() is None:
                if got:
                    try:
                        os.utime(m)
                    except OSError:
                        pass
                time.sleep(5.0)
            if got:
                m.unlink(missing_ok=True)
            if self.tiles.whole(n).exists():
                log('whole %s: ready in %.1f s' % (n, time.time() - t0))
                self.tiles.tidy(n)
                for fn in self.done_cb:
                    try:
                        fn(map_id, tx, ty)
                    except Exception as e:  # noqa: BLE001
                        log('whole %s: after-build call failed: %r' % (n, e))
            elif not self.tiles.part(n).exists():
                (self.tiles.dir / (n + '.none')).touch()
                log('whole %s: nothing to walk on (%.1f s)' % (n, time.time() - t0))
            else:
                # The part had ground, so the whole tile has: the generator failed. Its part stays the ground, and
                # it is asked again by the next process (this one does not retry in a loop).
                log('whole %s: FAILED after %.1f s (exit %s), its part stays; see the server\'s logs/mmaps.log'
                    % (n, time.time() - t0, p.returncode))


if __name__ == '__main__':
    if len(sys.argv) == 8 and sys.argv[1] == 'window':
        print(window(*(int(v) for v in sys.argv[2:4]), *(float(v) for v in sys.argv[4:8])))
    else:
        print(__doc__)
        sys.exit(2)
