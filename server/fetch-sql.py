#!/usr/bin/env python3
"""fetch-sql.py: the server's database SQL, made on the player's PC at the first start (wowbg3-server.sh init) from
the pack the release carries (server/sqlpack). No network.

The pack is vmangos' database as the vmangos project publishes it (GPL-2.0; server/sqlpack/SOURCE.md): the world
dump as its 7z, and the rest of vmangos' SQL (characters, logon, logs and every migration since that dump, merged)
as one tar.xz. release/make-sqlpack.py makes the pack from the sources pinned in sql.lock; every file unpacked here
is checked against its sha256 there, so a damaged pack never reaches the database.

  fetch-sql.py fetch OUT_DIR [--pack DIR] [--progress FILE] [--error FILE]
        OUT_DIR/world.sql, characters.sql, logon.sql, logs.sql and migrations/*_db_updates.sql (OUT_DIR/.complete
        when all are right). DIR defaults to sqlpack/ next to this file.
  fetch-sql.py feed FILE [--label TEXT] [--progress FILE]
        FILE to stdout, how far it is in the progress file (the database import: `feed world.sql | mariadb`).
  fetch-sql.py version
        the database's version: a short hash of the SQL's pins (wowbg3-server.sh keeps it in var/sql.version).

Progress: one line in --progress, replaced as it goes (wowbg3-coord.py puts it in run/coord.json Detail).
Errors: one line in --error and on stderr, exit 4 when the pack is missing or a file is not the pinned one.
Standard library only, Python 3.9 or later (Steam's runtime). The world dump is a 7z of one LZMA stream: read here
with the lzma module, no 7z program needed.
"""
import argparse, hashlib, io, lzma, os, re, struct, sys, tarfile, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
LOCK = HERE / 'sql.lock'
PACK = HERE / 'sqlpack'
CHUNK = 1 << 20
REST = 'vmangos-sql.tar.xz'         # the pack's second file: every SQL file but world.sql, by its OUTPUTS path


class Failed(Exception):
    def __init__(self, code, text):
        super().__init__(text)
        self.code = code


def pins(path=LOCK):
    out = {}
    for line in Path(path).read_text().splitlines():
        m = re.match(r'([A-Za-z_][A-Za-z0-9_]*)=(\S+)$', line.strip())
        if m:
            out[m.group(1)] = m.group(2)
    return out


def version(p):
    """The database's identity: what the SQL holds, not where it came from."""
    keys = sorted(k for k in p if k.startswith('SQL_SHA256_'))
    return hashlib.sha256(''.join('%s=%s\n' % (k, p[k]) for k in keys).encode()).hexdigest()[:16]


class Progress:
    def __init__(self, path):
        self.path, self.last, self.text = path, 0.0, None

    def say(self, text, force=False):
        now = time.time()
        if not self.path or (not force and now - self.last < 0.5) or text == self.text:
            return
        self.last, self.text = now, text
        tmp = '%s.tmp' % self.path
        with open(tmp, 'w') as f:
            f.write(text + '\n')
        os.replace(tmp, self.path)


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(CHUNK), b''):
            h.update(b)
    return h.hexdigest()


# ---- 7z: one folder, one LZMA or LZMA2 coder (what the world dump is) ----
class _R:
    def __init__(self, b):
        self.b, self.i = b, 0

    def byte(self):
        v = self.b[self.i]
        self.i += 1
        return v

    def take(self, n):
        v = self.b[self.i:self.i + n]
        self.i += n
        return v

    def num(self):
        first, mask, v = self.byte(), 0x80, 0
        for i in range(8):
            if not first & mask:
                return v | ((first & (mask - 1)) << (8 * i))
            v |= self.byte() << (8 * i)
            mask >>= 1
        return v


def _digests(r, n):
    if r.byte():
        defined = [True] * n
    else:
        defined, b, mask = [], 0, 0
        for _ in range(n):
            if not mask:
                b, mask = r.byte(), 0x80
            defined.append(bool(b & mask))
            mask >>= 1
    return [struct.unpack('<I', r.take(4))[0] if d else None for d in defined]


