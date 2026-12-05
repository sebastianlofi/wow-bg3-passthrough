#!/usr/bin/env python3
"""test_server_dbpack.py: server/wowbg3_server.py's databases at the first start, and its dbpack command, against
stand-in programs (MariaDB's server, client and installer, fetch-sql.py) that write down every call.

  init with server/dbpack there: the pack unpacked (the real dbpack.py), root given its password, the server's account
  and the realm made, the pack's sql.version kept; no installer, nothing imported;
  init without one, or with WOWBG3_SQL_DIR set: the SQL imported as before;
  dbpack OUT_DIR: installer with --cross-bootstrap, the SQL imported with root's empty password, the installer's other
  accounts dropped, no account of ours, a clean shutdown (innodb_fast_shutdown 0), the pack and its notes written,
  my.ini left out; refused for an account the installer does not make, a name with a capital, and this machine's
  name left in MariaDB's own tables;
  Windows (the module's WINDOWS set, programs not run): the unpack on MariaDB's named pipe, root and the server's
  account at 'localhost'.

Unix only (the stand-ins are scripts). Run: python3 tools/test_server_dbpack.py
"""
import importlib.util, json, os, signal, socket, subprocess, sys, tarfile, tempfile, textwrap, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('dbpack', str(ROOT / 'server/dbpack.py'))
dbpack = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dbpack)

# Each stand-in appends {"prog", "argv", "stdin"} to $WOWBG3_SERVER_VAR/../calls.jsonl.
LOG = r'''
import json, os, sys
def log(prog, stdin=""):
    with open(os.path.join(os.path.dirname(os.environ["WOWBG3_SERVER_VAR"]), "calls.jsonl"), "a") as f:
        f.write(json.dumps({"prog": prog, "argv": sys.argv[1:], "stdin": stdin}) + "\n")
'''
MARIADBD = LOG + r'''
import signal, time
d = [a.split("=", 1)[1] for a in sys.argv if a.startswith("--datadir=")][0]
log("mariadbd")
open(os.path.join(d, "UP"), "w").close()
def bye(*_):
    os.unlink(os.path.join(d, "UP")); sys.exit(0)
signal.signal(signal.SIGTERM, bye)
time.sleep(3600)
'''
# The client: up while the server's marker is there; canned answers to the queries dbpack asks (files beside calls.jsonl
# change them); an import's SQL read from stdin and written down.
MARIADB = LOG + r'''
v = os.environ["WOWBG3_SERVER_VAR"]
t = os.path.dirname(v)
if not os.path.exists(os.path.join(v, "db", "UP")):
    print("ERROR 2002: Can't connect", file=sys.stderr); sys.exit(1)
e = sys.argv[sys.argv.index("-e") + 1] if "-e" in sys.argv else None
def canned(name, default):
    p = os.path.join(t, name)
    return open(p).read() if os.path.exists(p) else default
if e is None:
    log("mariadb", sys.stdin.buffer.read().decode())
    sys.exit(0)
log("mariadb")
if "FROM mysql.global_priv" in e:
    sys.stdout.write(canned("accounts.txt", "root\t127.0.0.1\nroot\t::1\n"))
elif "CURRENT_USER()" in e:
    print("root@localhost")
elif "information_schema.TABLES" in e:
    sys.stdout.write(canned("badnames.txt", ""))
elif "VERSION()" in e:
    print("11.4.8-MariaDB\t0")
'''
# MariaDB's installer: system tables in ./db (and a my.ini, as Windows' installer writes one).
INSTALL_DB = LOG + r'''
log("install-db")
t = os.path.dirname(os.environ["WOWBG3_SERVER_VAR"])
os.makedirs("db/mysql", exist_ok=True)
host = open(os.path.join(t, "hostname-in-db")).read() if os.path.exists(os.path.join(t, "hostname-in-db")) else ""
open("db/mysql/global_priv.MAD", "w").write("root localhost " + host)
open("db/aria_log.00000001", "w").write("log")
open("db/my.ini", "w").write("[mysqld]\ndatadir=C:/Users/someone/db\n")
'''
FETCH_SQL = r'''
import os, sys
c = sys.argv[1]
if c == "fetch":
    d = sys.argv[2]
    os.makedirs(os.path.join(d, "migrations"), exist_ok=True)
    for f in ("world", "characters", "logon", "logs"):
        open(os.path.join(d, f + ".sql"), "w").write("-- %s\n" % f)
    for f in ("world", "characters", "logon", "logs"):
        open(os.path.join(d, "migrations", f + "_db_updates.sql"), "w").write("-- %s updates\n" % f)
    open(os.path.join(d, ".complete"), "w").close()
elif c == "feed":
    sys.stdout.write(open(sys.argv[2]).read())
elif c == "version":
    print("v-test")
'''
MANGOSD_DIST = ''.join('%s = x\n' % k for k in (
    'DataDir', 'LogsDir', 'HonorDir', 'LoginDatabase.Info', 'WorldDatabase.Info', 'CharacterDatabase.Info',
    'LogsDatabase.Info', 'BindIP', 'WorldServerPort', 'Console.Enable', 'Ra.Enable', 'SOAP.Enabled', 'PlayerLimit',
    'GM.LoginState', 'GM.Visible', 'GM.CheatGod', 'Warden.WinEnabled', 'Warden.OSXEnabled', 'PidFile'))
