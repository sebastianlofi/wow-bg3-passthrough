#!/usr/bin/env python3
"""wbtest's own tests: the metrics on made-up pictures, the scene comparison, the structure and log checks, the
gate's verdict with a fake driver. No game, no GPU. Needs numpy and Pillow (skips with a line when they are missing,
as the tools that need them do)."""
import json, shlex, stat, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1]))
try:
    import numpy as np
    import PIL  # noqa: F401
except ImportError as e:
    print('skipped: %s' % e)
    sys.exit(0)
from wbtest import checks, compare, metrics, run  # noqa: E402


def scene_pic(seed=1, w=160, h=96):
    rng = np.random.default_rng(seed)
    y, x = np.mgrid[0:h, 0:w]
    base = np.stack([x / w, y / h, 0.5 + 0.3 * np.sin(x / 9.0), np.ones_like(x, float)], -1).astype(np.float32)
    return np.clip(base + rng.normal(0, 0.01, base.shape).astype(np.float32) * [1, 1, 1, 0], 0, 1)


def folder(d, name, final, masks=None, structure=None, logs=None, passes=None):
    f = Path(d) / name
    (f / 'logs').mkdir(parents=True)
    metrics.write_wbi(f / 'final.wbi', final)
    for k, m in (masks or {}).items():
        metrics.write_wbi(f / ('region-%s.wbi' % k), m[..., None].astype(np.float32), 'R8')
    for k, (px, fmt) in (passes or {}).items():
        metrics.write_wbi(f / ('pass-%s.wbi' % k), px, fmt)
    if structure is not None:
        (f / 'structure.json').write_text(json.dumps(structure))
    for k, text in (logs or {}).items():
        (f / 'logs' / k).write_text(text)
    return f


def test_same_picture_with_jitter_passes_and_a_dark_figure_fails_by_name():
    a = scene_pic(1)
    mask = np.zeros(a.shape[:2], bool)
    mask[30:70, 60:90] = True
    jitter = a.copy()
    jitter[:, 1:] = (a[:, :-1] + a[:, 1:]) / 2          # half a pixel of TAA jitter
    dark = a.copy()
    dark[mask, :3] *= 0.55                              # the character too dark
    with tempfile.TemporaryDirectory() as d:
        ref = folder(d, 'ref', a, {'characters': mask})
        ok = folder(d, 'ok', jitter, {'characters': mask})
        bad = folder(d, 'bad', dark, {'characters': mask})
        assert compare.compare_scene('s', ref, ok) == [], [f.line() for f in compare.compare_scene('s', ref, ok)]
        fails = compare.compare_scene('s', ref, bad, crops=Path(d) / 'crops')
        lines = [f.line() for f in fails]
        assert any(l.startswith('s: characters.lightness on final') for l in lines), lines
        assert any('final p99' in l and 'crop' in l for l in lines), lines
        crop = next(f.crop for f in fails if f.crop)
        from PIL import Image
        assert Image.open(crop).size == (128 * 3, 96)   # reference | result | difference of the worst tile


def test_a_missing_surface_is_a_coverage_number():
    a = scene_pic(2)
    m = np.zeros(a.shape[:2], bool)
    m[50:60, 20:70] = True
    with tempfile.TemporaryDirectory() as d:
        ref = folder(d, 'ref', a, {'surfaces': m})
        got = folder(d, 'got', a, {'surfaces': np.zeros_like(m)})
        lines = [f.line() for f in compare.compare_scene('grease', ref, got)]
        assert lines == ['grease: surfaces.coverage on final 0.0 (want %s within 0.004)' % round(float(m.mean()), 6)], lines


