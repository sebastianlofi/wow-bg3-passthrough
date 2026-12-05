#!/usr/bin/env python3
"""The macOS release carries every file the mod needs at run time, and runs from any folder on any Mac.

    python3 tools/test_release_mac.py                    the builder and the recipes (no build needed)
    python3 tools/test_release_mac.py RELEASE_FOLDER     and a built WOW-BG3-VERSION-macos folder

The folder checks are what went wrong, or would have, on the way to the first Mac build: a server that named
libraries by the build Mac's own paths (its build folder, a package manager's OpenSSL), a python that was a link
into a developer's folder, a plugin missing from the pak's list. Programs that still hold build paths in their text
(panic and assert messages) are listed, not failed: they run anywhere, and are to be rebuilt before a public build."""
import importlib.util, json, os, re, subprocess, sys, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FOLDER = None  # a built release, from the command line

# What a player's Mac needs, relative to WOW-BG3-VERSION-macos/.
NEEDED = """WOW-BG3.pak README.md THIRD-PARTY-NOTICES.md MANIFEST.txt
WOW-BG3/wowbg3-launcher.dylib WOW-BG3/wowbg3.dylib WOW-BG3/wowbg3_render.dylib WOW-BG3/wowbg3-early.dylib
WOW-BG3/fxbg-table.bin WOW-BG3/launcher.conf WOW-BG3/settings.conf
WOW-BG3/bg3le/libbg3le.dylib WOW-BG3/bg3le/install.sh WOW-BG3/bg3le/install.py WOW-BG3/bg3le/bg3le_install.py
WOW-BG3/bg3le/wowbg3-steam-launch.sh
WOW-BG3/server/wowbg3-server.sh WOW-BG3/server/fetch-sql.py WOW-BG3/server/sql.lock WOW-BG3/server/dbpack.py
WOW-BG3/server/dbpack/db.sha256 WOW-BG3/server/dbpack/sql.version WOW-BG3/server/dbpack/pack.info
WOW-BG3/server/dbpack/SOURCE.md WOW-BG3/server/dbpack/LICENSE
WOW-BG3/server/sqlpack/world_full_14_june_2021.7z WOW-BG3/server/sqlpack/vmangos-sql.tar.xz
WOW-BG3/server/sqlpack/SOURCE.md WOW-BG3/server/sqlpack/LICENSE
WOW-BG3/server/bin/mangosd WOW-BG3/server/bin/realmd WOW-BG3/server/bin/Extractors/MapExtractor
WOW-BG3/server/bin/Extractors/VMapExtractor WOW-BG3/server/bin/Extractors/VMapAssembler
WOW-BG3/server/bin/Extractors/MoveMapGenerator WOW-BG3/server/etc/mangosd.conf.dist WOW-BG3/server/etc/realmd.conf.dist
WOW-BG3/server/mariadb/bin/mariadbd WOW-BG3/server/mariadb/bin/mariadb WOW-BG3/server/mariadb/bin/my_print_defaults
WOW-BG3/server/mariadb/scripts/mariadb-install-db WOW-BG3/server/mariadb/share/mariadb_system_tables.sql
WOW-BG3/server/lib/libmariadb.3.dylib
WOW-BG3/benilla/benilla WOW-BG3/benilla/AddOns/WowBg3Layout/WowBg3Layout.toc
WOW-BG3/tools/wowbg3-coord.py WOW-BG3/tools/link/tools/relenv.py WOW-BG3/tools/link/tools/colour_table.py
WOW-BG3/tools/link/tools/libfastlz.so WOW-BG3/tools/server/tools/world-console.py WOW-BG3/tools/bin/wow-bg3-link
WOW-BG3/python/bin/python3 WOW-BG3/WoW/PUT-YOUR-WOW-FILES-HERE.txt""".split()
PROGRAMS = [n for n in NEEDED if "/bin/" in n or n.endswith((".sh", "install.py", "benilla/benilla", "mariadb-install-db"))]
OWN = ("/usr/lib/", "/System/")                       # macOS's own libraries
INSIDE = ("@rpath/", "@loader_path/", "@executable_path/")


def load(name, rel):
    spec = importlib.util.spec_from_file_location(name, str(ROOT / rel))
    m = importlib.util.module_from_spec(spec)
    sys.path.insert(0, str((ROOT / rel).parent))
    spec.loader.exec_module(m)
    return m


def run(*args):
    return subprocess.run(args, capture_output=True, text=True).stdout


