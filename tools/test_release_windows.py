#!/usr/bin/env python3
"""The Windows test release: built from stand-in parts, it holds the plugins as .dll files beside the plugin host, the
pak lists them by their .so names, install-windows/ has the installer, the loader and the pinned extender version,
and nothing of bg3le or a Linux program goes in."""
import importlib.util, json, re, shutil, sys, tempfile, unittest, zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "release"))
spec = importlib.util.spec_from_file_location("build_release", ROOT / "release/build-release.py")
BR = importlib.util.module_from_spec(spec)
spec.loader.exec_module(BR)
import lspk  # noqa: E402


class WindowsRelease(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp())
        parts = cls.tmp / "parts"
        parts.mkdir()
        for n in ("wowbg3-launcher.dll", "wowbg3.dll", "wowbg3_render.dll", "wowbg3_host.dll", "version.dll", "benilla.exe", "wow-bg3-link.exe", "DWrite.dll", "wowbg3-early.dll"):
            (parts / n).write_bytes(b"MZ stand-in " + n.encode())
        out = cls.tmp / "out"
        argv = ["build-release.py", "--platform", "windows", "--version", "0.2.0.1", "--out", str(out), "--allow-missing",
                "--launcher", str(parts / "wowbg3-launcher.dll"), "--plugin", str(parts / "wowbg3.dll"),
                "--render", str(parts / "wowbg3_render.dll"), "--host", str(parts / "wowbg3_host.dll"),
                "--loader", str(parts / "version.dll"), "--benilla", str(parts / "benilla.exe"),
                "--fight-bridge", str(parts / "wow-bg3-link.exe"), "--extender-updater", str(parts / "DWrite.dll"), "--cursor-plugin", str(parts / "wowbg3-early.dll"), "--extender-version", "34.0.0.0", "--extender-channel", "Devel"]
        old, sys.argv = sys.argv, argv
        try:
            import contextlib, io
            with contextlib.redirect_stdout(io.StringIO()):
                BR.main()
        finally:
            sys.argv = old
        cls.dist = out / "WOW-BG3-0.2.0.1-windows"
        cls.zip = out / "WOW-BG3-0.2.0.1-windows.zip"

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_the_plugins_and_the_host_are_beside_the_pak(self):
        f = self.dist / "WOW-BG3"
        for n in ("wowbg3-launcher.dll", "wowbg3.dll", "wowbg3_render.dll", "wowbg3-early.dll", "wowbg3_host.dll", "launcher.conf"):
            self.assertTrue((f / n).is_file(), n)
        self.assertTrue((f / "benilla/benilla.exe").is_file())
        self.assertTrue((f / "tools/bin/wow-bg3-link.exe").is_file())

    def test_the_pak_names_the_plugins_as_on_linux(self):
        pak = str(self.dist / "WOW-BG3.pak")
        entry = next(e for e in lspk.read_list(pak)[0] if e["Name"].endswith("ScriptExtender/Config.json"))
        cfg = json.loads(lspk.read_file(pak, entry))
        self.assertEqual(cfg["NativePlugins"], ["wowbg3-early.so", "wowbg3-launcher.so", "wowbg3.so", "wowbg3_render.so"])
        self.assertEqual(cfg["EarlyNativePlugins"], ["wowbg3_render.so"])

    def test_install_windows_holds_the_installer_the_loader_and_the_pin(self):
        inst = self.dist / "install-windows"
        self.assertTrue((inst / "install.py").is_file())
        self.assertTrue((inst / "version.dll").is_file())
        # the extender's updater for a game that has none (install.py copies it only then)
        self.assertEqual((inst / "DWrite.dll").read_bytes(), b"MZ stand-in DWrite.dll")
        pin = json.loads((inst / "extender.json").read_text())
        self.assertEqual((pin["TargetVersion"], pin["UpdateChannel"]), ("34.0.0.0", "Devel"))
        self.assertEqual(pin["LoaderSha256"], [BR.sha256(inst / "version.dll")])

    def test_the_windows_install_page_ships(self):
        page = (self.dist / "docs" / "install-windows.md").read_text()
        self.assertIn("install-windows", page)
        self.assertIn("Vulkan", page)

    def test_no_bg3le_and_no_linux_launcher_conf(self):
        self.assertFalse((self.dist / "WOW-BG3/bg3le").exists())
        conf = (self.dist / "WOW-BG3/launcher.conf").read_text()
        self.assertNotIn(".sh", conf)
        self.assertNotIn("/bin/sh", conf)
        self.assertIn("python.exe", conf)

    def test_fastlz_ships_or_is_named_missing(self):
        # Tav's textures need it at run time (house rule: a run-time file ships, or the release says it is missing).
        self.assertIn("MISSING FastLZ", (self.dist / "MANIFEST.txt").read_text())

    def test_the_zip_is_made_and_says_what_is_missing(self):
        self.assertTrue(self.zip.is_file())
        names = zipfile.ZipFile(self.zip).namelist()
        self.assertTrue(any(n.endswith("install-windows/install.py") for n in names))
        self.assertIn("MISSING server", (self.dist / "MANIFEST.txt").read_text())


if __name__ == "__main__":
    unittest.main()
