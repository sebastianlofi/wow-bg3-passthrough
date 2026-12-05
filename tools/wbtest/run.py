"""wbtest tiers and the gate.

Settings come from a private env file (KEY=VALUE lines; `--env FILE`, else $WBTEST_ENV, else wbtest.env next to the
references): nothing about a machine is in this repository. See README.md, "The env file".

  REF        the reference folder: REF/t1/<scene>/ (recordings with out-<backend>/), REF/t2/<scene>/, REF/thresholds.json
  WORK       where runs are written: WORK/<run>/t<tier>/<scene>/, report.html, results.json
  PYTHON     the python that runs the repository's tests (default: this one)
  T0_EXTRA   more T0 commands, separated by ' ;; ' (the cross-builds and shader builds of this machine)
  REPLAY     the wbreplay program of this system: REPLAY <recording folder> <out folder> writes the taps
  DRIVER     this system's live driver, a program with the sub-commands:
               start | stop                 the warm session (server, WoW side, BG3 from the fixture save)
               scene <scene.json> <out>     set the scene, capture, write the scene folder (compare.py's layout)
               prepare <scene.json>         (with DRIVER_PREPARE=1) BG3 brought to the state the scene needs first:
                                            started again for other options, a fight left over or a halted server;
                                            under PREPARE_LIMIT seconds (default 2400), so the scene's own limit
                                            (timeout_s, default 300) is the scene's work alone
  SCENE_LIMIT  a scene's own limit when its file names none (default 300 s)
               proof <name> <out>           a cold proof; writes <out>/proof.json {"ok": bool, "numbers": {}, "why": ""}
               fps <out>                    the frame-rate run; writes <out>/structure.json (fps, lock, frame_ms)
  ZIP        the built release folder the gate checks (release-contents tests take it)
  T2_PICTURES  judge (default) | report: a live scene's pictures against the reference's as failures, or as numbers
             only. Across systems (another GPU, size, pace) the structure is what is judged (crosscheck.py); the
             Windows line sets report.
"""
import fnmatch
import json
import os
import shlex
import subprocess
import sys
import time
from pathlib import Path

from . import checks, compare, crosscheck
from .compare import Failure

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
SCENES = HERE / 'scenes'


def matches(name, pattern):
    """A scene (or proof) name against --scenes: a glob, or several globs and names separated by commas
    ("party-*,room-day,zoom-near"), so a rerun takes exactly the scenes that failed."""
    return any(fnmatch.fnmatch(name, p.strip()) for p in pattern.split(',') if p.strip())
PROOFS = ('newgame', 'cleaninstall-offline', 'fight', 'saveload')
REPLAY_BASE = 'vulkan'       # the backend whose replay output is the reference of every other backend's


def split_cmd(cmd, windows=None):
    """A command line from the env file as a list. On Windows backslashes are path separators, not escapes, and a
    path may hold an apostrophe (Baldur's Gate 3): split by spaces outside quotes, backslashes kept."""
    if not (os.name == 'nt' if windows is None else windows):
        return shlex.split(cmd)
    # Double quotes anywhere; single quotes (shlex.quote's) where a word starts or right after a closing quote
    # (shlex.quote writes an apostrophe as '"'"'): elsewhere an apostrophe is a letter. Backslashes are kept.
    out, word, quote, started, closed = [], [], None, False, False
    for ch in cmd:
        if quote:
            if ch == quote:
                quote, closed = None, True
            else:
                word.append(ch)
            continue
        if ch == '"' or (ch == "'" and (closed or (not word and not started))):
            quote, started = ch, True
        elif ch.isspace():
            if word or started:
                out.append(''.join(word))
            word, started = [], False
        else:
            word.append(ch)
        closed = False
    if quote:
        raise ValueError('unclosed %s in %r' % (quote, cmd))
    if word or started:
        out.append(''.join(word))
    return out


def read_env(path):
    env = {}
    if path and Path(path).is_file():
        for line in Path(path).read_text().splitlines():
            line = line.strip()
            if line and not line.startswith('#') and '=' in line:
                k, v = line.split('=', 1)
                v = v.strip()
                if len(v) >= 2 and v[0] == v[-1] and v[0] in '"\'':     # one matching pair of outer quotes only
                    v = v[1:-1]
                env[k.strip()] = v
    return env


