#!/usr/bin/env python3
"""wowbg3_server.py: the portable WoW server, one program for Linux, macOS and Windows.

The same commands and the same var/ as wowbg3-server.sh (whose rules it carries over); it is what Windows runs, where
a bash script cannot, and is to take the bash script's place on Linux and macOS once it has its proof there.

  wowbg3_server.py init WOW_DIR       first run: maps, vmaps and dbc from WOW_DIR/Data; the databases, ready made
                                      from dbpack/ beside this file (dbpack.py) when the release carries it, else
                                      imported from the SQL pack beside it (fetch-sql.py); the configs
  wowbg3_server.py dbpack OUT_DIR     at build time, in a var/ of its own: the SQL imported as a first start without a
                                      ready-made database imports it, MariaDB stopped cleanly, its data folder packed
                                      into OUT_DIR (the release's server/dbpack), as wowbg3-server.sh dbpack does
  wowbg3_server.py start | stop | status
  wowbg3_server.py account NAME PASS [GMLEVEL]
  wowbg3_server.py console 'CMD' [SECONDS]   one line to mangosd's console; prints what it logs
  wowbg3_server.py mmtile MAP X Y [W] | mmtiles MAP X Y [R]   W x0,y0,x1,y1: only those sub-tiles (0-24), as
                                      MMMYYXX.part.mmtile, which the server takes until the whole tile is built
  wowbg3_server.py run WOW_DIR        the release's way (the launcher's [server] child): init on the first run, start,
                                      stay in the foreground; asked to stop (SIGTERM, SIGINT, or on Windows the
                                      launcher's stop event) it stops cleanly (saveall, exit 0); exit 1 when a daemon
                                      dies. var/run/state: init, starting, running, stopping, stopped, failed;
                                      var/run/progress the first start's step, var/run/error why it failed.

var/ is WOWBG3_SERVER_VAR when set (the release: Mods/WOW-BG3/data/server), else this folder's var/.

What differs by system, and only that:
  - MariaDB: a Unix socket in var/run on Linux and macOS, a named pipe on Windows (wowbg3-HASH of var/); no TCP.
  - The world and logon servers listen on socket files (world.sock, auth.sock in var/run or a shorter folder: vmangos
    patch 0035, BindIP "unix:PATH"; AF_UNIX on Windows 10 1803 and later too), named in var/sockets.env for the
    coordinator, which hands them to benilla. Nothing of the server listens on the network.
  - mangosd's console: its standard input is held by the process that started it (`run`, or the small `serve`
    process `start` leaves behind); `console` and `stop` hand it lines through request files in var/run/console.d.
  - Stopping mangosd: SIGINT on Linux and macOS (as the bash script); on Windows its own `server shutdown 0`.
  - "Is this pid ours": a pid file holds the pid and the process's start time (tools/osproc.start_time), so a pid
    handed out again to something else is never taken for the server.
"""
import argparse
import hashlib
import os
import re
import secrets
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(os.path.abspath(__file__)).parent   # the folder it lies in (a link to it is that folder's program)
sys.path.insert(0, str(ROOT.parent / 'tools' / 'link' / 'tools'))   # the release's tools (osproc.py)
sys.path.insert(0, str(ROOT.parent / 'tools'))                        # the source tree's
import osproc  # noqa: E402

WINDOWS = osproc.WINDOWS
EXE = '.exe' if WINDOWS else ''
V = Path(os.environ.get('WOWBG3_SERVER_VAR') or ROOT / 'var')
RUN = V / 'run'
CONSOLE_DIR = RUN / 'console.d'
# The realm list's port is only the realm's label (benilla goes to world.sock); kept for a client without that.
WORLD_PORT = os.environ.get('WOWBG3_WORLD_PORT', '8105')
MDB = ROOT / 'mariadb'
PY = sys.executable


class Failed(Exception):
    pass


def say(text):
    print('wowbg3-server: %s' % text, flush=True)


def die(text):
    raise Failed(text)


def put(path, text):
    """`text` into `path` in one step (a reader sees the old file or the new one)."""
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + '.tmp')
    tmp.write_text(text)
    os.replace(tmp, path)


def progress(text):
    put(RUN / 'progress', text + '\n')


def fail(text):
    put(RUN / 'error', text + '\n')
    die(text)


def state(name):
    put(RUN / 'state', name + '\n')


# ---- MariaDB's address ----
def sock_path(name):
    """var/run/NAME.sock, unless that path is longer than a socket's 107 bytes (the release's var/ is deep in BG3's
    profile); then the first of WOWBG3_SHM, XDG_RUNTIME_DIR and /tmp (Windows: TEMP) where it fits, one per var/."""
    sock = str(RUN / ('%s.sock' % name))
    if len(sock) > 100:
        short = '%s-%s.sock' % (name, hashlib.md5(str(V).encode()).hexdigest()[:8])
        places = (os.environ.get('TEMP'), os.environ.get('TMP')) if WINDOWS else \
            (os.environ.get('WOWBG3_SHM'), os.environ.get('XDG_RUNTIME_DIR'), '/tmp')
        for d in places:
            if d:
                sock = os.path.join(d, short)
                if len(sock) <= 100:
                    break
    if len(sock) > 107:
        die('no socket path for %s under 108 bytes (%s)' % (name, sock))
    return sock


def db_socket():
    """Linux and macOS: MariaDB's socket file."""
    return sock_path('mariadb')


def db_pipe():
    """Windows: MariaDB's named pipe (\\\\.\\pipe\\NAME), one per var/: pipe names are machine-wide."""
    return 'wowbg3-%s' % hashlib.md5(str(V).encode()).hexdigest()[:8]


def world_socket():
    return sock_path('world')


def auth_socket():
    return sock_path('auth')


def db_client_args():
    return ['--protocol=PIPE', '--socket=%s' % db_pipe()] if WINDOWS else ['--socket=%s' % db_socket()]


