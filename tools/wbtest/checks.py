"""wbtest structure checks: what a scene must do, read from traces and logs. No picture is opened here.

structure.json (written by the system's driver from the plugin's trace and logs; every key optional):

  {"passes": ["compose", "ground", ...],                  the layer's passes that drew over the scene (not their order: the
                                                         Linux driver reads them from layer.log's periodic lines)
   "draws": {"ground": 1, "standin": 0, "cone": 4},     draw counts by role
   "counts": {"standins_hidden": 3, "cones": 4, ...},   anything else that is a count
   "lock": {"hits": 1180, "misses": 6},                 the frame lock
   "frame_ms": {"p50": 16.6, "p95": 17.4, "max": 21.0}, frame times over the scene
   "fps": 60.1,
   "hud": {"bg3": {"hotbar": [x, y, w, h], ...}, "wow": {"minimap": [x, y, w, h], ...}}}   rectangles, in pixels

A scene's "structure" block says what to hold it to; against a reference the pass lists must hold the same passes
(order is compared only when the scene asks: same.order) and the counts the scene names (same.counts) must be within
same.count_tolerance. Log checks are regular expressions with a wanted number of matching lines.
"""
import re
from pathlib import Path

from .compare import Failure, read_json


def _num(v):
    return isinstance(v, (int, float)) and not isinstance(v, bool)


def check_structure(scene, want, got, ref=None):
    """want: the scene's structure block. got / ref: structure.json of the result / the reference (or None)."""
    fails = []
    got = got or {}

    def need(key):
        if key not in got:
            fails.append(Failure(scene, 'structure', key, 'not measured', 'measured'))
            return False
        return True

    # Absolute rules of the scene
    for name in want.get('passes_include', []):
        if need('passes') and name not in got['passes']:
            fails.append(Failure(scene, 'passes', name, 'did not run', 'ran'))
    for name in want.get('passes_exclude', []):
        if 'passes' in got and name in got['passes']:
            fails.append(Failure(scene, 'passes', name, 'ran', 'did not run'))
    order = want.get('passes_order')
    if order and need('passes'):
        seq = [p for p in got['passes'] if p in order]
        first = [p for i, p in enumerate(seq) if p not in seq[:i]]
        wanted = [p for p in order if p in first]
        if first != wanted or len(wanted) != len(order):
            fails.append(Failure(scene, 'passes', 'order', ' > '.join(first) or 'none', ' > '.join(order)))
    for group in ('draws', 'counts'):
        for name, rule in want.get(group, {}).items():
            if not need(group):
                break
            v = got[group].get(name)
            rule = rule if isinstance(rule, dict) else {'min': rule, 'max': rule}
            if v is None:
                fails.append(Failure(scene, group, name, 'not measured', rule))
            elif ('min' in rule and v < rule['min']) or ('max' in rule and v > rule['max']):
                fails.append(Failure(scene, group, name, v, ' '.join('%s %s' % kv for kv in sorted(rule.items()))))
    if 'lock_hit_min' in want and need('lock'):
        hits, misses = got['lock'].get('hits', 0), got['lock'].get('misses', 0)
        rate = hits / max(hits + misses, 1)
        if hits + misses == 0 or rate < want['lock_hit_min']:
            fails.append(Failure(scene, 'lock', 'hit rate', round(rate, 4), '>= %s' % want['lock_hit_min']))
    for key, rule in want.get('frame_ms', {}).items():           # e.g. {"p95": {"max": 20}}
        if need('frame_ms'):
            v = got['frame_ms'].get(key)
            if v is None or v > rule['max']:
                fails.append(Failure(scene, 'frame_ms', key, v, '<= %s' % rule['max']))
    if 'fps_min' in want and need('fps') and got['fps'] < want['fps_min']:
        fails.append(Failure(scene, 'fps', 'mean', got['fps'], '>= %s' % want['fps_min']))

    # Against the reference: the same passes in the same order, the same counts, HUD rectangles in the same places
    if ref:
        same = want.get('same', {})
        if same.get('passes', True) and 'passes' in ref and need('passes'):
            if same.get('order'):
                if got['passes'] != ref['passes']:
                    i = next((k for k, (a, b) in enumerate(zip(got['passes'], ref['passes'])) if a != b), min(len(got['passes']), len(ref['passes'])))
                    g = got['passes'][i] if i < len(got['passes']) else 'end'
                    r = ref['passes'][i] if i < len(ref['passes']) else 'end'
                    fails.append(Failure(scene, 'passes', 'step %d' % i, g, r))
            else:
                for name in ref['passes']:
                    if name not in got['passes']:
                        fails.append(Failure(scene, 'passes', name, 'did not draw', 'drew (as in the reference)'))
                for name in got['passes']:
                    if name not in ref['passes']:
                        fails.append(Failure(scene, 'passes', name, 'drew', 'did not draw (as in the reference)'))
        # Counts against the reference only where the scene names them (same.counts): most counts (frames, feeds,
        # shadow passes) follow the scene's length and differ run to run; what a scene is about (stand-ins hidden, a
        # pass that drew) it names, with a tolerance from the Linux spread.
        tol = same.get('count_tolerance', 0)
        named = set(same.get('counts', []))
        for group in ('draws', 'counts'):
            for name, rv in ref.get(group, {}).items():
                if name not in named or not _num(rv):
                    continue
                gv = got.get(group, {}).get(name)
                allowed = tol.get(name, tol.get('*', 0)) if isinstance(tol, dict) else tol
                if not _num(gv) or abs(gv - rv) > allowed * max(abs(rv), 1) + 1e-9:
                    fails.append(Failure(scene, group, name, gv, rv if not allowed else '%s within %d %%' % (rv, allowed * 100)))
        hud_px = same.get('hud_px', 2)
        for side, rects in ref.get('hud', {}).items():
            for name, rr in rects.items():
                gr = got.get('hud', {}).get(side, {}).get(name)
                if gr is None:
                    fails.append(Failure(scene, 'hud', '%s.%s' % (side, name), 'missing', rr))
                elif max(abs(a - b) for a, b in zip(gr, rr)) > hud_px:
                    fails.append(Failure(scene, 'hud', '%s.%s' % (side, name), gr, '%s within %d px' % (rr, hud_px)))
    return fails


