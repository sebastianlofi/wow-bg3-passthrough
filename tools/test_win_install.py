"""release/win/install.py: the loader beside bg3.exe, the extender found or copied, its version pinned and put back."""
import importlib.util
import io
import json
import os
import sys
import tempfile
import unittest
from unittest import mock
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("win_install", ROOT / "release/win/install.py")
I = importlib.util.module_from_spec(spec)
spec.loader.exec_module(I)


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.game = self.tmp / "Baldurs Gate 3"
        (self.game / "bin").mkdir(parents=True)
        (self.game / "bin/bg3.exe").write_bytes(b"MZ")
        self.here = self.tmp / "release"
        self.here.mkdir()
        (self.here / "version.dll").write_bytes(b"our loader")
        (self.here / "DWrite.dll").write_bytes(b"the extender's updater")
        (self.here / "extender.json").write_text(json.dumps({"TargetVersion": "33.0.0.0", "LoaderSha256": []}))
        self._here, I.HERE = I.HERE, str(self.here)

    def tearDown(self):
        I.HERE = self._here

    def run_install(self, *args):
        out = sys.stdout
        sys.stdout = open(os.devnull, "w")
        try:
            return I.main(["--game", str(self.game), *args])
        finally:
            sys.stdout.close()
            sys.stdout = out

    def config(self):
        return json.loads((self.game / "bin" / I.CONFIG).read_text())


class Install(Base):
    def test_a_plain_game_gets_the_extender_the_loader_and_the_pin(self):
        self.assertEqual(self.run_install(), 0)
        self.assertEqual((self.game / "bin/version.dll").read_bytes(), b"our loader")
        self.assertEqual((self.game / "bin/DWrite.dll").read_bytes(), b"the extender's updater")
        self.assertEqual(self.config(), {"WowBg3PinnedFrom": "", "TargetVersion": "33.0.0.0"})

    def test_an_installed_extender_is_left_as_it_is(self):
        (self.game / "bin/DWrite.dll").write_bytes(b"his own")
        self.run_install()
        self.assertEqual((self.game / "bin/DWrite.dll").read_bytes(), b"his own")

    def test_his_other_settings_and_his_own_pin_are_kept(self):
        (self.game / "bin" / I.CONFIG).write_text(json.dumps({"UpdateChannel": "Devel", "TargetVersion": "30.0.0.0"}))
        self.run_install()
        self.assertEqual(self.config(), {"UpdateChannel": "Devel", "TargetVersion": "33.0.0.0", "WowBg3PinnedFrom": "30.0.0.0"})
        self.run_install()                                   # again: what it was is remembered once
        self.assertEqual(self.config()["WowBg3PinnedFrom"], "30.0.0.0")
        self.run_install("--uninstall")
        self.assertEqual(self.config(), {"UpdateChannel": "Devel", "TargetVersion": "30.0.0.0"})

    def test_a_build_that_names_a_channel_pins_it_and_gives_it_back(self):
        (self.here / "extender.json").write_text(json.dumps({"TargetVersion": "34.0.0.0", "UpdateChannel": "Devel", "LoaderSha256": []}))
        (self.game / "bin" / I.CONFIG).write_text(json.dumps({"UpdateChannel": "Release", "CachePath": "x"}))
        self.run_install()
        self.assertEqual(self.config(), {"UpdateChannel": "Devel", "TargetVersion": "34.0.0.0", "CachePath": "x",
                                         "WowBg3PinnedFrom": "", "WowBg3ChannelFrom": "Release"})
        self.run_install("--uninstall")
        self.assertEqual(self.config(), {"UpdateChannel": "Release", "CachePath": "x"})

    def test_another_mods_version_dll_is_not_overwritten(self):
        (self.game / "bin/version.dll").write_bytes(b"someone else's")
        with self.assertRaises(SystemExit):
            self.run_install()
        self.assertEqual((self.game / "bin/version.dll").read_bytes(), b"someone else's")
        self.assertFalse((self.game / "bin" / I.CONFIG).exists())

    def test_an_older_loader_of_ours_is_updated(self):
        (self.game / "bin/version.dll").write_bytes(b"our older loader")
        (self.here / "extender.json").write_text(json.dumps({"TargetVersion": "33.0.0.0", "LoaderSha256": [I.sha256(str(self.game / "bin/version.dll"))]}))
        self.run_install()
        self.assertEqual((self.game / "bin/version.dll").read_bytes(), b"our loader")

    def test_a_dry_run_changes_nothing(self):
        self.run_install("--dry-run")
        self.assertEqual(sorted(p.name for p in (self.game / "bin").iterdir()), ["bg3.exe"])

    def test_a_broken_settings_file_is_not_replaced(self):
        (self.game / "bin" / I.CONFIG).write_text("{ not json")
        with self.assertRaises(SystemExit):
            self.run_install()
        self.assertEqual((self.game / "bin" / I.CONFIG).read_text(), "{ not json")