REALMD_DIST = ''.join('%s = x\n' % k for k in ('LoginDatabaseInfo', 'BindIP', 'RealmServerPort', 'LogsDir', 'PidFile'))


def script(path, body, py):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text('#!%s\n%s' % (py, textwrap.dedent(body)))
    path.chmod(0o755)


@unittest.skipIf(os.name == 'nt', 'the stand-ins are Unix scripts')
class ServerDb(unittest.TestCase):
    def setUp(self):
        self.t = Path(tempfile.mkdtemp(prefix='wbd'))
        self.root = self.t / 'server'
        self.root.mkdir()
        os.symlink(ROOT / 'server/wowbg3_server.py', self.root / 'wowbg3_server.py')
        os.symlink(ROOT / 'server/dbpack.py', self.root / 'dbpack.py')
        (self.root / 'fetch-sql.py').write_text(FETCH_SQL)
        py = self.t / 'py'   # a shebang path without spaces
        os.symlink(sys.executable, py)
        script(self.root / 'mariadb/bin/mariadbd', MARIADBD, py)
        script(self.root / 'mariadb/bin/mariadb', MARIADB, py)
        script(self.root / 'mariadb/scripts/mariadb-install-db', INSTALL_DB, py)
        (self.root / 'etc').mkdir()
        (self.root / 'etc/mangosd.conf.dist').write_text(MANGOSD_DIST)
        (self.root / 'etc/realmd.conf.dist').write_text(REALMD_DIST)
        (self.t / 'wow/Data').mkdir(parents=True)
        self.var = self.t / 'var'
        (self.var / 'data').mkdir(parents=True)
        (self.var / 'data/.complete').touch()   # the maps are another test's
        self.env = dict(os.environ, WOWBG3_SERVER_VAR=str(self.var), PYTHONPATH=str(ROOT / 'tools'))
        for k in ('WOWBG3_SQL_DIR', 'WOWBG3_SQL_PACK', 'WOWBG3_HOME'):
            self.env.pop(k, None)

    def tearDown(self):
        for f in (self.var / 'run').glob('*.pid'):
            try:
                os.kill(int(f.read_text().split()[0]), signal.SIGKILL)
            except (OSError, ValueError):
                pass
        subprocess.run(['rm', '-rf', str(self.t)])

    def cmd(self, *args, env=None):
        return subprocess.run([sys.executable, str(self.root / 'wowbg3_server.py')] + list(args), env=env or self.env,
                              capture_output=True, text=True, timeout=120)

    def calls(self, prog=None):
        f = self.t / 'calls.jsonl'
        rows = [json.loads(l) for l in f.read_text().splitlines()] if f.exists() else []
        return [r for r in rows if prog is None or r['prog'] == prog]

    def statements(self):
        return [r['argv'][r['argv'].index('-e') + 1] for r in self.calls('mariadb') if '-e' in r['argv']]

    def imported(self):
        return ''.join(r['stdin'] for r in self.calls('mariadb'))

    def make_pack(self):
        d = self.t / 'packsrc'
        (d / 'mysql').mkdir(parents=True)
        (d / 'mysql/global_priv.MAD').write_bytes(b'root localhost')
        (d / 'mangos').mkdir()
        (d / 'mangos/creature.frm').write_bytes(b'frm' * 100)
        out = sys.stdout
        sys.stdout = open(os.devnull, 'w')
        try:
            dbpack.pack(d, self.root / 'dbpack')
        finally:
            sys.stdout.close()
            sys.stdout = out
        (self.root / 'dbpack/sql.version').write_text('v-pack\n')

    def assert_initialised(self, r):
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertTrue((self.var / '.initialized').exists())
        self.assertFalse((self.var / 'db/UP').exists(), 'MariaDB left running')
        s = self.statements()
        self.assertTrue(any("ALTER USER 'root'@'localhost' IDENTIFIED BY" in x for x in s))
        self.assertTrue(any("CREATE USER IF NOT EXISTS 'mangos'@'localhost'" in x for x in s))
        self.assertTrue(any('INSERT INTO realmlist' in x for x in s))
        alter = next(r for r in self.calls('mariadb') if '-e' in r['argv'] and 'ALTER USER' in r['argv'][r['argv'].index('-e') + 1])
        self.assertFalse(any(a.startswith('-p') for a in alter['argv']), 'a new root has no password to give')
        # The core reaches MariaDB by its socket ("." host, no TCP) and listens on socket files itself.
        sock = (self.var / 'run/socket').read_text().strip()
        conf = (self.var / 'etc/mangosd.conf').read_text()
        self.assertIn('LoginDatabase.Info = ".;%s;mangos;' % sock, conf)
        self.assertIn('BindIP = "unix:', conf)
        self.assertIn('BindIP = "unix:', (self.var / 'etc/realmd.conf').read_text())
        for c in self.calls('mariadb'):
            self.assertIn('--socket=%s' % sock, c['argv'])

    def test_init_unpacks_the_pack_when_the_release_carries_one(self):
        self.make_pack()
        r = self.cmd('init', str(self.t / 'wow'))
        self.assert_initialised(r)
        self.assertEqual((self.var / 'db/mangos/creature.frm').read_bytes(), b'frm' * 100)
        self.assertEqual(self.calls('install-db'), [])
        self.assertEqual(self.imported(), '')
        self.assertFalse(any('CREATE DATABASE' in x for x in self.statements()))
        self.assertEqual((self.var / 'sql.version').read_text(), 'v-pack\n')
        self.assertFalse((self.var / 'sql').exists())
        self.assertIn('unpacking the database', r.stdout)

    def test_init_imports_without_a_pack(self):
        r = self.cmd('init', str(self.t / 'wow'))
        self.assert_initialised(r)
        (inst,) = self.calls('install-db')
        self.assertIn('--cross-bootstrap', inst['argv'])
        self.assertIn('--skip-test-db', inst['argv'])
        got = self.imported()
        for f in ('world', 'characters', 'logon', 'logs', 'world updates', 'logs updates'):
            self.assertIn('-- %s\n' % f, got)
        self.assertTrue(any('CREATE DATABASE IF NOT EXISTS `mangos`' in x for x in self.statements()))
        self.assertEqual((self.var / 'sql.version').read_text(), 'v-test\n')
        self.assertFalse((self.var / 'sql').exists(), 'the unpacked SQL goes once imported')

    def test_init_imports_the_given_sql_even_with_a_pack(self):
        self.make_pack()
        sqld = self.t / 'given'
        subprocess.run([sys.executable, str(self.root / 'fetch-sql.py'), 'fetch', str(sqld)], check=True)
        r = self.cmd('init', str(self.t / 'wow'), env=dict(self.env, WOWBG3_SQL_DIR=str(sqld)))
        self.assert_initialised(r)
        self.assertEqual(len(self.calls('install-db')), 1)
        self.assertIn('-- world\n', self.imported())
        self.assertFalse((self.var / 'db/mangos/creature.frm').exists())
        self.assertTrue((sqld / 'world.sql').exists(), 'a given SQL folder is kept')

    def test_dbpack_makes_the_pack(self):
        out = self.t / 'pack'
        r = self.cmd('dbpack', str(out))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        (inst,) = self.calls('install-db')
        self.assertIn('--cross-bootstrap', inst['argv'])
        self.assertIn('-- world\n', self.imported())
        for c in self.calls('mariadb'):
            self.assertFalse(any(a.startswith('-p') for a in c['argv']), 'root has no password in a pack: %r' % c['argv'])
        s = self.statements()
        self.assertIn("DROP USER 'root'@'127.0.0.1', 'root'@'::1'; FLUSH PRIVILEGES;", s)
        self.assertTrue(any('DROP DATABASE IF EXISTS test' in x for x in s))
        self.assertFalse(any('mangos' in x and 'CREATE USER' in x for x in s), 'no account of ours in a pack')
        self.assertFalse(any('realmlist' in x for x in s))
        self.assertIn('SET GLOBAL innodb_fast_shutdown = 0', s[-1], 'the clean shutdown is asked for last')
        self.assertFalse((self.var / 'db/UP').exists(), 'MariaDB left running')
        name = (out / 'db.sha256').read_text().split()[1]
        self.assertEqual(sorted(p.name for p in out.iterdir()), sorted(['SOURCE.md', 'db.sha256', 'pack.info', 'sql.version', name]))
        self.assertEqual((out / 'sql.version').read_text(), 'v-test\n')
        info = dict(l.split('=', 1) for l in (out / 'pack.info').read_text().splitlines())
        self.assertEqual((info['mariadb'], info['names'], info['lower_case_table_names']), ('11.4.8-MariaDB', 'lowercase', '0'))
        self.assertIn('vmangos', (out / 'SOURCE.md').read_text())
        dbpack.unpack(out, self.t / 'back')
        got = sorted(p.relative_to(self.t / 'back').as_posix() for p in (self.t / 'back').rglob('*') if p.is_file())
        self.assertIn('mysql/global_priv.MAD', got)
        self.assertNotIn('my.ini', got)

    def test_dbpack_wants_a_var_of_its_own(self):
        (self.var / 'db').mkdir()
        r = self.cmd('dbpack', str(self.t / 'pack'))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('var/ of its own', r.stderr)

    def refused(self, why):
        out = self.t / 'pack'
        r = self.cmd('dbpack', str(out))
        self.assertNotEqual(r.returncode, 0, r.stdout)
        self.assertIn(why, r.stderr)
        self.assertFalse((out / 'db.sha256').exists())
        self.assertFalse((self.var / 'db/UP').exists(), 'MariaDB left running after a refusal')

    def test_dbpack_refuses_an_account_the_installer_does_not_make(self):
        (self.t / 'accounts.txt').write_text('root\t127.0.0.1\nbob\t%\n')
        self.refused('installer does not make: bob@%')

    def test_dbpack_refuses_a_name_with_a_capital(self):
        (self.t / 'badnames.txt').write_text('mangos.Creature\n')
        self.refused('mangos.Creature')

    @unittest.skipIf(socket.gethostname().lower() in ('', 'localhost'), 'no machine name to find')
    def test_dbpack_refuses_this_machines_name_left_in_the_data_folder(self):
        (self.t / 'hostname-in-db').write_text(socket.gethostname().lower())
        self.refused("this machine's name (mysql/global_priv.MAD)")


