"""wbtest crosscheck: one scene's structure.json against the Linux reference's, across systems.

A scene run on another system (Windows, macOS) or another PC draws at another pace: its raw counts (frames
composited, G-buffer passes, feeds) follow the present rate and the window's length, so they are never compared.
What the layer did per frame, and what a scene shows, does not depend on the system; those are held to the
reference within Linux's own spread. Every field of structure.json is in one of four classes:

  passes     which of the layer's passes drew: the same set (checks.py, against the reference)
  content    what the scene shows: the same number (characters with a shadow, stand-ins and the hide list, the
             compose line's options) or the same reading within the spread (WoW's share of the picture)
  share      a per-frame rate or a part of a whole, from two counts of the same scene (ground drawn per G-buffer
             pass, post passes per composited frame, lock hits per locked frame): within the spread
  error      a share or a count of things gone wrong (refused, without a WoW frame or framebuffer, late, black, crash
             lines, layerlog's fault lines, the frame lock's mean wait): may be lower than the reference, not higher
             than it plus the spread
  system     pace and GPU (fps, frame_ms, every raw count): reported beside the reference, never judged against it.
             A scene's own absolute rules (lock_hit_min, frame_ms limits, passes_include) still apply on every system.

Tolerances: thresholds.json's `_structure` entry for the scene (written by `wbtest thresholds` from the spread of
the Linux runs, each value times 1.5), else the spread of the runs found beside the reference (REF/t2/<scene>/run*),
else the floors below. The floor keeps a scene that happened to repeat exactly from failing on rounding.
"""
from .compare import Failure

MARGIN = 1.5
# share name: (numerator, denominator, class, floor of the tolerance)
SHARES = {
    'ground.drawn_per_pass': ('ground.drawn', 'ground.gbuffer_passes', 'share', 0.05),
    'compose.skipped_share': ('compose.skipped', 'compose.frames', 'error', 0.02),
    'wdepth.per_frame': ('wdepth.draws', 'compose.frames', 'share', 0.10),
    'wdepth.no_wow_frame_share': ('wdepth.no_wow_frame', 'wdepth.draws', 'error', 0.02),
    'wdepth.no_camera_share': ('wdepth.no_camera', 'wdepth.draws', 'error', 0.02),
    'surf.idle_share': ('surf.idle', 'surf.injections', 'share', 0.10),
    'surf.albedo_per_injection': ('surf.albedo_passes', 'surf.injections', 'share', 0.10),
    'surf.decal_per_injection': ('surf.decal_copies', 'surf.injections', 'share', 0.10),
    'surf.forward_per_injection': ('surf.forward_copies', 'surf.injections', 'share', 0.10),
    'wdpost.per_frame': ('wdpost.passes', 'compose.frames', 'share', 0.05),
    'wdpost.refused_share': ('wdpost.refused', 'wdpost.passes', 'error', 0.01),
    'wdpostcas.per_frame': ('wdpostcas.runs', 'compose.frames', 'share', 0.05),
    'wdpostcas.refused_share': ('wdpostcas.refused', 'wdpostcas.runs', 'error', 0.01),
    'wdpostcas_dt.per_frame': ('wdpostcas_dt.runs', 'compose.frames', 'share', 0.05),
    'fxbg.per_frame': ('fxbg.feeds', 'compose.frames', 'share', 0.05),
    'fxbg.refused_share': ('fxbg.refused', 'fxbg.feeds', 'error', 0.01),
    'fxbg.no_wow_frame_share': ('fxbg.no_wow_frame', 'fxbg.feeds', 'error', 0.02),
    'shade.shadow_per_frame': ('shade.shadow_passes', 'compose.frames', 'share', 0.25),
    'preview.black_share': ('preview.black', 'preview.drawn', 'error', 0.02),
    'wdlock.per_frame': ('wdlock.frames', 'compose.frames', 'share', 0.05),
    'wdlock.late_share': ('wdlock.late', 'wdlock.frames', 'error', 0.02),
    # The video-settings faults (2026-11-26): ground passes BG3 drew with no framebuffer of ours (the view tables full
    # after size changes), bloom masks refused, figure shadow passes refused their discs.
    'ground.no_framebuffer_share': ('ground.no_framebuffer', 'ground.gbuffer_passes', 'error', 0.02),
    'wdbloom.refused_share': ('wdbloom.refused', 'wdbloom.masks', 'error', 0.01),
    'shade.discs_per_pass': ('shade.disc_passes', 'shade.shadow_passes', 'share', 0.25),
    'shade.refused_share': ('shade.refused', 'shade.shadow_passes', 'error', 0.02),
}
# content: (class, floor). 'exact' must equal the reference (unless the Linux runs themselves differ); 'reading'
# within the spread; 'error' not above it.
CONTENT = {
    'shade.figures': ('exact', 0),
    'standins': ('exact', 0),
    'standins_hidden': ('exact', 0),
    'compose_line': ('exact', 0),
    'compose.wow_percent': ('reading', 3.0),
    'crash_lines': ('error', 0),
    'bg3_crash': ('error', 0),
    # Lines that each mean a fault (layerlog.EVENTS): not more than the reference has
    'fxbg.retire_full': ('error', 0),
    'compose.not_composited': ('error', 0),
    'wdexp.skipped': ('error', 0),
    # The frame lock's mean wait (ms): what a stalled WoW side costs every BG3 frame; may be shorter than Linux's
    'wdlock.wait_mean': ('error', 2.0),
}
SYSTEM_TOP = ('fps', 'frame_ms', 'lock')


