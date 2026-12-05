"""Processes, by the system: the few things the tools ask of it that Linux, macOS and Windows do differently.

  alive(pid)            whether a process exists (never os.kill(pid, 0): on Windows that ends the process)
  start_time(pid)       when a process started, as text that only compares equal for the very same process (a pid
                        and its start time name one process, where a pid alone may be handed out again)
  exe_path(pid)         a process's program file
  on_stop(fn)           fn() when this program is asked to stop: SIGTERM or SIGINT; on Windows also the event the
                        launcher plugin names in WOWBG3_STOP_EVENT (Windows has no SIGTERM to send a child)
  start(argv, ...)      a child in a group of its own that does not outlive this program, its output to a file
  stop(proc, grace, hard=False)   asks it (and what it started) to stop, ends it after `grace` seconds; hard: at once
"""
import ctypes
import os
import signal
import subprocess
import sys
import threading
from pathlib import Path

WINDOWS = os.name == 'nt'
MAC = sys.platform == 'darwin'

if WINDOWS:
    from ctypes import wintypes
    _k32 = ctypes.WinDLL('kernel32', use_last_error=True)
    _k32.OpenProcess.restype = wintypes.HANDLE
    _k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    _k32.OpenEventW.restype = wintypes.HANDLE
    _k32.OpenEventW.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.LPCWSTR]
    _k32.CreateEventW.restype = wintypes.HANDLE
    _k32.CreateEventW.argtypes = [wintypes.LPVOID, wintypes.BOOL, wintypes.BOOL, wintypes.LPCWSTR]
    _k32.CreateJobObjectW.restype = wintypes.HANDLE
    _k32.CreateJobObjectW.argtypes = [wintypes.LPVOID, wintypes.LPCWSTR]
    _k32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    _k32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    _k32.SetEvent.argtypes = [wintypes.HANDLE]
    _k32.CloseHandle.argtypes = [wintypes.HANDLE]
    _k32.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
    _k32.TerminateJobObject.argtypes = [wintypes.HANDLE, wintypes.UINT]
    _k32.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, wintypes.LPVOID, wintypes.DWORD]
    _k32.GetProcessTimes.argtypes = [wintypes.HANDLE] + [ctypes.POINTER(wintypes.FILETIME)] * 4
    _k32.QueryFullProcessImageNameW.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR, ctypes.POINTER(wintypes.DWORD)]
    _QUERY, _SYNCHRONIZE, _EVENT_MODIFY, _STILL_ACTIVE = 0x1000, 0x00100000, 0x0002, 259
    _serial = [0]
    _life_job = [None]   # every child is in it; it closes with this program, and they end with it


def alive(pid):
    try:
        pid = int(pid)
    except (TypeError, ValueError):
        return False
    if pid <= 0:
        return False
    if not WINDOWS:
        try:
            os.kill(pid, 0)
        except OSError:
            return False
        return True
    h = _k32.OpenProcess(_QUERY, False, pid)
    if not h:
        return False
    code = wintypes.DWORD()
    ok = _k32.GetExitCodeProcess(h, ctypes.byref(code)) and code.value == _STILL_ACTIVE
    _k32.CloseHandle(h)
    return bool(ok)


def start_time(pid):
    """The process's start, as text; None when it is gone. Linux: its start in clock ticks since boot (/proc/PID/stat
    field 22); macOS: ps's start time; Windows: its creation time in 100 ns units."""
    try:
        pid = int(pid)
    except (TypeError, ValueError):
        return None
    if pid <= 0:
        return None
    if WINDOWS:
        h = _k32.OpenProcess(_QUERY, False, pid)
        if not h:
            return None
        made, gone, kernel, user = (wintypes.FILETIME() for _ in range(4))
        ok = _k32.GetProcessTimes(h, ctypes.byref(made), ctypes.byref(gone), ctypes.byref(kernel), ctypes.byref(user))
        _k32.CloseHandle(h)
        return '%d' % ((made.dwHighDateTime << 32) | made.dwLowDateTime) if ok and alive(pid) else None
    if os.path.isdir('/proc/self'):
        try:
            stat = Path('/proc/%d/stat' % pid).read_text()
        except OSError:
            return None
        fields = stat[stat.rindex(')') + 2:].split()
        return None if fields[0] == 'Z' else fields[19]
    r = subprocess.run(['ps', '-o', 'stat=,lstart=', '-p', str(pid)], capture_output=True, text=True)
    out = r.stdout.strip()
    if not out or out.startswith('Z'):
        return None
    return out.split(None, 1)[1] if ' ' in out else None


def exe_path(pid):
    """/proc/PID/exe on Linux, libproc's proc_pidpath on macOS, QueryFullProcessImageName on Windows."""
    if WINDOWS:
        h = _k32.OpenProcess(_QUERY, False, int(pid))
        if not h:
            raise OSError('no process %s' % pid)
        buf = ctypes.create_unicode_buffer(4096)
        n = wintypes.DWORD(4096)
        ok = _k32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(n))
        _k32.CloseHandle(h)
        if not ok:
            raise OSError('no program path for %s' % pid)
        return Path(buf.value)
    if not MAC:
        return Path(os.readlink('/proc/%s/exe' % pid))
    buf = ctypes.create_string_buffer(4096)
    if ctypes.CDLL('/usr/lib/libproc.dylib').proc_pidpath(int(pid), buf, 4096) <= 0:
        raise OSError('proc_pidpath %s' % pid)
    return Path(buf.value.decode())


