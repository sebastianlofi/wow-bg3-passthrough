#!/usr/bin/env python3
"""wbtest's cross-system checks: layer.log as structure.json (layerlog.py), one system's structure against the Linux
reference's (crosscheck.py), a run recorded on one machine judged on another (`wbtest judge`), and the env file's
command lines with Windows paths. Standard library only: no game, no pictures."""
import json
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1]))
from wbtest import checks, crosscheck, layerlog, run  # noqa: E402


def periodic(n, frames=300, scale=1.0, refused=0, no_frame=0, wow=42.5, figures=2, fps=60.0):
    """n rounds of the layer's periodic lines as it writes them (running totals grow, counts per round do not)."""
    out = []
    for i in range(1, n + 1):
        f = int(frames * scale) * i
        out += [
            'compose: %d frames (GPU, 0.400 ms of GPU time each, max 0.90), %d skipped, ui yes (final pass, 1 changes), '
            'wow %.1f%% of pixels, WoW frame 1920x1080, layouts d1 u1' % (f, 2, wow),
            'ground: %d G-buffer passes, %d drawn (812 of 900 WoW triangles; 0 loads), 0 without BG3\'s camera'
            % (int(frames * scale), int(frames * scale)),
            'wdepth: %d draws, %d without a WoW frame, 0 without its camera' % (f, no_frame * i),
            'surf: %d injections (%d idle: no surface drawn lately), 0 albedo passes (0.00 ms GPU), 0 decal copies, '
            '0 forward copies' % (int(frames * scale), int(frames * scale)),
            'wdpost: %d passes, %d refused (on wdbloom\'s mask)' % (f, refused * i),
            'wdpostcas: %d runs, 0 refused' % f,
            'fxbg: %d feeds, 0 refused, 0 without a WoW frame' % f,
            'shade: %d figures (deepest level 1.0, first at -1.0 2.0 3.0), %d shadow passes with a kept character' % (figures, 4 * f),
            'wdlock: %d frames, %d on the very camera, %d late, 0 presents with no camera yet; wait mean 0' % (f, f - i, i),
            'pace: %.1f presents/s, interval ms mean 16.67 p50 16.67 p95 17.36 max 30.52 (1 over 20); ticks/present 0.00' % fps,
            'perf: per present (ms, 300 presents): layer 0.2 (max 0.4)',
        ]
    return out


def test_layer_log_as_structure():
    st = layerlog.structure(periodic(3))
    assert st['passes'] == ['compose', 'ground', 'wdepth', 'wdpost', 'wdpostcas', 'fxbg', 'shade', 'wdlock'], st['passes']
    c = st['counts']
    assert c['compose.frames'] == 600 and c['ground.drawn'] == 900 and c['compose.wow_percent'] == 42.5, c   # running: last-first
    assert c['shade.figures'] == 2 and c['surf.injections'] == 900 and 'surf' not in st['passes'], c         # surf: no copy, no pass
    assert st['lock'] == {'hits': 598, 'misses': 2} and st['fps'] == 60.0 and st['frame_ms']['p95'] == 17.36, st
    one = layerlog.structure(periodic(1))
    assert 'compose.frames' not in one['counts'] and 'compose' not in one['passes'], one                     # one line: no count
    assert one['counts']['ground.drawn'] == 300 and one['passes'] == ['ground'], one
    # What a driver waits for before its frame: every running total seen once (the counts per round need one line).
    short = layerlog.short_of_two(periodic(1))
    assert short == ['compose', 'wdepth', 'wdpost', 'wdpostcas', 'fxbg', 'shade', 'wdlock'], short
    assert layerlog.short_of_two(periodic(2)) == [] and layerlog.short_of_two([]) == ['compose']
    slow = periodic(2) + ['shade: 2 figures (deepest level 1.0), 9000 shadow passes with a kept character, 400 with discs '
                          '(1600 discs), 0 refused']
    assert layerlog.short_of_two(slow) == ['shade_discs'], layerlog.short_of_two(slow)   # the disc counts' first line


