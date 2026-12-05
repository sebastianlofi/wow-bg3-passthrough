"""wbtest layerlog: the render layer's log (layer.log) as a scene's structure.json, one parser for every system.

Every system's driver keeps the lines the layer wrote during a scene (from its settle to its frame) and hands them
to structure(); the same code on Linux, macOS and Windows means a difference between two systems' structure.json is
a difference in what the layer did, never in how a driver read it.

The layer's periodic lines (one of each about every 300 presents) are of two kinds: counts since the last line
(`ground`, `surf`) and running totals (`compose`, `wdepth`, `wdpost`, `wdpostcas`, `fxbg`, `shade`, `preview`,
`wdlock`). A scene's count of a running total is its last line minus its first, so it needs two lines; a count of
the first kind is the sum of its lines. A reading (`compose.wow_percent`, `shade.figures`) is its last value.

  python3 tools/wbtest/layerlog.py LAYER.LOG [FIRST_LINE]     structure.json of the file (from FIRST_LINE, 0-based)
"""
import json
import re
import sys
from pathlib import Path

# name: (pattern, fields, running: the line carries totals since the start, so a scene's count is last minus first)
LINES = {
    'compose': (r'compose: (\d+) frames.*?(\d+) skipped.*?wow ([\d.]+)%', ('frames', 'skipped', 'wow_percent'), True),
    'ground': (r'ground: (\d+) G-buffer passes, (\d+) drawn', ('gbuffer_passes', 'drawn'), False),
    'wdepth': (r'wdepth: (\d+) draws, (\d+) without a WoW frame, (\d+) without its camera', ('draws', 'no_wow_frame', 'no_camera'), True),
    'surf': (r'surf: (\d+) injections \((\d+) idle.*?(\d+) albedo passes.*?(\d+) decal copies.*?(\d+) forward copies',
             ('injections', 'idle', 'albedo_passes', 'decal_copies', 'forward_copies'), False),
    'wdpost': (r'wdpost: (\d+) passes, (\d+) refused', ('passes', 'refused'), True),
    'wdpostcas': (r'wdpostcas: (\d+) runs, (\d+) refused', ('runs', 'refused'), True),
    # The same last colour step where BG3 has no CAS pass and it runs after BG3's display transform (the Mac, and on
    # Linux beside the CAS form): one pass for the structure check, its own counts.
    'wdpostcas_dt': (r"wdpostcas: (\d+) runs after BG3's display transform, (\d+) refused", ('runs', 'refused'), True),
    'fxbg': (r'fxbg: (\d+) feeds, (\d+) refused, (\d+) without a WoW frame', ('feeds', 'refused', 'no_wow_frame'), True),
    'shade': (r'shade: (\d+) figures.*?(\d+) shadow passes with a kept character', ('figures', 'shadow_passes'), True),
    'preview': (r'preview: drawn (\d+), black (\d+)', ('drawn', 'black'), True),
    'wdlock': (r'wdlock: (\d+) frames, (\d+) on the very camera, (\d+) late', ('frames', 'hits', 'late'), True),
}
STATE = {'compose.wow_percent', 'shade.figures'}       # a reading, not a count: the last one
PACE = r'pace: ([\d.]+) presents/s, interval ms mean ([\d.]+) p50 ([\d.]+) p95 ([\d.]+) max ([\d.]+)'
DREW = {'compose': 'frames', 'ground': 'drawn', 'wdepth': 'draws', 'surf': 'albedo_passes', 'wdpost': 'passes', 'wdpostcas': 'runs',
        'fxbg': 'feeds', 'shade': 'shadow_passes', 'preview': 'drawn', 'wdlock': 'frames', 'wdpostcas_dt': 'runs'}
PASS_AS = {'wdpostcas_dt': 'wdpostcas'}    # a log form that names the same pass
# More fields of lines above, or of lines that mark no pass: counted the same way (running or summed), never adding a
# pass (a reference recorded before them stays comparable). name: (prefix, pattern, fields, running).
MORE = {
    'ground_fb': ('ground', r'ground: .*? (\d+) without a framebuffer', ('no_framebuffer',), False),
    'wdbloom': ('wdbloom', r'wdbloom: (\d+) masks, (\d+) cuts, (\d+) refused', ('masks', 'cuts', 'refused'), True),
    'shade_discs': ('shade', r"shade: .*? (\d+) with discs \((\d+) discs(?:, \d+ passes on the layer's last view)?\), (\d+) refused", ('disc_passes', 'discs', 'refused'), True),
}
# The frame lock's wait, per 300 frames (each line's own window): the mean of the lines' means, the largest maximum.
WAIT = r'wdlock: .*?wait mean ([\d.]+) ms max ([\d.]+) ms'
# Lines that say something went wrong or changed, counted (name: pattern). The video-settings faults of 2026-11-26
# (docs of the Mac line): a size change that leaks an image, WoW's picture dropped, BG3's exposure not followed.
EVENTS = {
    'fxbg.retire_full': r'fxbg: no room to retire an image',
    'compose.not_composited': r"compose: WoW's picture not composited",
    'wdexp.skipped': r'wdexplog: an adaptation not on the main view skipped',
    'roles.scene_sizes': r"roles: BG3's scene is \d+x\d+",
    'swapchains': r'\bswapchain \d+x\d+ format -?\d+',
}
# What those lines said, in order (a size change and the swapchain formats are read here, not judged as numbers).
SAID = {
    'scene_sizes': r"roles: BG3's scene is (\d+x\d+)",
    'swapchains': r'\bswapchain (\d+x\d+ format -?\d+)',
    'not_composited': r"compose: WoW's picture not composited: (.*)",
    'shadow_maps': r'void: depth-only passes (\d+x\d+ \w+)',      # once a size: "1024x1024 voided" (the world's) or "kept"
}


