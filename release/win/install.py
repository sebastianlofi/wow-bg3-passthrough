#!/usr/bin/env python3
"""WOW-BG3 on Windows: the one step outside BG3's Mods folder.

The mod's own files live in Mods\\WOW-BG3 (unzipped there). BG3 itself needs two things beside bg3.exe:

  * the Script Extender (its DWrite.dll): the stock one, installed as its own instructions say. If it is not
    there, this installer copies the copy shipped beside it (the extender's own updater, unchanged);
  * version.dll, WOW-BG3's loader: a small file that hands every call on to Windows' own version.dll and loads the
    mod's plugin host from Mods\\WOW-BG3. Without the mod's folder it does nothing.

It also pins the Script Extender to the version this build of the mod was made for (ScriptExtenderUpdaterConfig.json,
"TargetVersion", and "UpdateChannel" when the build names one; every other setting in that file is kept): the plugin
host talks to the extender's Lua with its own copy of that Lua, so the two have to match, and it attaches through the
extender's native interface (SEGetAPIVersion and the rest), which only some builds carry.

    python install.py                 install or update
    python install.py --uninstall     the loader out, the extender's version setting back as it was
    python install.py --dry-run       show what would change
    python install.py --game DIR      BG3's folder (the one with bin\\bg3.exe) when Steam's is not found
    python install.py --check         after BG3 has run with the mod: which of the mod's files Windows refused
    python install.py --mod DIR       the mod's folder (Mods\\WOW-BG3) for --check, when it is not found

Nothing else is changed: no Steam setting, no registry entry, no file outside BG3's bin folder. Smart App Control is
read, never changed: when it is on, Windows refuses unsigned files it does not know, and --check reads Windows' Code
Integrity log to name the mod's files it refused, so the player can decide what to do.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import sys
import xml.etree.ElementTree as ET

HERE = os.path.dirname(os.path.abspath(__file__))
LOADER = "version.dll"
EXTENDER = "DWrite.dll"
CONFIG = "ScriptExtenderUpdaterConfig.json"
MARK = "WowBg3PinnedFrom"          # what TargetVersion was before the mod set it ("" for none)
CHANNEL_MARK = "WowBg3ChannelFrom"  # what UpdateChannel was before the mod set it ("" for none)
APP_ID = "1086940"
MOD_NAME = "WOW-BG3"


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def steam_libraries(steam_root):
    """Every Steam library folder named in steamapps/libraryfolders.vdf of steam_root, steam_root first."""
    out = [steam_root]
    try:
        text = open(os.path.join(steam_root, "steamapps", "libraryfolders.vdf"), encoding="utf-8", errors="replace").read()
    except OSError:
        return out
    for m in re.finditer(r'"path"\s+"((?:[^"\\]|\\.)*)"', text):
        p = m.group(1).replace("\\\\", "\\")
        if os.path.normcase(p) not in [os.path.normcase(x) for x in out]:
            out.append(p)
    return out


def steam_root():
    try:
        import winreg
    except ImportError:
        return None
    for hive, key, value in ((winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam", "SteamPath"),
                             (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\Valve\Steam", "InstallPath")):
        try:
            with winreg.OpenKey(hive, key) as k:
                return os.path.normpath(winreg.QueryValueEx(k, value)[0])
        except OSError:
            continue
    return None


def find_game(given=None):
    """BG3's folder (with bin\\bg3.exe): `given`, else Steam's install of it. None when there is none."""
    if given:
        return given if os.path.isfile(os.path.join(given, "bin", "bg3.exe")) else None
    root = steam_root()
    for lib in steam_libraries(root) if root else []:
        if os.path.isfile(os.path.join(lib, "steamapps", "appmanifest_%s.acf" % APP_ID)):
            game = os.path.join(lib, "steamapps", "common", "Baldurs Gate 3")
            if os.path.isfile(os.path.join(game, "bin", "bg3.exe")):
                return game
    return None


def pin(config, version, channel=None):
    """The updater's settings with TargetVersion `version` (and UpdateChannel `channel` when given), remembering once
    what each was. Returns the new dict."""
    out = dict(config)
    if MARK not in out:
        out[MARK] = out.get("TargetVersion", "")
    out["TargetVersion"] = version
    if channel:
        if CHANNEL_MARK not in out:
            out[CHANNEL_MARK] = out.get("UpdateChannel", "")
        out["UpdateChannel"] = channel
    return out


def unpin(config):
    """The settings as they were before pin(); None when nothing of them is left (the file goes)."""
    out = dict(config)
    if MARK in out:
        was = out.pop(MARK)
        if was:
            out["TargetVersion"] = was
        else:
            out.pop("TargetVersion", None)
    if CHANNEL_MARK in out:
        was = out.pop(CHANNEL_MARK)
        if was:
            out["UpdateChannel"] = was
        else:
            out.pop("UpdateChannel", None)
    return out or None


def read_config(path):
    try:
        with open(path, encoding="utf-8-sig") as f:
            data = json.load(f)
    except FileNotFoundError:
        return {}
    except (OSError, ValueError) as e:
        sys.exit("install: %s cannot be read as the extender's settings (%s); fix or move it, then run again" % (path, e))
    if not isinstance(data, dict):
        sys.exit("install: %s is not a settings object; fix or move it, then run again" % path)
    return data


def write_config(path, data, dry):
    if dry:
        return
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(data, f, indent=2)
        f.write("\n")
    os.replace(tmp, path)


def smart_app_control():
    """Windows 11's Smart App Control: 'on', 'evaluation', 'off', or None (not Windows, or no such setting). Read only.
    When it is on, Windows refuses to start a program or load a DLL that is unsigned and unknown to Microsoft's cloud.
    It decides file by file, and none of the mod's files is signed yet, so some of them may be refused."""
    try:
        import winreg
    except ImportError:
        return None
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\CurrentControlSet\Control\CI\Policy") as k:
            v, _ = winreg.QueryValueEx(k, "VerifiedAndReputablePolicyState")
    except OSError:
        return None
    return {0: "off", 1: "on", 2: "evaluation"}.get(v)


