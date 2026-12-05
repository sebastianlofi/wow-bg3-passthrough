#!/usr/bin/env python3
"""A Linux release ships exactly the bg3le library patches/bg3le/build.lock.json pins (library_sha256). 0.2.0.7 shipped
another (built without patch 0012, so the mod's files went to BG3's stock Script Extender folder) and nothing said so:
release/build-release.py only printed DIFFERS, and release/build-all.sh kept whatever libbg3le.so was in WOWBG3_SNIPER.

Given a release folder or zip (`test_release_bg3le_lock.py WOW-BG3-X.zip`), it also checks that release's library
against the lock. (bg3le is the only shipped binary with its own lock: the database packs are checked against
server/sql.lock by build-release.py itself, tools/test_release_sqlpack.py.)"""
import contextlib, hashlib, importlib.util, io, json, shutil, sys, tempfile, unittest, zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "release"))
spec = importlib.util.spec_from_file_location("build_release", ROOT / "release/build-release.py")
BR = importlib.util.module_from_spec(spec)
spec.loader.exec_module(BR)
RELEASE = None   # a built release (folder or zip) from the command line

LIB = b"\x7fELF stand-in libbg3le.so"


def build(tmp: Path, lib: bytes, allow_missing: bool, version: str):
    """A Linux release from stand-in parts, with `lib` as the bg3le library and a lock that pins LIB."""
    parts = tmp / "parts"
    parts.mkdir(exist_ok=True)
    (parts / "libbg3le.so").write_bytes(lib)
    for n in ("wowbg3-launcher.so", "wowbg3.so", "wowbg3_render.so", "wowbg3-early.so", "benilla", "wow-bg3-link"):
        (parts / n).write_bytes(b"\x7fELF stand-in " + n.encode())
    src = tmp / "bg3le-src"   # bg3le's own installer and launch wrapper, which the release carries unchanged
    (src / "installer").mkdir(parents=True, exist_ok=True)
    (src / "install.py").write_text("# stand-in\n")
    (src / "installer/bg3le-launch").write_text("#!/bin/sh\n")
    lock = tmp / "build.lock.json"
    lock.write_text(json.dumps({"library_sha256": hashlib.sha256(LIB).hexdigest()}))
    out = tmp / "out"
    argv = ["build-release.py", "--version", version, "--out", str(out), "--bg3le", str(parts / "libbg3le.so"),
            "--launcher", str(parts / "wowbg3-launcher.so"), "--plugin", str(parts / "wowbg3.so"),
            "--render", str(parts / "wowbg3_render.so"), "--cursor-plugin", str(parts / "wowbg3-early.so"),
            "--benilla", str(parts / "benilla"), "--fight-bridge", str(parts / "wow-bg3-link")]
    if allow_missing:
        argv.append("--allow-missing")
    old = sys.argv, BR.BG3LE_SRC, BR.BG3LE_LOCK
    sys.argv, BR.BG3LE_SRC, BR.BG3LE_LOCK = argv, src, lock
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            BR.main()
    finally:
        sys.argv, BR.BG3LE_SRC, BR.BG3LE_LOCK = old
    return out / f"WOW-BG3-{version}"


class Builder(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_the_locked_library_ships_and_is_not_missing(self):
        dist = build(self.tmp, LIB, True, "0.0.0.1")
        self.assertEqual((dist / "WOW-BG3/bg3le/libbg3le.so").read_bytes(), LIB)
        manifest = (dist / "MANIFEST.txt").read_text()
        self.assertIn("library_sha256: the same", manifest)
        self.assertNotIn("MISSING bg3le", manifest)

    def test_another_library_stops_a_release(self):
        with self.assertRaises(SystemExit) as e:
            build(self.tmp, b"\x7fELF an older build", False, "0.0.0.2")
        self.assertIn("libbg3le.so is not the locked build", str(e.exception.code))
        self.assertFalse((self.tmp / "out/WOW-BG3-0.0.0.2.zip").exists())
        self.assertTrue((self.tmp / "out/WOW-BG3-0.0.0.2.incomplete").is_dir())

    def test_a_test_build_names_another_library_missing(self):
        dist = build(self.tmp, b"\x7fELF an older build", True, "0.0.0.3")
        manifest = (dist / "MANIFEST.txt").read_text()
        self.assertIn("MISSING bg3le: libbg3le.so is not the locked build", manifest)
        self.assertIn("DIFFERS", manifest)

    def test_no_library_is_missing(self):
        self.assertIn("is not there", BR.bg3le_lock_problem(self.tmp / "none.so"))


class Lock(unittest.TestCase):
    def test_the_lock_pins_a_library(self):
        self.assertRegex(BR.bg3le_locked_sha() or "", r"^[0-9a-f]{64}$")

    def test_build_all_keeps_only_the_locked_library(self):
        """build-all.sh skipped bg3le whenever any libbg3le.so was in WOWBG3_SNIPER; it now checks it against the lock
        and builds again, and stops when the build still differs."""
        text = (ROOT / "release/build-all.sh").read_text()
        self.assertNotIn('have "$WOWBG3_SNIPER/bg3le/libbg3le.so"', text)
        self.assertIn('["library_sha256"]', text)
        self.assertIn("bg3le_locked || {", text)


class BuiltRelease(unittest.TestCase):
    def no_library(self, r: Path):
        if "-macos" in r.name or "-windows" in r.name:
            self.skipTest("no bg3le in a macOS or Windows release")
        self.fail(f"{r}: a Linux release without WOW-BG3/bg3le/libbg3le.so")

    def test_the_release_ships_the_locked_library(self):
        if not RELEASE:
            self.skipTest("no release given")
        r = Path(RELEASE)
        if r.suffix == ".zip":
            z = zipfile.ZipFile(r)
            name = next((n for n in z.namelist() if ("/" + n).endswith("/WOW-BG3/bg3le/libbg3le.so")), None)
            if name is None:
                self.no_library(r)
            got = hashlib.sha256(z.read(name)).hexdigest()
        else:
            lib = next(r.glob("**/WOW-BG3/bg3le/libbg3le.so"), None)
            if lib is None:
                self.no_library(r)
            got = BR.sha256(lib)
        self.assertEqual(got, BR.bg3le_locked_sha(), "the release's libbg3le.so is not patches/bg3le/build.lock.json's")


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        RELEASE = sys.argv.pop(1)
    unittest.main(verbosity=1)
