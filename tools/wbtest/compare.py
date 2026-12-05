"""wbtest compare: one scene's result folder against its reference folder, as failures.

A scene folder (the same layout from a live scene, a replay, or a reference run):

  final.wbi | final.png          the frame as the player sees it (live scenes)
  pass-<name>.wbi                one of the layer's own passes (a replay's taps; a live scene's captures)
  region-<name>.wbi              a mask made by the layer from its own data: characters, ground, surfaces, effects, hud
  structure.json                 numbers and lists read from traces and logs, no picture (see checks.py)
  logs/<file>                    the log files the scene's checks read

A failure is one line of text: scene, what was measured, where, the number against the wanted number, and the path
of a small difference crop when there is a picture to look at. That line is what an agent reads; the crop is opened
only when the line is not enough.
"""
import json
import re
from pathlib import Path

# Used where a scene (or the thresholds file made from Linux's own spread) gives none. Deliberately tight: a scene
# that cannot hold them needs a measured threshold, written down with the spread it came from.
DEFAULT = {
    'picture': {'mean': 0.6, 'p99': 3.0, 'over': 0.01, 'ssim': 0.97},     # Oklab x 100 after a 2-pixel blur; tol 2.0
    'data': {'mean': 0.1, 'p99': 1.0, 'over': 0.01},                       # percent of the reference's range; tol 1.0
    'region': {'coverage': 0.004, 'lightness': 1.5, 'colour': 1.5},
    'tol': 2.0, 'data_tol': 1.0,
}
PICTURE_EXT = ('.wbi', '.png', '.jpg')


class Failure:
    def __init__(self, scene, what, where, got, want, crop=None):
        self.scene, self.what, self.where, self.got, self.want, self.crop = scene, what, where, got, want, crop

    def line(self):
        s = '%s: %s %s %s (want %s)' % (self.scene, self.what, self.where, self.got, self.want)
        return s + (' crop %s' % self.crop if self.crop else '')

    def as_dict(self):
        return {'scene': self.scene, 'what': self.what, 'where': self.where, 'got': self.got, 'want': self.want, 'crop': self.crop}


def pictures(folder):
    """name -> path for final, pass-* and region-* pictures of a scene folder."""
    out = {}
    for p in sorted(Path(folder).iterdir()) if Path(folder).is_dir() else []:
        if p.suffix in PICTURE_EXT and (p.stem == 'final' or p.stem.startswith(('pass-', 'region-'))):
            out.setdefault(p.stem, p)
    return out


def limits(thresholds, name, kind):
    """The thresholds of one picture: the defaults, the scene's '*' entry, then its own entry (longest match first)."""
    base = dict(DEFAULT['region' if kind == 'region' else kind])
    for key in ('*', kind, name):
        base.update((thresholds or {}).get(key, {}))
    return base