def structure(lines):
    """From the layer.log lines written during the scene: each count over the scene's lines (a running total as
    its last line minus its first, so it needs two lines), each reading as its last value."""
    st = {'passes': [], 'draws': {}, 'counts': {}}
    for name, (rx, keys, running) in LINES.items():
        rows = [[float(v) for v in m.groups()] for m in (re.search(rx, line) for line in lines) if m]
        if not rows or (running and len(rows) < 2):
            continue
        for i, k in enumerate(keys):
            full = '%s.%s' % (name, k)
            if full in STATE:
                v = rows[-1][i]
            elif running:
                v = rows[-1][i] - rows[0][i]
            else:
                v = sum(r[i] for r in rows)
            st['counts'][full] = round(v, 2)
        # The surfaces' pass drew when it copied anything of BG3's surfaces (albedo, decals or the lit forward layer:
        # with surfscene a surface arrives by the forward copy alone); injections count frames, surface or not.
        if name == 'surf':
            drew = sum(st['counts']['surf.' + k] for k in ('albedo_passes', 'decal_copies', 'forward_copies'))
        else:
            drew = st['counts']['%s.%s' % (name, DREW[name])]
        if drew > 0 and PASS_AS.get(name, name) not in st['passes']:
            st['passes'].append(PASS_AS.get(name, name))
    for name, (prefix, rx, keys, running) in MORE.items():
        rows = [[float(v) for v in m.groups()] for m in (re.search(rx, line) for line in lines) if m]
        if not rows or (running and len(rows) < 2):
            continue
        for i, k in enumerate(keys):
            st['counts']['%s.%s' % (prefix, k)] = round(rows[-1][i] - rows[0][i] if running else sum(r[i] for r in rows), 2)
    waits = [m for m in (re.search(WAIT, line) for line in lines) if m]
    if waits:
        st['counts']['wdlock.wait_mean'] = round(sum(float(m.group(1)) for m in waits) / len(waits), 3)
        st['counts']['wdlock.wait_max'] = max(float(m.group(2)) for m in waits)
    for name, rx in EVENTS.items():
        st['counts'][name] = sum(1 for line in lines if re.search(rx, line))
    said = {k: [m.group(1).strip() for m in (re.search(rx, line) for line in lines) if m] for k, rx in SAID.items()}
    said = {k: v for k, v in said.items() if v}
    if said:
        st['said'] = said
    paces = [m for m in (re.search(PACE, line) for line in lines) if m]
    if paces:
        m = paces[-1]
        st['fps'] = float(m.group(1))
        st['frame_ms'] = {'mean': float(m.group(2)), 'p50': float(m.group(3)), 'p95': float(m.group(4)), 'max': float(m.group(5))}
    st['counts']['crash_lines'] = sum(1 for line in lines if 'crash' in line)
    if 'wdlock.frames' in st['counts']:      # the frame lock over the scene: WoW's frame on BG3's very camera, or late
        st['lock'] = {'hits': int(st['counts']['wdlock.hits']), 'misses': int(st['counts']['wdlock.late'])}
    return st


def short_of_two(lines):
    """The running totals the lines hold only once, and `compose` while it has fewer than two: a scene's count of a
    running total needs two lines, so a driver waits for these before its frame. The periodic lines come every few
    hundred presents, so a fixed wait gives a slow scene (ultra shadows, a fight) one line of each and no count
    (on the Mac, ultra shadows: 600 composited frames in 22 s, `shade` once, not measured)."""
    short = []
    for name, rx, running in [(n, rx, r) for n, (rx, _, r) in LINES.items()] + \
                             [(n, rx, r) for n, (_, rx, _, r) in MORE.items()]:
        if not running:
            continue
        n = sum(1 for line in lines if re.search(rx, line))
        if n == 1 or (name == 'compose' and n < 2):
            short.append(name)
    return short


def read_lines(path, first=0):
    """The lines of a layer.log from line `first` on (0-based), however the file's bytes decode."""
    return Path(path).read_text(encoding='utf-8', errors='replace').splitlines()[first:]


def line_count(path):
    with open(path, 'rb') as f:
        return sum(1 for _ in f)


if __name__ == '__main__':
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    print(json.dumps(structure(read_lines(sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 0)), indent=1))