def test_formats_hdr_and_data():
    a = scene_pic(3)
    hdr = a.copy()
    hdr[..., :3] *= 6.0
    depth = np.linspace(0, 1, a.shape[0] * a.shape[1], dtype=np.float32).reshape(a.shape[0], a.shape[1], 1)
    with tempfile.TemporaryDirectory() as d:
        ref = folder(d, 'ref', a, passes={'lit': (hdr, 'RGBA16F'), 'depth': (depth, 'R32F')})
        same = folder(d, 'same', a, passes={'lit': (hdr * 1.002, 'RGBA16F'), 'depth': (depth + 1e-5, 'R32F')})
        off = folder(d, 'off', a, passes={'lit': (hdr * 1.6, 'RGBA16F'), 'depth': (depth * 0.9, 'R32F')})
        gone = folder(d, 'gone', a, passes={'lit': (hdr, 'RGBA16F')})
        assert metrics.read(ref / 'pass-lit.wbi').hdr and metrics.read(ref / 'pass-depth.wbi').kind == 'data'
        assert compare.compare_scene('s', ref, same) == []
        what = {f.what for f in compare.compare_scene('s', ref, off)}
        assert what == {'pass-lit', 'pass-depth'}, what
        assert [f.line() for f in compare.compare_scene('s', ref, gone)] == ['s: picture pass-depth missing (want present)']
    # packed formats read as their values
    v = np.array([[1023 | (512 << 10) | (0 << 20) | (3 << 30)]], '<u4').tobytes()
    assert np.allclose(metrics.decode('RGB10A2', 1, 1, v)[0, 0], [1, 512 / 1023, 0, 1])
    one = (15 << 6)                                       # 1.0 as an 11-bit float
    px = metrics.decode('RG11B10F', 1, 1, np.array([[one | (one << 11) | ((15 << 5) << 22)]], '<u4').tobytes())[0, 0]
    assert np.allclose(px, [1, 1, 1]), px
    bgra = metrics.decode('BGRA8', 1, 1, bytes([10, 20, 30, 255]))[0, 0] * 255
    assert np.allclose(bgra, [30, 20, 10, 255])


def test_thresholds_come_from_the_spread():
    with tempfile.TemporaryDirectory() as d:
        runs = [folder(d, 'run%d' % i, scene_pic(10 + i)) for i in range(3)]
        worst = compare.spread(runs)
        t = compare.thresholds_from_spread(worst)
        assert 0 < worst['final']['p99'] and t['final']['p99'] >= worst['final']['p99'] * 1.5 - 1e-6
        assert t['final']['ssim'] <= worst['final']['ssim']
        # a fourth run of the same noise is inside; a real change is not
        assert compare.compare_scene('s', runs[0], folder(d, 'again', scene_pic(99)), {'final': t['final']}) == []
        shifted = scene_pic(5)
        shifted[..., 0] = np.clip(shifted[..., 0] + 0.08, 0, 1)
        assert compare.compare_scene('s', runs[0], folder(d, 'shift', shifted), {'final': t['final']})