def compare_scene(scene, ref_dir, got_dir, thresholds=None, crops=None, numbers=None):
    """Failures of got_dir against ref_dir. numbers (a dict) receives every measured value, for the report."""
    ref_dir, got_dir = Path(ref_dir), Path(got_dir)
    fails, numbers = [], numbers if numbers is not None else {}
    refs, gots = pictures(ref_dir), pictures(got_dir)
    if not refs and not (ref_dir / 'structure.json').is_file():
        return [Failure(scene, 'reference', str(ref_dir), 'missing', 'a recorded reference')]
    if not refs and not gots:
        return fails
    try:
        from . import metrics      # numpy and Pillow: only where there are pictures to measure
    except ImportError as e:
        return [Failure(scene, 'pictures', 'measure', 'cannot: %s' % e, 'numpy and Pillow in this Python')]
    tol = (thresholds or {}).get('tol', DEFAULT['tol'])
    loaded = {}

    def load(path):
        if path not in loaded:
            loaded[path] = metrics.read(path)
        return loaded[path]

    for name, rp in refs.items():
        if name.startswith('region-'):
            continue
        if name not in gots:
            fails.append(Failure(scene, 'picture', name, 'missing', 'present'))
            continue
        try:
            r, g = load(rp), load(gots[name])
        except (ValueError, OSError) as e:
            fails.append(Failure(scene, 'picture', name, 'unreadable: %s' % e, 'readable'))
            continue
        lim = limits(thresholds, name, 'picture' if r.kind == 'colour' else 'data')
        m, d = metrics.difference(r, g, tol if r.kind == 'colour' else (thresholds or {}).get('data_tol', DEFAULT['data_tol']))
        numbers[name] = m
        if 'error' in m:
            fails.append(Failure(scene, 'picture', name, m['error'], 'the reference\'s'))
            continue
        bad = [(k, m[k], lim[k]) for k in ('mean', 'p99', 'over') if k in lim and m[k] > lim[k]]
        if 'ssim' in m and 'ssim' in lim and m['ssim'] < lim['ssim']:
            bad.append(('ssim', m['ssim'], lim['ssim']))
        crop = None
        if bad and crops is not None:
            Path(crops).mkdir(parents=True, exist_ok=True)
            crop = str(Path(crops) / ('%s-%s.png' % (scene, name)))
            box = metrics.write_crop(crop, r, g, d)
            numbers[name]['crop_box'] = box
        for k, v, want in bad:
            fails.append(Failure(scene, name, k, v, ('>= %s' if k == 'ssim' else '<= %s') % want, crop))
    for name in gots:
        if name not in refs and not name.startswith('region-'):
            fails.append(Failure(scene, 'picture', name, 'present', 'absent (the reference has no such pass)'))

    # Regions: each mask applied to its own side's final picture (a pass's own picture where the mask is named
    # region-<name>@<picture>), so "characters too dark" or "surface missing" is a named number.
    for name, rp in refs.items():
        if not name.startswith('region-'):
            continue
        short, _, on = name[len('region-'):].partition('@')
        on = on or 'final'
        if name not in gots:
            fails.append(Failure(scene, 'region', short, 'missing', 'present'))
            continue
        if on not in refs or on not in gots:
            fails.append(Failure(scene, 'region', short, 'no %s picture to measure' % on, 'one on each side'))
            continue
        try:
            rr = metrics.region(load(refs[on]), metrics.mask_of(load(rp)))
            gg = metrics.region(load(gots[on]), metrics.mask_of(load(gots[name])))
        except (ValueError, OSError, IndexError) as e:
            fails.append(Failure(scene, 'region', short, 'unreadable: %s' % e, 'readable'))
            continue
        diff = metrics.region_difference(rr, gg)
        numbers[name] = {'ref': rr, 'got': gg, 'diff': diff}
        lim = limits(thresholds, name, 'region')
        for k in ('coverage', 'lightness', 'colour'):
            if diff[k] is not None and diff[k] > lim[k]:
                shown = {'coverage': 'coverage', 'lightness': 'lightness', 'colour': 'a'}[k]
                got_v = gg[shown] if k != 'colour' else '(%s, %s)' % (gg['a'], gg['b'])
                want_v = rr[shown] if k != 'colour' else '(%s, %s)' % (rr['a'], rr['b'])
                fails.append(Failure(scene, '%s.%s' % (short, k), 'on ' + on, got_v, '%s within %s' % (want_v, lim[k])))
    return fails


# ---- thresholds from Linux's own spread ----
def spread(runs, tol=None):
    """runs: folders of the same scene run several times on Linux. The largest value of each number between any two
    runs: what "inside Linux's own noise" means for that scene."""
    worst = {}
    for i in range(len(runs)):
        for j in range(i + 1, len(runs)):
            nums = {}
            compare_scene('spread', runs[i], runs[j], {'tol': tol} if tol else None, None, nums)
            for name, m in nums.items():
                src = m.get('diff', m)
                w = worst.setdefault(name, {})
                for k, v in src.items():
                    if isinstance(v, (int, float)):
                        w[k] = min(w.get(k, v), v) if k == 'ssim' else max(w.get(k, v), v)
    return worst


def thresholds_from_spread(worst, margin=1.5):
    """A thresholds table from a spread: each number times the margin, never under a quarter of the default (a
    scene that happened to repeat exactly still gets room for another driver's rounding)."""
    out = {}
    for name, w in worst.items():
        kind = 'region' if name.startswith('region-') else ('picture' if 'ssim' in w else 'data')
        floor = DEFAULT[kind]
        t = {}
        for k, v in w.items():
            if k == 'ssim':
                t[k] = round(min(floor['ssim'] + (1 - floor['ssim']) * 0.75, 1 - (1 - v) * margin), 5)
            elif k in floor:
                t[k] = round(max(v * margin, floor[k] * 0.25), 6)
        out[name] = t
    return out


def read_json(path, default=None):
    try:
        return json.loads(Path(path).read_text())
    except (OSError, ValueError):
        return default


def scene_name_ok(name):
    return bool(re.fullmatch(r'[a-z0-9][a-z0-9._-]{0,63}', name))
