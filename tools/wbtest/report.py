"""wbtest report: one HTML page per run. A table of every check, each failure's line, and for failed pictures the
small crop (reference | result | difference). Full frames are not embedded: the numbers are the verdict."""
import base64
import html
from pathlib import Path

CSS = """
:root{--bg:#fbfbfa;--fg:#1c1c1a;--mut:#6b6b66;--line:#dddcd6;--ok:#1f7a3d;--bad:#b3261e;--card:#fff}
@media (prefers-color-scheme: dark){:root{--bg:#161614;--fg:#eceae4;--mut:#9a988f;--line:#33322e;--ok:#6fcf8a;--bad:#ff8a80;--card:#1e1e1b}}
body{background:var(--bg);color:var(--fg);font:14px/1.45 system-ui,sans-serif;margin:0;padding:16px}
h1{font-size:20px;margin:0 0 4px}h2{font-size:15px;margin:22px 0 6px}
.sum{color:var(--mut);margin-bottom:12px}
table{border-collapse:collapse;width:100%;background:var(--card)}
td,th{border-bottom:1px solid var(--line);padding:4px 8px;text-align:left;vertical-align:top}
th{color:var(--mut);font-weight:500}
.ok{color:var(--ok)}.bad{color:var(--bad);font-weight:600}
code,.num{font:12px/1.4 ui-monospace,Menlo,monospace}
.wrap{overflow-x:auto}img{max-width:100%;image-rendering:pixelated;border:1px solid var(--line)}
"""


def _img(path):
    try:
        return '<img alt="reference, result, difference" src="data:image/png;base64,%s">' % base64.b64encode(Path(path).read_bytes()).decode()
    except OSError:
        return ''


def _nums(numbers):
    rows = []
    for name, m in sorted(numbers.items()):
        if isinstance(m, dict) and 'mean' in m:
            rows.append('%s: mean %s p99 %s over %s%s' % (name, m['mean'], m['p99'], m['over'], ' ssim %s' % m['ssim'] if 'ssim' in m else ''))
        elif isinstance(m, dict) and 'diff' in m:
            d = m['diff']
            rows.append('%s: coverage %s (d %s) lightness %s (d %s) colour d %s' % (name, m['got']['coverage'], d['coverage'], m['got']['lightness'], d['lightness'], d['colour']))
    return '<br>'.join(html.escape(r) for r in rows)


def _builds(builds):
    """What each side ran (the drivers' WBTEST-BUILD lines): a table of commit, release and render plugin."""
    if not builds:
        return ''
    rows = ['<h2>Builds</h2><div class="wrap"><table><tr><th>Side</th><th>Commit</th><th>Release</th><th>Render plugin</th><th>Checks</th></tr>']
    for side, b in builds.items():
        b = b or {}
        checks = '; '.join(str(x) for x in (b.get('note'), b.get('lua') and 'Lua: %s' % b['lua'], b.get('bg3le') and 'bg3le: %s' % b['bg3le']) if x)
        rows.append('<tr><td>%s</td><td class="num">%s</td><td class="num">%s</td><td class="num">%s</td><td>%s</td></tr>' % tuple(
            html.escape(str(v)) for v in (side, b.get('commit') or 'not known', ' '.join(str(x) for x in (b.get('zip'), b.get('version'), b.get('build')) if x),
                                          (b.get('render_sha256') or '')[:16], checks)))
    return ''.join(rows) + '</table></div>'


def write(path, on, results, run_dir, builds=None):
    fails = [(r, f) for r in results for f in r['failures']]
    by_tier = {t: [r for r in results if r['tier'] == t] for t in (0, 1, 2, 3)}
    out = ['<!doctype html><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">',
           '<title>wbtest %s</title><style>%s</style>' % (html.escape(on), CSS),
           '<h1>wbtest on %s</h1><div class="sum">%s &middot; %d checks, <span class="%s">%d failing lines</span></div>'
           % (html.escape(on), html.escape(Path(run_dir).name), len(results), 'bad' if fails else 'ok', len(fails)), _builds(builds)]
    if fails:
        out.append('<h2>Failures</h2><div class="wrap"><table><tr><th>Tier</th><th>Line</th><th>Crop</th></tr>')
        seen = set()
        for r, f in fails:
            line = '%s: %s %s %s (want %s)' % (f['scene'], f['what'], f['where'], f['got'], f['want'])
            crop = _img(f['crop']) if f['crop'] and f['crop'] not in seen else ''
            seen.add(f['crop'])
            out.append('<tr><td>T%d</td><td class="bad"><code>%s</code></td><td>%s</td></tr>' % (r['tier'], html.escape(line), crop))
        out.append('</table></div>')
    for t, title in ((0, 'T0: tests and builds'), (1, 'T1: frame replay'), (2, 'T2: live scenes'), (3, 'T3: cold proofs and frame rate')):
        if not by_tier[t]:
            continue
        out.append('<h2>%s</h2><div class="wrap"><table><tr><th>Check</th><th>Result</th><th>Seconds</th><th>Numbers</th></tr>' % title)
        for r in by_tier[t]:
            nums = _nums(r['numbers']) if t in (1, 2) else html.escape(', '.join('%s %s' % kv for kv in sorted(r['numbers'].items()) if kv[0] != 'tail' and not isinstance(kv[1], (dict, list))))
            out.append('<tr><td>%s</td><td class="%s">%s</td><td class="num">%s</td><td class="num">%s</td></tr>'
                       % (html.escape(r['scene']), 'ok' if r['ok'] else 'bad', 'pass' if r['ok'] else 'FAIL (%d)' % len(r['failures']), r['seconds'], nums))
        out.append('</table></div>')
    Path(path).write_text('\n'.join(out) + '\n')