def test_other_pace_is_the_same_scene_and_errors_are_not():
    ref = layerlog.structure(periodic(4))
    ref['counts'].update(standins=3, standins_hidden=3, compose_line=24, bg3_crash=0)
    win = layerlog.structure(periodic(3, scale=0.5, fps=144.0))       # another pace, fewer lines in the window
    win['counts'].update(standins=3, standins_hidden=3, compose_line=24, bg3_crash=0)
    nums = {}
    fails = crosscheck.check('bare-day', ref, win, {}, nums)
    assert fails == [], [f.line() for f in fails]
    assert nums['system']['fps'] == {'ref': 60.0, 'got': 144.0} and nums['system']['compose.frames'] == {'ref': 900, 'got': 300}, nums['system']
    assert nums['judged']['wdpost.per_frame'] == {'ref': 1.0, 'got': 1.0, 'tol': 0.05, 'class': 'share', 'ok': True}, nums['judged']
    # refused post passes and frames without WoW's picture: errors above the reference fail; below it they do not
    bad = layerlog.structure(periodic(3, refused=60, no_frame=150))
    bad['counts'].update(standins=2, standins_hidden=3, compose_line=24, bg3_crash=1)
    lines = [f.line() for f in crosscheck.check('bare-day', ref, bad, {})]
    for piece in ('structure wdpost.refused_share 0.2 (want <= 0.01)', 'structure wdepth.no_wow_frame_share 0.5 (want <= 0.02)',
                  'structure standins 2 (want 3)', 'structure bg3_crash 1 (want <= 0)'):
        assert any(piece in x for x in lines), (piece, lines)
    assert not any('wdpost.refused_share' in x for x in (f.line() for f in crosscheck.check('s', bad, ref, {})))
    # a line the layer never wrote on this system is a failure by name, never a pass
    gone = layerlog.structure([x for x in periodic(3) if not x.startswith('fxbg:')])
    gone['counts'].update(standins=3, standins_hidden=3, compose_line=24, bg3_crash=0)
    lines = [f.line() for f in crosscheck.check('s', ref, gone, {})]
    assert 's: structure fxbg.per_frame not measured (want 1.0)' in lines, lines


def test_tolerances_come_from_the_linux_spread():
    runs = [layerlog.structure(periodic(3, wow=w)) for w in (40.0, 44.0, 41.0)]
    worst = crosscheck.spread(runs)
    assert worst['compose.wow_percent'] == 4.0 and worst['wdpost.per_frame'] == 0.0, worst
    tol = crosscheck.tolerances(worst)
    assert tol['compose.wow_percent'] == 6.0 and tol['wdpost.per_frame'] == 0.05, tol      # spread x 1.5; the floor
    got = layerlog.structure(periodic(3, wow=46.0))
    assert crosscheck.check('s', runs[0], got, tol) == []
    assert [f.line() for f in crosscheck.check('s', runs[0], got, {})] == ['s: structure compose.wow_percent 46.0 (want 40.0 within 3.0)']


def scene_folder(d, structure, logs=''):
    d.mkdir(parents=True, exist_ok=True)
    (d / 'logs').mkdir(exist_ok=True)
    (d / 'structure.json').write_text(json.dumps(structure))
    (d / 'logs' / 'layer.log').write_text(logs)
    return d


