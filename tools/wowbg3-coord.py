#!/usr/bin/env python3
"""wowbg3-coord.py: the release coordinator.

Run by the wowbg3-launcher plugin as BG3's child inside Steam's runtime container (launcher.conf
[coord], start = enabled), with the container's python3 (3.9, standard library only). It does in the
release what the PC launchers (link/tools/world-headless.sh, play-world.sh) and their systemd units do
in the harness:

  * first start: waits for the portable server (launcher.conf [server], wowbg3-server.sh run: it unpacks the
    release's database SQL and imports it; its step goes in run/coord.json Detail, why it failed in Error and, for the
    player, wow-bg3/server-error.json, which WowSave.lua shows in a message box), makes
    the default WoW account (account.env, mode 600) and the fight bridge's creature numbers;
    wow-bg3/host.json (the host level) and window.json (BG3's window size, for the mod's cursor);
  * runs link/tools/lifecycle.py's watcher (Life) in this process: every BG3 load, save, new game and
    death, exactly as in the harness, with the `lc` actions done here instead of by a shell launcher:
      down               world mode's tools and benilla stopped (benilla logs its character out)
      benilla CHAR [ACC] benilla started offscreen and logged in as CHAR (account ACC or the default)
      create SPEC [ACC]  one benilla start that makes NAME,RACE,CLASS,GENDER if missing and logs it in
      world              compose words, the world bridge, the fight bridge (once BG3's client runs),
                         the inventory bridge and the chat command handler
  * stops everything cleanly on SIGTERM (BG3 closing): benilla first (its logout), then the rest.

Folders come from the launcher's environment (relenv.py). Logs: one line per step on stdout, which the
launcher writes to {data}/logs (Mods/WOW-BG3/data/logs)/coord.log; every child logs to logs/NAME.log.
Settings: WOW-BG3/settings.conf (`key = value`, see the shipped file).
"""
import argparse, ctypes, hashlib, importlib.util, json, os, re, secrets, shutil, signal, struct, subprocess, sys, threading, time
from pathlib import Path

HOME = Path(os.environ.get('WOWBG3_HOME') or Path(__file__).resolve().parents[1])
TOOLS = HOME / 'tools/link/tools'
sys.path.insert(0, str(TOOLS))
import relenv  # noqa: E402
import osproc  # noqa: E402

P = relenv.configure()
# Our interpreter for every child that runs a Python tool (the fight bridge's wow_arena.py): Windows has no python3 on
# PATH and the release ships its own Python.
os.environ['WOWBG3_PYTHON'] = sys.executable
import lifecycle  # noqa: E402
import colour_table  # noqa: E402
import crashreport  # noqa: E402
import wowsave  # noqa: E402
import wowserver  # noqa: E402
try:
    import wowaccount  # noqa: E402  one hidden WoW account per playthrough
except ImportError:
    wowaccount = None
sys.path.insert(0, str(HOME / 'tools/server/tools'))
WC = __import__('world-console')  # the release's console words (tools/server/tools/world-console.py)

DATA, IO, LINK, SHM, WOW = P['data'], P['io'], P['link'], P['shm'], P['wow']
PROFILE = P['profile']   # BG3's profile folder (graphicSettings.lsx)
LOGS = DATA / 'logs'
RUN = DATA / 'run'
CAPTURE = Path(os.environ.get('WOWBG3_CAPTURE_DIR') or DATA / 'capture')
VAR = Path(os.environ['WOWBG3_SERVER_VAR'])
DEFAULT_ACCOUNT = 'WOWBG3'
# The fight bridge's stand-in defaults, as link/tools/bridge.sh.
TEMPLATE = '41da0eff-b533-43cc-a014-218f7d23fa11'
FACTION = 'ACT0a_TUT_LowerDeckDevil_cb3a8427-8890-430c-9e9e-70db3a9de7a8'
CREATURES = """SELECT t.entry, t.name, t.level_min, t.level_max, t.type, t.pet_family, t.`rank`,
 t.unit_class, t.health_multiplier, t.damage_multiplier, t.damage_variance, t.base_attack_time, t.faction,
 t.flags_extra
 FROM creature_template t JOIN (SELECT entry, MAX(patch) AS p FROM creature_template GROUP BY entry) m
 ON m.entry = t.entry AND m.p = t.patch;"""
LEVELS = "SELECT class, level, melee_damage, health FROM creature_classlevelstats;"


def log(*a):
    print(time.strftime('%H:%M:%S'), *a, flush=True)


lifecycle.log = log  # the watcher's lines in the same log


def settings():
    """WOW-BG3/settings.conf: `key = value` lines, # comments."""
    s = {'debug_commands': '1', 'host': 'WOWBG3_Azeroth_A', 'wow_sound': '1', 'view_distance': '',
         'compose': 'auto void fxkeep wowbar ground surf fxprops fxsolid fxglow wdepth wdfeed wdlock wdgcam wdbare bg3tav wdbloom wdpost wdpostcas wdevref=11.7 wdamb=0.92 wdwfog wdwlit', 'inventory': '1', 'mob_abilities': '1', 'companions': '1', 'camp': '1', 'waypoints': '1', 'scaling': '1', 'difficulty': 'balanced', 'wow_spells': '0'}
    try:
        for line in (HOME / 'settings.conf').read_text().splitlines():
            line = line.split('#', 1)[0].strip()
            if '=' in line:
                k, v = line.split('=', 1)
                s[k.strip()] = v.strip()
    except OSError:
        pass
    return s


S = settings()


def write_json(path, body):
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + '.tmp')
    tmp.write_text(json.dumps(body))
    tmp.replace(path)


NOTE = {'text': None}


def status(phase, **extra):
    """run/coord.json: what the coordinator is doing (Busy holds BG3's loading screen past its timeout
    while the server's first start builds its data, wowbg3-launcher). While that work is Busy, its line goes on
    BG3's loading screen too (loading_note)."""
    write_json(RUN / 'coord.json', dict(extra, Format=1, Phase=phase, Pid=os.getpid(), Time=time.time()))
    loading_note(phase, extra)


def loading_note(phase, extra):
    """wow-bg3/loading-note.json {RunId, Text}: the line LoadingNote.lua puts on BG3's loading screen while a
    load waits for the WoW side; Text "" once nothing of ours is Busy. Written when it changes."""
    text, detail = '', extra.get('Detail') or ''
    if extra.get('Busy'):
        if phase == 'server-init':
            text = 'WoW server, first start: %s' % detail if detail else 'WoW server, first start'
        elif phase.startswith('server-'):
            text = 'Starting the WoW server'
        elif detail:
            text = 'WoW: %s' % detail
    if text != NOTE['text']:
        try:
            write_json(IO / 'loading-note.json', {'RunId': os.environ.get('WOW_BG3_RUN_ID'), 'Text': text})
            NOTE['text'] = text
        except OSError as e:
            log('loading note not written (%s)' % e)