def mdb_base():
    """MariaDB's folder, by a path without spaces or quotes on Linux and macOS (its scripts break on them): a link in
    var/, else in the user's temp folder."""
    if WINDOWS or not re.search(r'[\s\'"]', str(ROOT) + str(V)):
        return MDB
    V.mkdir(parents=True, exist_ok=True)
    link = V / 'mariadb-base'
    if re.search(r'[\s\'"]', str(V)):
        tmp = os.environ.get('TMPDIR', '/tmp').rstrip('/')
        link = Path('%s/wowbg3-mariadb-%d-%s' % (tmp, os.getuid(), hashlib.md5(str(ROOT).encode()).hexdigest()[:8]))
        if re.search(r'[\s\'"]', str(link)):
            die("no folder without spaces for MariaDB's base link (%s)" % link)
    if link.is_symlink() or link.exists():
        if link.is_symlink() and os.readlink(link) == str(MDB):
            return link
        link.unlink()
    link.symlink_to(MDB)
    return link


def secret(key):
    for line in (V / 'secrets.env').read_text().splitlines():
        if line.startswith(key + '='):
            return line.split('=', 1)[1]
    die('no %s in %s' % (key, V / 'secrets.env'))


def sql(db=None, statement=None, stdin=None, password=True, raw=False):
    """MariaDB's client as root. password: root's from secrets.env (False: a new data folder's root, which has none
    yet; dbpack). raw: tab-separated rows without the column names."""
    argv = [str(mdb_base() / 'bin' / ('mariadb' + EXE))] + db_client_args() + ['-uroot']
    if password:
        argv.append('-p' + secret('ROOT_PASS'))
    if raw:
        argv += ['-N', '-B']
    if db:
        argv.append(db)
    if statement:
        argv += ['-e', statement]
    r = subprocess.run(argv, stdin=stdin, capture_output=True, text=True)
    if r.returncode != 0:
        die('mariadb: %s' % (r.stderr.strip() or 'exit %d' % r.returncode))
    return r.stdout


# ---- our processes: pid files hold "PID START" ----
def pidfile(name):
    return RUN / ('%s.pid' % name)


def note(name, pid):
    put(pidfile(name), '%d %s\n' % (pid, osproc.start_time(pid) or ''))


def pid_of(name):
    """The pid of our `name` while it runs, else None (a pid file whose process is gone or is another is removed)."""
    try:
        pid, _, started = pidfile(name).read_text().strip().partition(' ')
        pid = int(pid)
    except (OSError, ValueError):
        return None
    now = osproc.start_time(pid)
    if now is None or (started and now != started):
        try:
            pidfile(name).unlink()
        except OSError:
            pass
        if now is not None:
            say("%s's pid file named pid %d, which is not our %s: left over" % (name, pid, name))
        return None
    return pid


def alive(name):
    return pid_of(name) is not None


def spawn(name, argv, out, stdin=None, own=False):
    """`argv` started with its output appended to `out`. own: a child of this program that goes with it (run);
    else one that outlives it (start)."""
    out.parent.mkdir(parents=True, exist_ok=True)
    with open(out, 'ab') as f:
        if own:
            p = osproc.start(argv, f, cwd=str(V))
            if stdin is not None:
                die('internal: a console pipe is made by serve')
        else:
            kw = {'creationflags': subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.CREATE_NO_WINDOW | subprocess.DETACHED_PROCESS} \
                if WINDOWS else {'start_new_session': True}
            p = subprocess.Popen([str(a) for a in argv], stdin=stdin if stdin is not None else subprocess.DEVNULL, stdout=f,
                                 stderr=subprocess.STDOUT, cwd=str(V), **kw)
    note(name, p.pid)
    return p


def terminate(name, hard=False):
    pid = pid_of(name)
    if pid is None:
        return
    if WINDOWS or hard:
        if WINDOWS:
            subprocess.run(['taskkill', '/PID', str(pid), '/T', '/F'], capture_output=True)
        else:
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
    else:
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            pass


def wait_gone(name, seconds):
    end = time.time() + seconds
    while time.time() < end:
        if not alive(name):
            return True
        time.sleep(0.25)
    return not alive(name)


# ---- MariaDB ----
def db_start(own=False):
    if alive('mariadb'):
        return
    (V / 'logs').mkdir(parents=True, exist_ok=True)
    argv = [str(mdb_base() / 'bin' / ('mariadbd' + EXE)), '--no-defaults', '--basedir=%s' % mdb_base(), '--datadir=%s' % (V / 'db'),
            '--log-error=%s' % (V / 'logs/mariadb.err'), '--innodb-buffer-pool-size=256M', '--max-connections=50',
            '--character-set-server=utf8mb3', '--collation-server=utf8mb3_general_ci']
    if WINDOWS:
        put(RUN / 'socket', db_pipe() + '\n')
        argv += ['--enable-named-pipe', '--socket=%s' % db_pipe(), '--skip-networking']
    else:
        sock = db_socket()
        Path(sock).parent.mkdir(parents=True, exist_ok=True)
        put(RUN / 'socket', sock + '\n')
        argv += ['--socket=%s' % sock, '--skip-networking']
    spawn('mariadb', argv, V / 'logs/mariadb.out', own=own)
    for _ in range(120):
        if not alive('mariadb'):
            break
        if db_ready():
            return
        time.sleep(0.5)
    die('MariaDB did not start (see var/logs/mariadb.err)')


def db_ready():
    argv = [str(mdb_base() / 'bin' / ('mariadb' + EXE))] + db_client_args() + ['-uroot']
    if (V / '.initialized').exists() or (V / 'secrets.env').exists() and (V / 'db/mysql').exists():
        argv.append('-p' + secret('ROOT_PASS'))
    r = subprocess.run(argv + ['-e', 'SELECT 1'], capture_output=True, text=True)
    if r.returncode == 0:
        return True
    # A new database's root has no password yet: that counts as up too.
    return 'Access denied' in r.stderr


def db_stop(password=True):
    if not alive('mariadb'):
        return
    if WINDOWS:
        try:
            sql(statement='SHUTDOWN', password=password)
        except Failed:
            pass
    else:
        terminate('mariadb')
    if not wait_gone('mariadb', 60):
        die('MariaDB did not stop')


