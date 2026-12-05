#!/usr/bin/env python3
"""sdk-case-links.py SDK [SOURCE_DIR...]: the case links a cross-build on a case-sensitive file system needs in the
Windows SDK folder (xwin's layout, crt/ and sdk/), as `xwin splat` makes them when it lays the SDK out on Linux. An SDK
folder laid out on macOS or Windows (case-blind) has none, so Linux finds no `kernel32.lib` (the file is kernel32.Lib)
and no <windows.h> (Windows.h).
  - every library file gets a lower-case link (lld-link and CMake ask for kernel32.lib, ws2_32.lib, ...);
  - every #include name used in the SDK's own headers and in the SOURCE_DIRs that has no file of that exact spelling
    but one of another case in the same include folder gets a link of that spelling.
Only links are added; nothing is changed or removed. Run again after a new source is added."""
import os
import re
import sys

INC = re.compile(rb'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.M)


def lib_dirs(sdk):
    for d in ("crt/lib/x86_64", "sdk/lib/um/x86_64", "sdk/lib/ucrt/x86_64"):
        p = os.path.join(sdk, d)
        if os.path.isdir(p):
            yield p


def inc_dirs(sdk):
    for d in ("crt/include", "sdk/include/ucrt", "sdk/include/um", "sdk/include/shared", "sdk/include/winrt"):
        p = os.path.join(sdk, d)
        if os.path.isdir(p):
            yield p


def link(target_name, folder, name):
    path = os.path.join(folder, name)
    if os.path.lexists(path):
        return 0
    os.makedirs(os.path.dirname(path), exist_ok=True)
    os.symlink(os.path.relpath(os.path.join(folder, target_name), os.path.dirname(path)), path)
    return 1


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    sdk = argv[1]
    made = 0
    for d in lib_dirs(sdk):
        for f in os.listdir(d):
            if f != f.lower():
                made += link(f, d, f.lower())
    # every file under each include folder, by its lower-case relative path
    folders = list(inc_dirs(sdk))
    index = {}
    for root in folders:
        for dp, _dn, fs in os.walk(root):
            for f in fs:
                rel = os.path.relpath(os.path.join(dp, f), root)
                index.setdefault((root, rel.lower()), rel)
    wanted = set()
    scan = folders + argv[2:]
    for top in scan:
        for dp, _dn, fs in os.walk(top):
            for f in fs:
                if not f.lower().endswith((".h", ".hpp", ".hh", ".inl", ".c", ".cc", ".cpp", ".cxx", ".rc", ".idl")):
                    continue
                try:
                    data = open(os.path.join(dp, f), "rb").read()
                except OSError:
                    continue
                for m in INC.finditer(data):
                    wanted.add(m.group(1).decode("latin-1").replace("\\", "/"))
    for name in wanted:
        for root in folders:
            if os.path.lexists(os.path.join(root, name)):
                break
        else:
            for root in folders:
                have = index.get((root, name.lower()))
                if have is not None:
                    made += link(have, root, name)
                    break
    print("%d case link(s) made in %s" % (made, sdk))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