# ---- children ----
MAC = sys.platform == 'darwin'
EXE = '.exe' if os.name == 'nt' else ''   # a program's file name ends so on Windows
# A child gets a group of its own and goes with the coordinator (osproc.start: Linux's parent-death signal,
# Windows' job). macOS has no parent-death signal: benilla exits with the coordinator through WOW_BG3_EXIT_WITH
# (benilla_env), and the coordinator stops, and stops every child, once its BG3 is gone (main: bg3_watch).


class Procs:
    def __init__(self):
        self.p = {}
        self.lock = threading.Lock()

    def start(self, name, argv, env=None, cwd=None):
        self.stop(name)
        LOGS.mkdir(parents=True, exist_ok=True)
        with open(str(LOGS / ('%s.log' % name)), 'a') as f:
            f.write('---- %s %s\n' % (time.strftime('%Y-%m-%d %H:%M:%S'), ' '.join(map(str, argv))))
            f.flush()
            proc = osproc.start(argv, f, env=env or os.environ.copy(), cwd=str(cwd or DATA))
        with self.lock:
            self.p[name] = proc
        log('%s: started pid %d (log logs/%s.log)' % (name, proc.pid, name))
        return proc

    def alive(self, name):
        with self.lock:
            proc = self.p.get(name)
        return proc is not None and proc.poll() is None

    def stop(self, name, grace=8.0, hard=False):
        """hard: killed at once (osproc.stop), not asked to stop. A flag, not a signal: Windows has no SIGKILL (the
        WoW side's restart failed there with AttributeError)."""
        with self.lock:
            proc = self.p.pop(name, None)
        if proc is None or proc.poll() is not None:
            return False
        if not osproc.stop(proc, grace, hard=hard):
            return False
        log('%s: stopped (exit %s)' % (name, proc.returncode))
        return True

    def names(self):
        with self.lock:
            return list(self.p)


PROCS = Procs()


def py(module, *args):
    """argv running a link/tools module configured for the release (relenv.py)."""
    return [sys.executable, '-u', str(TOOLS / 'relenv.py'), module] + [str(a) for a in args]


# ---- the server and the account ----
STARTED = time.time()   # this coordinator's start: the server of this BG3 writes its state after it


def server_state():
    """wowbg3-server.sh run's state (var/run/state); "running" only while its mangosd lives (a file left
    by a BG3 that crashed says running too). A state written before this coordinator started is an earlier BG3's
    (a "failed" of a first start that BG3 was closed or killed after): this one's server has not started yet."""
    f = VAR / 'run/state'
    try:
        st = f.read_text().strip()
        if st != 'running' and f.stat().st_mtime < STARTED:
            return 'none'
    except OSError:
        return 'none'
    if st == 'running':
        # The pid file is "PID" (wowbg3-server.sh) or "PID START" (wowbg3_server.py, the Windows server: its start
        # time tells our mangosd from a later process with the same pid). Read as one number, the second form made
        # every Windows start "starting" for ever, with the server up.
        try:
            pid, _, started = (VAR / 'run/mangosd.pid').read_text().strip().partition(' ')
            pid = int(pid)
        except (OSError, ValueError):
            return 'starting'
        if not osproc.alive(pid) or (started and osproc.start_time(pid) != started.strip()):
            return 'starting'
    return st


def server_note(name):
    """wowbg3-server.sh's one line in var/run/progress (the first start's step) or var/run/error."""
    try:
        return (VAR / 'run' / name).read_text().strip()
    except OSError:
        return ''


def wait_server(stop):
    last, said, said_at, told = None, None, 0.0, None
    while not stop['now']:
        st = server_state()
        if st != last:
            log('server: %s' % st)
            last = st
        if st == 'running':
            return True
        extra = {}
        detail = server_note('progress') if st == 'init' else ''
        if detail:
            extra['Detail'] = detail
            # The log: each step once, and how far it is every 15 s.
            if detail.split(':')[0] != (said or '').split(':')[0] or time.time() - said_at > 15:
                log('server: %s' % detail)
                said, said_at = detail, time.time()
        if st == 'failed':
            err = server_note('error') or 'the WoW server did not start (see logs/server.log)'
            extra['Error'] = err
            if err != told:
                log('server failed: %s' % err)
                write_json(IO / 'server-error.json', {'RunId': os.environ.get('WOW_BG3_RUN_ID'), 'Text': err})
                told = err
        status('server-' + st, Busy=st in ('none', 'init', 'starting'), **extra)
        time.sleep(1.0)
    return False


def ports():
    """A server set up before the socket files: its TCP ports (ports.env), as WOW_HOST names the logon server."""
    out = {'WORLD_PORT': '8105', 'AUTH_PORT': '3744'}
    try:
        for line in (VAR / 'ports.env').read_text().split():
            k, _, v = line.partition('=')
            out[k] = v
    except OSError:
        pass
    return out


def sockets():
    """The world and logon servers' socket files (sockets.env, written at each server start): benilla connects there,
    and nothing of the server listens on the network. {} for a server that still listens on TCP ports."""
    out = {}
    try:
        for line in (VAR / 'sockets.env').read_text().splitlines():
            k, _, v = line.partition('=')
            if k in ('WORLD_SOCKET', 'AUTH_SOCKET') and v:
                out[k] = v
    except OSError:
        pass
    return out


def account_env():
    f = DATA / 'account.env'
    vals = {}
    try:
        vals = dict(l.split('=', 1) for l in f.read_text().split() if '=' in l)
    except OSError:
        pass
    user, pw = vals.get('WOW_USER'), vals.get('WOW_PASS')
    # The row's second value: whether it has a password (wowsave.py rehome makes the row of a reinstall's
    # character without one, before mangosd starts; the console sets it below).
    row = wowsave.sh('mariadb -uroot -p"$MARIADB_ROOT_PASSWORD" -N realmd',
                     "select id, ifnull(v, '') <> '' from account where username = '%s';" % (user or DEFAULT_ACCOUNT)).split()
    if user and pw and row[1:] == ['1']:
        return user, pw
    user, pw = DEFAULT_ACCOUNT, secrets.token_hex(8)
    if row:
        out = wowserver.console('account set password %s %s %s' % (user, pw, pw), 2)
    else:
        out = wowserver.console('account create %s %s' % (user, pw), 2)
    log('default WoW account %s: %s' % (user, 'password renewed' if row else 'made'), out.replace(pw, '<redacted>').strip()[-120:])
    old = os.umask(0o077)
    try:
        f.write_text('WOW_USER=%s\nWOW_PASS=%s\n' % (user, pw))
    finally:
        os.umask(old)
    os.chmod(str(f), 0o600)
    return user, pw


def credentials(account):
    if account and account != DEFAULT_ACCOUNT and wowaccount is not None:
        wowaccount.ensure(account)
        return account, wowaccount.password(account)
    return account_env()


