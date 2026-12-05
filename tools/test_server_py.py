"""server/wowbg3_server.py against stand-in programs (a mangosd that answers its console, a realmd, a MariaDB that
says it is up while its marker file exists): start, console, status, stop; run in the foreground and stopped as the
launcher stops it; a pid file whose process is someone else's. Unix only (the stand-ins are scripts)."""
import os, signal, subprocess, sys, tempfile, textwrap, time, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SERVER = ROOT / "server/wowbg3_server.py"

MANGOSD = r'''
import signal, sys, time
signal.signal(signal.SIGINT, lambda *_: (print("Halting process...", flush=True), sys.exit(0)))
print("World initialized", flush=True)
for line in sys.stdin:
    line = line.strip()
    print("mangos>" , flush=True)
    if line == "server shutdown 0":
        print("Halting process...", flush=True); sys.exit(0)
    if line.startswith("wowbg3 "):
        w = line.split()
        print("WOWBG3 %s ok" % (w[1] if w[1] in ("inv", "loot", "vendor") else w[2]), flush=True)
    else:
        print("ran: " + line, flush=True)
time.sleep(3600)
'''
REALMD = "import time\ntime.sleep(3600)\n"
MARIADBD = r'''
import os, signal, sys, time
d = [a.split("=", 1)[1] for a in sys.argv if a.startswith("--datadir=")][0]
open(os.path.join(d, "UP"), "w").close()
def bye(*_):
    os.unlink(os.path.join(d, "UP")); sys.exit(0)
signal.signal(signal.SIGTERM, bye)
time.sleep(3600)
'''
MARIADB = r'''
import os, sys
v = os.environ["WOWBG3_SERVER_VAR"]
sys.exit(0 if os.path.exists(os.path.join(v, "db", "UP")) else 1)
'''


def script(path, body, py=None):
    """A stand-in program run by this Python. py: a path to it without spaces (a shebang line cannot hold one: the
    venv of a checkout under "My Stuff" made every stand-in fail to start)."""
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("#!%s\n%s" % (py or sys.executable, textwrap.dedent(body)))
    path.chmod(0o755)