class Bench:
    def __init__(self, env, on, run_id=None, say=print):
        self.env, self.on, self.say = env, on, say
        self.ref = Path(env['REF']) if env.get('REF') else None
        self.work = Path(env.get('WORK') or (REPO / 'build/wbtest'))
        self.run_dir = self.work / (run_id or time.strftime('%Y%m%d-%H%M%S-') + on)
        self.results = []          # {"tier", "scene", "ok", "seconds", "failures": [...], "numbers": {...}}
        self.thresholds = compare.read_json(self.ref / 'thresholds.json', {}) if self.ref else {}
        self.builds = {}           # side -> what it ran (the driver's WBTEST-BUILD line; the reference's build file)

    # ---- bookkeeping ----
    def add(self, tier, scene, fails, numbers=None, seconds=0.0):
        self.results.append({'tier': tier, 'scene': scene, 'ok': not fails, 'seconds': round(seconds, 2),
                             'failures': [f.as_dict() for f in fails], 'numbers': numbers or {}})
        for f in fails:
            self.say('FAIL T%d %s' % (tier, f.line()))

    def failures(self):
        return [f for r in self.results for f in r['failures']]

    def save(self):
        self.run_dir.mkdir(parents=True, exist_ok=True)
        (self.run_dir / 'results.json').write_text(json.dumps({'on': self.on, 'builds': self.builds, 'results': self.results}, indent=1))
        from . import report
        report.write(self.run_dir / 'report.html', self.on, self.results, self.run_dir, self.builds)
        return self.run_dir / 'report.html'

    def sh(self, cmd, timeout=3600, cwd=None):
        """A command line (string or list); returns (code, the tail of its output)."""
        args = cmd if isinstance(cmd, list) else split_cmd(cmd)
        try:
            r = subprocess.run(args, cwd=str(cwd or REPO), capture_output=True, text=True, timeout=timeout, errors='replace')
            return r.returncode, (r.stdout + r.stderr)[-1500:]
        except subprocess.TimeoutExpired as e:
            # What the command said before it was stopped, so a timeout names where it was (always bytes here).
            said = b''.join(x for x in (e.stdout, e.stderr) if isinstance(x, bytes)).decode('utf-8', 'replace')
            return 124, 'timed out after %d s%s' % (timeout, ('; last said: ' + said[-1200:]) if said.strip() else '')
        except OSError as e:
            return 127, str(e)

    def scenes(self, tier, pattern='*'):
        out = []
        for p in sorted(SCENES.glob('*.json')):
            s = json.loads(p.read_text())
            if tier in s.get('tiers', [2]) and matches(s['name'], pattern) and self.on not in s.get('skip_on', []):
                out.append(s)
        return out

    def scene_thresholds(self, scene):
        t = dict(self.thresholds.get('*', {}))
        t.update(self.thresholds.get(scene['name'], {}))
        t.update(scene.get('thresholds', {}))
        return t

    # ---- T0: no game ----
    def t0(self):
        py = self.env.get('PYTHON') or sys.executable
        t = time.time()
        for test in sorted((REPO / 'tools').glob('test_*.py')) + sorted((HERE / 'tests').glob('test_*.py')):
            t1 = time.time()
            folder = self.env.get('ZIP') if test.name in ('test_release_sqlpack.py', 'test_release_mac.py', 'test_release_windows.py') else None
            if test.name == 'test_release_mac.py' and self.on != 'mac' or test.name == 'test_release_windows.py' and self.on != 'win':
                folder = None
            code, tail = self.sh([py, str(test)] + ([folder] if folder else []), timeout=600)
            skip = code != 0 and 'No module named' in tail and any(m in tail for m in ("'lupa'",))
            fails = [] if code == 0 or skip else [Failure(test.stem, 'test', 'exit', code, 0)]
            if fails:
                self.say('     ' + tail.strip().splitlines()[-1] if tail.strip() else '')
            self.add(0, test.stem + (' (skipped: no lupa)' if skip else ''), fails, {'tail': tail[-400:] if fails else ''}, time.time() - t1)
        for i, cmd in enumerate(c for c in self.env.get('T0_EXTRA', '').split(' ;; ') if c.strip()):
            t1 = time.time()
            code, tail = self.sh(cmd, timeout=1800)
            name = 'extra-%d %s' % (i + 1, cmd.strip()[:40])
            self.add(0, name, [] if code == 0 else [Failure(name, 'command', 'exit', code, 0)], {'tail': tail[-400:] if code else ''}, time.time() - t1)
        return time.time() - t

    # ---- T1: frame replay ----
    def t1(self, pattern='*'):
        if not self.ref or not (self.ref / 't1').is_dir():
            self.add(1, 'recordings', [Failure('t1', 'recordings', str(self.ref and self.ref / 't1'), 'missing', 'the Linux recordings')])
            return
        recs = sorted(p for p in (self.ref / 't1').iterdir() if (p / 'frame.wbrec').is_file() and matches(p.name, pattern))
        if not recs:
            self.add(1, 'recordings', [Failure('t1', 'recordings', str(self.ref / 't1'), 'none', 'at least one')])
        replay = self.env.get('REPLAY')
        backend = {'linux': 'vulkan', 'win': 'vulkan', 'mac': 'metal'}[self.on]
        for rec in recs:
            t = time.time()
            out = self.run_dir / 't1' / rec.name
            out.mkdir(parents=True, exist_ok=True)
            if not replay:
                self.add(1, rec.name, [Failure(rec.name, 'replay', 'REPLAY', 'not set in the env file', 'the wbreplay program')])
                continue
            code, tail = self.sh(split_cmd(replay) + [str(rec), str(out)], timeout=300)
            if code != 0:
                self.add(1, rec.name, [Failure(rec.name, 'replay', 'exit', '%d: %s' % (code, tail.strip().splitlines()[-1] if tail.strip() else ''), 0)], seconds=time.time() - t)
                continue
            # The reference of a replay is the base backend's replay of the same recording (on Linux, where the
            # recording was made); on Linux itself that is also held against what the live game produced.
            base = rec / ('out-' + REPLAY_BASE)
            scene = compare.read_json(rec / 'scene.json', {})
            nums, fails = {}, []
            if base.is_dir():
                fails += compare_taps(rec.name, base, out, self.scene_thresholds({'name': rec.name, 'thresholds': scene.get('thresholds', {})}),
                                      self.run_dir / 'crops', nums)
            elif not (self.on == 'linux' and (rec / 'live').is_dir()):
                fails.append(Failure(rec.name, 'reference', str(base), 'missing', 'the Linux replay of this recording'))
            if self.on == 'linux' and (rec / 'live').is_dir():
                live_nums = {}
                fails += compare_taps(rec.name + ' (live)', rec / 'live', out, self.scene_thresholds({'name': rec.name}), self.run_dir / 'crops', live_nums)
                nums['live'] = live_nums
            self.add(1, rec.name, fails, nums, time.time() - t)
            _ = backend

    # ---- T2: live scenes ----
    def driver(self, *args, timeout=1800):
        d = self.env.get('DRIVER')
        if not d:
            return 127, 'DRIVER is not set in the env file'
        return self.sh(split_cmd(d) + [str(a) for a in args], timeout=timeout)

    def t2(self, pattern='*', record=False, judge=True):
        """The live scenes through this system's driver. record: into REF/t2/<scene>/<record> (a Linux reference
        run). judge False: into this run's folder, held only to each scene's own rules, for `wbtest judge` to hold
        against the reference later (where the reference is: Windows cannot reach the Linux side's disk)."""
        scenes = self.scenes(2, pattern)
        if not scenes:
            self.add(2, 'scenes', [Failure('t2', 'scenes', pattern, 'none match', 'at least one')])
            return
        code, tail = self.driver('start')
        # What this system runs: the driver's last "WBTEST-BUILD {json}" line. A reference run keeps it beside the
        # recordings (REF/build-<run>.json), so a judgement names both sides' commits.
        found = [line[len('WBTEST-BUILD '):] for line in tail.splitlines() if line.startswith('WBTEST-BUILD ')]
        try:
            self.builds[self.on] = json.loads(found[-1]) if found else None
        except ValueError:
            self.builds[self.on] = None
        if record and self.ref and self.builds.get(self.on):
            self.ref.mkdir(parents=True, exist_ok=True)
            (self.ref / ('build-%s.json' % record)).write_text(json.dumps(self.builds[self.on], indent=1))
        if code != 0:
            self.add(2, 'session', [Failure('t2', 'driver start', 'exit', '%d: %s' % (code, tail.strip()[-200:]), 0)])
            return
        try:
            for s in scenes:
                t = time.time()
                out = (self.ref / 't2' / s['name'] / record) if record else self.run_dir / 't2' / s['name']
                out.mkdir(parents=True, exist_ok=True)
                # BG3 brought to the scene's state first, under its own limit: a restart (other options, a fight left
                # over, a halted server) is a New Game of minutes, the scene's own work is not.
                if self.env.get('DRIVER_PREPARE') == '1':
                    code, tail = self.driver('prepare', SCENES / (s['name'] + '.json'), timeout=int(self.env.get('PREPARE_LIMIT', 2400)))
                    if code != 0:
                        self.add(2, s['name'], [Failure(s['name'], 'driver prepare', 'exit', '%d: %s' % (code, tail.strip()[-300:]), 0)], seconds=time.time() - t)
                        continue
                # Without prepare a scene with other video options starts BG3 again inside the driver's scene step.
                limit = s.get('timeout_s', 2400 if s.get('setup', {}).get('options') and self.env.get('DRIVER_PREPARE') != '1' else int(self.env.get('SCENE_LIMIT', 300)))
                code, tail = self.driver('scene', SCENES / (s['name'] + '.json'), out, timeout=limit)
                if code != 0:
                    self.add(2, s['name'], [Failure(s['name'], 'driver scene', 'exit', '%d: %s' % (code, tail.strip()[-300:]), 0)], seconds=time.time() - t)
                    continue
                if record or not judge:
                    # A reference run is held only to the scene's own rules (structure, logs), not to a reference.
                    self.add(2, s['name'], checks.check_scene_structure(s['name'], s, None, out), seconds=time.time() - t)
                    continue
                self.add(2, s['name'], *self.judge(s, out), seconds=time.time() - t)
        finally:
            code, tail = self.driver('stop')
            if code != 0:
                self.add(2, 'session', [Failure('t2', 'driver stop', 'exit', '%d: %s' % (code, tail.strip()[-200:]), 0)])

    def judge(self, s, out):
        ref = self.ref / 't2' / s['name'] / 'ref' if self.ref else None
        nums = {}
        if s.get('reference') == 'own':
            # No Linux side has it (HDR): held to the scene's own rules, its pictures listed only.
            nums['reference'] = 'none: the scene\'s own rules only'
            return checks.check_scene_structure(s['name'], s, None, out), nums
        if not ref or not ref.is_dir():
            return [Failure(s['name'], 'reference', str(ref), 'missing', 'the Linux reference of this scene')], nums
        pics = compare.compare_scene(s['name'], ref, out, self.scene_thresholds(s), self.run_dir / 'crops', nums)
        if self.env.get('T2_PICTURES', 'judge') == 'report':
            # Pictures as numbers only: a missing reference is still a failure, a difference is not.
            nums['pictures_not_judged'] = [f.line() for f in pics if f.what not in ('reference',)]
            pics = [f for f in pics if f.what == 'reference']
        fails = pics + checks.check_scene_structure(s['name'], s, ref, out)
        rs, gs = compare.read_json(ref / 'structure.json'), compare.read_json(out / 'structure.json')
        if rs is not None and gs is not None:
            tol, source = self.structure_tolerances(s['name'])
            snums = {'tolerances_from': source}
            fails += crosscheck.check(s['name'], rs, gs, tol, snums)
            nums['structure'] = snums
        fails += crosscheck.compose_words(s['name'], compare.read_json(ref / 'scene-run.json'), compare.read_json(out / 'scene-run.json'))
        return fails, nums

    def structure_tolerances(self, name):
        """The cross-system tolerances of one scene: thresholds.json's _structure entry, else the spread of the
        Linux runs beside the reference, else the floors (crosscheck.py)."""
        t = self.thresholds.get('_structure', {}).get(name)
        if t:
            return t, 'thresholds.json'
        runs = [compare.read_json(self.ref / 't2' / name / r / 'structure.json') for r in ('ref', 'run1', 'run2', 'run3')] if self.ref else []
        runs = [r for r in runs if r]
        if len(runs) >= 2:
            return crosscheck.tolerances(crosscheck.spread(runs)), 'spread of %d Linux runs' % len(runs)
        return {}, 'floors (fewer than two Linux runs)'

    def rejudge(self, run_dir, pattern='*'):
        """A recorded run's live scenes (RUN/t2/<scene>/, from `run --tier 2 --no-judge` on another machine)
        against the reference, offline."""
        t2 = Path(run_dir) / 't2'
        ran = (compare.read_json(Path(run_dir) / 'results.json', {}) or {}).get('builds') or {}
        self.builds = {'reference (linux)': compare.read_json(self.ref / 'build-ref.json') if self.ref else None,
                       'run (%s)' % self.on: ran.get(self.on)}
        # What the driver itself could not do on that machine (a scene with no step yet, a start that failed) stays a
        # failure here, with the reason the driver gave there.
        driver = {}
        for r in (compare.read_json(Path(run_dir) / 'results.json', {}) or {}).get('results', []):
            for f in r.get('failures', []):
                if r.get('tier') == 2 and f.get('what', '').startswith('driver'):
                    driver.setdefault(r['scene'], []).append(Failure(f['scene'], f['what'], f['where'], f['got'], f['want']))
        for name in sorted(driver):
            if name == 'session' or not (t2 / name / 'structure.json').is_file():
                self.add(2, name, driver[name])
        found = sorted(p for p in t2.iterdir() if p.is_dir() and matches(p.name, pattern)) if t2.is_dir() else []
        if not found:
            self.add(2, 'scenes', [Failure('t2', 'recorded scenes', str(t2), 'none', 'at least one scene folder')])
            return
        for out in found:
            f = SCENES / (out.name + '.json')
            if not f.is_file():
                self.add(2, out.name, [Failure(out.name, 'scene', str(f), 'missing', 'a scene file of this name')])
                continue
            s = json.loads(f.read_text())
            t = time.time()
            if not (out / 'structure.json').is_file():
                if s['name'] not in driver:
                    self.add(2, s['name'], [Failure(s['name'], 'structure', 'structure.json', 'missing', 'written by the driver')])
                continue
            fails, nums = self.judge(s, out)
            self.add(2, s['name'], driver.get(s['name'], []) + fails, nums, seconds=time.time() - t)

    # ---- T3: the cold proofs ----
    def t3(self, pattern='*'):
        for name in PROOFS:
            if not matches(name, pattern):
                continue
            t = time.time()
            out = self.run_dir / 't3' / name
            out.mkdir(parents=True, exist_ok=True)
            code, tail = self.driver('proof', name, out, timeout=3600)
            proof = compare.read_json(out / 'proof.json')
            fails = []
            if code != 0 or not proof:
                fails.append(Failure(name, 'proof', 'exit', '%d: %s' % (code, tail.strip()[-200:]), 'proof.json with ok true'))
            elif not proof.get('ok'):
                fails.append(Failure(name, 'proof', 'result', proof.get('why', 'not ok'), 'ok'))
            self.add(3, name, fails, (proof or {}).get('numbers', {}), time.time() - t)

    # ---- frame rate (the gate's own check) ----
    def fps(self, rule):
        t = time.time()
        out = self.run_dir / 'fps'
        out.mkdir(parents=True, exist_ok=True)
        code, tail = self.driver('fps', out, timeout=1800)
        got = compare.read_json(out / 'structure.json')
        if code != 0 or got is None:
            self.add(3, 'fps', [Failure('fps', 'driver fps', 'exit', '%d: %s' % (code, tail.strip()[-200:]), 'structure.json')], seconds=time.time() - t)
            return
        want = dict(rule)
        if 'fps_share_of_linux' in want:            # Windows: within 10 % of Linux on the same PC
            ref = compare.read_json(self.ref / 'fps-linux/structure.json') if self.ref else None
            if not ref or 'fps' not in ref:
                self.add(3, 'fps', [Failure('fps', 'reference', 'fps-linux/structure.json', 'missing', 'Linux\'s frame rate on this PC')], seconds=time.time() - t)
                return
            want['fps_min'] = round(ref['fps'] * want.pop('fps_share_of_linux'), 2)
        self.add(3, 'fps', checks.check_structure('fps', want, got), got, time.time() - t)