# ---- configs ----
def set_conf(path, **pairs):
    """KEY = value lines of a dist config set to ours (each key must be there once). Keys with dots: pass KEY_DOT."""
    text = path.read_text()
    for key, value in pairs.items():
        key = key.replace('_DOT_', '.')
        text, n = re.subn(r'^' + re.escape(key) + r'\s*=.*$', lambda _m: '%s = %s' % (key, value), text, flags=re.M)
        if n != 1:
            die('config key %s found %d times in %s' % (key, n, path))
    path.write_text(text)


def q(path):
    return '"%s"' % str(path).replace('\\', '/')


def db_info():
    """The core's database string up to the database name: host "." is the local server without TCP, and the second
    field names its socket file (Linux, macOS) or named pipe (Windows), which patch 0035 hands to the client library."""
    where = db_pipe() if WINDOWS else db_socket()
    if ';' in where:
        die('the database socket path has a ";", which the core\'s database string cannot carry (%s)' % where)
    return '".;%s;mangos;%s' % (where, secret('MANGOS_PASS'))


def db_users():
    """The core's database user. By socket or pipe a login comes from 'localhost' on every system (a server set up
    over TCP on Windows had 'mangos'@'127.0.0.1', which the pipe never matches)."""
    host = "'mangos'@'localhost'"
    sql(statement="CREATE USER IF NOT EXISTS %s IDENTIFIED BY '%s'; GRANT ALL ON mangos.* TO %s; GRANT ALL ON characters.* TO %s; "
                  "GRANT ALL ON realmd.* TO %s; GRANT ALL ON logs.* TO %s; FLUSH PRIVILEGES;" % ((host, secret('MANGOS_PASS')) + (host,) * 4))


def folders_conf():
    """The folders of var/ as it is now and the sockets, at every start: a moved var/ keeps working, and a server set
    up with TCP ports moves to the socket files at its next start. No TCP_NODELAY: there is no TCP (the core would
    log a failed option for every client)."""
    db = db_info()
    set_conf(V / 'etc/mangosd.conf', DataDir=q(V / 'data'), LogsDir=q(V / 'logs'), HonorDir=q(V / 'honor'),
             PidFile=q(RUN / 'mangosd-self.pid'), BindIP='"unix:%s"' % world_socket(), Network_DOT_TcpNoDelay='0',
             LoginDatabase_DOT_Info=db + ';realmd"', WorldDatabase_DOT_Info=db + ';mangos"',
             CharacterDatabase_DOT_Info=db + ';characters"', LogsDatabase_DOT_Info=db + ';logs"')
    set_conf(V / 'etc/realmd.conf', LogsDir=q(V / 'logs'), PidFile=q(RUN / 'realmd-self.pid'),
             BindIP='"unix:%s"' % auth_socket(), LoginDatabaseInfo=db + ';realmd"')
    put(V / 'sockets.env', 'WORLD_SOCKET=%s\nAUTH_SOCKET=%s\n' % (world_socket(), auth_socket()))


# ---- init ----
def init(wow):
    wow = Path(wow)
    if not (wow / 'Data').is_dir():
        die('no %s' % (wow / 'Data'))
    if (V / '.initialized').exists():
        die('already initialised (%s); move var/ aside for a new one' % V)
    for d in ('run', 'logs', 'etc', 'data', 'honor'):
        (V / d).mkdir(parents=True, exist_ok=True)
    if not WINDOWS:
        os.chmod(V, 0o700)
    try:
        (RUN / 'error').unlink()
    except OSError:
        pass
    if not (V / 'secrets.env').exists():
        put(V / 'secrets.env', 'ROOT_PASS=%s\nMANGOS_PASS=%s\n' % (secrets.token_hex(16), secrets.token_hex(16)))
        if not WINDOWS:
            os.chmod(V / 'secrets.env', 0o600)
    # 1. Server data from the player's own WoW files.
    if not (V / 'data/.complete').exists():
        say('generating maps, vmaps and dbc from %s' % (wow / 'Data'))
        progress("Making the server's maps from your WoW files")
        t0 = time.time()
        w = V / 'data/work'
        shutil.rmtree(w, ignore_errors=True)
        w.mkdir(parents=True)
        link_data(wow.resolve() / 'Data', w / 'Data')
        tools = ROOT / 'bin/Extractors'
        # The maps and the collision models side by side (they read the same files and write their own folders):
        # one after the other they took 16 s of the first loading screen (as wowbg3-server.sh make_data).
        with open(V / 'logs/extract-maps.log', 'w') as mlog:
            maps = subprocess.Popen([str(tools / ('MapExtractor' + EXE)), '--silent'], cwd=str(w), stdout=mlog,
                                    stderr=subprocess.STDOUT)
            try:
                run_logged([str(tools / ('VMapExtractor' + EXE)), '--silent'], w, V / 'logs/extract-vmaps.log')
                (w / 'vmaps').mkdir(exist_ok=True)
                run_logged([str(tools / ('VMapAssembler' + EXE)), '--silent'], w, V / 'logs/assemble-vmaps.log')
            finally:
                rc = maps.wait()
        if rc != 0:
            fail('MapExtractor failed (see %s)' % (V / 'logs/extract-maps.log'))
        for d in ('maps', 'vmaps'):
            os.replace(w / d, V / 'data' / d)
        (V / 'data/5875').mkdir(exist_ok=True)
        os.replace(w / 'dbc', V / 'data/5875/dbc')
        (V / 'data/mmaps').mkdir(exist_ok=True)
        unlink_data(w / 'Data')
        shutil.rmtree(w, ignore_errors=True)
        (V / 'data/.complete').touch()
        say('data ready in %d s' % (time.time() - t0))
    # 2. The databases: ready made when the release carries them (server/dbpack: MariaDB's data folder after the
    #    import, unpacked in seconds; dbpack.py says why), else vmangos' SQL from the pack the release carries,
    #    imported as before (WOWBG3_SQL_DIR: SQL already made, always imported).
    t0 = time.time()
    if not os.environ.get('WOWBG3_SQL_DIR') and (ROOT / 'dbpack/db.sha256').is_file():
        unpack_db()
    else:
        import_db()
    say('databases ready in %d s' % (time.time() - t0))
    # 3. Configs: the core's own dist files with our settings.
    db = db_info()
    shutil.copy2(ROOT / 'etc/mangosd.conf.dist', V / 'etc/mangosd.conf')
    shutil.copy2(ROOT / 'etc/realmd.conf.dist', V / 'etc/realmd.conf')
    if not WINDOWS:
        os.chmod(V / 'etc/mangosd.conf', 0o600)
        os.chmod(V / 'etc/realmd.conf', 0o600)
    set_conf(V / 'etc/mangosd.conf', DataDir=q(V / 'data'), LogsDir=q(V / 'logs'), HonorDir=q(V / 'honor'),
             LoginDatabase_DOT_Info=db + ';realmd"', WorldDatabase_DOT_Info=db + ';mangos"', CharacterDatabase_DOT_Info=db + ';characters"',
             LogsDatabase_DOT_Info=db + ';logs"', BindIP='"unix:%s"' % world_socket(), WorldServerPort=WORLD_PORT, Console_DOT_Enable='1',
             Ra_DOT_Enable='0', SOAP_DOT_Enabled='0', PlayerLimit='5', GM_DOT_LoginState='0', GM_DOT_Visible='1', GM_DOT_CheatGod='0',
             Warden_DOT_WinEnabled='0', Warden_DOT_OSXEnabled='0', PidFile=q(RUN / 'mangosd-self.pid'))
    set_conf(V / 'etc/realmd.conf', LoginDatabaseInfo=db + ';realmd"', BindIP='"unix:%s"' % auth_socket(),
             LogsDir=q(V / 'logs'), PidFile=q(RUN / 'realmd-self.pid'))
    db_stop()
    try:
        (RUN / 'progress').unlink()
    except OSError:
        pass
    (V / '.initialized').touch()
    say('initialised; start with: %s start' % Path(__file__).name)