@unittest.skipIf(os.name == "nt", "the stand-ins are Unix scripts")
class Server(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="wbs"))
        self.root = self.tmp / "server"
        (self.root).mkdir()
        os.symlink(SERVER, self.root / "wowbg3_server.py")
        py = self.tmp / "py"
        os.symlink(sys.executable, py)
        script(self.root / "bin/mangosd", MANGOSD, py)
        script(self.root / "bin/realmd", REALMD, py)
        script(self.root / "mariadb/bin/mariadbd", MARIADBD, py)
        script(self.root / "mariadb/bin/mariadb", MARIADB, py)
        self.var = self.tmp / "var"
        for d in ("db", "etc", "logs", "run"):
            (self.var / d).mkdir(parents=True)
        (self.var / "secrets.env").write_text("ROOT_PASS=r\nMANGOS_PASS=m\n")
        # A server set up with TCP ports, as the first Windows ones were: its next start moves it to the socket files.
        (self.var / "etc/mangosd.conf").write_text(
            "DataDir = x\nLogsDir = x\nHonorDir = x\nPidFile = x\nAutoHonorRestart = 1\nReusableGuidPoolSize = 1\nInstance.IgnoreRaid = 0\n"
            'BindIP = "127.0.0.1"\nNetwork.TcpNoDelay = 1\nLoginDatabase.Info = "127.0.0.1;3310;mangos;m;realmd"\n'
            'WorldDatabase.Info = "x"\nCharacterDatabase.Info = "x"\nLogsDatabase.Info = "x"\n')
        (self.var / "etc/realmd.conf").write_text('LogsDir = x\nPidFile = x\nBindIP = "127.0.0.1"\nLoginDatabaseInfo = "x"\n')
        (self.var / ".initialized").touch()
        self.env = dict(os.environ, WOWBG3_SERVER_VAR=str(self.var), PYTHONPATH=str(ROOT / "tools"))
        self.env.pop("WOWBG3_HOME", None)

    def tearDown(self):
        self.cmd("stop")
        for f in (self.var / "run").glob("*.pid"):
            try:
                os.kill(int(f.read_text().split()[0]), signal.SIGKILL)
            except (OSError, ValueError):
                pass

    def cmd(self, *args, timeout=60):
        return subprocess.run([sys.executable, str(self.root / "wowbg3_server.py"), *args], env=self.env, capture_output=True,
                              text=True, timeout=timeout)

    def test_start_console_status_stop(self):
        r = self.cmd("start")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("running", r.stdout)
        self.assertIn("mangosd running", self.cmd("status").stdout)
        out = self.cmd("console", "wowbg3 vendor list", "3").stdout
        self.assertIn("WOWBG3 vendor ok", out)
        self.assertNotIn("mangos>", out)
        self.assertIn("ran: account create bob secret", self.cmd("console", "account create bob secret", "1").stdout)
        conf = (self.var / "etc/mangosd.conf").read_text()
        self.assertIn("AutoHonorRestart = 0", conf)
        self.assertIn(str(self.var / "logs"), conf)
        # No TCP: the world server on its socket file, the database by its socket, both named for the coordinator.
        sockets = dict(l.split("=", 1) for l in (self.var / "sockets.env").read_text().split())
        self.assertIn('BindIP = "unix:%s"' % sockets["WORLD_SOCKET"], conf)
        self.assertIn("Network.TcpNoDelay = 0", conf)
        self.assertIn('LoginDatabase.Info = ".;', conf)
        self.assertIn('BindIP = "unix:%s"' % sockets["AUTH_SOCKET"], (self.var / "etc/realmd.conf").read_text())
        self.assertEqual(self.cmd("stop").returncode, 0)
        self.assertIn("ran: saveall", (self.var / "logs/mangosd.out").read_text())
        st = self.cmd("status").stdout
        self.assertEqual(st.count("stopped"), 3, st)
        self.assertFalse((self.var / "db/UP").exists())

    def test_run_stops_cleanly_when_asked(self):
        p = subprocess.Popen([sys.executable, str(self.root / "wowbg3_server.py"), "run", str(self.tmp)], env=self.env,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        for _ in range(200):
            if (self.var / "run/state").exists() and (self.var / "run/state").read_text().strip() == "running":
                break
            time.sleep(0.05)
        self.assertEqual((self.var / "run/state").read_text().strip(), "running")
        self.assertIn("WOWBG3 inv ok", self.cmd("console", "wowbg3 inv list", "3").stdout)
        p.send_signal(signal.SIGTERM)
        out, _ = p.communicate(timeout=60)
        self.assertEqual(p.returncode, 0, out)
        self.assertEqual((self.var / "run/state").read_text().strip(), "stopped")
        self.assertIn("ran: saveall", (self.var / "logs/mangosd.out").read_text())
        self.assertFalse((self.var / "db/UP").exists())

    def test_run_fails_when_a_daemon_dies(self):
        p = subprocess.Popen([sys.executable, str(self.root / "wowbg3_server.py"), "run", str(self.tmp)], env=self.env,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        for _ in range(200):
            if (self.var / "run/state").exists() and (self.var / "run/state").read_text().strip() == "running":
                break
            time.sleep(0.05)
        os.kill(int((self.var / "run/realmd.pid").read_text().split()[0]), signal.SIGKILL)
        out, _ = p.communicate(timeout=60)
        self.assertEqual(p.returncode, 1, out)
        self.assertIn("realmd stopped by itself", out)
        self.assertEqual((self.var / "run/state").read_text().strip(), "failed")

    def test_a_pid_file_naming_someone_elses_process_is_not_ours(self):
        other = subprocess.Popen(["sleep", "30"])
        try:
            (self.var / "run/mangosd.pid").write_text("%d some-other-start\n" % other.pid)
            self.assertIn("mangosd stopped", self.cmd("status").stdout)
            self.assertFalse((self.var / "run/mangosd.pid").exists())
            self.assertIsNone(other.poll())          # and it was not touched
        finally:
            other.kill()


if __name__ == "__main__":
    unittest.main()
