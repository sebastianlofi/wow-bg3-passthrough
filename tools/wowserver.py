"""wowserver.py: which WoW server a tool talks to.

WOW_BG3_SERVER=FOLDER (the release's launcher and coordinator set it, and so does a test harness): a portable
server (server/wowbg3-server.sh): the shell command runs on the host with `mariadb` and
`mariadb-dump` on PATH, MYSQL_UNIX_PORT at its socket and MARIADB_ROOT_PASSWORD set, and console lines go
through `wowbg3-server.sh console`.
WOW_BG3_SERVER unset: only in the source tree, the developers' test server (devserver.py, which no release
carries); in a release it is an error that says so.

    db_sh(cmd, stdin=None, container='wow-bg3-database-1') -> subprocess.CompletedProcess (text)
    console(line, seconds=3, container='wow-bg3-mangosd-1') -> what the console printed
    mangosd_running() -> whether the world server runs (wowsave.py rehome needs it stopped)
"""
import os, shlex, subprocess, sys
from pathlib import Path


def portable():
    p = os.environ.get('WOW_BG3_SERVER')
    return Path(p) if p else None


def dev():
    """The developers' test server (devserver.py, beside this file in the source tree only)."""
    try:
        import devserver
    except ImportError:
        raise SystemExit('WOW_BG3_SERVER is not set: no WoW server to talk to (WOW-BG3\'s launcher sets it; '
                         'by hand, name the WOW-BG3/server folder)')
    return devserver


def db_sh(cmd, stdin=None, container='wow-bg3-database-1'):
    p = portable()
    if p is None:
        return dev().db_sh(cmd, stdin, container)
    # var/ from WOWBG3_SERVER_VAR when set (the release: Mods/WOW-BG3/data/server).
    var = Path(os.environ.get('WOWBG3_SERVER_VAR') or p / 'var')
    sec = dict(l.split('=', 1) for l in (var / 'secrets.env').read_text().split() if '=' in l)
    env = dict(os.environ, PATH='%s:%s' % (p / 'mariadb/bin', os.environ.get('PATH', '/usr/bin:/bin')),
               LD_LIBRARY_PATH=str(p / 'lib'), MYSQL_UNIX_PORT=str(db_socket(var)),
               MARIADB_ROOT_PASSWORD=sec['ROOT_PASS'])
    if os.name == 'nt':
        return _db_lines(cmd, stdin, p, sec['ROOT_PASS'], var)
    return subprocess.run(['sh', '-c', cmd], input=stdin, capture_output=True, text=True, env=env)


def db_command(cmd):
    """argv that runs one database command line of the tools (`mariadb -uroot -p"$MARIADB_ROOT_PASSWORD" --batch
    mangos`, as wowbg3-coord.py's datagen hands it on) with the environment db_env gives: `sh -c` on Linux and macOS;
    on Windows, where there is no sh, the server's own mariadb.exe through its named pipe, the password put in
    (datagen's tools failed there with FileNotFoundError on `sh`)."""
    if os.name != 'nt':
        return ['sh', '-c', cmd]
    p = portable()
    if p is None:
        raise SystemExit('WOW_BG3_SERVER is not set: no WoW server to talk to')
    var = Path(os.environ.get('WOWBG3_SERVER_VAR') or p / 'var')
    password = os.environ.get('MARIADB_ROOT_PASSWORD')
    if not password:
        sec = dict(l.split('=', 1) for l in (var / 'secrets.env').read_text().split() if '=' in l)
        password = sec['ROOT_PASS']
    argv = _win_db_argv(cmd, p, password, var)
    if argv is None:
        raise SystemExit('not a database command for Windows: %s' % cmd.split()[:1])
    return argv


def _win_db_argv(line, server, password, var):
    """Windows: one `mariadb ...` or `mariadb-dump ...` line as the server's own client program through MariaDB's named
    pipe (server/wowbg3_server.py writes its name to var/run/socket; no TCP); None for any other program."""
    argv = shlex.split(line.replace('$MARIADB_ROOT_PASSWORD', password))
    if not argv or argv[0] not in ('mariadb', 'mariadb-dump'):
        return None
    try:
        pipe = (var / 'run/socket').read_text().strip()
    except OSError:
        raise SystemExit('the server has not started its database (no var/run/socket)')
    return [str(server / 'mariadb' / 'bin' / (argv[0] + '.exe')), '--protocol=PIPE', '--socket=%s' % pipe] + argv[1:]