class Uninstall(Base):
    def test_it_takes_out_only_what_it_put_in(self):
        self.run_install()
        self.run_install("--uninstall")
        self.assertEqual(sorted(p.name for p in (self.game / "bin").iterdir()), ["DWrite.dll", "bg3.exe"])

    def test_someone_elses_loader_stays(self):
        (self.game / "bin/version.dll").write_bytes(b"someone else's")
        self.run_install("--uninstall")
        self.assertTrue((self.game / "bin/version.dll").exists())


class Steam(unittest.TestCase):
    def test_library_folders_are_read_from_the_vdf(self):
        tmp = Path(tempfile.mkdtemp())
        (tmp / "steamapps").mkdir()
        (tmp / "steamapps/libraryfolders.vdf").write_text('"libraryfolders"\n{\n "0"\n {\n  "path"  "%s"\n }\n "1"\n {\n  "path"  "D:\\\\Games\\\\Steam"\n }\n}\n'
                                                          % str(tmp).replace("\\", "\\\\"))
        self.assertEqual(I.steam_libraries(str(tmp)), [str(tmp), "D:\\Games\\Steam"])

    def test_no_game_no_install(self):
        with self.assertRaises(SystemExit):
            I.main(["--game", tempfile.mkdtemp()])


def event(eid, path, sha, process=r"\Device\HarddiskVolume3\Steam\Baldurs Gate 3\bin\bg3.exe",
          policy=None, name="VerifiedAndReputableDesktop", when="2030-01-02T03:04:05.6789012Z"):
    """A Code Integrity event as Windows renders it (3077 refused / 3076 would refuse), fields as in a real one."""
    policy = policy or I.SAC_POLICY
    return ("<Event xmlns='http://schemas.microsoft.com/win/2004/08/events/event'><System>"
            "<Provider Name='Microsoft-Windows-CodeIntegrity' Guid='{4ee76bd8-3cf4-44a0-a0ac-3937643e37a3}'/>"
            "<EventID>%d</EventID><Version>5</Version><Level>2</Level><TimeCreated SystemTime='%s'/>"
            "<Channel>Microsoft-Windows-CodeIntegrity/Operational</Channel></System><EventData>"
            "<Data Name='FileNameLength'>%d</Data><Data Name='File Name'>%s</Data>"
            "<Data Name='ProcessNameLength'>%d</Data><Data Name='Process Name'>%s</Data>"
            "<Data Name='Requested Signing Level'>2</Data><Data Name='Validated Signing Level'>1</Data>"
            "<Data Name='Status'>0xc0e90002</Data><Data Name='SHA256 Hash'>%s</Data>"
            "<Data Name='SHA256 Flat Hash'>%s</Data><Data Name='PolicyName'>%s</Data>"
            "<Data Name='PolicyGUID'>%s</Data><Data Name='UserWriteable'>false</Data></EventData></Event>"
            % (eid, when, len(path), path, len(process), process, "AB" * 32, sha.upper(), name, policy))


VOL = r"\Device\HarddiskVolume3"
DEVICES = {VOL: "C:"}
MOD = r"C:\Users\p\AppData\Local\Larian Studios\Baldur's Gate 3\Mods\WOW-BG3"
GAME = r"C:\Steam\Baldurs Gate 3"


def dev(path):
    return VOL + path[2:]