def test_a_run_from_windows_judged_where_the_reference_is():
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        for r, w in (('ref', 40.0), ('run1', 43.0)):
            st = layerlog.structure(periodic(4, wow=w))
            st['counts'].update(compose_line=24)
            scene_folder(d / 'ref/t2/bare-day' / r, st)
        win = layerlog.structure(periodic(3, scale=0.5, fps=144.0, wow=44.0))
        win['counts'].update(compose_line=24)
        rundir = d / 'win-run'
        scene_folder(rundir / 't2/bare-day', win)
        (rundir / 't2/camp').mkdir(parents=True)          # the driver had no step for it on Windows
        (rundir / 'results.json').write_text(json.dumps({'on': 'win', 'results': [
            {'tier': 2, 'scene': 'camp', 'ok': False, 'failures': [{'scene': 'camp', 'what': 'driver scene', 'where': 'exit',
                                                                  'got': '1: driver: action camp: no step yet', 'want': 0, 'crop': None}]},
            {'tier': 2, 'scene': 'bare-day', 'ok': True, 'failures': []}]}))
        said = []
        b = run.Bench({'REF': str(d / 'ref'), 'WORK': str(d / 'work'), 'T2_PICTURES': 'report'}, 'win', 'j', said.append)
        (d / 'ref/build-ref.json').write_text(json.dumps({'commit': 'abc1234', 'zip': 'WOW-BG3-x.zip'}))
        (rundir / 'results.json').write_text(json.dumps(dict(json.loads((rundir / 'results.json').read_text()),
                                                             builds={'win': {'commit': 'abc1234', 'system': 'win'}})))
        b.rejudge(rundir)
        b.save()
        page = (d / 'work/j/report.html').read_text()
        assert 'Builds' in page and page.count('abc1234') == 2, page[:2000]
        res = {r['scene']: r for r in b.results}
        assert res['bare-day']['ok'], res['bare-day']
        assert res['bare-day']['numbers']['structure']['tolerances_from'] == 'spread of 2 Linux runs', res['bare-day']['numbers']
        assert not res['camp']['ok'] and 'no step yet' in said[0], said
        # the same run with a pass that did not draw on Windows
        win['passes'].remove('fxbg')
        scene_folder(rundir / 't2/bare-day', win)
        said = []
        b = run.Bench({'REF': str(d / 'ref'), 'WORK': str(d / 'work')}, 'win', 'j2', said.append)
        b.rejudge(rundir, 'bare-*')
        assert 'FAIL T2 bare-day: passes fxbg did not draw (want drew (as in the reference))' in said, said
        b.save()
        assert (d / 'work/j2/results.json').is_file()


def test_the_compose_line_by_feature():
    ref = {'compose': 'compose auto ground surf wdepth wdpost wdpostcas wdevref=11.7'}
    got = {'compose': 'compose auto ground wdepth wdpost wdpostcas wdevref=12.0 wdwlit'}
    assert [f.line() for f in crosscheck.compose_words('s', ref, got)] == \
        ["s: compose features +wdevref=12.0 +wdwlit -surf -wdevref=11.7 (want the reference's line)"]
    assert crosscheck.compose_words('s', ref, dict(ref)) == [] and crosscheck.compose_words('s', ref, {}) == []


def test_a_reference_run_keeps_what_it_ran():
    import shlex
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        drv = d / 'driver.py'
        drv.write_text('import json, sys, pathlib\n'
                       'if sys.argv[1] == "start": print("loading"); print("WBTEST-BUILD " + json.dumps({"commit": "ce66dbc", "system": "linux"}))\n'
                       'if sys.argv[1] == "scene": pathlib.Path(sys.argv[3], "logs").mkdir(exist_ok=True); pathlib.Path(sys.argv[3], "logs", "layer.log").write_text("ok\\n"); pathlib.Path(sys.argv[3], "structure.json").write_text(json.dumps({"passes": ["ground", "compose"], "lock": {"hits": 99, "misses": 0}}))\n')
        b = run.Bench({'REF': str(d / 'ref'), 'WORK': str(d / 'work'), 'DRIVER': '%s %s' % (shlex.quote(sys.executable), shlex.quote(str(drv)))},
                      'linux', 'rec', lambda s: None)
        b.scenes = lambda tier, pattern='*': [json.loads((run.SCENES / 'bare-day.json').read_text())]
        b.t2(record='ref')
        assert b.failures() == [], b.failures()
        assert json.loads((d / 'ref/build-ref.json').read_text())['commit'] == 'ce66dbc'
        b.save()
        assert json.loads((d / 'work/rec/results.json').read_text())['builds']['linux']['commit'] == 'ce66dbc'


def test_command_lines_with_windows_paths():
    py = r'"D:\Games\Larian Studios\Baldur' + "'" + r's Gate 3\Mods\WOW-BG3\python\python.exe"'
    got = run.split_cmd(py + r' D:\bench\driver.py', windows=True)
    assert got == [py[1:-1], r'D:\bench\driver.py'], got
    assert run.split_cmd('python3 "/a b/c.py" x', windows=False) == ['python3', '/a b/c.py', 'x']
    q = run.split_cmd("'C:\\Users\\x y\\python.exe' 'C:\\t\\driver.py' --a=Baldur's", windows=True)     # shlex.quote's form
    assert q == ['C:\\Users\\x y\\python.exe', 'C:\\t\\driver.py', "--a=Baldur's"], q
    import shlex
    path = "D:\\Games\\Larian Studios\\Baldur's Gate 3\\python.exe"
    assert run.split_cmd('%s %s' % (shlex.quote(path), shlex.quote('C:\\t\\d.py')), windows=True) == [path, 'C:\\t\\d.py']