def check_logs(scene, rules, folder):
    """rules: [{"file": "layer.log", "re": "...", "min": 1, "max": null}]; max 0 means the line must not appear."""
    fails, cache = [], {}
    for rule in rules or []:
        path = Path(folder) / 'logs' / rule['file']
        if rule['file'] not in cache:
            try:
                cache[rule['file']] = path.read_text(errors='replace').splitlines()
            except OSError:
                cache[rule['file']] = None
        lines = cache[rule['file']]
        if lines is None:
            fails.append(Failure(scene, 'log', rule['file'], 'missing', 'present'))
            continue
        rx = re.compile(rule['re'])
        n = sum(1 for line in lines if rx.search(line))
        lo, hi = rule.get('min', 1 if rule.get('max') != 0 else 0), rule.get('max')
        if n < lo or (hi is not None and n > hi):
            want = ('%d or more' % lo) if hi is None else ('none' if hi == 0 else '%d to %d' % (lo, hi))
            fails.append(Failure(scene, 'log', '%s /%s/' % (rule['file'], rule['re']), '%d lines' % n, want))
    return fails


def check_scene_structure(scene_name, scene, ref_dir, got_dir):
    got = read_json(Path(got_dir) / 'structure.json')
    ref = read_json(Path(ref_dir) / 'structure.json') if ref_dir else None
    want = scene.get('structure', {})
    fails = []
    if want or ref:
        if got is None:
            fails.append(Failure(scene_name, 'structure', 'structure.json', 'missing', 'written by the driver'))
        else:
            fails += check_structure(scene_name, want, got, ref)
    return fails + check_logs(scene_name, scene.get('logs'), got_dir)