def _db_lines(cmd, stdin, server, password, var):
    """Windows, where there is no sh: the tools' database commands are `mariadb ...` or `mariadb-dump ...` lines, each
    may end in `|| exit 1`; run one after another with the server's own client programs through MariaDB's named pipe
    (server/wowbg3_server.py writes its name to var/run/socket; no TCP), the password put in for
    $MARIADB_ROOT_PASSWORD. The first that fails ends the rest, as `|| exit 1` does."""
    out, err = [], []
    if not (var / 'run/socket').is_file():
        return subprocess.CompletedProcess(cmd, 2, '', 'the server has not started its database (no var/run/socket)')
    for line in cmd.strip().split('\n'):
        line = line.strip()
        if not line:
            continue
        stop_on_fail = line.endswith('|| exit 1')
        if stop_on_fail:
            line = line[:-len('|| exit 1')].strip()
        argv = _win_db_argv(line, server, password, var)
        if argv is None:
            return subprocess.CompletedProcess(cmd, 2, '', 'not a database command for Windows: %s' % line.split()[:1])
        r = subprocess.run(argv, input=stdin, capture_output=True, text=True)
        out.append(r.stdout)
        err.append(r.stderr)
        if r.returncode and stop_on_fail:
            return subprocess.CompletedProcess(cmd, 1, ''.join(out), ''.join(err))
        if r.returncode and len(cmd.strip().split('\n')) == 1:
            return subprocess.CompletedProcess(cmd, r.returncode, ''.join(out), ''.join(err))
    return subprocess.CompletedProcess(cmd, 0, ''.join(out), ''.join(err))


def server_command(server, *args):
    """argv for one of the portable server's commands: its Python program on Windows (no bash there), else the bash
    script, which stays the Linux and macOS one until the Python program has its proof there."""
    if os.name == 'nt':
        return [sys.executable, str(Path(server) / 'wowbg3_server.py'), *map(str, args)]
    return ['bash', str(Path(server) / 'wowbg3-server.sh'), *map(str, args)]


def db_client_args(var):
    """How a mariadb client program reaches the portable server: its named pipe on Windows (--protocol=PIPE; without it
    the Windows client tries TCP, where nothing listens: a test command failed with ERROR 2002 ... (10061)), its socket
    file elsewhere. var/run/socket holds the pipe's name or the socket's path (server/wowbg3_server.py writes it)."""
    if os.name == 'nt':
        return ['--protocol=PIPE', '--socket=%s' % db_socket(var)]
    return ['--socket=%s' % db_socket(var)]


def db_socket(var):
    """The portable server's MariaDB socket: the path server/wowbg3-server.sh wrote to var/run/socket (a short folder
    when var/ is too deep for a socket's 107 bytes, as in the release's Mods/WOW-BG3/data/server), else var/run/."""
    f = Path(var) / 'run/socket'
    try:
        return Path(f.read_text().strip() or Path(var) / 'run/mariadb.sock')
    except OSError:
        return Path(var) / 'run/mariadb.sock'


def mangosd_running(container='wow-bg3-mangosd-1'):
    """Whether the world server runs (its pid file names a live mangosd)."""
    p = portable()
    if p is None:
        return dev().mangosd_running(container)
    var = Path(os.environ.get('WOWBG3_SERVER_VAR') or p / 'var')
    try:
        pid = int((var / 'run/mangosd.pid').read_text().split()[0])
    except (OSError, ValueError, IndexError):
        return False
    if os.name == 'nt':
        import osproc   # the Python server's pid file: "PID START"; the pid alone may be someone else's by now
        parts = (var / 'run/mangosd.pid').read_text().split()
        return osproc.start_time(pid) is not None and (len(parts) < 2 or osproc.start_time(pid) == parts[1])
    try:
        return proc_name(pid).startswith('mangosd')  # its main thread: mangosd-main
    except OSError:
        return False


def proc_name(pid):
    """A live process's name: /proc's comm on Linux, ps's on macOS (no /proc); '' when it is gone."""
    if os.path.isdir('/proc/self'):
        return Path('/proc/%d/comm' % pid).read_text().strip()
    r = subprocess.run(['ps', '-p', str(pid), '-o', 'stat=,comm='], capture_output=True, text=True)
    stat, _, comm = r.stdout.strip().partition(' ')
    return '' if not comm or stat.startswith('Z') else os.path.basename(comm.strip())


def console(line, seconds=3, container='wow-bg3-mangosd-1'):
    p = portable()
    if p is not None:
        r = subprocess.run(server_command(p, 'console', line, seconds), capture_output=True, text=True)
        return r.stdout + r.stderr
    return dev().console(line, seconds, container)