def test_scene_rules_still_hold_on_every_system():
    win = layerlog.structure(periodic(3))
    win['lock'] = {'hits': 50, 'misses': 50}
    lines = [f.line() for f in checks.check_structure('s', {'passes_include': ['ground', 'surf'], 'lock_hit_min': 0.98}, win)]
    assert lines == ['s: passes surf did not run (want ran)', 's: lock hit rate 0.5 (want >= 0.98)'], lines


def fault_lines(no_fb=0, refused=0, retire=0, waits=(2.5, 3.5), sizes=()):
    """The lines the video-settings faults show by (2026-11-26 research), in the layer's own words."""
    out = []
    for i, wait in enumerate(waits, 1):
        out += ['ground: 300 G-buffer passes, %d drawn (812 of 900 WoW triangles; 0 loads), 0 without BG3\'s camera, 0 with one '
                'bound elsewhere (0 binds, 0 unmapped, 0 rejected), 0 without triangles, %d without a framebuffer; GPU 0.1 ms each'
                % (300 - no_fb, no_fb),
                'wdbloom: %d masks, %d cuts, %d refused' % (600 * i, 590 * i, refused * i),
                'shade: 4 figures (deepest level 0.20, first at 1.0 2.0 3.0), %d shadow passes with a kept character (4 views '
                'read, 0 passes without a known layout), %d with discs (%d discs), 0 refused' % (40 * i, 30 * i, 90 * i),
                'wdlock: %d frames, %d on the very camera, 0 late, 0 presents with no camera yet; wait mean %.2f ms max %.2f ms; '
                'deadline 33.0 ms' % (300 * i, 300 * i, wait, wait * 4)]
    out += ['fxbg: no room to retire an image: it is kept (a leak, not a fault)'] * retire
    out += ["roles: BG3's scene is %s (the screen 3440x1440)%s" % (z, ': BG3 upscales it' if z != '3440x1440' else '') for z in sizes]
    return out


def test_video_settings_faults_counted_and_judged():
    sizes = ('2293x960', '2023x847', '1720x720', '3440x1440')
    ref = layerlog.structure(periodic(3) + fault_lines(sizes=sizes))
    c = ref['counts']
    assert c['ground.no_framebuffer'] == 0 and c['wdbloom.refused'] == 0 and c['shade.disc_passes'] == 30, c
    assert c['wdlock.wait_mean'] == 3.0 and c['wdlock.wait_max'] == 14.0 and c['roles.scene_sizes'] == 4, c
    assert ref['said']['scene_sizes'] == list(sizes) and 'wdbloom' not in ref['passes'], ref      # no new pass: old refs hold
    # the shade line since 2026-12-03 names the passes drawn on a layer's last view inside the brackets
    new = layerlog.structure(periodic(3) + [l.replace('discs), 0 refused', "discs, 7 passes on the layer's last view), 0 refused")
                                             for l in fault_lines(sizes=sizes)])
    assert new['counts']['shade.disc_passes'] == 30 and new['counts']['shade.refused'] == 0, new['counts']
    # The Mac's 11-21 session: 86 of 300 ground passes without a framebuffer, bloom masks refused, an image leaked
    mac = layerlog.structure(periodic(3) + fault_lines(no_fb=86, refused=195, retire=1, waits=(30.0, 40.0), sizes=sizes))
    lines = sorted(f.line() for f in crosscheck.check('live-upscale-3440', ref, mac))
    for want in ('ground.no_framebuffer_share', 'wdbloom.refused_share', 'fxbg.retire_full', 'wdlock.wait_mean'):
        assert any(want in l for l in lines), (want, lines)
    assert not any('shade.discs_per_pass' in l for l in lines), lines
    # A reference recorded before these lines judges nothing of them
    old = layerlog.structure(periodic(3))
    for k in [k for k in old['counts'] if k.startswith(('fxbg.retire', 'compose.not', 'wdexp', 'roles', 'swapchains'))]:
        del old['counts'][k]
    late = layerlog.structure(periodic(3) + fault_lines(retire=1)[-1:])
    assert late['counts']['fxbg.retire_full'] == 1 and not crosscheck.check('s', old, late), [f.line() for f in crosscheck.check('s', old, late)]
    # The scene's own rules: four scene sizes or the switches did not happen; a fault line at all fails
    scene = json.loads((run.SCENES / 'live-upscale-3440.json').read_text())
    got = [f.line() for f in checks.check_structure('live-upscale-3440', scene['structure'], mac)]
    assert any('ground.no_framebuffer' in l for l in got) and any('fxbg.retire_full' in l for l in got), got
    one = layerlog.structure(periodic(3) + fault_lines(sizes=sizes[:1]))
    got = [f.line() for f in checks.check_structure('live-upscale-3440', scene['structure'], one)]
    assert any('roles.scene_sizes' in l for l in got), got