def creature_stats():
    out = DATA / 'creature-stats.json'
    if out.is_file():
        return out

    def q(sql):
        txt = wowsave.sh('mariadb -uroot -p"$MARIADB_ROOT_PASSWORD" --batch --skip-column-names mangos', sql)
        return [l.split('\t') for l in txt.splitlines() if l]
    entries = {}
    for r in q(CREATURES):
        entries[r[0]] = {'name': r[1].replace('\\t', ' ').replace('\\n', ' '), 'level_min': int(r[2]),
                         'level_max': int(r[3]), 'type': int(r[4]), 'family': int(r[5]), 'rank': int(r[6]),
                         'class': int(r[7]), 'health_mult': float(r[8]), 'damage_mult': float(r[9]),
                         'variance': float(r[10]), 'attack_ms': int(r[11]), 'faction': int(r[12]),
                         'flags_extra': int(r[13])}
    levels = {}
    for c, lv, dmg, hp in q(LEVELS):
        levels.setdefault(c, {})[lv] = [float(dmg), int(hp)]
    write_json(out, {'source': 'vmangos creature_template + creature_classlevelstats', 'entries': entries, 'levels': levels})
    log('creature numbers: %d creatures -> %s' % (len(entries), out))
    return out


# ---- BG3's side files ----
def host_json():
    host = S.get('host') or 'WOWBG3_Azeroth_A'
    f = IO / 'host.json'
    try:
        now = json.loads(f.read_text()).get('Region')
    except (OSError, ValueError):
        now = None
    if host == 'TUT_Avernus_C':
        if f.exists():
            f.rename(f.with_name('host.json.off'))
        return
    if now != host:
        write_json(f, {'Region': host})
        log('host level: %s (wow-bg3/host.json)' % host)


def bg3_size():
    """BG3's picture size now, (W, H), from link/bg3size.txt ("W H"): the render plugin writes it whenever BG3 makes
    its swapchain (at its start, and again when a resolution or aspect ratio is changed in its options while playing),
    and benilla's window follows that file (patch 0143). None when there is none (the plugin has not written it)."""
    try:
        v = [int(x) for x in (LINK / 'bg3size.txt').read_text().split()[:2]]
    except (OSError, ValueError):
        return None
    return (v[0], v[1]) if len(v) == 2 and 0 < v[0] <= 16384 and 0 < v[1] <= 16384 else None


def window():
    """BG3's window size (W, H), also written to window.json (the mod's Lua takes it until BG3's HUD gives its own):
    what BG3 renders at now (link/bg3size.txt, the size benilla's window follows), else the size graphicSettings.lsx holds.
    Asked at every benilla start (WOW_WIN): read once at the coordinator's start, a resolution changed in BG3's options
    while playing gave every later benilla start, and the Lua's cursor, the size before."""
    now = bg3_size()
    if now:
        w, h = now
    else:
        g = PROFILE / 'graphicSettings.lsx'
        w, h = 1920, 1080
        try:
            t = g.read_text()
            def val(key):
                m = re.search(r'value="%s"/>\s*<attribute id="Type" type="int32" value="0"/>\s*<attribute id="Value" type="int32" value="(\d+)"' % key, t)
                return int(m.group(1)) if m else None
            w, h = val('ScreenWidth') or w, val('ScreenHeight') or h
        except OSError:
            pass
    want = {'Width': w, 'Height': h, 'Mode': 'release'}
    try:
        same = json.loads((IO / 'window.json').read_text()) == want
    except (OSError, ValueError):
        same = False
    if not same:
        write_json(IO / 'window.json', want)
        log('BG3 window %dx%d (%s): window.json' % (w, h, 'link/bg3size.txt' if now else 'graphicSettings.lsx'))
    return w, h


def bridge_project():
    """The fight bridge runs from PROJECT/link and writes PROJECT/tmp/bridge-arena-*: a tmpfs folder with
    link/tools pointing at the shipped tools."""
    proj = SHM / 'bridge'
    (proj / 'link').mkdir(parents=True, exist_ok=True)
    (proj / 'tmp').mkdir(exist_ok=True)
    # Rewritten when it points anywhere else: the folder is per user id, not per install, so another install with the
    # same user id (a Wolf container's next to the desktop's, a moved Steam library) leaves its own link there, and every
    # fight then failed on a wow_arena.py that was not there (a play report: the guards' stand-ins came and went at once).
    osproc.dir_link(proj / 'link/tools', TOOLS)
    return proj


def placed(since):
    """benilla's player is placed in the world (camera.bin flag), written after epoch `since`."""
    f = LINK / 'camera.bin'
    try:
        b = f.read_bytes()
        return len(b) >= 92 and b[:4] == b'WBC1' and struct.unpack_from('<I', b, 88)[0] & 1 and f.stat().st_mtime > since
    except OSError:
        return False


def charcreate(since):
    try:
        d = json.loads((LINK / 'charcreate.json').read_text())
    except (OSError, ValueError):
        return None
    return d if float(d.get('Time') or 0) >= since else None


exe_path = osproc.exe_path


def game_data():
    """BG3's Data folder: its executable is <game>/bin/bg3 (Linux) or <app>/Contents/MacOS/Baldur's Gate 3 (macOS)."""
    try:
        return exe_path(os.environ.get('WOWBG3_BG3_PID')).parents[1] / 'Data'
    except (OSError, ValueError):
        return None


def tav_ok():
    """Tav's textures need numpy, Pillow, lz4 and zstandard (the release's own python) and libfastlz.so."""
    if not (TOOLS / 'libfastlz.so').is_file() or not (TOOLS / 'tavtex.py').is_file():
        return False
    try:
        import numpy, PIL.Image, lz4.block, zstandard  # noqa: F401
        return True
    except ImportError:
        return False


def client_running():
    try:
        return json.loads((IO / 'm3-client.json').read_text()).get('GameState') == 'Running'
    except (OSError, ValueError):
        return False


def seed_msaa(cfg):
    """WoW's own multisampling (its gxMultisample CVar in benilla's config.toml) at 4x for a player who never set it: the
    render plugin puts WoW's world in after BG3's TAA, so WoW's edges are smoothed by WoW's MSAA (benilla 0123 exports
    the resolved frame). A value the player chose stays."""
    try:
        t = cfg.read_text() if cfg.exists() else ''
    except OSError:
        return
    if re.search(r'(?m)^\s*gxMultisample\s*=', t):
        return
    if not re.search(r'(?m)^\[cvars\]\s*$', t):
        t += ('' if not t or t.endswith('\n') else '\n') + '[cvars]\n'
    t = re.sub(r'(?m)^\[cvars\]\s*$\n?', '[cvars]\ngxMultisample = "4"\n', t, count=1)
    try:
        cfg.parent.mkdir(parents=True, exist_ok=True)
        cfg.write_text(t)
    except OSError:
        pass