# Windows' Code Integrity log: 3077 is a file refused by an enforced policy, 3076 one an audit policy (Smart App
# Control in evaluation) would have refused. Both name the file and the process, and carry the file's sha256
# ("SHA256 Flat Hash", the plain hash of the whole file), so a refusal is told apart from one of an older build.
CI_LOG = "Microsoft-Windows-CodeIntegrity/Operational"
REFUSED, WOULD_REFUSE = 3077, 3076
SAC_POLICY = "{0283ac0f-fff1-49ae-ada1-8a933130cad6}"   # Smart App Control's own policy (VerifiedAndReputableDesktop)
EVT_NS = "{http://schemas.microsoft.com/win/2004/08/events/event}"


def read_ci_events(limit=5000):
    """The XML of Code Integrity's refusal events (3077, 3076), newest first, at most `limit`. Read only, through
    Windows' event log API (wevtapi). Raises OSError when the log cannot be read; a signed-in user may read it."""
    import ctypes
    from ctypes import wintypes
    api = ctypes.WinDLL("wevtapi.dll", use_last_error=True)
    api.EvtQuery.restype = wintypes.HANDLE
    api.EvtQuery.argtypes = [wintypes.HANDLE, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.DWORD]
    api.EvtNext.restype = wintypes.BOOL
    api.EvtNext.argtypes = [wintypes.HANDLE, wintypes.DWORD, ctypes.POINTER(wintypes.HANDLE), wintypes.DWORD,
                            wintypes.DWORD, ctypes.POINTER(wintypes.DWORD)]
    api.EvtRender.restype = wintypes.BOOL
    api.EvtRender.argtypes = [wintypes.HANDLE, wintypes.HANDLE, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
                              ctypes.POINTER(wintypes.DWORD), ctypes.POINTER(wintypes.DWORD)]
    api.EvtClose.restype = wintypes.BOOL
    api.EvtClose.argtypes = [wintypes.HANDLE]
    EVT_QUERY_CHANNEL_PATH, EVT_QUERY_REVERSE_DIRECTION, EVT_RENDER_EVENT_XML = 0x1, 0x200, 1
    ERROR_NO_MORE_ITEMS, ERROR_INSUFFICIENT_BUFFER, INFINITE = 259, 122, 0xFFFFFFFF
    query = api.EvtQuery(None, CI_LOG, "*[System[(EventID=%d or EventID=%d)]]" % (REFUSED, WOULD_REFUSE),
                         EVT_QUERY_CHANNEL_PATH | EVT_QUERY_REVERSE_DIRECTION)
    if not query:
        raise ctypes.WinError(ctypes.get_last_error())
    out = []
    try:
        batch = (wintypes.HANDLE * 64)()
        got = wintypes.DWORD()
        while len(out) < limit:
            if not api.EvtNext(query, len(batch), batch, INFINITE, 0, ctypes.byref(got)):
                err = ctypes.get_last_error()
                if err == ERROR_NO_MORE_ITEMS:
                    break
                raise ctypes.WinError(err)
            for i in range(got.value):
                event = batch[i]
                try:
                    used, props = wintypes.DWORD(), wintypes.DWORD()
                    if not api.EvtRender(None, event, EVT_RENDER_EVENT_XML, 0, None, ctypes.byref(used), ctypes.byref(props)):
                        if ctypes.get_last_error() != ERROR_INSUFFICIENT_BUFFER:
                            raise ctypes.WinError(ctypes.get_last_error())
                    buf = ctypes.create_unicode_buffer(used.value // 2 + 1)
                    if not api.EvtRender(None, event, EVT_RENDER_EVENT_XML, used.value, buf, ctypes.byref(used), ctypes.byref(props)):
                        raise ctypes.WinError(ctypes.get_last_error())
                    out.append(buf.value)
                finally:
                    api.EvtClose(event)
    finally:
        api.EvtClose(query)
    return out[:limit]


def parse_ci_event(xml):
    """One Code Integrity event as a dict (id, time in UTC, file, process, sha256, policy GUID and name), or None
    when it is not one this check reads."""
    try:
        root = ET.fromstring(xml)
    except ET.ParseError:
        return None
    system = root.find(EVT_NS + "System")
    if system is None:
        return None
    try:
        eid = int(system.findtext(EVT_NS + "EventID") or 0)
    except ValueError:
        return None
    if eid not in (REFUSED, WOULD_REFUSE):
        return None
    created = system.find(EVT_NS + "TimeCreated")
    data = {d.get("Name"): (d.text or "") for d in root.iter(EVT_NS + "Data")}
    if not data.get("File Name"):
        return None
    return {"id": eid, "time": created.get("SystemTime", "") if created is not None else "",
            "file": data["File Name"], "process": data.get("Process Name", ""),
            "sha256": data.get("SHA256 Flat Hash", "").lower(), "policy": data.get("PolicyGUID", "").lower(),
            "policy_name": data.get("PolicyName", "")}


def dos_devices():
    r"""{r'\Device\HarddiskVolume3': 'C:', ...} for the drive letters in use: the log names files by device."""
    try:
        import ctypes
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    except (ImportError, OSError, AttributeError):
        return {}
    out = {}
    mask = k32.GetLogicalDrives()
    for i in range(26):
        if mask & (1 << i):
            drive = "%c:" % (65 + i)
            buf = ctypes.create_unicode_buffer(1024)
            if k32.QueryDosDeviceW(drive, buf, len(buf)):
                out[buf.value] = drive
    return out


def dos_path(path, devices):
    r"""The log's \Device\HarddiskVolumeN\... path as C:\..., with `devices` from dos_devices()."""
    if path.startswith("\\??\\"):
        return path[4:]
    low = path.lower()
    for device, drive in devices.items():
        if low.startswith(device.lower() + "\\"):
            return drive + path[len(device):]
    return path


def _key(path):
    return path.replace("/", "\\").rstrip("\\").lower()


def _under(path, folder):
    return bool(folder) and _key(path).startswith(_key(folder) + "\\")


def _file_sha256(path):
    try:
        return sha256(path)
    except OSError:
        return None


def owner(path, process, mod, game):
    """Whose file a refused `path` is: 'mod' (in the mod's folder, or its loader beside bg3.exe), 'extender'
    (Norbyte's Script Extender), 'other' (something else BG3 tried to load), or None (not this check's business)."""
    name = _key(path).rsplit("\\", 1)[-1]
    bindir = game and os.path.join(game, "bin")
    if _under(path, mod):
        return "mod"
    if bindir and _under(path, bindir) and "\\" not in _key(path)[len(_key(bindir)) + 1:]:
        if name == LOADER.lower():
            return "mod"
        if name == EXTENDER.lower():
            return "extender"
    if name in ("bg3scriptextender.dll", "crashreporter.exe") and "scriptextender" in _key(path):
        return "extender"
    if bindir and _key(process).rsplit("\\", 1)[-1] in ("bg3.exe", "bg3_dx11.exe") and _under(process, bindir):
        return "other"
    return None


def refused_files(events, mod, game, devices, file_hash=_file_sha256):
    r"""What Windows refused, of the files installed now: one entry per file (newest refusal first), each the event
    dict plus 'path' (C:\...) and 'owner'. A refusal of a file that has since changed (an older build) or is gone
    does not count: the event's sha256 must be the file's as it is now. `events` are parse_ci_event() dicts."""
    found, hashes = {}, {}
    for e in events:
        if not e:
            continue
        path = dos_path(e["file"], devices)
        k = _key(path)
        if k in found:
            continue
        who = owner(path, dos_path(e["process"], devices), mod, game)
        if not who:
            continue
        if k not in hashes:
            hashes[k] = file_hash(path)
        if hashes[k] is None or (e["sha256"] and e["sha256"] != hashes[k]):
            continue
        found[k] = dict(e, path=path, owner=who)
    return list(found.values())


ROLES = {
    "version.dll": "WOW-BG3's loader beside bg3.exe: without it BG3 starts without the mod's plugins",
    "wowbg3_host.dll": "the mod's plugin host: without it BG3 starts without the mod's plugins",
    "wowbg3.dll": "the mod's main plugin: BG3 started without it",
    "wowbg3-early.dll": "the mod's early plugin: BG3 started without it",
    "wowbg3-launcher.dll": "the plugin that starts the WoW side: BG3 started without it",
    "wowbg3_render.dll": "the plugin that draws the WoW picture: BG3 started without it",
    "benilla.exe": "the WoW engine: the WoW side cannot start",
    "mangosd.exe": "the WoW world server: the WoW side cannot start",
    "realmd.exe": "the WoW login server: the WoW side cannot start",
    "mapextractor.exe": "it builds the server's maps from your WoW files: the first start cannot finish",
    "vmapextractor.exe": "it builds the server's maps from your WoW files: the first start cannot finish",
    "vmapassembler.exe": "it builds the server's maps from your WoW files: the first start cannot finish",
    "movemapgenerator.exe": "it builds the server's movement maps: mobs cannot find their way",
    "wow-bg3-link.exe": "the fight bridge between WoW and BG3",
    "python.exe": "the mod's Python, which runs its tools",
    "mariadbd.exe": "the WoW server's database",
    "dwrite.dll": "the Script Extender's loader (Norbyte's, not part of WOW-BG3)",
    "bg3scriptextender.dll": "the Script Extender itself (Norbyte's, not part of WOW-BG3)",
    "crashreporter.exe": "the Script Extender's crash reporter (Norbyte's, not part of WOW-BG3)",
}

SAC_ON = ("Smart App Control is on in Windows. It refuses programs and plugins that are unsigned and unknown to "
          "Microsoft, and WOW-BG3's files are not signed yet, so Windows may refuse some of them (it decides file by "
          "file). The install goes ahead. After BG3 has started once with the mod, run this again with --check: it "
          "reads Windows' log, says which files were refused, if any, and what you can do. Smart App Control is not "
          "changed.")
SAC_EVAL = ("Smart App Control is in evaluation mode: Windows may switch it on by itself later, and then it may refuse "
            "some of WOW-BG3's files, which are not signed yet. If the mod then stops working, run this again with "
            "--check: it says which files and what you can do.")
SAC_CHOICE = ("Smart App Control cannot allow single files: it is on or off for the whole PC. Your choices: wait for a "
              "signed release of WOW-BG3, or switch Smart App Control off yourself (Windows Security, App & browser "
              "control, Smart App Control settings). Switching it off lowers Windows' protection against unknown "
              "programs on the whole PC, and on some Windows 11 versions it cannot be switched back on without "
              "resetting Windows. That choice is yours; this installer never changes it.")


def describe(entry, mod):
    name = os.path.basename(entry["path"].replace("\\", os.sep))
    shown = entry["path"]
    if mod and _under(entry["path"], mod):
        shown = entry["path"].replace("/", "\\")[len(mod.rstrip("\\/")) + 1:]
    role = ROLES.get(name.lower()) if entry["owner"] != "other" else "a file BG3 tried to load: not WOW-BG3's (another mod's?)"
    return "  %s: %s (last at %s UTC)" % (shown, role or "a file of WOW-BG3", entry["time"][:19].replace("T", " "))


def check_report(state, found, mod, error=None):
    """The check's words for the player, and its exit status: 1 when Windows refuses a file now, else 0."""
    lines = []
    if error:
        return ("Could not read Windows' Code Integrity log (%s). Windows Security, Protection history, lists what "
                "Smart App Control blocked." % error), 0
    sac = [e for e in found if e["policy"] == SAC_POLICY]
    if state == "off":
        sac = []                                       # refused while it was on; with it off they run
    other = [e for e in found if e["policy"] != SAC_POLICY]
    refused = [e for e in sac if e["id"] == REFUSED]
    would = [e for e in sac if e["id"] == WOULD_REFUSE]
    if refused:
        lines.append("Smart App Control refused %d file%s, as installed now:" % (len(refused), "" if len(refused) == 1 else "s"))
        lines += [describe(e, mod) for e in refused]
    if would:
        lines.append("Smart App Control is in evaluation mode. Once Windows switches it on, it would refuse:")
        lines += [describe(e, mod) for e in would]
    if refused or would:
        if any(e["owner"] == "extender" for e in refused + would):
            lines.append("The Script Extender is Norbyte's: only its own maintainer can get it signed.")
        lines.append(SAC_CHOICE)
    blocked = [e for e in other if e["id"] == REFUSED]
    if blocked:
        names = sorted({e["policy_name"] or e["policy"] or "unnamed" for e in blocked})
        lines.append("An app control policy on this PC (%s), set by whoever manages it, refused:" % ", ".join(names))
        lines += [describe(e, mod) for e in blocked]
    if not lines:
        what = {"on": "Smart App Control is on", "evaluation": "Smart App Control is in evaluation mode",
                "off": "Smart App Control is off"}.get(state, "Smart App Control is not on this PC")
        lines.append("%s, and Windows has refused none of WOW-BG3's files as they are installed now. If BG3 has not "
                     "run with the mod since this install, start it once and check again." % what)
    return "\n".join(lines), (1 if refused or blocked else 0)


def mod_folder(given=None):
    """The mod's folder (Mods\\WOW-BG3): `given`, else the one whose python runs this, else BG3's default Mods."""
    if given:
        return given
    here = os.path.dirname(os.path.dirname(os.path.abspath(sys.executable)))
    if os.path.isfile(os.path.join(here, "wowbg3_host.dll")):
        return here
    local = os.environ.get("LOCALAPPDATA")
    if local:
        d = os.path.join(local, "Larian Studios", "Baldur's Gate 3", "Mods", MOD_NAME)
        if os.path.isdir(d):
            return d
    return None


def check(game, mod, state=None, only_found=False):
    """Read Windows' log and say what it refused (state: smart_app_control()); with only_found, say nothing when it
    refused nothing. Read only. Returns the exit status."""
    try:
        events = [parse_ci_event(x) for x in read_ci_events()]
        error = None
    except (OSError, AttributeError, ImportError) as e:   # not Windows, or the log cannot be read
        events, error = [], (getattr(e, "strerror", None) or str(e))
    found = refused_files(events, mod, game, dos_devices())
    text, status = check_report(state, found, mod, error)
    if found or not only_found:
        print(text)
    return status


def main(argv=None):
    ap = argparse.ArgumentParser(description="Install WOW-BG3's loader beside Baldur's Gate 3 (Windows).")
    ap.add_argument("--uninstall", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--game", help="BG3's folder (the one with bin\\bg3.exe)")
    ap.add_argument("--check", action="store_true", help="say which of the mod's files Windows refused (read only)")
    ap.add_argument("--mod", help="the mod's folder (Mods\\WOW-BG3), for --check")
    a = ap.parse_args(argv)
    game = find_game(a.game)
    if a.check:
        if not mod_folder(a.mod) and not game:
            sys.exit("install: neither the mod's folder nor BG3 found; give them with --mod and --game")
        return check(game, mod_folder(a.mod), smart_app_control())
    if not game:
        sys.exit("install: Baldur's Gate 3 not found%s; give its folder with --game" % (" in " + a.game if a.game else " in Steam's libraries"))
    bindir = os.path.join(game, "bin")
    loader, config = os.path.join(bindir, LOADER), os.path.join(bindir, CONFIG)
    ours = os.path.join(HERE, LOADER)
    try:
        pinned = json.load(open(os.path.join(HERE, "extender.json"), encoding="utf-8"))
    except (OSError, ValueError):
        sys.exit("install: missing %s (a broken WOW-BG3 download?)" % os.path.join(HERE, "extender.json"))
    known = set(pinned.get("LoaderSha256", []))   # every loader this mod has shipped, so an older one is updated

    if a.uninstall:
        if os.path.isfile(loader):
            if sha256(loader) in known or (os.path.isfile(ours) and sha256(loader) == sha256(ours)):
                print("removing %s" % loader)
                if not a.dry_run:
                    os.remove(loader)
            else:
                print("%s is not WOW-BG3's loader: left alone" % loader)
        cfg = read_config(config)
        if MARK in cfg:
            back = unpin(cfg)
            print("the extender's version setting goes back to %s" % (repr(cfg[MARK]) if cfg[MARK] else "none"))
            if back is None:
                if not a.dry_run:
                    os.remove(config)
            else:
                write_config(config, back, a.dry_run)
        print("Uninstalled. The Script Extender itself (%s) is left as it is." % EXTENDER)
        return 0

    sac = smart_app_control()
    if sac == "on":
        print(SAC_ON)
    if sac == "evaluation":
        print(SAC_EVAL)
    if not os.path.isfile(ours):
        sys.exit("install: missing %s (a broken WOW-BG3 download?)" % ours)
    if os.path.isfile(loader) and sha256(loader) != sha256(ours) and sha256(loader) not in known:
        sys.exit("install: %s is there already and is not WOW-BG3's (another mod's loader?). The two cannot both be "
                 "version.dll; nothing was changed." % loader)
    extender = os.path.join(bindir, EXTENDER)
    if not os.path.isfile(extender):
        shipped = os.path.join(HERE, EXTENDER)
        if not os.path.isfile(shipped):
            sys.exit("install: the Script Extender is not installed (%s) and this download has no copy of it; install it "
                     "from github.com/Norbyte/bg3se, then run again" % extender)
        print("Script Extender: not installed; copying its updater to %s" % extender)
        if not a.dry_run:
            shutil.copy2(shipped, extender)
    else:
        print("Script Extender: found (%s)" % extender)
    print("loader: %s" % loader)
    if not a.dry_run:
        tmp = loader + ".tmp"
        shutil.copy2(ours, tmp)
        os.replace(tmp, loader)
    cfg = read_config(config)
    new = pin(cfg, pinned["TargetVersion"], pinned.get("UpdateChannel"))
    if new != cfg:
        print("Script Extender pinned to %s%s in %s (it was %s)" % (
            pinned["TargetVersion"], " on its %s channel" % pinned["UpdateChannel"] if pinned.get("UpdateChannel") else "", CONFIG,
            repr(cfg.get("TargetVersion")) if cfg.get("TargetVersion") else "not pinned"))
        write_config(config, new, a.dry_run)
    print("Done." if not a.dry_run else "Dry run: nothing was changed.")
    if sac in ("on", "evaluation") and mod_folder(a.mod):
        check(game, mod_folder(a.mod), sac, only_found=True)   # what an earlier start refused, of the files as now
    return 0


if __name__ == "__main__":
    sys.exit(main())