def test_a_scene_no_linux_side_has_is_held_to_its_own_rules():
    scene = json.loads((run.SCENES / 'hdr-live.json').read_text())
    assert scene['reference'] == 'own' and 'linux' in scene['skip_on']
    with tempfile.TemporaryDirectory() as d:
        out = Path(d) / 'hdr-live'
        (out / 'logs').mkdir(parents=True)
        (out / 'logs' / 'layer.log').write_text('\n'.join(periodic(3)) + '\n')
        bench = run.Bench.__new__(run.Bench)
        bench.ref = Path(d) / 'no-ref'
        bad = layerlog.structure(periodic(3) + fault_lines() + ["compose: WoW's picture not composited: BG3 presents a format neither path takes"])
        (out / 'structure.json').write_text(json.dumps(bad))
        fails, nums = bench.judge(scene, out)
        assert nums['reference'].startswith('none') and [f for f in fails if 'compose.not_composited' in f.line()], [f.line() for f in fails]
        (out / 'structure.json').write_text(json.dumps(layerlog.structure(periodic(3) + fault_lines())))
        fails, _ = bench.judge(scene, out)
        assert not fails, [f.line() for f in fails]



def test_scenes_by_list():
    """--scenes takes a glob or a comma list of globs and names: a rerun of exactly the scenes that failed."""
    assert run.matches('party-night', 'party-*,room-day') and run.matches('room-day', 'party-*, room-day')
    assert not run.matches('room-night', 'party-*,room-day') and run.matches('zoom-near', '*') and not run.matches('x', ',')
    want = ['fight-standins', 'party-night', 'party-shade', 'party-sun', 'preview-destination', 'preview-trade', 'room-day',
            'room-night', 'shadows-ultra', 'zoom-far-orbit', 'zoom-near']
    got = sorted(p.stem for p in run.SCENES.glob('*.json') if run.matches(p.stem, ','.join(want)))
    assert got == want, got


def test_prepare_before_each_scene_and_a_timeout_says_where():
    """DRIVER_PREPARE=1: `prepare SCENE.json` before each scene under its own limit (a restart is not the scene's own
    work); a failed prepare fails that scene by name. A step stopped by its limit keeps the tail of what it said."""
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        calls = d / 'calls.txt'
        fake = d / 'driver.py'
        fake.write_text('import sys\nopen(%r, "a").write(" ".join(a.rsplit("/", 1)[-1] for a in sys.argv[1:3]) + "\\n")\n'
                        'sys.exit(3 if sys.argv[1] == "prepare" and "bare-dusk" in sys.argv[2] else 1 if sys.argv[1] == "scene" else 0)\n' % str(calls))
        said = []
        bench = run.Bench({'DRIVER': '%s %s' % (sys.executable, fake), 'DRIVER_PREPARE': '1', 'WORK': str(d / 'work')}, 'mac', 'r1', say=said.append)
        bench.t2('bare-dawn,bare-dusk', judge=False)
        assert calls.read_text().split('\n')[:5] == ['start', 'prepare bare-dawn.json', 'scene bare-dawn.json', 'prepare bare-dusk.json', 'stop'], calls.read_text()
        assert any(x.startswith('FAIL T2 bare-dusk: driver prepare exit 3') for x in said), said
        code, tail = bench.sh([sys.executable, '-c', 'import time; print("in the fight step", flush=True); time.sleep(5)'], timeout=1)
        assert code == 124 and tail.startswith('timed out after 1 s; last said: in the fight step'), tail

if __name__ == '__main__':
    for name, fn in list(globals().items()):
        if name.startswith('test_'):
            fn()
            print('ok', name)
