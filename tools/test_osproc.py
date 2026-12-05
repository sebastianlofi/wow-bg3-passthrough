"""tools/osproc.py: a process alive, its program, a child that is asked to stop and one that is ended."""
import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import osproc  # noqa: E402

POLITE = ("import sys, time\nsys.path.insert(0, %r)\nimport osproc\nstop = {}\nosproc.on_stop(lambda: stop.update(now=True))\n"
          "print('up', flush=True)\nwhile not stop: time.sleep(0.02)\nprint('asked', flush=True)\n") % str(Path(__file__).resolve().parent)
DEAF = "import signal, time\nsignal.signal(signal.SIGTERM, signal.SIG_IGN)\nprint('up', flush=True)\ntime.sleep(60)\n"


def wait_for(path, word, seconds=5.0):
    end = time.time() + seconds
    while time.time() < end:
        if word in Path(path).read_text():
            return True
        time.sleep(0.02)
    return False


class Alive(unittest.TestCase):
    def test_this_process_is_alive_and_nonsense_is_not(self):
        self.assertTrue(osproc.alive(os.getpid()))
        for bad in (0, -1, None, "x", ""):
            self.assertFalse(osproc.alive(bad))

    def test_an_ended_child_is_not_alive(self):
        p = subprocess.Popen([sys.executable, "-c", "pass"])
        p.wait()
        self.assertFalse(osproc.alive(p.pid))

    def test_the_program_of_this_process(self):
        # A Python program file (not always sys.executable: macOS's framework python starts another file of its own).
        exe = osproc.exe_path(os.getpid())
        self.assertTrue(exe.is_file())
        self.assertIn("ython", exe.name)


class Children(unittest.TestCase):
    def setUp(self):
        self.log = tempfile.NamedTemporaryFile(suffix=".log", delete=False)

    def tearDown(self):
        self.log.close()
        os.unlink(self.log.name)

    def test_a_child_asked_to_stop_stops_itself(self):
        p = osproc.start([sys.executable, "-u", "-c", POLITE], self.log)
        self.assertTrue(wait_for(self.log.name, "up"))
        self.assertTrue(osproc.stop(p, grace=5.0))
        self.assertEqual(p.returncode, 0)
        self.assertIn("asked", Path(self.log.name).read_text())
        self.assertFalse(osproc.stop(p))                     # gone already

    def test_a_child_that_does_not_listen_is_ended_after_the_grace(self):
        p = osproc.start([sys.executable, "-u", "-c", DEAF], self.log)
        self.assertTrue(wait_for(self.log.name, "up"))
        t0 = time.time()
        self.assertTrue(osproc.stop(p, grace=0.3))
        self.assertLess(time.time() - t0, 5.0)
        self.assertNotEqual(p.returncode, 0)

    def test_hard_ends_it_at_once(self):
        p = osproc.start([sys.executable, "-u", "-c", POLITE], self.log)
        self.assertTrue(wait_for(self.log.name, "up"))
        self.assertTrue(osproc.stop(p, grace=5.0, hard=True))
        self.assertNotIn("asked", Path(self.log.name).read_text())

    def test_a_child_has_its_own_group(self):
        if osproc.WINDOWS:
            self.skipTest("process groups are Unix's; on Windows the child has its own job")
        p = osproc.start([sys.executable, "-u", "-c", POLITE], self.log)
        try:
            self.assertEqual(os.getpgid(p.pid), p.pid)
            self.assertNotEqual(os.getpgid(p.pid), os.getpgid(0))
        finally:
            osproc.stop(p, grace=2.0)


if __name__ == "__main__":
    unittest.main()