class CodeIntegrityLog(unittest.TestCase):
    def test_a_refusal_is_read_with_its_file_process_hash_and_policy(self):
        e = I.parse_ci_event(event(3077, dev(MOD + r"\wowbg3.dll"), "aa" * 32))
        self.assertEqual((e["id"], e["file"], e["sha256"], e["policy"], e["time"][:19]),
                         (3077, dev(MOD + r"\wowbg3.dll"), "aa" * 32, I.SAC_POLICY, "2030-01-02T03:04:05"))
        self.assertTrue(e["process"].endswith(r"\bin\bg3.exe"))

    def test_other_events_and_broken_xml_are_skipped(self):
        self.assertIsNone(I.parse_ci_event(event(3033, dev(MOD + r"\wowbg3.dll"), "aa" * 32)))
        self.assertIsNone(I.parse_ci_event("<Event"))
        self.assertIsNone(I.parse_ci_event("<x/>"))

    def test_device_paths_become_drive_paths(self):
        self.assertEqual(I.dos_path(VOL + r"\Games\a.exe", DEVICES), r"C:\Games\a.exe")
        self.assertEqual(I.dos_path(r"\??\D:\a.exe", DEVICES), r"D:\a.exe")
        self.assertEqual(I.dos_path(r"\Device\HarddiskVolume33\a.exe", DEVICES), r"\Device\HarddiskVolume33\a.exe")


class Refused(unittest.TestCase):
    def found(self, events, files):
        return I.refused_files([I.parse_ci_event(x) for x in events], MOD, GAME, DEVICES,
                               file_hash=lambda p: files.get(I._key(p)))

    def test_only_refusals_of_the_files_as_they_are_now_count(self):
        dll, exe, gone = MOD + r"\wowbg3.dll", MOD + r"\benilla\benilla.exe", MOD + r"\server\bin\realmd.exe"
        files = {I._key(dll): "aa" * 32, I._key(exe): "cc" * 32}
        out = self.found([event(3077, dev(dll), "aa" * 32),          # this build: counts
                          event(3077, dev(exe), "bb" * 32),          # an older build of it: does not
                          event(3077, dev(gone), "dd" * 32)], files)  # not there any more: does not
        self.assertEqual([(e["path"], e["owner"]) for e in out], [(dll, "mod")])

    def test_one_entry_per_file_the_newest(self):
        dll = MOD + r"\wowbg3.dll"
        out = self.found([event(3077, dev(dll), "aa" * 32, when="2030-01-03T00:00:00Z"),
                          event(3077, dev(dll), "aa" * 32, when="2030-01-01T00:00:00Z")], {I._key(dll): "aa" * 32})
        self.assertEqual([e["time"][:10] for e in out], ["2030-01-03"])

    def test_whose_file_it_is(self):
        loader, upd = GAME + r"\bin\version.dll", GAME + r"\bin\DWrite.dll"
        se = r"C:\Users\p\AppData\Local\BG3ScriptExtender\ScriptExtender\34.0.0.0_x\BG3ScriptExtender.dll"
        theirs, unrelated = GAME + r"\bin\NativeMods\other.dll", r"C:\Tools\thing.exe"
        files = {I._key(p): "aa" * 32 for p in (loader, upd, se, theirs, unrelated)}
        out = self.found([event(3077, dev(p), "aa" * 32) for p in (loader, upd, se, theirs)]
                         + [event(3077, dev(unrelated), "aa" * 32, process=dev(r"C:\Windows\explorer.exe"))], files)
        self.assertEqual({e["path"]: e["owner"] for e in out},
                         {loader: "mod", upd: "extender", se: "extender", theirs: "other"})


