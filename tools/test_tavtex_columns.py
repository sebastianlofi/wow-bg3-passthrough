#!/usr/bin/env python3
"""test_tavtex_columns.py: tavtex.txt's file columns survive a data folder with spaces in its path.

benilla splits each tavtex.txt line at whitespace (parse_tex_line, cut_token). The mod's data folder sits under
"Larian Studios/Baldur's Gate 3/Mods/WOW-BG3/data" on every system, so an absolute path written as it is became
several columns: the flags column failed to parse, the line was dropped, and benilla put no map on any mesh of the
hero's and party's copies ("maps for plan N on 0 meshes", "N meshes had no maps after 12 s: drawn untextured", on
Linux and on the Mac). tavtex.py's tex_col writes a file as one column ('%', whitespace and ':' as %XX) and benilla
patch 0150 (tex_path) decodes it. tex_col is lifted out of tavtex.py, so its imports (numpy) are not needed.

  python3 tools/test_tavtex_columns.py
"""
import ast, os, re, unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent


def lift(path, names):
    tree = ast.parse(path.read_text())
    keep = [n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name in names]
    ns = {'os': os}
    exec(compile(ast.Module(body=keep, type_ignores=[]), str(path), 'exec'), ns)
    return ns


def benilla_decode(s):
    """benilla 0150's tex_path, the same rule: %XX (two hex digits) is that byte, anything else is itself."""
    b, out, i = s.encode(), bytearray(), 0
    while i < len(b):
        if b[i] == 0x25 and i + 2 < len(b) and all(chr(c) in '0123456789abcdefABCDEF' for c in b[i + 1:i + 3]):
            out.append(int(b[i + 1:i + 3], 16)); i += 3
        else:
            out.append(b[i]); i += 1
    return out.decode()


class Columns(unittest.TestCase):
    def setUp(self):
        self.tex_col = lift(HERE / 'tavtex.py', {'tex_col'})['tex_col']

    def test_spaced_path_is_one_column_and_comes_back(self):
        for p in ("/Users/a/Documents/Larian Studios/Baldur's Gate 3/Mods/WOW-BG3/data/cache/tavtex/6c57.tvt",
                  "/home/a/.local/share/Larian Studios/Baldur's Gate 3/Mods/WOW-BG3/data/cache/tavtex/6c57-n.tvt",
                  "/tmp/odd 50%:x\ty.tvt", "/tmp/café b/x.tvt", "/tmp/no break　wide/x.tvt"):
            c = self.tex_col(p)
            self.assertIsNone(re.search(r'\s', c), c)
            self.assertNotIn(':', c)   # benilla takes a column with ':' for a key:value token
            self.assertEqual(benilla_decode(c), os.path.abspath(p))

    def test_plain_path_is_unchanged(self):
        # what an older benilla reads as it always did
        self.assertEqual(self.tex_col('/dev/shm/wow-bg3-1000/x/tav/a.tvt'), '/dev/shm/wow-bg3-1000/x/tav/a.tvt')

    def test_line_keeps_its_columns(self):
        a = self.tex_col("/d/Larian Studios/Baldur's Gate 3/c/a.tvt")
        n = self.tex_col("/d/Larian Studios/Baldur's Gate 3/c/a-n.tvt")
        line = f'7b9c11ce40 {a} 16 {n} - cut:3,7 model:3 extra:{a}'
        f = line.split()
        self.assertEqual(len(f), 8)
        self.assertEqual(int(f[2]), 16)
        self.assertEqual(benilla_decode(f[3]), "/d/Larian Studios/Baldur's Gate 3/c/a-n.tvt")

    def test_benilla_patch_decodes(self):
        # the reader half ships beside the writer half: a benilla patch defines tex_path and the line parser uses it
        texts = [p.read_text() for p in sorted((REPO / 'patches' / 'benilla').glob('*.patch'))]
        hits = [t for t in texts if 'fn tex_path' in t]
        self.assertEqual(len(hits), 1, 'one benilla patch defines tex_path')
        self.assertIn('tex_path(', hits[0].split('fn parse_tex_line', 1)[-1])


if __name__ == '__main__':
    unittest.main()