def _streams(r):
    info = {'pack_pos': 0, 'pack_sizes': [], 'folders': []}
    t = r.byte()
    if t == 0x06:                                   # PackInfo
        info['pack_pos'], n = r.num(), r.num()
        t = r.byte()
        while t:
            if t == 0x09:
                info['pack_sizes'] = [r.num() for _ in range(n)]
            elif t == 0x0A:
                _digests(r, n)
            else:
                raise ValueError('7z: pack info %#x' % t)
            t = r.byte()
        t = r.byte()
    if t == 0x07:                                   # UnPackInfo
        if r.byte() != 0x0B:
            raise ValueError('7z: no folders')
        nf = r.num()
        if r.byte():
            raise ValueError('7z: external folders')
        for _ in range(nf):
            coders, tin, tout = [], 0, 0
            for _ in range(r.num()):
                flag = r.byte()
                cid = bytes(r.take(flag & 0x0F))
                nin, nout = (r.num(), r.num()) if flag & 0x10 else (1, 1)
                props = bytes(r.take(r.num())) if flag & 0x20 else b''
                if flag & 0x80:
                    raise ValueError('7z: alternative coders')
                coders.append((cid, props))
                tin, tout = tin + nin, tout + nout
            for _ in range(tout - 1):
                r.num(), r.num()
            if tin - (tout - 1) > 1:
                for _ in range(tin - (tout - 1)):
                    r.num()
            info['folders'].append({'coders': coders, 'nout': tout})
        if r.byte() != 0x0C:
            raise ValueError('7z: no unpack sizes')
        for f in info['folders']:
            f['sizes'] = [r.num() for _ in range(f['nout'])]
    return info