def test_structure_and_logs():
    ref = {'passes': ['shadow', 'gbuffer', 'ground', 'lighting', 'effects', 'compose'], 'draws': {'ground': 1, 'cone': 4, 'fx': 120},
           'counts': {'standins_hidden': 3}, 'hud': {'bg3': {'hotbar': [400, 980, 1120, 90]}}}
    want = {'passes_include': ['ground'], 'passes_order': ['gbuffer', 'ground', 'lighting'], 'draws': {'cone': {'min': 1}},
            'lock_hit_min': 0.98, 'frame_ms': {'p95': {'max': 20}},
            'same': {'order': True, 'counts': ['ground', 'cone', 'fx', 'standins_hidden'], 'count_tolerance': {'fx': 0.2}}}
    good = dict(ref, lock={'hits': 995, 'misses': 5}, frame_ms={'p95': 17.2}, draws={'ground': 1, 'cone': 4, 'fx': 131})
    assert checks.check_structure('s', want, good, ref) == []
    bad = dict(good, passes=['shadow', 'gbuffer', 'lighting', 'ground', 'effects', 'compose'], draws={'ground': 1, 'cone': 0, 'fx': 300},
               lock={'hits': 90, 'misses': 10}, hud={'bg3': {'hotbar': [400, 960, 1120, 90]}}, counts={'standins_hidden': 0})
    lines = sorted(f.line() for f in checks.check_structure('s', want, bad, ref))
    assert lines == ['s: counts standins_hidden 0 (want 3)',
                     's: draws cone 0 (want 4)',
                     's: draws cone 0 (want min 1)',
                     's: draws fx 300 (want 120 within 20 %)',
                     's: hud bg3.hotbar [400, 960, 1120, 90] (want [400, 980, 1120, 90] within 2 px)',
                     's: lock hit rate 0.9 (want >= 0.98)',
                     's: passes order gbuffer > lighting > ground (want gbuffer > ground > lighting)',
                     's: passes step 2 lighting (want ground)'], lines
    assert [f.line() for f in checks.check_structure('s', want, {}, None)][0] == 's: structure passes not measured (want measured)'
    # without same.order the passes are a set; counts the scene does not name are not compared
    loose = {'same': {}}
    assert checks.check_structure('s', loose, dict(ref, passes=list(reversed(ref['passes'])), draws={'fx': 9}), ref) == []
    lines = [f.line() for f in checks.check_structure('s', loose, dict(ref, passes=['ground', 'compose', 'void']), ref)]
    assert 's: passes shadow did not draw (want drew (as in the reference))' in lines and 's: passes void drew (want did not draw (as in the reference))' in lines, lines
    with tempfile.TemporaryDirectory() as d:
        (Path(d) / 'logs').mkdir()
        (Path(d) / 'logs/layer.log').write_text('wdepth: ready\nsurf: 3 drawn\nNO COLOUR TABLE\n')
        rules = [{'file': 'layer.log', 're': r'^wdepth: ready'}, {'file': 'layer.log', 're': 'NO COLOUR TABLE', 'max': 0},
                 {'file': 'layer.log', 're': 'cones drawn', 'min': 1}, {'file': 'coord.log', 're': 'x'}]
        lines = [f.line() for f in checks.check_logs('s', rules, d)]
        assert lines == ['s: log layer.log /NO COLOUR TABLE/ 1 lines (want none)', 's: log layer.log /cones drawn/ 0 lines (want 1 or more)',
                         's: log coord.log missing (want present)'], lines


DRIVER = '''#!/usr/bin/env python3
import json, shutil, sys
from pathlib import Path
src = Path(%r)
cmd = sys.argv[1]
if cmd == 'scene':
    name = json.loads(Path(sys.argv[2]).read_text())['name']
    shutil.copytree(src / name, sys.argv[3], dirs_exist_ok=True)
elif cmd == 'proof':
    Path(sys.argv[3], 'proof.json').write_text(json.dumps({'ok': sys.argv[2] != %r, 'why': 'no XP after the fight', 'numbers': {'xp': 0}}))
elif cmd == 'fps':
    Path(sys.argv[2], 'structure.json').write_text(json.dumps({'fps': %s, 'lock': {'hits': 990, 'misses': 10}}))
'''


def bench_with(d, fps=60.0, broken_proof='none', scene_px=None, on='mac'):
    """A reference tree, a fake driver that serves scene folders, an env; one live scene (bare-day)."""
    d = Path(d)
    a = scene_pic(4)
    st = {'passes': ['gbuffer', 'ground', 'compose'], 'lock': {'hits': 99, 'misses': 1}, 'frame_ms': {'p95': 17.0}}
    folder(d / 'ref/t2/bare-day', 'ref', a, structure=st, logs={'layer.log': 'wdepth: ready\n'})
    folder(d / 'served', 'bare-day', a if scene_px is None else scene_px, structure=st, logs={'layer.log': 'wdepth: ready\n'})
    drv = d / 'driver.py'
    drv.write_text(DRIVER % (str(d / 'served'), broken_proof, fps))
    drv.chmod(drv.stat().st_mode | stat.S_IXUSR)
    env = {'REF': str(d / 'ref'), 'WORK': str(d / 'work'), 'DRIVER': '%s %s' % (shlex.quote(sys.executable), shlex.quote(str(drv)))}
    said = []
    b = run.Bench(env, on, 'run', said.append)
    b.scenes = lambda tier, pattern='*': [s for s in [json.loads((run.SCENES / 'bare-day.json').read_text())] if tier in s['tiers']]
    b.t0 = lambda: None                                   # the repository's own tests are not this test's subject
    return b, said