# ---- the lc actions ----
class Release:
    def __init__(self):
        self.size = window()
        self.hero = None
        self.fight_pending = None
        self.tav_pending = False
        self.tav_index = DATA / 'cache/bg3index.json'

    def benilla_env(self, char=None, spec=None, account=None):
        seed_msaa(DATA / 'benilla' / 'config.toml')
        self.size = window()  # BG3's size now: it may have changed in BG3's options since the last start
        user, pw = credentials(account)
        e = os.environ.copy()
        for k in ('WAYLAND_DISPLAY', 'DISPLAY', 'WOW_CHAR', 'WOW_BG3_CREATE'):
            e.pop(k, None)
        e.update({'WOW_BG3_OFFSCREEN': '1', 'WOW_BG3_LINK_DIR': str(LINK), 'WOW_BG3_LEAD': '1',
                  'WOW_BG3_FRAMES': str(SHM / 'wowframe.bin'),
                  'WOW_BG3_TAV_DIR': os.environ.get('WOWBG3_TAV_DIR') or str(SHM / 'tav'),
                  'WOW_BG3_FX_DIR': str(CAPTURE / 'fx'),  # BG3's effects library (render plugin)
                  'WOW_BG3_M5': '1', 'WOW_WIN': '%dx%d' % self.size, 'WOW_NOVSYNC': '1',
                  'WOW_BG3_TAV_OUT': 'gamma', 'WOW_HOST': '127.0.0.1:%s' % ports()['AUTH_PORT'],
                  'WOW_DATA': str(WOW / 'Data'), 'BENILLA_HOME': str(DATA / 'benilla'), 'WOW_GM': 'off',
                  'WOW_GOD': 'off', 'WOW_USER': user, 'WOW_PASS': pw})
        rt = e.get('XDG_RUNTIME_DIR', '')
        sound = MAC or e.get('PULSE_SERVER') or (rt and os.path.exists(rt + '/pulse/native'))  # macOS: CoreAudio
        if S.get('wow_sound') != '1' or not sound:
            e['WOW_NOSOUND'] = '1'
        if MAC:
            e['WOW_BG3_EXIT_WITH'] = str(os.getpid())  # no parent-death signal on macOS (_child_setup)
        if S.get('view_distance'):
            e['WOW_FARCLIP'] = S['view_distance']
        if os.environ.get('WOWBG3_FRAMES_SHM'):  # Windows: the frames' shared memory (launcher, benilla patch 0149)
            e['WOW_BG3_FRAMES_SHM'] = os.environ['WOWBG3_FRAMES_SHM']
        sock = sockets()
        if len(sock) == 2:                   # benilla patch 0147: these, not WOW_HOST's address or the realm list's
            e['WOW_BG3_LOGON_SOCKET'], e['WOW_BG3_WORLD_SOCKET'] = sock['AUTH_SOCKET'], sock['WORLD_SOCKET']
        if char:
            e['WOW_CHAR'] = char
        if spec:
            e['WOW_BG3_CREATE'] = spec
        return e

    def benilla_start(self, char=None, spec=None, account=None):
        (SHM / 'tav').mkdir(parents=True, exist_ok=True)
        # Tav's texture baker with benilla, not after the world bridge: benilla has the plan a few seconds after its
        # start and draws the meshes untextured once 12 s pass without their maps, while the baker loads BG3's index
        # for seconds before it serves. Started after the world bridge (behind lc create's wait for benilla), it
        # served 7 s after benilla's 12 s had run out at every start. tick() starts it once the index exists.
        if not PROCS.alive('tavtex'):
            self.tav_pending = tav_ok()
            if self.tav_pending and self.tav_start():
                self.tav_pending = False
        try:  # benilla's crash files: it writes one at a panic and removes none
            crashreport.prune_crashes(DATA / 'benilla/Diagnostics')
        except OSError:
            pass
        addons = DATA / 'benilla/AddOns'
        addons.mkdir(parents=True, exist_ok=True)
        src = HOME / 'benilla/AddOns'
        if src.is_dir():  # WoW's world-mode HUD (chat, minimap, tracker clear of BG3's HUD)
            # Python's copy, not cp: Windows has no cp (the hero's start failed there with FileNotFoundError).
            shutil.copytree(src, addons, dirs_exist_ok=True)
            if S.get('waypoints') == '1':  # the map pins (wow_waypoints.py); the copy above is fresh each start
                with open(addons / 'WowBg3Layout/Settings.lua', 'a') as fh:
                    fh.write('\nWowBg3Layout_Waypoints = true\n')
        conf = DATA / 'benilla/config.toml'
        if not conf.exists():  # benilla picks the saved realm by itself (else it parks at the realm list)
            conf.write_text('# benilla local config (WOW-BG3 release: the local server\'s realm)\n[cvars]\nrealmName = "WOW-BG3"\n')
        return PROCS.start('benilla', [HOME / 'benilla' / ('benilla' + EXE)], self.benilla_env(char, spec, account), cwd=HOME / 'benilla')

    def world_down(self):
        self.fight_pending = None
        self.tav_pending = False
        for name in ('tavtex', 'chatcmd', 'inventory', 'fight', 'world'):
            PROCS.stop(name, grace=2.0, hard=name == 'world')
        c = CAPTURE / 'compose'
        if c.exists():
            c.replace(CAPTURE / 'compose.off')

    def lc(self, action, *args):
        args = [a for a in args if a]
        if action == 'down':
            self.world_down()
            PROCS.stop('benilla', grace=10.0)
            return 0, 'WoW side down'
        if action == 'benilla':
            char, account = args[0], (args[1] if len(args) > 1 else None)
            if not re.fullmatch(r'[A-Za-z]{2,12}', char):
                return 1, 'lc benilla CHAR'
            PROCS.stop('benilla', grace=10.0)
            t0 = time.time()
            self.benilla_start(char=char, account=account)
            # Looked at ten times a second: benilla is in the world about 1.5 s after its start, and a look every
            # second made that 2 s on every load.
            while time.time() - t0 < 90:
                if placed(t0):
                    self.hero = char
                    return 0, 'benilla in the world as %s (%.1f s)' % (char, time.time() - t0)
                if not PROCS.alive('benilla'):
                    return 1, 'benilla exited before placing %s (logs/benilla.log)' % char
                time.sleep(0.1)
            return 1, 'benilla did not place %s in 90 s' % char
        if action == 'create':
            spec, account = args[0], (args[1] if len(args) > 1 else None)
            if not re.fullmatch(r'[A-Za-z]{2,12},[0-9]+,[0-9]+,[01]', spec):
                return 1, 'lc create NAME,RACE,CLASS,GENDER'
            name = spec.split(',')[0]
            PROCS.stop('benilla', grace=10.0)
            t0 = time.time()
            self.benilla_start(spec=spec, account=account)
            while time.time() - t0 < 150:
                r = charcreate(t0)
                res = '%s %s %s' % (r.get('Result'), r.get('Code'), r.get('Reason')) if r else 'none'
                if placed(t0):
                    self.hero = name
                    return 0, 'benilla in the world as %s (%.1f s; %s)' % (name, time.time() - t0, res)
                if r and r.get('Result') in ('refused', 'timeout', 'login-refused', 'invalid'):
                    PROCS.stop('benilla')
                    return 2, 'create %s failed: %s' % (name, res)
                if not PROCS.alive('benilla'):
                    return 1, 'benilla exited (%s; logs/benilla.log)' % res
                time.sleep(0.1)
            PROCS.stop('benilla')
            return 1, 'benilla did not place %s in 150 s' % name
        if action == 'world':
            return self.world_up()
        return 1, 'lc: down, benilla CHAR [ACCOUNT], create SPEC [ACCOUNT], world'

    def world_up(self):
        CAPTURE.mkdir(parents=True, exist_ok=True)
        # The render plugin's colour table into the data folder, where the plugin reads it (colour_table.py says why:
        # without it WoW's picture goes into BG3 as one grey and BG3's characters get none of WoW's light).
        try:
            ok, text = colour_table.place(HOME / colour_table.NAME, CAPTURE)
        except OSError as e:
            ok, text = False, 'NO COLOUR TABLE: not placed: %s' % e
        if text:
            log('world: ' + text)
        (CAPTURE / 'compose').write_text('compose %s\n' % S['compose'])
        for _ in range(60):
            if placed(0):
                break
            time.sleep(2)
        e = os.environ.copy()
        # The level of our own (tools/wowbg3_level.py): its pool is 100 blank squares, parked outside WoW's map at y -20.
        e.setdefault('WOW_BG3_POOL', '100')
        e.setdefault('WOW_BG3_LAYER', '-20')
        e['WOWBG3_CAPTURE_DIR'] = str(CAPTURE)  # Camp: the compose file aside during a trip
        PROCS.start('world', py('world_bridge', '--maps', P['maps']), e)
        if not PROCS.alive('tavtex'):  # (started with benilla: benilla_start)
            self.tav_pending = tav_ok()  # Tav's textures for benilla (tick() starts the baker once its index exists)
        self.fight_pending = time.time()  # started by tick() once BG3's client runs the level
        char = self.hero or 'Test'
        if S.get('inventory') == '1':
            PROCS.start('inventory', py('inventory_bridge', '--char', char))
        chat = TOOLS / 'wowbg3-chatcmd.py'
        if chat.is_file():
            e2 = os.environ.copy()
            e2.update({'WOW_CHAR': char, 'WOWBG3_DEBUG_COMMANDS': '1' if S.get('debug_commands') == '1' else '0',
                       'WOWBG3_WAYPOINTS': '1' if S.get('waypoints') == '1' else '0'})
            PROCS.start('chatcmd', [sys.executable, '-u', chat], e2)
        time.sleep(1.0)
        if not PROCS.alive('world'):
            return 1, 'the world bridge exited at once (logs/world.log)'
        return 0, 'world mode up (fight bridge once BG3 runs the level)'

    def tav_prepare(self):
        """BG3's resource index for the texture baker, once (about a minute), while BG3 is at its menu."""
        if not tav_ok():
            log('Tav textures: off (no numpy/Pillow/lz4/zstandard or libfastlz.so in this python)')
            return
        if self.tav_index.is_file() or game_data() is None:
            return
        self.tav_index.parent.mkdir(parents=True, exist_ok=True)
        PROCS.start('tavindex', [sys.executable, '-u', TOOLS / 'bg3index.py', game_data(), self.tav_index])

    def tav_start(self):
        if PROCS.alive('tavindex') or not self.tav_index.is_file():
            return False
        (DATA / 'cache/tavtex').mkdir(parents=True, exist_ok=True)
        PROCS.start('tavtex', [sys.executable, '-u', TOOLS / 'tavtex.py', LINK / 'tavplan.txt', game_data(),
                               self.tav_index, os.environ.get('WOWBG3_TAV_DIR') or SHM / 'tav', DATA / 'cache/tavtex'])
        return True

    def tick(self):
        if self.tav_pending and self.tav_start():   # the index is there now (not waiting for the world bridge)
            self.tav_pending = False
        """From the main loop (children are started from the main thread only: PR_SET_PDEATHSIG fires
        when the starting thread ends). The fight bridge needs BG3's client Running (bridge.rs); under the
        held loading screen world mode starts in PrepareRunning (bg3le patch 0004)."""
        if not self.fight_pending:
            return
        if not PROCS.alive('world') or time.time() - self.fight_pending > 600:
            self.fight_pending = None
            return
        if not client_running():
            return
        self.fight_pending = None
        proj = bridge_project()
        PROCS.start('fight', [HOME / 'tools/bin' / ('wow-bg3-link' + EXE), 'bridge', LINK, IO, '--template', TEMPLATE,
                              '--faction', FACTION, '--stats', creature_stats()], cwd=proj / 'link')