def unpack_db():
    """The database as the release carries it (server/dbpack): unpacked and checked (dbpack.py), root given its
    password, the server's account and the realm made. Nothing imported."""
    say('unpacking the database')
    progress('Unpacking the database')
    with open(V / 'logs/dbpack.log', 'w') as log:
        r = subprocess.run([PY, str(ROOT / 'dbpack.py'), 'unpack', str(ROOT / 'dbpack'), str(V / 'db')], stdout=log,
                           stderr=subprocess.STDOUT)
    if r.returncode != 0:
        fail('the database could not be unpacked (see var/logs/dbpack.log)')
    db_start()
    root_password()
    db_users()
    realmlist()
    shutil.copy2(ROOT / 'dbpack/sql.version', V / 'sql.version')


def import_db():
    """No ready-made database: vmangos' SQL, unpacked from the pack the release carries (fetch-sql.py, every file
    checked) and imported into a new data folder."""
    sqld = Path(os.environ.get('WOWBG3_SQL_DIR') or V / 'sql')
    if not os.environ.get('WOWBG3_SQL_DIR') and not (sqld / '.complete').exists():
        fetch_sql(sqld)
    if not (sqld / 'world.sql').exists():
        fail('no world.sql in %s' % sqld)
    say('creating the databases')
    progress('Creating the databases')
    (V / 'db').mkdir(exist_ok=True)
    install_db()
    db_start()
    root_password()
    create_databases()
    db_users()
    import_sql(sqld)
    realmlist()
    put(V / 'sql.version', subprocess.run([PY, str(ROOT / 'fetch-sql.py'), 'version'], capture_output=True, text=True).stdout)
    if not os.environ.get('WOWBG3_SQL_DIR'):
        shutil.rmtree(sqld, ignore_errors=True)