def test_gate_prints_one_line_and_fails_closed():
    with tempfile.TemporaryDirectory() as d:
        b, said = bench_with(d)
        b.t1 = lambda pattern='*': None
        assert run.gate(b, 'mac') == 0 and said[-1] == 'GATE PASS mac', said
        assert (Path(d) / 'work/run/report.html').is_file() and (Path(d) / 'work/run/results.json').is_file()
    with tempfile.TemporaryDirectory() as d:              # no recordings, a slow frame rate, a failed proof, a changed picture
        dark = scene_pic(4)
        dark[..., :3] *= 0.7
        b, said = bench_with(d, fps=38.0, broken_proof='fight', scene_px=dark)
        assert run.gate(b, 'mac') == 1
        text = '\n'.join(said)
        assert said[-1].startswith('GATE FAIL mac: ') and 'GATE PASS' not in text
        for piece in ('FAIL T1 t1: recordings', 'FAIL T2 bare-day: final mean', 'FAIL T3 fight: proof result no XP after the fight (want ok)',
                      'FAIL T3 fps: fps mean 38.0 (want >= 45)'):
            assert piece in text, (piece, text)
        assert 'reference, result, difference' in (Path(d) / 'work/run/report.html').read_text()
    with tempfile.TemporaryDirectory() as d:              # no driver at all: every live check fails, nothing passes silently
        b, said = bench_with(d)
        b.env.pop('DRIVER')
        b.t1 = lambda pattern='*': None
        assert run.gate(b, 'mac') == 1 and 'DRIVER is not set' in '\n'.join(said)
    with tempfile.TemporaryDirectory() as d:              # Windows: within 10 % of Linux on the same PC
        b, said = bench_with(d, fps=52.0, on='win')
        b.t1 = lambda pattern='*': None
        (Path(d) / 'ref/fps-linux').mkdir()
        (Path(d) / 'ref/fps-linux/structure.json').write_text(json.dumps({'fps': 60.0}))
        assert run.gate(b, 'win') == 1 and 'FAIL T3 fps: fps mean 52.0 (want >= 54.0)' in '\n'.join(said)


def test_replay_taps_against_the_base_backend():
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        a = scene_pic(6)
        rec = d / 'ref/t1/grease'
        (rec / 'out-vulkan').mkdir(parents=True)
        (rec / 'frame.wbrec').write_bytes(b'WBREC1\0\0')
        (rec / 'scene.json').write_text('{}')
        metrics.write_wbi(rec / 'out-vulkan/000-wowbg3_wd_frag.wbi', a)
        metrics.write_wbi(rec / 'out-vulkan/001-wowbg3_compose_comp.wbi', a)
        replay = d / 'replay.py'
        replay.write_text('import pathlib, shutil, sys\nshutil.copytree(sys.argv[-2] + "/out-vulkan", sys.argv[-1], dirs_exist_ok=True)\n'
                          'if "--drop" in sys.argv: pathlib.Path(sys.argv[-1], "001-wowbg3_compose_comp.wbi").unlink()\n')
        b = run.Bench({'REF': str(d / 'ref'), 'WORK': str(d / 'work'), 'REPLAY': '%s %s' % (shlex.quote(sys.executable), shlex.quote(str(replay)))}, 'mac', 'r1', lambda s: None)
        b.t1()
        assert b.failures() == [], b.failures()
        said = []
        b = run.Bench({'REF': str(d / 'ref'), 'WORK': str(d / 'work'), 'REPLAY': '%s %s --drop' % (shlex.quote(sys.executable), shlex.quote(str(replay)))}, 'mac', 'r2', said.append)
        b.t1()
        assert said == ['FAIL T1 grease: tap 001-wowbg3_compose_comp missing (want present)'], said