REL = None


# ---- first-run data: the item table, the icon atlas, the quest cursors (from the player's own files) ----
def db_env():
    """The portable server's database for a tool that runs `mariadb` itself (as wowserver.db_sh does)."""
    srv, var = Path(os.environ['WOW_BG3_SERVER']), VAR
    sec = dict(l.split('=', 1) for l in (var / 'secrets.env').read_text().split() if '=' in l)
    e = os.environ.copy()
    e.update(PATH=os.pathsep.join([str(srv / 'mariadb/bin'), e.get('PATH', '/usr/bin:/bin')]), LD_LIBRARY_PATH=str(srv / 'lib'),
             MYSQL_UNIX_PORT=str(wowserver.db_socket(var)), MARIADB_ROOT_PASSWORD=sec['ROOT_PASS'])
    return e


def items_current():
    """items.json is there and of this version's schema (its first key)."""
    try:
        with open(LINK / 'items.json') as f:
            m = re.match(r'\{"Schema":\s*(\d+)', f.read(40))
    except OSError:
        return False
    return bool(m) and int(m.group(1)) >= 6


ABILITIES_CARRIER = 'Public/GustavX/Stats/Generated/Data/Spell_Wall.txt'  # wow_abilities.py CARRIER
# The mobs' abilities are made on this PC, never shipped: the seed (the server's creatures and spells, wow_abilities.py
# localseed) once the server's first start imported its database, then the table from the seed and the rules. Both
# are keyed: the seed by the database and its format, the table by the rules (ours and the player's overlays, below),
# the tool and the database, so a changed rules file is a new table at the next start, before BG3 loads its stats.
ABILITIES_SEED = DATA / 'abilities-seed.json.gz'
# A player's or mod pack's rules, merged over tools/wow_abilities_rules.json (README: Changing mob abilities).
ABILITIES_OVERLAY, ABILITIES_OVERLAYS = DATA / 'abilities-rules.json', DATA / 'abilities-rules.d'