def fetch_sql(sqld):
    """vmangos' SQL unpacked from the sqlpack (WOWBG3_SQL_PACK, else the one beside this file) into `sqld`."""
    say('unpacking the world database (fetch-sql.py, sqlpack)')
    progress('Unpacking the world database')
    pack = os.environ.get('WOWBG3_SQL_PACK') or str(ROOT / 'sqlpack')
    with open(V / 'logs/fetch-sql.log', 'w') as log:
        r = subprocess.run([PY, str(ROOT / 'fetch-sql.py'), 'fetch', str(sqld), '--pack', pack, '--progress', str(RUN / 'progress'),
                            '--error', str(RUN / 'error')], stdout=log, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        err = (RUN / 'error').read_text().strip() if (RUN / 'error').exists() else ''
        fail(err or 'the world database could not be unpacked (see var/logs/fetch-sql.log)')


def root_password():
    """A new data folder's root (no password yet) gets the one in secrets.env."""
    r = subprocess.run([str(mdb_base() / 'bin' / ('mariadb' + EXE))] + db_client_args() + ['-uroot', '-e',
                       "ALTER USER 'root'@'localhost' IDENTIFIED BY '%s'; FLUSH PRIVILEGES;" % secret('ROOT_PASS')], capture_output=True, text=True)
    if r.returncode != 0:
        die('setting the database password: %s' % r.stderr.strip())


def create_databases(password=True):
    for db in ('mangos', 'characters', 'realmd', 'logs'):
        sql(statement='CREATE DATABASE IF NOT EXISTS `%s` DEFAULT CHARSET utf8 COLLATE utf8_general_ci;' % db, password=password)


def import_sql(sqld, password=True):
    """The four databases' SQL in `sqld` imported (the world dump, the other three, then every update)."""
    say('importing the world database (a few minutes)')

    def feed(path, label, db):
        f = subprocess.Popen([PY, str(ROOT / 'fetch-sql.py'), 'feed', str(path), '--label', label, '--progress', str(RUN / 'progress')],
                             stdout=subprocess.PIPE)
        try:
            sql(db, stdin=f.stdout, password=password)
        finally:
            f.stdout.close()
            if f.wait() != 0:
                die('reading %s failed' % path)

    def load(path, db):
        with open(path, 'rb') as f:
            sql(db, stdin=f, password=password)
    feed(sqld / 'world.sql', 'Importing the world database', 'mangos')
    load(sqld / 'characters.sql', 'characters')
    load(sqld / 'logon.sql', 'realmd')
    load(sqld / 'logs.sql', 'logs')
    feed(sqld / 'migrations/world_db_updates.sql', 'Updating the world database', 'mangos')
    progress('Updating the other databases')
    for f, db in (('characters_db_updates.sql', 'characters'), ('logon_db_updates.sql', 'realmd'), ('logs_db_updates.sql', 'logs')):
        load(sqld / 'migrations' / f, db)


def realmlist():
    sql('realmd', "DELETE FROM realmlist; INSERT INTO realmlist (id, name, address, localAddress, localSubnetMask, port, icon, realmflags, "
                  "timezone, allowedSecurityLevel, population, gamebuild_min, gamebuild_max, flag, realmbuilds) VALUES (1, 'WOW-BG3', '127.0.0.1', "
                  "'127.0.0.1', '255.255.255.0', %s, 0, 0, 1, 0, 0, 5875, 5875, 0, '5875');" % WORLD_PORT)


def link_data(src, dst):
    """The extractors read Data/ in their working folder: a link to the player's (a junction on Windows)."""
    if WINDOWS:
        r = subprocess.run(['cmd', '/c', 'mklink', '/J', str(dst), str(src)], capture_output=True, text=True)
        if r.returncode != 0:
            die('linking %s: %s' % (src, r.stderr.strip() or r.stdout.strip()))
    else:
        dst.symlink_to(src)


def unlink_data(link):
    """The link only, never what it points at."""
    if WINDOWS:
        os.rmdir(link)       # a junction is removed as an empty folder, its target untouched
    else:
        link.unlink()


def run_logged(argv, cwd, log):
    with open(log, 'w') as f:
        r = subprocess.run(argv, cwd=str(cwd), stdout=f, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        fail('%s failed (see %s)' % (Path(argv[0]).name, log))


def plain_junction(target, tag):
    """Windows: a directory junction to `target` by a path without spaces or quotes, in the user's temp folder (one per
    install and tag), or `target` itself when its own path has none. MariaDB's installer starts its server through cmd
    with its own path and the data folder's quoted for cmd, which a path with an apostrophe breaks (BG3's own folder is
    "Baldur's Gate 3": 'mysqld.exe is not recognized', 'database creation failed', 2026-11-25), as its scripts break
    on spaces on Linux and macOS (mdb_base)."""
    target = Path(target)
    if not re.search(r'[\s\'"]', str(target)):
        return target
    tmp = os.environ.get('TEMP') or os.environ.get('TMP') or ''
    link = Path(tmp) / ('wowbg3-%s-%s' % (tag, hashlib.md5(str(ROOT).encode()).hexdigest()[:8]))
    if not tmp or re.search(r'[\s\'"]', str(link)):
        die("no folder without spaces or quotes for MariaDB's %s junction (%s)" % (tag, link))
    if os.path.lexists(link):
        if os.path.realpath(link).lower() == os.path.realpath(target).lower():
            return link
        os.rmdir(link)   # a junction: rmdir takes the link only, never what it points at
    r = subprocess.run(['cmd', '/c', 'mklink', '/J', str(link), str(target)], capture_output=True, text=True)
    if r.returncode != 0:
        die('could not make the junction %s (%s)' % (link, (r.stdout + r.stderr).strip()))
    return link


def install_db():
    """MariaDB's system tables in var/db (its own installer, run from var/ with relative paths on Linux and macOS).
    Root without a password, and on Linux and macOS no account named after this machine (--cross-bootstrap, as
    wowbg3-server.sh: the data folder may go into a release, dbpack). Windows' installer has no such switch: it makes
    roots by this machine's name and by address, anonymous accounts and a test database, which dbpack_accounts()
    removes before a pack is made."""
    with open(V / 'logs/install-db.log', 'w') as log:
        if WINDOWS:
            (V / 'db').mkdir(parents=True, exist_ok=True)
            base, data = plain_junction(MDB, 'mariadb'), plain_junction(V / 'db', 'db')
            argv = [str(base / 'bin/mariadb-install-db.exe'), '--datadir=%s' % data]
            r = subprocess.run(argv, stdout=log, stderr=subprocess.STDOUT)
        else:
            base = mdb_base()
            rel = './' + os.path.relpath(base, V) if str(base).startswith(str(V)) else str(base)
            argv = ['%s/scripts/mariadb-install-db' % rel, '--no-defaults', '--basedir=%s' % rel, '--datadir=./db',
                    '--auth-root-authentication-method=normal', '--skip-test-db', '--cross-bootstrap']
            r = subprocess.run(argv, cwd=str(V), stdout=log, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        die('mariadb-install-db failed (see var/logs/install-db.log)')


# ---- dbpack: the database a first start unpacks ----
SOURCE_NOTE = """# The WoW server's database, ready made

`db.tar.*` is MariaDB's data folder holding the database of the vmangos project (https://github.com/vmangos,
GPL-2.0), imported unchanged: the world dump and the core's SQL with its updates, exactly the files `../sql.lock`
pins by address and sha256. Its source is that SQL, which this release carries beside it (`../sqlpack`, with its
own source note and licence); `../wowbg3-server.sh dbpack OUT_DIR` (or `../wowbg3_server.py dbpack OUT_DIR`) makes
this folder from it again. It holds no account, password or character. `pack.info` says which MariaDB made it.
"""
# Names the data folder must not hold for one pack to serve every system: a table or database name with a capital
# (Windows' MariaDB keeps names in lowercase, lower_case_table_names 1, and InnoDB looks a table up by that name), or
# one of Windows' device names, which no file there can have.
NAMES_PORTABLE = ("SELECT CONCAT(TABLE_SCHEMA, '.', TABLE_NAME) FROM information_schema.TABLES "
                  "WHERE TABLE_SCHEMA NOT IN ('information_schema', 'performance_schema') "
                  "AND (BINARY TABLE_NAME <> LOWER(TABLE_NAME) OR BINARY TABLE_SCHEMA <> LOWER(TABLE_SCHEMA) "
                  "OR LOWER(TABLE_NAME) REGEXP '^(con|prn|aux|nul|com[1-9]|lpt[1-9])$' "
                  "OR LOWER(TABLE_SCHEMA) REGEXP '^(con|prn|aux|nul|com[1-9]|lpt[1-9])$')")


def dbpack(out):
    """OUT_DIR: db.tar.* and db.sha256 (dbpack.py), sql.version, pack.info, SOURCE.md. In a var/ of its own
    (WOWBG3_SERVER_VAR, without db/): the SQL from the sqlpack (WOWBG3_SQL_PACK, as sql.lock pins it) imported as
    import_db() imports it, nothing of this machine left in it, MariaDB stopped cleanly (innodb_fast_shutdown 0: no
    work left in its logs), its data folder packed."""
    out = Path(out)
    if (V / 'db').exists():
        die('%s exists: dbpack wants a var/ of its own' % (V / 'db'))
    for d in ('run', 'logs'):
        (V / d).mkdir(parents=True, exist_ok=True)
    sqld = V / 'sql'
    if not (sqld / '.complete').exists():
        fetch_sql(sqld)
    (V / 'db').mkdir()
    install_db()
    db_start()
    try:
        create_databases(password=False)
        import_sql(sqld, password=False)
        dbpack_accounts()
        bad = sql(statement=NAMES_PORTABLE, password=False, raw=True).split()
        if bad:
            die('names one pack cannot carry to every system (a capital, or a Windows device name): %s' % ', '.join(bad))
        version, lctn = sql(statement='SELECT VERSION(), @@lower_case_table_names', password=False, raw=True).split()
        sql(statement='FLUSH PRIVILEGES; SET GLOBAL innodb_fast_shutdown = 0;', password=False)
    finally:
        db_stop(password=False)   # a refused pack leaves no MariaDB running behind it either
    hits = machine_name_in(V / 'db')
    if hits:
        die("the data folder still holds this machine's name (%s): not for a release" % ', '.join(hits))
    r = subprocess.run([PY, str(ROOT / 'dbpack.py'), 'pack', str(V / 'db'), str(out)])
    if r.returncode != 0:
        die('dbpack.py pack failed')
    put(out / 'sql.version', subprocess.run([PY, str(ROOT / 'fetch-sql.py'), 'version'], capture_output=True, text=True).stdout)
    system = 'windows' if WINDOWS else 'macos' if sys.platform == 'darwin' else 'linux'
    put(out / 'pack.info', 'mariadb=%s\nsystem=%s\nlower_case_table_names=%s\nnames=lowercase\n' % (version, system, lctn))
    put(out / 'SOURCE.md', SOURCE_NOTE)
    say('database pack in %s (SQL %s)' % (out, (out / 'sql.version').read_text().strip()))


def dbpack_accounts():
    """Only MariaDB's passwordless local root stays, the account the first start gives its password: the installer's
    other roots (by address; on Windows also by this machine's name) and anonymous accounts go, and Windows' test
    database with its grants (Linux and macOS make none: --skip-test-db). An account of any other name is not the
    installer's and stops the pack."""
    sql(statement="DROP DATABASE IF EXISTS test; DELETE FROM mysql.db WHERE Db IN ('test', 'test\\\\_%');", password=False)
    rows = [l.split('\t') for l in sql(statement="SELECT User, Host FROM mysql.global_priv WHERE NOT (User = 'root' AND Host = 'localhost') "
                                                 "AND NOT (User = 'PUBLIC' AND Host = '')", password=False, raw=True).splitlines() if l]
    other = ['%s@%s' % (u, h) for u, h in rows if u not in ('root', '')]
    if other:
        die('the data folder has accounts its installer does not make: %s' % ', '.join(other))
    if rows:
        sql(statement='DROP USER %s; FLUSH PRIVILEGES;' % ', '.join("'%s'@'%s'" % (u.replace("'", "''"), h.replace("'", "''")) for u, h in rows),
            password=False)
    # The dropped rows' bytes out of the tables' files too (a rebuilt table has none of them).
    sql(statement='OPTIMIZE TABLE mysql.global_priv, mysql.db, mysql.proxies_priv;', password=False)
    who = sql(statement='SELECT CURRENT_USER()', password=False, raw=True).strip()
    if who != 'root@localhost':
        die('the client logs in as %s, not root@localhost (the only account a pack keeps)' % who)


def machine_name_in(data):
    """The files of MariaDB's own tables and of Aria's log (where its accounts and their changes are) that hold this
    machine's name as MariaDB writes it (LOWER(@@hostname)) or as given."""
    host = socket.gethostname()
    names = {n.encode() for n in (host, host.lower()) if n and n.lower() != 'localhost'}
    if not names:
        return []
    files = sorted(p for p in (data / 'mysql').rglob('*') if p.is_file()) + sorted(p for p in data.glob('aria_log*') if p.is_file())
    return [p.relative_to(data).as_posix() for p in files if any(n in p.read_bytes() for n in names)]


# ---- the console: requests in var/run/console.d, fed to mangosd's stdin by whoever holds it ----
def feeder(stdin, stop):
    """Hands each request file's line to mangosd, oldest first, until `stop` is set or mangosd's input closes."""
    CONSOLE_DIR.mkdir(parents=True, exist_ok=True)
    while not stop.is_set():
        for f in sorted(CONSOLE_DIR.glob('*.req')):
            try:
                line = f.read_text().rstrip('\r\n')
                f.unlink()
            except OSError:
                continue
            try:
                stdin.write((line + '\n').encode())
                stdin.flush()
            except OSError:
                return
        stop.wait(0.05)


def ask(line):
    """One line for mangosd's console, through the request folder."""
    CONSOLE_DIR.mkdir(parents=True, exist_ok=True)
    put(CONSOLE_DIR / ('%020d-%d.req' % (time.time_ns(), os.getpid())), line + '\n')


def reply_pattern(line):
    """What this console line's own reply looks like in mangosd's output, or None (then the call waits its whole
    time). `wowbg3 vendor ...` answers `WOWBG3 vendor ...`, `wowbg3 HERO VERB ...` answers `WOWBG3 VERB ...`, and
    `bot list` answers `WOWBG3 bots` (the plural: looked for as "WOWBG3 bot " it was never found, and every load
    waited 3 s on it); `account create` answers "Account created: NAME"."""
    words = line.split()
    if len(words) > 1 and words[0] == 'wowbg3':
        if words[1] in ('inv', 'loot', 'vendor'):
            return re.compile(r'WOWBG3 %s ' % re.escape(words[1]))
        return re.compile(r'WOWBG3 %ss?( |$)' % re.escape(words[2]), re.M) if len(words) > 2 else None
    if words[:2] == ['account', 'create']:
        return re.compile(r'Account created: ')
    return None


def console(line, seconds=2.0):
    if not alive('mangosd'):
        die('mangosd is not running')
    log = V / 'logs/mangosd.out'
    before = log.stat().st_size
    ask(line)
    # The reply comes in one server tick: done once this command's own reply line is there and the log has been still
    # for 0.15 s; `seconds` is only the most.
    want = reply_pattern(line)
    size, still, end = before, 0, time.time() + seconds
    while time.time() < end:
        time.sleep(0.05)
        now = log.stat().st_size
        if now != size:
            size, still = now, 0
        else:
            still += 1
        if want and still >= 3 and now > before and want.search(read_from(log, before)):
            break
    text = re.sub(r'\x1b\[[0-9;]*m', '', read_from(log, before).replace('\r', ''))
    return '\n'.join(l for l in text.split('\n') if l and l != 'mangos>')


def read_from(path, offset):
    with open(path, 'rb') as f:
        f.seek(offset)
        return f.read().decode('utf-8', 'replace')


# ---- start, stop ----
def start(own=False):
    """MariaDB, realmd and mangosd. own: they are this program's children and go with it (run); else they outlive it,
    and a small `serve` process holds mangosd's console."""
    if not (V / '.initialized').exists():
        die('not initialised (init WOW_DIR first)')
    for name in ('mangosd', 'realmd', 'mariadb', 'serve'):
        pid_of(name)                       # a left-over pid file goes
    db_start(own)
    if WINDOWS:
        db_users()                         # a server set up over TCP gets its pipe login (db_users)
    folders_conf()
    if not alive('realmd'):
        spawn('realmd', [str(ROOT / 'bin' / ('realmd' + EXE)), '-c', str(V / 'etc/realmd.conf')], V / 'logs/realmd.out', own=own)
    if not alive('mangosd'):
        # No restart of the server's own, no reuse of item guids, raids without a raid group: as the bash script.
        set_conf(V / 'etc/mangosd.conf', AutoHonorRestart='0', ReusableGuidPoolSize='0', Instance_DOT_IgnoreRaid='1')
        rehome()
        if own:
            return 'mangosd'               # run starts it itself, holding its console
        spawn('serve', [PY, os.path.abspath(__file__), 'serve'], V / 'logs/serve.out')
    wait_world()
    return None


def wait_world():
    log = V / 'logs/mangosd.out'
    for _ in range(240):
        if log.exists() and b'World initialized' in log.read_bytes():
            say('running: world %s, auth %s' % (world_socket(), auth_socket()))
            return
        if _ > 10 and not alive('mangosd'):
            die('mangosd stopped (see var/logs/mangosd.out)')
        time.sleep(0.5)
    die('mangosd did not finish starting in 2 minutes')


def mangosd_argv():
    return [str(ROOT / 'bin' / ('mangosd' + EXE)), '-c', str(V / 'etc/mangosd.conf')]


def hold_console(own_job):
    """mangosd started with its standard input held here, fed from the request folder. Returns (process, stop event)."""
    log = V / 'logs/mangosd.out'
    with open(log, 'ab') as f:
        if own_job:
            p = osproc.start(mangosd_argv(), f, cwd=str(V), stdin=subprocess.PIPE)
        else:
            p = subprocess.Popen(mangosd_argv(), stdin=subprocess.PIPE, stdout=f, stderr=subprocess.STDOUT, cwd=str(V))
    note('mangosd', p.pid)
    stop = threading.Event()
    threading.Thread(target=feeder, args=(p.stdin, stop), daemon=True).start()
    return p, stop


def serve():
    """`start`'s console holder: mangosd's parent, feeding its console until it ends."""
    p, stop = hold_console(own_job=False)
    p.wait()
    stop.set()


def stop_server():
    for name in ('mangosd', 'realmd', 'mariadb', 'serve'):
        pid_of(name)
    if alive('mangosd'):
        ask('saveall')
        time.sleep(1)
        if WINDOWS:
            ask('server shutdown 0')
        else:
            pid = pid_of('mangosd')
            try:
                os.kill(pid, signal.SIGINT)
            except (OSError, TypeError):
                pass
        if not wait_gone('mangosd', 60):
            terminate('mangosd', hard=True)
    if alive('realmd'):
        terminate('realmd')
        if not wait_gone('realmd', 10):
            terminate('realmd', hard=True)
    db_stop()
    for name in ('mangosd', 'realmd', 'mariadb', 'serve'):
        try:
            pidfile(name).unlink()
        except OSError:
            pass
    say('stopped')


def status():
    for name in ('mariadb', 'realmd', 'mangosd'):
        pid = pid_of(name)
        print('%s %s' % (name, 'running (pid %d)' % pid if pid else 'stopped'))


def rehome():
    """A BG3 save's WoW character the database lacks is put back from its snapshot (wowsave.py rehome) before mangosd
    starts. The release only; a failure is logged and the server starts anyway."""
    t = ROOT.parent / 'tools/link/tools/relenv.py'
    if not (t.is_file() and os.environ.get('WOWBG3_HOME') and os.environ.get('WOWBG3_DATA') and os.environ.get('WOWBG3_IO')):
        return
    env = dict(os.environ, WOWBG3_SERVER_VAR=str(V), WOW_BG3_SERVER=str(ROOT))
    if subprocess.run([PY, str(t), 'wowsave', 'rehome'], env=env).returncode != 0:
        say("the snapshots' characters were not all put back (the lines above say why)")


def mmtile(m, x, y, win=None):
    """The movement tile (MoveMapGenerator --tile X,Y) built if missing and loaded into the running server. `win`
    'x0,y0,x1,y1': only those sub-tiles, as MMMYYXX.part.mmtile, which the server takes until the whole tile is
    built; a part the server holds is swapped for the whole tile (or a wider part) with `reload`."""
    f = V / ('data/mmaps/%03d%02d%02d.mmtile' % (m, y, x))
    part = f.with_name(f.stem + '.part.mmtile')
    swap = ' reload' if part.exists() else ''
    if not f.exists():
        tools = ROOT / 'bin/Extractors'
        with open(V / 'logs/mmaps.log', 'a') as log:
            subprocess.run([str(tools / ('MoveMapGenerator' + EXE)), str(m), '--tile', '%d,%d' % (x, y)]
                           + (['--window', win] if win else []) + ['--silent', '--threads', '1',
                           '--configInputPath', str(tools / 'config.json'), '--offMeshInput', str(tools / 'offmesh.txt')],
                           cwd=str(V / 'data'), stdout=log, stderr=subprocess.STDOUT,
                           # a whole tile built behind its part: on a spare core below the game
                           creationflags=0x4000 if os.name == 'nt' and os.environ.get('WOWBG3_MMTILE_LOW') == '1' else 0)
    if win and not f.exists():
        if not part.exists():
            say('no tile part %d %d %d %s (nothing walkable there?)' % (m, x, y, win))
            return
        swap = ' reload'
    elif not f.exists():
        say('no tile %d %d %d (nothing walkable there?)' % (m, x, y))
        return
    if alive('mangosd'):
        for line in console('wowbg3 - mmtile %d %d %d%s' % (m, x, y, swap), 1).split('\n'):
            if 'WOWBG3 mmtile' in line:
                print(line)


# ---- run: the release's foreground mode ----
def run(wow):
    quit = threading.Event()
    osproc.on_stop(quit.set)
    for old in V.parent.glob(V.name + '.incomplete-*'):
        say('removing %s (an unfinished first start an older version kept)' % old)
        shutil.rmtree(old, ignore_errors=True)
    if not (V / '.initialized').exists():
        if (V / 'db').is_dir():
            aside = V.with_name(V.name + '.incomplete-' + time.strftime('%Y%m%d-%H%M%S'))
            say('an unfinished first start in %s: moved to %s' % (V, aside))
            os.replace(V, aside)
            V.mkdir(parents=True)
            if (aside / 'data/.complete').exists():
                os.replace(aside / 'data', V / 'data')
            if (aside / 'secrets.env').exists():
                os.replace(aside / 'secrets.env', V / 'secrets.env')
            shutil.rmtree(aside, ignore_errors=True)
        state('init')
        try:
            init(wow)
        except Failed as e:
            if not (RUN / 'error').exists() or not (RUN / 'error').read_text().strip():
                put(RUN / 'error', 'the first start failed (see %s/logs)\n' % V)
            state('failed')
            try:
                db_stop()
            except Failed:
                pass
            raise Failed('first start failed: %s' % e)
        if quit.is_set():
            state('stopped')
            return 0
    state('starting')
    p = stop_feeding = None
    try:
        if start(own=True) == 'mangosd':
            p, stop_feeding = hold_console(own_job=True)
            wait_world()
    except Failed:
        state('failed')
        stop_server()
        raise
    state('running')
    bg3 = os.environ.get('WOWBG3_BG3_PID')
    code = 0
    while not quit.wait(1.0):
        gone = [n for n in ('mariadb', 'realmd', 'mangosd') if not alive(n)]
        if gone and not quit.is_set():
            say('%s stopped by itself' % gone[0])
            code = 1
            break
        if bg3 and not osproc.alive(bg3):
            say('BG3 (pid %s) is gone: stopping' % bg3)
            break
    state('stopping' if code == 0 else 'failed')
    stop_server()
    if stop_feeding:
        stop_feeding.set()
    if code == 0:
        state('stopped')
    return code


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('command')
    ap.add_argument('args', nargs='*')
    a = ap.parse_args(argv)
    c, args = a.command, a.args
    try:
        if c == 'init':
            init(args[0] if args else die('init WOW_DIR'))
        elif c == 'dbpack':
            dbpack(args[0] if args else die('dbpack OUT_DIR'))
        elif c == 'run':
            return run(args[0] if args else die('run WOW_DIR'))
        elif c == 'start':
            start()
        elif c == 'serve':
            serve()
        elif c == 'stop':
            stop_server()
        elif c == 'status':
            status()
        elif c == 'account':
            if len(args) < 2:
                die('account NAME PASS [GMLEVEL]')
            print('\n'.join(l for l in console('account create %s %s' % (args[0], args[1]), 2).split('\n') if args[1] not in l))
            if len(args) > 2:
                print(console('account set gmlevel %s %s' % (args[0], args[2]), 1))
        elif c == 'console':
            if not args:
                die('console CMD [SECONDS]')
            print(console(args[0], float(args[1]) if len(args) > 1 else 2.0))
        elif c == 'mmtile':
            mmtile(*(int(v) for v in args[:3]), win=args[3] if len(args) > 3 else None)
        elif c == 'mmtiles':
            m, x, y = (int(v) for v in args[:3])
            r = int(args[3]) if len(args) > 3 else 1
            for dx in range(-r, r + 1):
                for dy in range(-r, r + 1):
                    mmtile(m, x + dx, y + dy)
        else:
            print(__doc__)
            return 2
    except Failed as e:
        print('wowbg3-server: %s' % e, file=sys.stderr, flush=True)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