def shares(st):
    """The per-frame rates and parts of a whole of one structure.json (only those whose counts were measured and
    whose denominator is above 0)."""
    c = (st or {}).get('counts', {})
    out = {}
    for name, (num, den, _, _) in SHARES.items():
        if num in c and den in c and c[den] > 0:
            out[name] = round(c[num] / c[den], 6)
    return out


def values(st):
    """Every number crosscheck judges, by name: the shares and the content counts."""
    out = shares(st)
    c = (st or {}).get('counts', {})
    for name in CONTENT:
        if isinstance(c.get(name), (int, float)) and not isinstance(c.get(name), bool):
            out[name] = c[name]
    return out


def spread(structures):
    """structures: several Linux runs' structure.json of the same scene. The largest difference of each judged
    number between any two runs."""
    vals = [values(s) for s in structures if s]
    worst = {}
    for i in range(len(vals)):
        for j in range(i + 1, len(vals)):
            for k in set(vals[i]) & set(vals[j]):
                worst[k] = max(worst.get(k, 0.0), abs(vals[i][k] - vals[j][k]))
    return worst


def tolerances(worst, margin=MARGIN):
    """A tolerance per judged number from a spread: the spread times the margin, never under the number's floor."""
    out = {}
    for k, w in (worst or {}).items():
        floor = SHARES[k][3] if k in SHARES else CONTENT[k][1] if k in CONTENT else 0
        out[k] = round(max(w * margin, floor), 6)
    return out


def floor_of(name):
    return SHARES[name][3] if name in SHARES else CONTENT[name][1]


def kind_of(name):
    return SHARES[name][2] if name in SHARES else CONTENT[name][0]


def check(scene, ref, got, tol=None, numbers=None):
    """Failures of got against ref (two structure.json dicts) under the cross-system classes. tol: name -> tolerance
    (from the Linux spread); a name not in it takes its floor. numbers (a dict) receives each judged value beside
    the reference's and the system's numbers side by side."""
    fails, tol = [], tol or {}
    numbers = numbers if numbers is not None else {}
    rv, gv = values(ref), values(got)
    judged = numbers.setdefault('judged', {})
    for name in sorted(rv):
        kind = kind_of(name)
        allowed = tol.get(name, floor_of(name))
        r = rv[name]
        g = gv.get(name)
        entry = judged[name] = {'ref': r, 'got': g, 'tol': allowed, 'class': kind}
        if g is None:
            # A share needs both counts on this side; one the layer never logged here is a failure, not a pass.
            num, den = (SHARES[name][0], SHARES[name][1]) if name in SHARES else (name, name)
            have = (got or {}).get('counts', {})
            why = 'not measured' if num not in have or den not in have else '%s is 0' % den
            fails.append(Failure(scene, 'structure', name, why, r))
            entry['ok'] = False
            continue
        if kind == 'exact':           # the same number; a spread between the Linux runs (a stand-in more) is room
            bad = abs(g - r) > allowed + 1e-9
            want = r if not allowed else '%s within %s' % (r, allowed)
        elif kind == 'error':
            bad = g > r + allowed + 1e-9
            want = '<= %s' % round(r + allowed, 6)
        else:
            bad = abs(g - r) > allowed + 1e-9
            want = '%s within %s' % (r, allowed)
        entry['ok'] = not bad
        if bad:
            fails.append(Failure(scene, 'structure', name, g, want))
    sysnums = numbers.setdefault('system', {})
    for k in SYSTEM_TOP:
        if k in (ref or {}) or k in (got or {}):
            sysnums[k] = {'ref': (ref or {}).get(k), 'got': (got or {}).get(k)}
    rc, gc = (ref or {}).get('counts', {}), (got or {}).get('counts', {})
    for k in sorted(set(rc) | set(gc)):
        if k not in CONTENT:
            sysnums[k] = {'ref': rc.get(k), 'got': gc.get(k)}
    return fails


def compose_words(scene, ref_run, got_run):
    """The render layer's feature line (capture/compose, kept in each scene's scene-run.json by the drivers) on both
    sides, word by word: a feature on one system only is named. Numbers after = (wdevref=11.7) are part of the word."""
    r, g = (ref_run or {}).get('compose'), (got_run or {}).get('compose')
    if not r or not g:
        return []
    rw, gw = set(r.split()), set(g.split())
    if rw == gw:
        return []
    diff = ' '.join(['+' + w for w in sorted(gw - rw)] + ['-' + w for w in sorted(rw - gw)])
    return [Failure(scene, 'compose', 'features', diff, 'the reference\'s line')]