class WindowsUnpack(unittest.TestCase):
    """The first start's unpack as it runs on Windows (WINDOWS set in the module; every program call written down
    instead of run): MariaDB on its named pipe with no networking, every client call by that pipe, root and the
    server's account both at 'localhost', which is the host MariaDB gives a pipe login (sql/sql_connect.cc,
    VIO_TYPE_NAMEDPIPE), so a pack made on Linux with root@localhost serves it."""

    def setUp(self):
        self.t = Path(tempfile.mkdtemp(prefix='wbw'))
        spec = importlib.util.spec_from_file_location('wowbg3_server_win', str(ROOT / 'server/wowbg3_server.py'))
        m = self.m = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(m)
        m.WINDOWS, m.EXE = True, '.exe'
        m.ROOT = self.t / 'server'
        m.MDB = m.ROOT / 'mariadb'
        m.V = self.t / 'var'
        m.RUN = m.V / 'run'
        (m.ROOT / 'dbpack').mkdir(parents=True)
        (m.ROOT / 'dbpack/sql.version').write_text('v-pack\n')
        for d in ('run', 'logs'):
            (m.V / d).mkdir(parents=True)
        (m.V / 'secrets.env').write_text('ROOT_PASS=r\nMANGOS_PASS=m\n')
        self.runs, self.spawned, up = [], [], []

        def run(argv, **kw):
            self.runs.append([str(a) for a in argv])
            if 'dbpack.py' in str(argv[1:2]):
                (m.V / 'db/mysql').mkdir(parents=True)
            return subprocess.CompletedProcess(argv, 0, '', '')
        m.subprocess = type('sp', (), {'run': staticmethod(run), 'PIPE': subprocess.PIPE, 'STDOUT': subprocess.STDOUT,
                                       'CompletedProcess': subprocess.CompletedProcess})
        m.spawn = lambda name, argv, out, stdin=None, own=False: (self.spawned.append(argv), up.append(name))
        m.alive = lambda name: name in up
        m.db_ready = lambda: True

    def tearDown(self):
        subprocess.run(['rm', '-rf', str(self.t)])

    def test_unpack_runs_on_the_named_pipe(self):
        m = self.m
        m.unpack_db()
        pipe = m.db_pipe()
        self.assertRegex(pipe, r'^wowbg3-[0-9a-f]{8}$')
        (server,) = self.spawned
        self.assertTrue(server[0].endswith('mariadbd.exe'))
        for a in ('--enable-named-pipe', '--socket=%s' % pipe, '--skip-networking'):
            self.assertIn(a, server)
        self.assertFalse([a for a in server if a.startswith(('--port', '--bind-address'))])
        self.assertEqual((m.RUN / 'socket').read_text(), pipe + '\n')
        clients = [r for r in self.runs if r[0].endswith('mariadb.exe')]
        self.assertTrue(clients)
        for c in clients:
            self.assertEqual(c[1:3], ['--protocol=PIPE', '--socket=%s' % pipe], c)
            self.assertFalse([a for a in c if a.startswith(('--host', '--port'))], c)
        said = ' '.join(c[c.index('-e') + 1] for c in clients if '-e' in c)
        self.assertIn("ALTER USER 'root'@'localhost'", said)
        self.assertIn("CREATE USER IF NOT EXISTS 'mangos'@'localhost'", said)
        self.assertNotIn("'mangos'@'127.0.0.1'", said)
        self.assertEqual((m.V / 'sql.version').read_text(), 'v-pack\n')
        self.assertEqual(m.db_info(), '".;%s;mangos;m' % pipe)


if __name__ == '__main__':
    unittest.main()