def _decoder(cid, props, size):
    if cid == b'\x03\x01\x01':                      # LZMA: 7z's has no end mark, its size is the folder's
        d, = struct.unpack('<I', props[1:5])
        lc, lp, pb = props[0] % 9, props[0] // 9 % 5, props[0] // 45
        return lzma.LZMADecompressor(lzma.FORMAT_RAW, filters=[{'id': lzma.FILTER_LZMA1, 'dict_size': d, 'lc': lc, 'lp': lp, 'pb': pb}]), b''
    if cid == b'\x21':                              # LZMA2
        bits = props[0]
        dict_size = 0xFFFFFFFF if bits == 40 else (2 | (bits & 1)) << (bits // 2 + 11)
        return lzma.LZMADecompressor(lzma.FORMAT_RAW, filters=[{'id': lzma.FILTER_LZMA2, 'dict_size': dict_size}]), b''
    raise ValueError('7z: coder %s is not LZMA' % cid.hex())


def _unpack(f, info, out, prog=None, label=''):
    """The archive's one stream to out.write; returns its size."""
    if len(info['folders']) != 1 or len(info['folders'][0]['coders']) != 1:
        raise ValueError('7z: more than one stream or coder')
    folder = info['folders'][0]
    size = folder['sizes'][-1]
    dec, head = _decoder(*folder['coders'][0], size)
    f.seek(32 + info['pack_pos'])
    left, done = info['pack_sizes'][0], 0
    if head:
        piece = dec.decompress(head)
        out(piece)
        done += len(piece)
    while left > 0 and done < size:
        b = f.read(min(CHUNK, left))
        if not b:
            raise ValueError('7z: archive cut short')
        left -= len(b)
        piece = dec.decompress(b, size - done)
        out(piece)
        done += len(piece)
    while done < size and not dec.eof and not dec.needs_input:   # what the last block left in the decoder
        piece = dec.decompress(b'', size - done)
        if not piece:
            break
        out(piece)
        done += len(piece)
        if prog:
            prog.say('%s: %d%%' % (label, 100 * done // size))
    if done != size:
        raise ValueError('7z: %d of %d bytes' % (done, size))
    return size


def unpack_7z(path, out, prog=None, label=''):
    """The one file of a 7z archive (plain or encoded header) to out.write."""
    with open(path, 'rb') as f:
        h = f.read(32)
        if h[:6] != b"7z\xbc\xaf\x27\x1c":
            raise ValueError('not a 7z archive')
        off, size = struct.unpack('<QQ', h[12:28])
        f.seek(32 + off)
        r = _R(f.read(size))
        t = r.byte()
        if t == 0x17:                               # the header is itself packed
            buf = io.BytesIO()
            _unpack(f, _streams(r), buf.write)
            r = _R(buf.getvalue())
            t = r.byte()
        if t != 0x01 or r.byte() != 0x04:
            raise ValueError('7z: header without main streams')
        return _unpack(f, _streams(r), out, prog, label)


OUTPUTS = {'world': 'world.sql', 'characters': 'characters.sql', 'logon': 'logon.sql', 'logs': 'logs.sql',
           'world_updates': 'migrations/world_db_updates.sql', 'characters_updates': 'migrations/characters_db_updates.sql',
           'logon_updates': 'migrations/logon_db_updates.sql', 'logs_updates': 'migrations/logs_db_updates.sql'}


def world_name(p):
    return Path(p['WORLD_DB_URL']).name


def fetch(out_dir, pack, prog, p):
    out_dir, pack = Path(out_dir), Path(pack)
    world7z, rest = pack / world_name(p), pack / REST
    for f in (world7z, rest):
        if not f.is_file():
            raise Failed(4, "this WOW-BG3 folder has no %s (the server's world database; a broken download? "
                            'Unpack the release again)' % f)
    out_dir.mkdir(parents=True, exist_ok=True)
    if (out_dir / '.complete').exists():
        (out_dir / '.complete').unlink()
    t0 = time.time()
    with open(out_dir / 'world.sql.tmp', 'wb') as f:
        unpack_7z(world7z, f.write, prog, 'Unpacking the world database')
    os.replace(out_dir / 'world.sql.tmp', out_dir / 'world.sql')
    want = {rel: key for key, rel in OUTPUTS.items() if key != 'world'}
    (out_dir / 'migrations').mkdir(exist_ok=True)
    with tarfile.open(rest, 'r:xz') as t:
        for m in t:
            if m.isfile() and m.name in want:       # only the names we expect, written where we say
                prog.say('Unpacking %s' % m.name)
                with open(out_dir / m.name, 'wb') as f:
                    src = t.extractfile(m)
                    for b in iter(lambda: src.read(CHUNK), b''):
                        f.write(b)
    prog.say('Checking the SQL', force=True)
    bad = []
    for key, rel in OUTPUTS.items():
        got = sha256_file(out_dir / rel) if (out_dir / rel).is_file() else 'missing'
        if got != p['SQL_SHA256_' + key]:
            bad.append('%s (sha256 %s)' % (rel, got))
    if bad:
        raise Failed(4, 'not the pinned SQL: %s' % '; '.join(bad))
    (out_dir / '.complete').write_text(version(p) + '\n')
    print('SQL ready in %s (%.0f s): version %s' % (out_dir, time.time() - t0, version(p)))


def feed(path, label, prog):
    size, done = os.path.getsize(path), 0
    out = sys.stdout.buffer
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(CHUNK), b''):
            out.write(b)
            done += len(b)
            prog.say('%s: %d%%' % (label, 100 * done // max(size, 1)))
    out.flush()


def main(argv=None):
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument('cmd', choices=('fetch', 'feed', 'version'))
    a.add_argument('path', nargs='?')
    a.add_argument('--pack', default=str(PACK))
    a.add_argument('--progress')
    a.add_argument('--error')
    a.add_argument('--label', default='Importing')
    a.add_argument('--lock', default=str(LOCK))
    args = a.parse_args(argv)
    p = pins(args.lock)
    prog = Progress(args.progress)
    if args.cmd == 'version':
        print(version(p))
        return 0
    if args.cmd == 'feed':
        feed(args.path, args.label, prog)
        return 0
    if not args.path:
        a.error('fetch needs OUT_DIR')
    try:
        fetch(args.path, args.pack, prog, p)
        return 0
    except (Failed, ValueError, lzma.LZMAError, tarfile.TarError, EOFError) as e:
        code = getattr(e, 'code', 4)
        text = str(e) if isinstance(e, Failed) else 'the world database could not be unpacked: %s' % e
        if args.error:
            Path(args.error).write_text(text + '\n')
        print('fetch-sql: %s' % text, file=sys.stderr)
        return code


if __name__ == '__main__':
    sys.exit(main())