def compare_taps(name, ref_dir, got_dir, thresholds, crops, numbers):
    """Two tap folders (NNN-<shader>.wbi each): every tap of the reference against the same tap of the result."""
    fails = []
    refs = {p.stem: p for p in sorted(Path(ref_dir).glob('*.wbi'))}
    gots = {p.stem: p for p in sorted(Path(got_dir).glob('*.wbi'))}
    if not refs:
        return [Failure(name, 'reference', str(ref_dir), 'no taps', 'the taps of this recording')]
    from . import metrics, spvnames
    names = spvnames.table()
    for tap, rp in refs.items():
        if tap not in gots:
            fails.append(Failure(name, 'tap', tap, 'missing', 'present'))
            continue
        try:
            r, g = metrics.read(rp), metrics.read(gots[tap])
        except (ValueError, OSError) as e:
            fails.append(Failure(name, 'tap', tap, 'unreadable: %s' % e, 'readable'))
            continue
        kind = 'picture' if r.kind == 'colour' else 'data'
        shader = tap.split('-', 1)[1] if '-' in tap else tap
        shader = names.get(shader, shader)                # thresholds are written by the shader's name
        lim = dict(compare.limits(thresholds, shader, kind))
        lim.update((thresholds or {}).get(tap, {}))
        m, d = metrics.difference(r, g, (thresholds or {}).get('tol', compare.DEFAULT['tol']) if kind == 'picture' else compare.DEFAULT['data_tol'])
        numbers[tap] = m
        if 'error' in m:
            fails.append(Failure(name, 'tap', tap, m['error'], "the reference's"))
            continue
        bad = [(k, m[k], '<= %s' % lim[k]) for k in ('mean', 'p99', 'over') if m[k] > lim[k]]
        if 'ssim' in m and m['ssim'] < lim.get('ssim', 0):
            bad.append(('ssim', m['ssim'], '>= %s' % lim['ssim']))
        crop = None
        if bad and crops:
            Path(crops).mkdir(parents=True, exist_ok=True)
            crop = str(Path(crops) / ('%s-%s.png' % (name.replace(' ', '').replace('(', '-').replace(')', ''), tap)))
            metrics.write_crop(crop, r, g, d)
        fails += [Failure(name, tap, k, v, want, crop) for k, v, want in bad]
    for tap in gots:
        if tap not in refs:
            fails.append(Failure(name, 'tap', tap, 'present', 'absent (not in the reference)'))
    return fails