def rule_overlays():
    out = [ABILITIES_OVERLAY] if ABILITIES_OVERLAY.is_file() else []
    try:
        out += sorted(p for p in ABILITIES_OVERLAYS.iterdir() if p.suffix == '.json' and p.is_file())
    except OSError:
        pass
    return out


def db_version():
    """Which SQL the server's database holds (wowbg3-server.sh init writes var/sql.version); an install made before
    that imported the same SQL this release's sql.lock pins."""
    try:
        return (VAR / 'sql.version').read_text().strip()
    except OSError:
        pass
    try:
        spec = importlib.util.spec_from_file_location('fetch_sql', str(Path(os.environ['WOW_BG3_SERVER']) / 'fetch-sql.py'))
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        return mod.version(mod.pins(mod.LOCK))
    except Exception:
        return 'unknown'


def _key_of(path):
    try:
        return Path(str(path) + '.key').read_text().strip()
    except OSError:
        return None


def seed_key():
    m = re.search(r'^SEED_FORMAT = (\d+)', (TOOLS / 'wow_abilities.py').read_text(), re.M)
    return 'db %s seed %s' % (db_version(), m.group(1) if m else '?')


def seed_current():
    return ABILITIES_SEED.is_file() and _key_of(ABILITIES_SEED) == seed_key()


def abilities_key():
    h = hashlib.sha256(db_version().encode())
    for f in [TOOLS / 'wow_abilities.py', TOOLS / 'wow_abilities_rules.json'] + rule_overlays():
        try:
            h.update(b'\0%s\0' % f.name.encode() + f.read_bytes())
        except OSError:
            h.update(b'\0missing %s' % f.name.encode())
    return h.hexdigest()[:20]


def abilities_ready():
    """A table is there, of this version's schema (wow_abilities.py SCHEMA), with its stats files."""
    try:
        with open(LINK / 'abilities.json') as f:
            m = re.match(r'\{"Schema":\s*(\d+)', f.read(40))
    except OSError:
        return False
    return bool(m) and int(m.group(1)) >= 3 and (LINK / 'abilities-stats.txt').is_file()


def abilities_current():
    """The table is there and made from today's rules, tool and database."""
    return abilities_ready() and _key_of(LINK / 'abilities.json') == abilities_key()


def abilities_make():
    """argv: the table from this PC's seed and the rules with their overlays."""
    argv = ['make', LINK / 'abilities.json', '--seed', ABILITIES_SEED, '--bg3', game_data(), '--key', abilities_key()]
    for o in rule_overlays():
        argv += ['--overlay', o]
    return py('wow_abilities', *argv)


BOOT_OVERRIDES = IO / 'boot-path-overrides.txt'   # bg3le patch 0006 reads it as BG3 loads its stats (in the IO folder: 0012)


def camp_grid():
    """Our level's AI grid with BG3's camp in it (tools/camp_grid.py), made here from this PC's BG3 paks when its
    inputs changed: the camp inside our own level (Camp.lua) needs the camp's walkable tiles, which BG3 bakes into the
    parent level's grid and does not load with the placed sub-level. Returns the override line, or None (Camp.lua then
    keeps the camp trip to INT_Main_A: camp-grid.json says which)."""
    on = False
    line = None
    try:
        import camp_grid as CG
        data = game_data()
        if S.get('camp') == '1' and data and (IO / 'host.json').is_file() \
                and json.loads((IO / 'host.json').read_text()).get('Region') == CG.LEVEL:
            out = DATA / 'levels' / CG.LEVEL / 'aigrid.data'
            log(CG.make(HOME.parent / 'WOW-BG3.pak', data, out))
            line, on = '%s\t%s' % (CG.GAME_PATH, out), True
    except Exception as e:  # noqa: BLE001  the camp falls back to its own level; the game goes on
        log('camp grid: not made (%s): camp stays a trip to INT_Main_A' % e)
    (IO / 'camp-grid.json').write_text(json.dumps({'On': on}))
    return line


ATLAS_BOOT = IO / 'gui/wow-icons-boot.json'   # {RunId, Atlas}: WoW's icon atlas was in this start's boot overrides


def atlas_lines():
    """Boot overrides for WoW's icon atlas, once wow_icons.py made it: BG3's own boot load reads the placeholder the
    mod's pak carries (release/build-release.py atlas_files) from the made files instead. BG3 reads atlases once, at
    boot, so an atlas made during a session shows from the next start."""
    import wow_icons as WI
    made = [IO / 'gui' / (WI.ATLAS + '.lsx'), IO / 'gui' / (WI.ATLAS + '.dds')]
    if not icons_current() or not all(p.is_file() for p in made):
        return []
    return ['Public/WOWBG3/%s\t%s' % (WI.PAK_LSX, made[0]), 'Public/WOWBG3/%s\t%s' % (WI.PAK_DDS, made[1])]


def boot_write(lines):
    tmp = IO / 'boot-path-overrides.tmp'
    tmp.write_text(''.join(l + '\n' for l in lines))
    os.replace(tmp, BOOT_OVERRIDES)


def boot_overrides():
    """This start's overrides file: it ends bg3le's wait for it (patch 0006). BG3's stats load no longer reads the
    mobs' copies: Abilities.lua makes a stand-in's copies when it is granted (bg3le patch 0009), so nothing of them is
    made at BG3's boot and a new install's first session has them too. Its lines: our level's AI grid with the camp in
    it (camp_grid), read in place of the pak's; WoW's icon atlas (atlas_lines).

    BG3 loads its atlases in the same batch of jobs as its stats, so the atlas lines must be in the file before BG3
    starts: the extender (the Windows host, bg3le) also reads the file as it is when it sets up, before BG3's module
    load, and this rewrite comes moments after BG3 starts. So datagen writes them too as soon as it makes the atlas
    (boot_atlas_refresh), and ATLAS_BOOT says whether this start's boot had them: only when the file already held them
    before this rewrite (the mod's Lua gives items WoW's icon names then, InventoryClient.lua)."""
    try:
        before = BOOT_OVERRIDES.read_text().splitlines()
    except OSError:
        before = []
    atlas = atlas_lines()
    boot_write([l for l in (camp_grid(),) if l] + atlas)
    import wow_icons as WI
    in_boot = bool(atlas) and all(l in before for l in atlas)
    write_json(ATLAS_BOOT, {'RunId': os.environ.get('WOW_BG3_RUN_ID'), 'Atlas': WI.ATLAS if in_boot else None})
    log('icons: WoW\'s icon atlas %s' % ('in this start\'s boot overrides' if in_boot else
                                        'made, in the boot overrides from the next start' if atlas else 'not made yet'))