class Report(unittest.TestCase):
    def entry(self, eid=3077, path=MOD + r"\wowbg3.dll", owner="mod", policy=I.SAC_POLICY, name="VerifiedAndReputableDesktop"):
        return {"id": eid, "time": "2030-01-02T03:04:05.6Z", "file": path, "process": "", "sha256": "aa" * 32,
                "policy": policy, "policy_name": name, "path": path, "owner": owner}

    def test_a_refused_file_is_named_with_what_it_does_and_the_choice_is_his(self):
        text, status = I.check_report("on", [self.entry()], MOD)
        self.assertEqual(status, 1)
        self.assertIn("wowbg3.dll: the mod's main plugin", text)
        self.assertIn("wait for a signed release", text)
        self.assertIn("never changes it", text)

    def test_evaluation_mode_names_what_it_would_refuse(self):
        text, status = I.check_report("evaluation", [self.entry(eid=3076)], MOD)
        self.assertEqual(status, 0)
        self.assertIn("would refuse", text)
        self.assertIn("wowbg3.dll", text)

    def test_with_it_off_old_refusals_do_not_count(self):
        text, status = I.check_report("off", [self.entry()], MOD)
        self.assertEqual(status, 0)
        self.assertIn("Smart App Control is off", text)
        self.assertNotIn("wowbg3.dll", text)

    def test_the_extender_is_said_to_be_norbytes(self):
        text, _ = I.check_report("on", [self.entry(path=GAME + r"\bin\DWrite.dll", owner="extender")], MOD)
        self.assertIn("Norbyte", text)

    def test_another_policy_is_named(self):
        text, status = I.check_report("off", [self.entry(policy="{1234}", name="Contoso apps")], MOD)
        self.assertEqual(status, 1)
        self.assertIn("Contoso apps", text)

    def test_nothing_refused(self):
        text, status = I.check_report("on", [], MOD)
        self.assertEqual(status, 0)
        self.assertIn("refused none", text)

    def test_an_unreadable_log_says_where_else_to_look(self):
        text, status = I.check_report("on", [], MOD, error="Access is denied")
        self.assertEqual(status, 0)
        self.assertIn("Protection history", text)


class SmartAppControl(Base):
    def test_on_installs_and_says_what_to_check_after_the_first_start(self):
        out = io.StringIO()
        with mock.patch.object(I, "smart_app_control", return_value="on"), mock.patch.object(I, "check", return_value=0) as c, \
                mock.patch("sys.stdout", out):
            self.assertEqual(I.main(["--game", str(self.game), "--mod", str(self.tmp / "mod")]), 0)
        self.assertEqual((self.game / "bin/version.dll").read_bytes(), b"our loader")
        self.assertIn("--check", out.getvalue())
        self.assertTrue(c.call_args.kwargs["only_found"])     # at install, only an earlier start's refusals are said

    def test_evaluation_installs_and_warns(self):
        with mock.patch.object(I, "smart_app_control", return_value="evaluation"), mock.patch.object(I, "check", return_value=0):
            self.assertEqual(self.run_install(), 0)
        self.assertEqual((self.game / "bin/version.dll").read_bytes(), b"our loader")

    def test_off_or_unknown_installs(self):
        for state in ("off", None):
            with mock.patch.object(I, "smart_app_control", return_value=state):
                self.assertEqual(self.run_install(), 0)

    def test_check_reads_and_changes_nothing(self):
        with mock.patch.object(I, "smart_app_control", return_value="on"), \
                mock.patch.object(I, "read_ci_events", return_value=[]), mock.patch("sys.stdout", io.StringIO()):
            self.assertEqual(I.main(["--check", "--game", str(self.game), "--mod", str(self.tmp / "mod")]), 0)
        self.assertEqual(sorted(p.name for p in (self.game / "bin").iterdir()), ["bg3.exe"])

    def test_check_on_a_system_without_the_log(self):
        with mock.patch.object(I, "read_ci_events", side_effect=OSError(2, "no such log")), \
                mock.patch("sys.stdout", io.StringIO()) as out:
            self.assertEqual(I.check(str(self.game), str(self.tmp / "mod"), "on"), 0)
        self.assertIn("Could not read", out.getvalue())

    def test_the_installer_never_writes_smart_app_control(self):
        src = (ROOT / "release/win/install.py").read_text(encoding="utf-8")
        for call in ("SetValue", "CreateKey", "DeleteValue", "DeleteKey", "CiTool", "reg.exe", "reg add"):
            self.assertNotIn(call, src)


if __name__ == "__main__":
    unittest.main()
