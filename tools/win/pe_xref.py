#!/usr/bin/env python3
"""pe_xref.py: find things in the Windows game (bg3.exe), which carries no names of its own: functions by their unwind
records (.pdata gives every function's start and end), and code that reads a string, a global or a vtable by RIP-relative
address. Test tooling for finding the engine addresses the main plugin needs on Windows; numpy for the scans.

  pe_xref.py EXE str TEXT            the string's addresses (ASCII and UTF-16) and the functions that load each
  pe_xref.py EXE refs 0xVA...        the functions whose code addresses one of these (RIP-relative)
  pe_xref.py EXE calls 0xVA...       the functions with a direct call or jump to one of these
  pe_xref.py EXE func 0xVA           the function holding this address: start, end
  pe_xref.py EXE dis 0xVA            disassembly of the function holding this address (llvm-objdump on PATH)
  pe_xref.py EXE find HEXBYTES       code places with these bytes (?? for any byte), with their function

Addresses are virtual addresses at the file's own image base (0x140000000 for bg3.exe); `rva` = VA - base.
"""
import bisect
import struct
import subprocess
import sys

import numpy as np


class PE:
    def __init__(self, path):
        self.path = path
        self.data = open(path, "rb").read()
        d = self.data
        pe = struct.unpack_from("<I", d, 0x3C)[0]
        nsec = struct.unpack_from("<H", d, pe + 6)[0]
        optsz = struct.unpack_from("<H", d, pe + 20)[0]
        opt = pe + 24
        self.base = struct.unpack_from("<Q", d, opt + 24)[0]
        dirs = opt + 112
        self.pdata_rva, self.pdata_size = struct.unpack_from("<II", d, dirs + 3 * 8)
        self.sections = []
        for i in range(nsec):
            s = opt + optsz + 40 * i
            name = d[s:s + 8].rstrip(b"\0").decode()
            vsize, rva, rsize, roff = struct.unpack_from("<IIII", d, s + 8)
            chars = struct.unpack_from("<I", d, s + 36)[0]
            self.sections.append((name, rva, vsize, roff, rsize, bool(chars & 0x20000000)))
        self._funcs = None

    def off(self, rva):
        for _n, r, vs, ro, rs, _x in self.sections:
            if r <= rva < r + max(vs, rs):
                return ro + (rva - r) if rva - r < rs else None
        return None

    def rva_of_off(self, o):
        for _n, r, _vs, ro, rs, _x in self.sections:
            if ro <= o < ro + rs:
                return r + (o - ro)
        return None

    def funcs(self):
        if self._funcs is None:
            o = self.off(self.pdata_rva)
            a = np.frombuffer(self.data, dtype="<u4", count=self.pdata_size // 4, offset=o).reshape(-1, 3)
            order = np.argsort(a[:, 0], kind="stable")
            self._funcs = (a[order, 0].astype(np.int64), a[order, 1].astype(np.int64))
        return self._funcs

    def func_of(self, rva):
        starts, ends = self.funcs()
        i = bisect.bisect_right(starts, rva) - 1
        if i >= 0 and starts[i] <= rva < ends[i]:
            # a function split into chained unwind parts: report the outermost part that starts here
            return int(starts[i]), int(ends[i])
        return None

    def code(self):
        for name, rva, vs, ro, rs, x in self.sections:
            if x:
                yield rva, np.frombuffer(self.data, dtype=np.uint8, count=min(vs, rs), offset=ro)

    def rip_refs(self, targets):
        """Every (rva of the disp32) in code whose RIP-relative value is a target, for operands ending the
        instruction (lea/mov/cmp mem) and those followed by an 8- or 32-bit immediate."""
        hits = []
        t = np.array(sorted(targets), dtype=np.int64)
        for rva, b in self.code():
            n = len(b) - 4
            if n <= 0:
                continue
            disp = np.frombuffer(b[: n + 4].tobytes(), dtype=np.uint8)
            d32 = (disp[0:n].astype(np.int64) | (disp[1:n + 1].astype(np.int64) << 8) | (disp[2:n + 2].astype(np.int64) << 16)
                   | (disp[3:n + 3].astype(np.int64) << 24))
            d32 = np.where(d32 >= 1 << 31, d32 - (1 << 32), d32)
            pos = np.arange(n, dtype=np.int64) + rva
            for imm in (0, 1, 4):
                dest = pos + 4 + imm + d32
                m = np.isin(dest, t)
                for p in np.nonzero(m)[0]:
                    hits.append((int(pos[p]), int(dest[p]), imm))
        return hits

    def branch_refs(self, targets):
        """Direct call (e8) and jmp (e9) to a target."""
        hits = []
        t = np.array(sorted(targets), dtype=np.int64)
        for rva, b in self.code():
            n = len(b) - 5
            op = b[:n]
            d = (b[1:n + 1].astype(np.int64) | (b[2:n + 2].astype(np.int64) << 8) | (b[3:n + 3].astype(np.int64) << 16)
                 | (b[4:n + 4].astype(np.int64) << 24))
            d = np.where(d >= 1 << 31, d - (1 << 32), d)
            pos = np.arange(n, dtype=np.int64) + rva
            m = ((op == 0xE8) | (op == 0xE9)) & np.isin(pos + 5 + d, t)
            for p in np.nonzero(m)[0]:
                hits.append((int(pos[p]), int(pos[p] + 5 + d[p]), "call" if op[p] == 0xE8 else "jmp"))
        return hits

    def find_bytes(self, pattern):
        """pattern: list of int or None (any byte)."""
        hits = []
        fixed = [(i, v) for i, v in enumerate(pattern) if v is not None]
        i0, v0 = fixed[0]
        for rva, b in self.code():
            n = len(b) - len(pattern)
            cand = np.nonzero(b[i0:i0 + n] == v0)[0]
            for i, v in fixed[1:]:
                cand = cand[b[cand + i] == v]
                if len(cand) == 0:
                    break
            hits += [int(rva + c) for c in cand]
        return hits

    def strings(self, text):
        out = []
        for enc in (text.encode(), text.encode("utf-16-le")):
            start = 0
            while True:
                o = self.data.find(enc, start)
                if o < 0:
                    break
                r = self.rva_of_off(o)
                if r is not None:
                    out.append((r, "utf-16" if enc != text.encode() else "ascii"))
                start = o + 1
        return out


def fmt_func(pe, rva):
    f = pe.func_of(rva)
    return "func 0x%x..0x%x" % (pe.base + f[0], pe.base + f[1]) if f else "no function"


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    pe = PE(argv[1])
    cmd, args = argv[2], argv[3:]
    va = lambda s: int(s, 16) - pe.base
    if cmd == "str":
        for r, enc in pe.strings(" ".join(args)):
            print("string at 0x%x (%s)" % (pe.base + r, enc))
            for site, _dest, _imm in pe.rip_refs([r]):
                print("  loaded at 0x%x, %s" % (pe.base + site, fmt_func(pe, site)))
    elif cmd == "refs":
        for site, dest, imm in pe.rip_refs([va(a) for a in args]):
            print("0x%x -> 0x%x  %s" % (pe.base + site, pe.base + dest, fmt_func(pe, site)))
    elif cmd == "calls":
        for site, dest, kind in pe.branch_refs([va(a) for a in args]):
            print("0x%x %s 0x%x  %s" % (pe.base + site, kind, pe.base + dest, fmt_func(pe, site)))
    elif cmd == "func":
        print(fmt_func(pe, va(args[0])))
    elif cmd == "find":
        pat = [None if t == "??" else int(t, 16) for t in " ".join(args).split()]
        for r in pe.find_bytes(pat):
            print("0x%x  %s" % (pe.base + r, fmt_func(pe, r)))
    elif cmd == "dis":
        f = pe.func_of(va(args[0]))
        if not f:
            print("no function at that address")
            return 1
        subprocess.run(["llvm-objdump", "-d", "--no-show-raw-insn", "--start-address=0x%x" % (pe.base + f[0]),
                        "--stop-address=0x%x" % (pe.base + f[1]), pe.path], check=False)
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