def boot_atlas_refresh():
    """After datagen made the atlas: its lines into the boot overrides file now, the other lines kept, so the next
    start's boot reads the made atlas (boot_overrides)."""
    import wow_icons as WI
    games = {'Public/WOWBG3/' + WI.PAK_LSX, 'Public/WOWBG3/' + WI.PAK_DDS}
    try:
        kept = [l for l in BOOT_OVERRIDES.read_text().splitlines() if l and l.split('\t', 1)[0] not in games]
    except OSError:
        kept = []
    boot_write(kept + atlas_lines())


def abilities_run(argv, env=None):
    LOGS.mkdir(parents=True, exist_ok=True)
    with open(str(LOGS / 'abilities.log'), 'a') as f:
        return subprocess.run([str(a) for a in argv], env=env, stdin=subprocess.DEVNULL, stdout=f, stderr=subprocess.STDOUT).returncode


def abilities_first():
    """Before BG3 loads its stats (they are read once a start, and every copy must be there then): the table from
    this PC's seed when the rules or the database changed, needing no server. With no table at all (a new
    install's first start) BG3 goes on at once: its mobs use their basic attacks this start, and datagen makes
    the seed and the table once the server runs, for the next start."""
    on = S.get('mob_abilities') == '1'
    if on and not abilities_current():
        t0 = time.time()
        if seed_current() and game_data():
            rc = abilities_run(abilities_make())
            log('abilities: table made again from this PC\'s seed (rules, overlays %d, or database changed), exit %d in %.1f s'
                % (len(rule_overlays()), rc, time.time() - t0))
        elif abilities_ready():
            log('abilities: the rules changed, the seed is not of this database yet: last table kept, a new one after the server starts')
        elif game_data():
            log('abilities: none yet: the table is made once the server runs; stand-ins get their copies then')
        else:
            log('abilities: none, and no BG3 data folder to make them from')
    boot_overrides()


def icons_current():
    """The icon atlas of our own (Icons_WowBg3). An atlas of an earlier build, a larger copy of BG3's Icons_Items_6
    that only a restart could show, is made again."""
    try:
        return json.loads((IO / 'gui/wow-icons.json').read_text()).get('Atlas') == 'Icons_WowBg3'
    except (OSError, ValueError):
        return False


def datagen_needed():
    return not (items_current() and abilities_current() and icons_current()
                and (IO / 'cursors/quest-turnin.cur').is_file() and (LINK / 'see-noise.r8').is_file() and (LINK / 'spells.json').is_file())


def datagen():
    """`wowbg3-coord.py --datagen`: what the inventory and the quest cursors need, made once from the player's
    WoW files, BG3's paks and the server's database (link/tools wow_items.py, wow_icons.py, wowcursor.py; about
    a minute), and BG3's see-through noise for benilla (seenoise.py, from BG3's paks). The icon atlas goes into the
    boot overrides as soon as it is made (boot_atlas_refresh): BG3's boot load takes it from the next start. benilla
    picks the noise up while it runs."""
    rc = 0
    steps = []
    if not items_current():
        steps.append(('items', py('wow_items', 'build', '--out', LINK / 'items.json', '--data', WOW / 'Data',
                                  '--db', 'mariadb -uroot -p"$MARIADB_ROOT_PASSWORD" --batch mangos')))
    if not abilities_current() and game_data():
        if not seed_current():
            steps.append(('abilities-seed', py('wow_abilities', 'localseed', ABILITIES_SEED, '--data', WOW / 'Data', '--key', seed_key(),
                                               '--db', 'mariadb -uroot -p"$MARIADB_ROOT_PASSWORD" --batch mangos')))
        steps.append(('abilities', abilities_make()))
    if not (LINK / 'spells.json').is_file():
        steps.append(('spells', py('wow_spells', '--data', WOW / 'Data', '--out', LINK / 'spells.json')))
    if not icons_current():
        steps.append(('icons', py('wow_icons', 'build', '--data', WOW / 'Data', '--out', IO / 'gui', '--items', LINK / 'items.json')))
    if not (IO / 'cursors/quest-turnin.cur').is_file():
        steps.append(('cursors', py('wowcursor', '--data', WOW / 'Data', '--out', IO / 'cursors')))
    if not (LINK / 'see-noise.r8').is_file() and game_data():
        steps.append(('seenoise', [sys.executable, '-u', TOOLS / 'seenoise.py', '--bg3', game_data(),
                                   '--out', LINK / 'see-noise.r8']))
    env = db_env()
    for name, argv in steps:
        t0 = time.time()
        r = subprocess.run([str(a) for a in argv], env=env, stdin=subprocess.DEVNULL)
        log('datagen %s: exit %d in %.1f s' % (name, r.returncode, time.time() - t0))
        rc |= r.returncode
        if name == 'icons' and r.returncode == 0:
            boot_atlas_refresh()
        if name == 'items' and r.returncode:
            break
    return rc


# ---- movement tiles, built where they are needed ----
# The portable server's first start makes no movement maps; wow_arena.py builds the tiles a ground square
# needs when it first needs them (6 to 10 s each, about a minute cold) and keeps run/tiles.busy fresh
# while it does. Nothing is built ahead: a held loading screen waits for them past hold_timeout (Busy).
TILES_BUSY = RUN / 'tiles.busy'


# ---- the WoW side coming in for a loaded session ----
# A held loading screen (wowbg3-launcher, hold at PrepareRunning) lets BG3 in once world mode's Start has
# placed the hero on WoW's ground; past hold_timeout only while coord.json says Busy. Between the server
# running and that Start the coordinator still works (accounts, benilla's login, world mode, the first square's
# movement tiles), so a session whose WoW side is not in yet is Busy too: else a first start gave up the hold
# a minute and a half before WoW's ground was there and BG3 showed an empty void.
BRING = {'session': None, 'placed': None, 'since': 0.0}
STEPS = {None: 'logging in', 'benilla': 'entering the world', 'world': 'placing the world', 'up': 'placing the ground'}


def _io_json(name):
    try:
        p = IO / name
        return json.loads(p.read_text()), p.stat().st_mtime
    except (OSError, ValueError):
        return None, 0.0


def bringing_in():
    """The step the WoW side is at for the session BG3 has loaded (hero.json, this run), or None when it is in
    (world-status.json Active and OK, written since the session was first seen), failed, or no session is loaded."""
    run = os.environ.get('WOW_BG3_RUN_ID')
    hero, _ = _io_json('hero.json')
    session = hero.get('Session') if isinstance(hero, dict) and hero.get('RunId') == run else None
    if not session:
        return None
    flag, _ = _io_json('worldflag.json')
    if isinstance(flag, dict) and flag.get('On') is False:   # a vanilla BG3 game: no WoW side comes in
        return None
    if session != BRING['session']:
        BRING.update(session=session, placed=None, since=time.time())
    if BRING['placed'] == session:
        return None
    ws, wm = _io_json('world-status.json')
    if isinstance(ws, dict) and ws.get('RunId') == run and ws.get('Active') and ws.get('OK') and wm >= BRING['since'] - 1.0:
        BRING['placed'] = session
        return None
    lc, _ = _io_json('lifecycle-state.json')
    phase = lc.get('Phase') if isinstance(lc, dict) and lc.get('Session') == session else None
    if phase in ('failed', 'down'):
        return None
    return STEPS.get(phase, 'logging in')