def test_env_values_keep_inner_quotes():
    with tempfile.TemporaryDirectory() as d:
        f = Path(d) / 'e.env'
        f.write_text('A="/x y/ref"\nB=python3 "/x y/z.py"\nC=\'a "b"\'\nD=plain\n')
        env = run.read_env(f)
        assert env == {'A': '/x y/ref', 'B': 'python3 "/x y/z.py"', 'C': 'a "b"', 'D': 'plain'}, env


# A live step (setup.live, README "Live steps"): one of these, with its wait_s (default 20) and, for hold, s.
LIVE_OPTIONS = {'upscaler': {'off', 'fsr1', 'fsr2-quality', 'fsr2-balanced', 'fsr2-performance', 'fsr2-ultraperformance'},
                'shadows': {'low', 'medium', 'high', 'ultra'}, 'hdr': {'on', 'off'}}
LIVE = {
    'options': lambda o: bool(o) and all(k in LIVE_OPTIONS and v in LIVE_OPTIONS[k] for k, v in o.items()),
    'resolution': lambda r: len(r.split('x')) == 2 and all(v.isdigit() for v in r.split('x')),
    'window': lambda m: m in ('fullscreen', 'borderless', 'windowed'),
    'place': lambda p: isinstance(p, str) and bool(p.split()),
    'hold': lambda k: k == ['shift'],
}


def test_every_scene_file_is_well_formed():
    names = set()
    for p in sorted(run.SCENES.glob('*.json')):
        s = json.loads(p.read_text())
        assert s['name'] == p.stem and compare.scene_name_ok(s['name']), p
        assert s.get('title') and set(s.get('tiers', [2])) <= {1, 2}, p
        assert set(s) <= {'name', 'title', 'tiers', 'setup', 'capture', 'structure', 'logs', 'thresholds', 'skip_on', 'timeout_s', 'look',
                          'reference'}, (p, set(s))
        assert set(s['setup']) <= {'place', 'time', 'faction', 'party', 'camera', 'action', 'settle_s', 'options', 'hold',
                                   'display', 'words', 'live', 'why_place', 'wow_level'}, (p, s['setup'])
        assert s.get('reference', 'linux') in ('linux', 'own') and (s.get('reference') != 'own' or s.get('skip_on')), p
        if 'display' in s['setup']:
            w, h = (int(v) for v in s['setup']['display'].split('x'))
            assert 640 <= w <= 7680 and 360 <= h <= 4320, p
        for step in s['setup'].get('live', []):
            acts = set(step) & set(LIVE)
            assert len(acts) == 1 and set(step) <= set(LIVE) | {'wait_s', 's'}, (p, step)
            act = acts.pop()
            assert LIVE[act](step[act]), (p, step)
        for k, v in s['setup'].get('options', {}).items():     # at the start (BG3 restarted): fsr2 or a live option's value
            assert (k, v) == ('upscaler', 'fsr2') or v in LIVE_OPTIONS.get(k, ()), (p, k, v)
        if s['setup'].get('live'):     # a live scene runs longer than the 300 s a scene without a restart gets
            assert s.get('timeout_s', 0) >= 30 * len(s['setup']['live']) + 300, p
        for rule in s.get('logs', []):
            import re
            re.compile(rule['re'])
        names.add(s['name'])
    assert len(names) >= 30, len(names)


if __name__ == '__main__':
    for name, fn in list(globals().items()):
        if name.startswith('test_'):
            fn()
            print('ok', name)