def dir_link(link, target):
    """`link` made a link to the folder `target`, replaced when it points anywhere else: a symlink on Linux and macOS,
    a directory junction on Windows, where a symlink needs administrator rights or developer mode (WinError 1314)
    and a junction needs neither. Removing the link never touches what it points at."""
    link, target = Path(link), Path(target)
    if os.path.lexists(link):
        if os.path.realpath(link) == os.path.realpath(target):
            return link
        if WINDOWS and not link.is_symlink():
            os.rmdir(link)   # a junction: rmdir takes the link only
        else:
            link.unlink()
    if WINDOWS:
        import _winapi
        _winapi.CreateJunction(str(target), str(link))
    else:
        link.symlink_to(target)
    return link


def on_stop(fn):
    signal.signal(signal.SIGTERM, lambda *_: fn())
    signal.signal(signal.SIGINT, lambda *_: fn())
    name = os.environ.get('WOWBG3_STOP_EVENT') if WINDOWS else None
    if name:
        h = _k32.OpenEventW(_SYNCHRONIZE, False, name)
        if h:
            def wait():
                _k32.WaitForSingleObject(h, 0xFFFFFFFF)
                fn()
            threading.Thread(target=wait, daemon=True, name='stop-event').start()


_libc = None


def _child_setup():
    """Unix, in the child before its program starts: its own session; on Linux it gets SIGTERM when this program
    dies. macOS has no parent-death signal: a child there watches for its parent itself."""
    global _libc
    os.setsid()
    if not MAC:
        if _libc is None:
            _libc = ctypes.CDLL(None)
        _libc.prctl(1, signal.SIGTERM)  # PR_SET_PDEATHSIG


def start(argv, stdout, env=None, cwd=None, stdin=None):
    """Popen of argv with stdout and stderr to the open file `stdout`; no stdin, or `stdin` (subprocess.PIPE)."""
    env = dict(env if env is not None else os.environ)
    if not WINDOWS:
        return subprocess.Popen([str(a) for a in argv], stdin=stdin if stdin is not None else subprocess.DEVNULL, stdout=stdout,
                                stderr=subprocess.STDOUT, env=env, cwd=cwd, preexec_fn=_child_setup)
    _serial[0] += 1
    name = 'Local\\wowbg3-stop-%d-%d' % (os.getpid(), _serial[0])
    event = _k32.CreateEventW(None, True, False, name)
    env['WOWBG3_STOP_EVENT'] = name
    proc = subprocess.Popen([str(a) for a in argv], stdin=stdin if stdin is not None else subprocess.DEVNULL, stdout=stdout,
                            stderr=subprocess.STDOUT, env=env, cwd=cwd,
                            creationflags=subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.CREATE_NO_WINDOW)
    if _life_job[0] is None:
        class _Limits(ctypes.Structure):   # JOBOBJECT_EXTENDED_LIMIT_INFORMATION, only LimitFlags used
            _fields_ = [('PerProcessUserTimeLimit', ctypes.c_int64), ('PerJobUserTimeLimit', ctypes.c_int64), ('LimitFlags', wintypes.DWORD),
                        ('MinimumWorkingSetSize', ctypes.c_size_t), ('MaximumWorkingSetSize', ctypes.c_size_t), ('ActiveProcessLimit', wintypes.DWORD),
                        ('Affinity', ctypes.c_size_t), ('PriorityClass', wintypes.DWORD), ('SchedulingClass', wintypes.DWORD),
                        ('IoInfo', ctypes.c_uint64 * 6), ('ProcessMemoryLimit', ctypes.c_size_t), ('JobMemoryLimit', ctypes.c_size_t),
                        ('PeakProcessMemoryUsed', ctypes.c_size_t), ('PeakJobMemoryUsed', ctypes.c_size_t)]
        lim = _Limits()
        lim.LimitFlags = 0x2000   # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        _life_job[0] = _k32.CreateJobObjectW(None, None)
        if _life_job[0]:
            _k32.SetInformationJobObject(_life_job[0], 9, ctypes.byref(lim), ctypes.sizeof(lim))
    job = _k32.CreateJobObjectW(None, None)
    handle = wintypes.HANDLE(int(proc._handle))
    if _life_job[0]:
        _k32.AssignProcessToJobObject(_life_job[0], handle)
    if job and not _k32.AssignProcessToJobObject(job, handle):
        _k32.CloseHandle(job)
        job = None
    proc.wowbg3_stop_event, proc.wowbg3_job = event, job
    return proc


def stop(proc, grace=8.0, hard=False):
    """False when it was gone already."""
    if proc.poll() is not None:
        return False
    if WINDOWS:
        if not hard and getattr(proc, 'wowbg3_stop_event', None):
            _k32.SetEvent(proc.wowbg3_stop_event)
            try:
                proc.wait(grace)
            except subprocess.TimeoutExpired:
                hard = True
        else:
            hard = True
        if hard and proc.poll() is None:
            if getattr(proc, 'wowbg3_job', None):
                _k32.TerminateJobObject(proc.wowbg3_job, 137)
            else:
                proc.kill()
            proc.wait(5)
        return True
    try:
        os.killpg(proc.pid, signal.SIGKILL if hard else signal.SIGTERM)
    except ProcessLookupError:
        return False
    try:
        proc.wait(grace)
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, signal.SIGKILL)
        proc.wait(5)
    return True
