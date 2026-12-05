"""wbtest: the test bench of WOW-BG3, the same command on Linux, macOS and Windows.

  python3 tools/wbtest run --tier N [--on linux|mac|win] [--scenes GLOBS]   one tier: 0 tests and builds, 1 frame
                                                                           replay, 2 live scenes, 3 cold proofs
  python3 tools/wbtest run --tier 2 --no-judge  live scenes held to their own rules only; the folder for `judge`
  python3 tools/wbtest judge RUN_DIR [--on win] [--scenes GLOB]   a recorded run's live scenes against REF (offline,
                                               wherever the Linux reference is); structure across systems: crosscheck.py
  python3 tools/wbtest gate linux|mac|win      every check of that line; prints "GATE PASS <line>" or the failing lines
  python3 tools/wbtest record t2 [--as ref|run1|run2|run3] [--scenes GLOB]  (Linux) live scenes into REF/t2/<scene>/<as>
  python3 tools/wbtest thresholds              REF/thresholds.json from the spread of REF/t2/<scene>/run* and ref
                                               (pictures, and `_structure`: the cross-system numbers' tolerances)
  python3 tools/wbtest compare REF_DIR GOT_DIR [--scene NAME]               two scene folders, or two tap folders (--taps)
  python3 tools/wbtest scenes                  the scene list

Checks are numbers: a failure prints one line (scene, what, where, measured, wanted) and the path of a small
difference crop. Exit code 0 only when nothing failed. Settings: --env FILE, else $WBTEST_ENV (see run.py).
"""
import argparse
import json
import platform
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))     # `python3 tools/wbtest ...` and `python3 -m wbtest`
from wbtest import compare, crosscheck, run  # noqa: E402


def main(argv=None):
    here = {'Linux': 'linux', 'Darwin': 'mac', 'Windows': 'win'}.get(platform.system(), 'linux')
    ap = argparse.ArgumentParser(prog='wbtest', description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--env')
    sub = ap.add_subparsers(dest='cmd', required=True)
    r = sub.add_parser('run')
    r.add_argument('--tier', type=int, choices=(0, 1, 2, 3), required=True)
    r.add_argument('--on', choices=('linux', 'mac', 'win'), default=here)
    r.add_argument('--scenes', default='*')
    r.add_argument('--no-judge', action='store_true', help='tier 2: record and hold to the scenes\' own rules only')
    j = sub.add_parser('judge')
    j.add_argument('run_dir')
    j.add_argument('--on', choices=('linux', 'mac', 'win'), default='win')
    j.add_argument('--scenes', default='*')
    g = sub.add_parser('gate')
    g.add_argument('line', choices=sorted(run.GATES))
    rec = sub.add_parser('record')
    rec.add_argument('what', choices=('t2',))
    rec.add_argument('--as', dest='as_', default='ref', choices=('ref', 'run1', 'run2', 'run3'))
    rec.add_argument('--scenes', default='*')
    sub.add_parser('thresholds')
    c = sub.add_parser('compare')
    c.add_argument('ref')
    c.add_argument('got')
    c.add_argument('--scene', default='scene')
    c.add_argument('--taps', action='store_true')
    c.add_argument('--crops')
    sub.add_parser('scenes')
    a = ap.parse_args(argv)
    env = run.read_env(run.find_env(a.env))

    if a.cmd == 'scenes':
        for p in sorted(run.SCENES.glob('*.json')):
            s = json.loads(p.read_text())
            print('%-28s T%s  %s' % (s['name'], ','.join(str(t) for t in s.get('tiers', [2])), s.get('title', '')))
        return 0
    if a.cmd == 'compare':
        nums = {}
        if a.taps:
            fails = run.compare_taps(a.scene, a.ref, a.got, None, a.crops, nums)
        else:
            fails = compare.compare_scene(a.scene, a.ref, a.got, None, a.crops, nums)
        for f in fails:
            print('FAIL ' + f.line())
        print('%d pictures compared, %d failing lines' % (len(nums), len(fails)))
        return 1 if fails else 0
    if a.cmd == 'gate':
        return run.gate(run.Bench(env, a.line), a.line)
    if a.cmd == 'thresholds':
        if not env.get('REF'):
            print('thresholds: REF is not set in the env file')
            return 2
        ref = Path(env['REF'])
        table = compare.read_json(ref / 'thresholds.json', {})
        made = 0
        for scene in sorted(p for p in (ref / 't2').iterdir() if p.is_dir()) if (ref / 't2').is_dir() else []:
            runs = [d for d in (scene / n for n in ('ref', 'run1', 'run2', 'run3')) if d.is_dir()]
            if len(runs) < 2:
                print('thresholds: %s has %d runs (needs two or more), left as it was' % (scene.name, len(runs)))
                continue
            worst = compare.spread(runs)
            table[scene.name] = compare.thresholds_from_spread(worst)
            table.setdefault('_spread', {})[scene.name] = {'runs': len(runs), 'worst': worst}
            structs = [compare.read_json(d / 'structure.json') for d in runs]
            structs = [x for x in structs if x]
            if len(structs) >= 2:
                sworst = crosscheck.spread(structs)
                table.setdefault('_structure', {})[scene.name] = crosscheck.tolerances(sworst)
                table['_spread'][scene.name]['structure'] = sworst
            made += 1
        (ref / 'thresholds.json').write_text(json.dumps(table, indent=1, sort_keys=True))
        print('thresholds: %d scenes written to %s' % (made, ref / 'thresholds.json'))
        return 0
    if a.cmd == 'judge':
        if not Path(a.run_dir).is_dir():
            print('judge: no folder %s' % a.run_dir)
            return 2
        bench = run.Bench(env, a.on, run_id='judge-%s-%s' % (Path(a.run_dir).resolve().name, time.strftime('%Y%m%d-%H%M%S')))
        bench.rejudge(a.run_dir, a.scenes)
        report = bench.save()
        fails = bench.failures()
        print('%d scenes judged against %s, %d failing lines; report %s' % (len(bench.results), env.get('REF'), len(fails), report))
        return 1 if fails else 0
    bench = run.Bench(env, a.on if a.cmd == 'run' else 'linux')
    if a.cmd == 'record':
        bench.t2(a.scenes, record=a.as_)
    else:
        {0: lambda: bench.t0(), 1: lambda: bench.t1(a.scenes), 2: lambda: bench.t2(a.scenes, judge=not a.no_judge),
         3: lambda: bench.t3(a.scenes)}[a.tier]()
    report = bench.save()
    fails = bench.failures()
    print('%d checks, %d failing lines; report %s' % (len(bench.results), len(fails), report))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
