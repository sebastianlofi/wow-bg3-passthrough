#!/usr/bin/env python3
"""WOW-BG3 on macOS: installs the Script Extender build WOW-BG3 needs (the Mac twin of release/bg3le-install.py).

Shipped as Mods/WOW-BG3/bg3le/install.py with bg3le's own installer (bg3le_install.py, MIT, unchanged: its Steam
config reader and writer are used as they are), the launch script (wowbg3-steam-launch.sh) and libbg3le.dylib:
bg3le (github.com/lenonk/bg3le) with WOW-BG3's patches (patches/bg3le, patches/bg3le-macos).

  * copies libbg3le.dylib and wowbg3-steam-launch.sh into ~/Library/Application Support/WOW-BG3 (bg3le/ and the
    folder itself). Nothing is written into the game's .app: the script loads the library into the unmodified,
    Larian-signed game when Steam starts it;
  * puts the script in front of %command% in BG3's Steam launch options. Steam rewrites that file when it exits,
    so Steam must be closed first: this installer says so and stops; it never quits Steam itself.

    python3 install.py                 install (or update)
    python3 install.py --uninstall     launch option out, the two files removed
    python3 install.py --dry-run       show what would change
    python3 install.py --files-only    only the files, no Steam change (a launch option set by hand)
"""
import argparse, os, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import bg3le_install as b  # noqa: E402  bg3le's own install.py

SCRIPT = "wowbg3-steam-launch.sh"
b.WRAPPER_NAME = SCRIPT  # what add_wrapper and remove_wrapper look for in the launch options


def target():
    return os.path.expanduser("~/Library/Application Support/WOW-BG3")


def steam_root():
    root = os.path.expanduser("~/Library/Application Support/Steam")
    return root if os.path.isdir(os.path.join(root, "userdata")) else None


def steam_running():
    return subprocess.run(["/usr/bin/pgrep", "-x", "steam_osx"], capture_output=True).returncode == 0


def main():
    ap = argparse.ArgumentParser(description="Install WOW-BG3's bg3le for Steam's Baldur's Gate 3 on macOS.")
    ap.add_argument("--uninstall", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--files-only", action="store_true")
    args = ap.parse_args()
    if sys.platform != "darwin":
        sys.exit("install: this is the macOS installer (Linux: the install.py of the Linux download)")
    home = target()
    script = os.path.join(home, SCRIPT)
    files = [(os.path.join(HERE, "libbg3le.dylib"), os.path.join(home, "bg3le", "libbg3le.dylib"), 0o755),
             (os.path.join(HERE, SCRIPT), script, 0o755)]
    if not args.uninstall:
        for src, _, _ in files:
            if not os.path.isfile(src):
                sys.exit("install: missing %s (a broken WOW-BG3 download?)" % src)
    configs = []
    transform = (lambda old: b.remove_wrapper(old)) if args.uninstall else (lambda old: b.add_wrapper(old, script))
    if not args.files_only:
        root = steam_root()
        if not root:
            sys.exit("install: no Steam installation found (~/Library/Application Support/Steam)")
        configs = b.local_configs(root)
        if not configs:
            sys.exit("install: no Steam user has a localconfig.vdf yet; start Steam once and log in")
        if not args.dry_run and b.configs_need_edit(configs, transform) and steam_running():
            sys.exit("install: Steam is running and would overwrite the launch option when it quits.\n"
                     "Quit Steam (Steam menu, Quit Steam), then run this again.")
    if args.uninstall:
        if configs:
            print("Steam launch options:")
            b.edit_configs(configs, transform, args.dry_run)
        for _, dst, _ in files:
            if os.path.isfile(dst):
                print("remove %s" % dst)
                if not args.dry_run:
                    os.remove(dst)
        print("Done: Baldur's Gate 3 starts without bg3le again." if not args.dry_run else "Dry run: nothing changed.")
        return
    print("Files, into %s:" % home)
    for src, dst, mode in files:
        print("  %s" % os.path.relpath(dst, home))
        if not args.dry_run:
            b.copy_atomic(src, dst, mode)
            # A downloaded file carries macOS's quarantine mark, and the system refuses to load a marked library
            # into the game: the mark comes off the two files this installer put in place.
            subprocess.run(["/usr/bin/xattr", "-d", "com.apple.quarantine", dst], capture_output=True)
    if args.files_only:
        print("Done (files only; the Steam launch option is up to you: \"%s\" %%command%%)" % script)
        return
    print("Steam launch options:")
    b.edit_configs(configs, transform, args.dry_run)
    print("Done: the next launch of Baldur's Gate 3 from Steam loads bg3le." if not args.dry_run else "Dry run: nothing changed.")


if __name__ == "__main__":
    main()
