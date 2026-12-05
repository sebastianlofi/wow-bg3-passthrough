#!/usr/bin/env python3
"""The server script runs under macOS's own bash, 3.2 (/bin/bash; `#!/usr/bin/env bash` finds it on a player's Mac).

progress() wrote through "$RUN/progress.tmp.$BASHPID"; bash 3.2 has no BASHPID, and under `set -u` the script stopped
there: the first start's map build and database import on every Mac. These tests fail when the script uses something
bash 3.2 does not have, and run progress() under /bin/bash (3.2 on a Mac) from two subshells at once."""
import os, re, subprocess, tempfile, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / 'server/wowbg3-server.sh'
# What bash 4 or 5 added that 3.2 lacks (variables, builtins and expansions a script like this one would reach for).
BASH4 = [r'\$\{?BASHPID', r'\bmapfile\b', r'\breadarray\b', r'declare -A', r'local -A', r'local -n', r'declare -n',
         r'\bwait -n\b', r'\$\{[A-Za-z_][A-Za-z_0-9]*(,,|\^\^)\}', r'\$\{[A-Za-z_][A-Za-z_0-9]*@[QEPAa]\}',
         r'\$\{?EPOCH(REAL)?(TIME|SECONDS)', r'\bcoproc\b', r'&>>', r'\[\[ -v ']


class Bash32(unittest.TestCase):
    def test_nothing_bash_32_lacks(self):
        code = '\n'.join(l.split(' #')[0] for l in SCRIPT.read_text().splitlines() if not l.lstrip().startswith('#'))
        found = [p for p in BASH4 if re.search(p, code)]
        self.assertEqual(found, [], 'bash 4+ only (macOS has 3.2)')

    def test_progress_runs_under_bin_bash(self):
        text = SCRIPT.read_text()
        fn = next(l for l in text.splitlines() if l.startswith('progress() {'))
        with tempfile.TemporaryDirectory() as t:
            r = subprocess.run(['/bin/bash', '-c', 'set -euo pipefail; RUN="$1"; %s\n(progress one) & (progress two) & wait; '
                                'progress three' % fn, 'x', t + '/run'], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual((Path(t) / 'run/progress').read_text(), 'three\n')
            self.assertEqual(sorted(os.listdir(Path(t) / 'run')), ['progress'], 'no temporary file left')


if __name__ == '__main__':
    unittest.main()