def busy_now():
    """(Busy, Detail) for coord.json once the server runs: movement tiles being built, or a session's WoW side
    still coming in."""
    if tiles_busy():
        return True, 'building movement maps'
    step = bringing_in()
    return (True, step) if step else (False, None)


def tiles_busy():
    """wow_arena.py is building movement tiles: run/tiles.busy written in the last 30 s (one tile takes 6 to 10 s)."""
    try:
        return time.time() - TILES_BUSY.stat().st_mtime < 30.0
    except OSError:
        return False


# ---- the watcher, pointed at the release ----
def bg3_run():
    """The running BG3's run id (the launcher puts WOW_BG3_RUN_ID into BG3 and us), None once BG3 is gone."""
    if not osproc.alive(os.environ.get('WOWBG3_BG3_PID') or 0):
        return None
    return os.environ.get('WOW_BG3_RUN_ID')


def console(args, timeout=30):
    return WC.send(args)


def where(e):
    """The frames of our own tools an exception went through, innermost last ("lifecycle.py:512 < wowsave.py:88"): a
    step error said only FileNotFoundError, not which call."""
    import traceback
    own = [f for f in traceback.extract_tb(e.__traceback__) if Path(f.filename).resolve().parent in (Path(__file__).resolve().parent, TOOLS.resolve())]
    return ' < '.join('%s:%d' % (Path(f.filename).name, f.lineno) for f in own[-4:]) or 'outside our tools'


def lc(self, action, *args, timeout=240):
    t0 = time.time()
    try:
        rc, tail = REL.lc(action, *args)
    except Exception as e:  # one failed action is logged; the watcher retries the session
        rc, tail = 1, 'error %r' % e
    log('lc %s %s -> %s in %.1f s: %s' % (action, ' '.join(a for a in args if a), rc, time.time() - t0, tail))
    return rc == 0


def level_watch(self, hero):
    self.level_stop()
    self.level = PROCS.start('wowlevel', py('wowlevel', 'watch', hero))


def level_stop(self):
    PROCS.stop('wowlevel', grace=5.0)
    self.level = None


lifecycle.bg3_run = bg3_run
# benilla is our child: the process table says whether it runs, on every system (lifecycle's own look reads /proc or
# ps, and Windows has neither: every step after the WoW side came up failed there with FileNotFoundError).
lifecycle.benilla_runs = lambda: PROCS.alive('benilla')
lifecycle.console = console
lifecycle.Life.lc = lc
lifecycle.Life.level_watch = level_watch
lifecycle.Life.level_stop = level_stop


def main():
    global REL
    stop = {'now': False}
    osproc.on_stop(lambda: stop.update(now=True))
    log('wowbg3-coord: WOW-BG3 %s, data %s, run %s, BG3 pid %s' % (HOME, DATA, os.environ.get('WOW_BG3_RUN_ID'),
                                                                   os.environ.get('WOWBG3_BG3_PID')))
    if MAC and os.environ.get('WOWBG3_BG3_PID'):
        # macOS has no parent-death signal (_child_setup): a BG3 that crashes or is killed would leave this
        # coordinator running, and the next BG3 would start a second one beside it (both writing run/coord.json).
        # So it watches for its own BG3 and stops as on SIGTERM, wherever it is waiting.
        def bg3_watch():
            while not stop['now']:
                if bg3_run() is None:
                    log('BG3 (pid %s) is gone: stopping' % os.environ.get('WOWBG3_BG3_PID'))
                    stop.update(now=True)
                    return
                time.sleep(1.0)
        threading.Thread(target=bg3_watch, daemon=True).start()
    for d in (LOGS, RUN, LINK, CAPTURE, SHM / 'tav'):
        d.mkdir(parents=True, exist_ok=True)
    host_json()
    (IO / 'mob-abilities.json').write_text(json.dumps({'On': S.get('mob_abilities') == '1'}))
    (IO / 'companions.json').write_text(json.dumps({'On': S.get('companions') == '1'}))
    (IO / 'camp.json').write_text(json.dumps({'On': S.get('camp') == '1'}))
    (IO / 'wow-spells.json').write_text(json.dumps({'On': S.get('wow_spells') == '1'}))
    (IO / 'scaling.json').write_text(json.dumps({'On': S.get('scaling') == '1', 'Difficulty': S.get('difficulty')}))
    abilities_first()
    REL = Release()
    log('window %dx%d, settings %s' % (REL.size + (S,)))
    log('server: starts when a session loads (launcher.conf start = session)')
    if not wait_server(stop):
        status('stopped')
        return
    status('accounts', Busy=True, Detail='setting up accounts')
    account_env()
    REL.tav_prepare()
    if datagen_needed():
        PROCS.start('datagen', [sys.executable, '-u', Path(__file__).resolve(), '--datagen'])
    try:
        creature_stats()
    except Exception as e:
        log('creature numbers not made (%r): fights without WoW damage scaling' % e)
    life = lifecycle.Life(argparse.Namespace(launcher='release', tag='release', char=''))
    def watching():
        busy, detail = busy_now()
        status('watching', Busy=busy, **({'Detail': detail} if detail else {}))

    watching()

    def busy_writer():
        # While the WoW side comes in for a loaded session or movement tiles are being built (a square's first
        # visit), a held loading screen waits for world mode past hold_timeout (coord.json Busy, refreshed every
        # 2 s: wowbg3-launcher wants it under 10 s old; a thread, as a bring-up blocks the main loop for many
        # seconds).
        while not stop['now']:
            watching()
            time.sleep(2.0)
    threading.Thread(target=busy_writer, daemon=True).start()
    log('lifecycle: watching BG3 (run %s)' % os.environ.get('WOW_BG3_RUN_ID'))
    while not stop['now']:
        try:
            if life.step() == 'exit':
                log('BG3 stopped: lifecycle done')
                break
        except Exception as e:
            log('step error: %r (at %s)' % (e, where(e)))
            time.sleep(5.0)
        REL.tick()
        if server_state() != 'running':
            log('server: %s; the WoW side waits for it' % server_state())
            life.down('the WoW server stopped')
            if not wait_server(stop):
                break
        time.sleep(0.1)  # a pass reads a few small files; at 0.5 s a loaded session waited a quarter second on average
    stop['now'] = True   # ends the Busy writer
    time.sleep(0.1)
    status('stopping')
    REL.world_down()
    PROCS.stop('benilla', grace=10.0)
    for name in PROCS.names():
        PROCS.stop(name, grace=3.0)
    status('stopped')
    log('stopped')


if __name__ == '__main__':
    if sys.argv[1:] == ['--datagen']:
        sys.exit(datagen())
    main()
