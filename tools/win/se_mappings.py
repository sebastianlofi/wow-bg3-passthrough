#!/usr/bin/env python3
"""Resolves the Script Extender's byte patterns for the Windows game (BG3Extender/GameHooks/BinaryMappings.xml) in a
bg3.exe file: for each pattern, where it matches and what each of its targets comes to, as addresses relative to the
start of the program (RVA). The extender finds the engine's functions and globals this way at every start; the Windows
plugin host finds the ones the mod's plugins ask bg3le for on Linux (the allocator, the level managers, the game
state machines) the same way, from the table this prints with --c.

  se_mappings.py BinaryMappings.xml bg3.exe          every symbol and its RVA, or why not
  se_mappings.py BinaryMappings.xml bg3.exe --c NAME...   a C table of the named symbols' patterns for the host
"""
import re, struct, sys

def sections(data):
    pe = struct.unpack_from('<I', data, 0x3c)[0]
    n = struct.unpack_from('<H', data, pe + 6)[0]
    opt = struct.unpack_from('<H', data, pe + 20)[0]
    base = struct.unpack_from('<Q', data, pe + 24 + 24)[0]
    out = []
    for i in range(n):
        o = pe + 24 + opt + 40 * i
        name = data[o:o + 8].rstrip(b'\0').decode()
        vsize, va, rsize, raw = struct.unpack_from('<IIII', data, o + 8)
        out.append((name, va, vsize, raw, rsize))
    return base, out

def parse(xml):
    """[(name, [(byte or None, ...)], {refname: offset}, [(type, ref, symbol-or-next)])] of the default mapping set."""
    maps = []
    for m in re.finditer(r'<Mapping\s+Name="([^"]+)"[^>]*>(.*?)</Mapping>', xml, re.S):
        name, body = m.group(1), m.group(2)
        pat, refs, targets, conds = [], {}, [], []
        for t in re.finditer(r'<(Target|Condition)\b(.*?)/?>', body, re.S):
            (targets if t.group(1) == 'Target' else conds).append(dict(re.findall(r'(\w+)="([^"]*)"', t.group(2))))
        body = re.sub(r'<[^>]*>', '', body, flags=re.S)
        for line in body.split('\n'):
            line = line.split('//')[0].strip()
            for tok in line.split():
                if tok.startswith('@'):
                    refs[tok] = len(pat)
                elif tok == '??':
                    pat.append(None)
                elif re.fullmatch(r'[0-9a-fA-F]{2}', tok):
                    pat.append(int(tok, 16))
                else:
                    raise ValueError('%s: token %r' % (name, tok))
        maps.append((name, pat, refs, targets, conds))
    return maps

def find_all(text, pat):
    """Offsets in text where pat (bytes with None for any) matches; by its longest fixed run, then a full check."""
    best, run, start = (0, 0), 0, 0
    for i, b in enumerate(pat + [None]):
        if b is None:
            if run > best[1]: best = (start, run)
            run = 0; start = i + 1
        else:
            run += 1
    anchor = bytes(pat[best[0]:best[0] + best[1]])
    out, at = [], text.find(anchor)
    while at >= 0:
        s = at - best[0]
        if s >= 0 and s + len(pat) <= len(text) and all(b is None or text[s + i] == b for i, b in enumerate(pat)):
            out.append(s)
        at = text.find(anchor, at + 1)
    return out

def insn_target(text, off, text_rva):
    """The address a rip-relative instruction at off refers to (call/jmp rel32, or an instruction with a 3-byte
    opcode and a rel32, as the extender's AsmResolveInstructionRef reads them)."""
    b = text[off]
    if b in (0xe8, 0xe9):
        return text_rva + off + 5 + struct.unpack_from('<i', text, off + 1)[0]
    if b in (0x48, 0x4c, 0x44, 0x40, 0x41, 0x45, 0x49, 0x4d) and text[off + 1] in (0x8b, 0x8d, 0x89, 0x3b, 0x39, 0x03, 0x63):
        return text_rva + off + 7 + struct.unpack_from('<i', text, off + 3)[0]
    if b in (0x8b, 0x8d, 0x89, 0x3b, 0x39) or (b == 0x0f and text[off + 1] in (0xb6, 0xb7, 0x10, 0x11, 0x28, 0x29)):
        n = 2 if b != 0x0f else 3
        return text_rva + off + n + 4 + struct.unpack_from('<i', text, off + n)[0]
    return None

def resolve(maps, data):
    base, secs = sections(data)
    name, va, vsize, raw, rsize = next(s for s in secs if s[0] == '.text')
    text = data[raw:raw + min(vsize, rsize)]
    out = {}
    for mname, pat, refs, targets, conds in maps:
        hits = find_all(text, pat)
        for t in targets:
            sym = t.get('Symbol') or ('next:' + t.get('NextSymbol', '?'))
            if not hits:
                out.setdefault(sym, (None, '%s: no match' % mname))
                continue
            # Several places may match (the same few instructions around calls of one function): the symbol is found
            # when every one of them comes to the same address.
            got = set()
            for h in hits:
                o = t.get('Offset', '')
                off = h + (refs.get(o, 0) if o.startswith('@') else int(o or '0', 0))
                got.add(va + off if t.get('Type') == 'Absolute' else insn_target(text, off, va))
            if len(got) == 1 and None not in got:
                out[sym] = (got.pop(), '%s (%d matches)' % (mname, len(hits)))
            elif None in got:
                out.setdefault(sym, (None, '%s: an instruction at the target is not read' % mname))
            else:
                out.setdefault(sym, (None, '%s: %d matches come to %d addresses' % (mname, len(hits), len(got))))
    return base, out

def main():
    xml = open(sys.argv[1], encoding='utf-8').read()
    data = open(sys.argv[2], 'rb').read()
    maps = parse(xml)
    base, out = resolve(maps, data)
    if '--c' in sys.argv:
        want = sys.argv[sys.argv.index('--c') + 1:]
        print('// Made by tools/win/se_mappings.py from the Script Extender\'s BinaryMappings.xml (Norbyte, MIT with the Commons')
        print('// Clause): the byte patterns of the symbols the plugin host resolves in bg3.exe. -1 in a pattern: any byte.')
        for mname, pat, refs, targets, conds in maps:
            for t in targets:
                sym = t.get('Symbol')
                if sym not in want: continue
                ref = refs.get(t.get('Offset', ''), 0)
                print('{"%s", %d, %d, %d, (const short[]){%s}},' % (sym, 1 if t.get('Type') == 'Indirect' else 0, ref, len(pat),
                                                                 ', '.join('-1' if b is None else str(b) for b in pat)))
        return
    ok = sum(1 for v in out.values() if v[0] is not None)
    print('%d of %d symbols resolved (image base 0x%x)' % (ok, len(out), base))
    for sym in sorted(out):
        v = out[sym]
        print('%-58s %s' % (sym, '0x%08x' % v[0] if v[0] is not None else 'NOT FOUND  ' + v[1]))

if __name__ == '__main__':
    main()