def machos(folder):
    out = []
    for p in sorted(folder.rglob("*")):
        if p.is_file() and not p.is_symlink():
            with p.open("rb") as f:
                if f.read(4) in (b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe"):
                    out.append(p)
    return out


class Recipes(unittest.TestCase):
    def test_the_builder_has_a_mac_platform_and_ships_the_mac_installer(self):
        rel = (ROOT / "release/build-release.py").read_text()
        self.assertRegex(rel, r'"--platform", choices=\([^)]*"macos"')  # among the systems the builder knows
        for needle in ('"mac/install.py"', '"mac/install.sh"', '"mac/wowbg3-steam-launch.sh"',
                       'b3 / "libbg3le.dylib"', 'mac/README-player.md'):
            self.assertIn(needle, rel)
        for f in ("install.py", "install.sh", "wowbg3-steam-launch.sh", "README-player.md", "pack-server.sh",
                  "build-server.sh", "build-all.sh"):
            self.assertTrue((ROOT / "release/mac" / f).is_file(), f)

    def test_the_pak_names_the_plugins_as_on_linux(self):
        br = load("build_release", "release/build-release.py")
        cfg = json.loads(br.config_json(["wowbg3-launcher.so", "wowbg3.so", "wowbg3_render.so"]))
        self.assertEqual(cfg["EarlyNativePlugins"], ["wowbg3_render.so"])

    def test_the_launch_script_and_the_installer_agree_on_the_place(self):
        sh = (ROOT / "release/mac/wowbg3-steam-launch.sh").read_text()
        py = (ROOT / "release/mac/install.py").read_text()
        self.assertIn('here="$HOME/Library/Application Support/WOW-BG3"', sh)
        self.assertIn('dylib="$here/bg3le/libbg3le.dylib"', sh)
        self.assertIn('"~/Library/Application Support/WOW-BG3"', py)
        self.assertIn('os.path.join(home, "bg3le", "libbg3le.dylib")', py)

    def test_nothing_of_one_mac_is_in_the_mac_recipes(self):
        for p in sorted((ROOT / "release/mac").iterdir()):
            if p.is_file():
                self.assertIsNone(re.search(r"/Users/|/opt/homebrew", p.read_text(errors="replace")), p.name)


@unittest.skipUnless(sys.platform == "darwin", "a built Mac release is checked on a Mac")
class Built(unittest.TestCase):
    def setUp(self):
        if FOLDER is None:
            self.skipTest("no release folder given")

    def test_every_needed_file_is_there(self):
        missing = [n for n in NEEDED if not (FOLDER / n).exists()]
        self.assertEqual(missing, [])
        notx = [n for n in PROGRAMS if not os.access(FOLDER / n, os.X_OK)]
        self.assertEqual(notx, [])

    def test_no_link_leaves_the_folder(self):
        bad = [str(p.relative_to(FOLDER)) for p in FOLDER.rglob("*")
               if p.is_symlink() and (os.path.isabs(os.readlink(p)) or FOLDER.resolve() not in p.resolve().parents)]
        self.assertEqual(bad, [])

    def test_every_program_finds_its_libraries_inside_the_folder(self):
        bad = []
        for p in machos(FOLDER):
            rel = str(p.relative_to(FOLDER))
            for line in run("/usr/bin/otool", "-L", str(p)).splitlines()[1:]:
                dep = line.split(" (")[0].strip()
                if dep and not dep.startswith(OWN + INSIDE) and not dep.startswith("/DLC/"):   # /DLC/: a wheel's library's own id
                    bad.append("%s names %s" % (rel, dep))
            cmds = run("/usr/bin/otool", "-l", str(p))
            for m in re.finditer(r"cmd LC_RPATH\n\s+cmdsize \d+\n\s+path (.+?) \(offset", cmds):
                # (a Python package's library may keep its own builder's run path; nothing of ours is found through it)
                if not (m.group(1) + "/").startswith(INSIDE) and "python" not in p.relative_to(FOLDER).parts:
                    bad.append("%s has the run path %s" % (rel, m.group(1)))
            if "arm64" not in run("/usr/bin/lipo", "-archs", str(p)):
                bad.append("%s is not for arm64" % rel)
            if subprocess.run(["/usr/bin/codesign", "-v", str(p)], capture_output=True).returncode != 0:
                bad.append("%s is not signed (an unsigned arm64 program does not start)" % rel)
        self.assertEqual(bad, [])

    def test_the_servers_and_the_python_start(self):
        w = FOLDER / "WOW-BG3"
        self.assertIn("MariaDB", run(str(w / "server/mariadb/bin/mariadbd"), "--version"))
        self.assertIn("Core revision", subprocess.run([str(w / "server/bin/mangosd"), "--version"], capture_output=True, text=True).stdout)
        out = run(str(w / "python/bin/python3"), "-I", "-c",
                  "import numpy, PIL.Image, lz4.block, zstandard, ssl, sqlite3, ctypes, sys;"
                  "ctypes.CDLL(sys.argv[1]); print('ok')", str(w / "tools/link/tools/libfastlz.so"))
        self.assertEqual(out.strip(), "ok")

    def test_the_pak_lists_the_four_plugins(self):
        lspk = load("lspk", "release/lspk.py")
        pak = str(FOLDER / "WOW-BG3.pak")
        entry = [e for e in lspk.read_list(pak)[0] if e["Name"].endswith("ScriptExtender/Config.json")]
        self.assertEqual(len(entry), 1)
        cfg = json.loads(lspk.read_file(pak, entry[0]))
        self.assertEqual(cfg["NativePlugins"], ["wowbg3-early.so", "wowbg3-launcher.so", "wowbg3.so", "wowbg3_render.so"])
        self.assertEqual(cfg["EarlyNativePlugins"], ["wowbg3_render.so"])

    def test_no_text_file_names_a_build_folder(self):
        bad = []
        for p in sorted(FOLDER.rglob("*")):
            if "python" in p.relative_to(FOLDER).parts:
                continue
            if p.is_file() and p.suffix in (".sh", ".py", ".conf", ".md", ".txt", ".json", ".lua", ".toc", ".cnf", ".dist"):
                if re.search(r"/Users/[A-Za-z]", p.read_text(errors="replace")):
                    bad.append(str(p.relative_to(FOLDER)))
        self.assertEqual(bad, [])

    def test_report_programs_that_hold_build_paths(self):
        held = []
        for p in machos(FOLDER):
            if "python" in p.relative_to(FOLDER).parts:   # Python's and its packages' own published builds
                continue
            n = len(re.findall(rb"/Users/[A-Za-z]", p.read_bytes()))
            if n:
                held.append("%5d  %s" % (n, p.relative_to(FOLDER)))
        if held:
            print("\nbuild paths in program text (they run anywhere; rebuild with a path map before a public build):\n  "
                  + "\n  ".join(held))


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        FOLDER = Path(sys.argv.pop(1)).resolve()
    unittest.main(verbosity=1)