# ---- the gate: one printed line ----
GATES = {
    # Linux: the ports branch against the references recorded from the release line. No frame-rate rule of its own:
    # its frame times are in every scene's structure checks.
    'linux': {'tiers': (0, 1, 2, 3), 'fps': None},
    'mac': {'tiers': (0, 1, 2, 3), 'fps': {'fps_min': 45, 'lock_hit_min': 0.98}},        # 3440x1440 output, FSR on
    'win': {'tiers': (0, 1, 2, 3), 'fps': {'fps_share_of_linux': 0.9}},
}


def gate(bench, line):
    g = GATES[line]
    if 0 in g['tiers']:
        bench.t0()
    if 1 in g['tiers']:
        bench.t1()
    if 2 in g['tiers']:
        bench.t2()
    if 3 in g['tiers']:
        bench.t3()
    if g['fps']:
        bench.fps(g['fps'])
    report = bench.save()
    fails = bench.failures()
    ran = {t: sum(1 for r in bench.results if r['tier'] == t) for t in (0, 1, 2, 3)}
    bench.say('checks: T0 %d, T1 %d, T2 %d, T3 %d; report %s' % (ran[0], ran[1], ran[2], ran[3], report))
    if fails:
        bench.say('GATE FAIL %s: %d failing checks' % (line, len(fails)))
        return 1
    bench.say('GATE PASS %s' % line)
    return 0


def find_env(arg):
    return arg or os.environ.get('WBTEST_ENV') or str(REPO / 'build/wbtest.env')
