#!/usr/bin/env python3
"""dbpack.py: the server's database as the release carries it, ready made.

A first start used to download vmangos' SQL and import it (about 90 s of the first loading screen, most of it the
import and its updates). The release now carries MariaDB's data folder as it stands after that import, made once at
build time (wowbg3-server.sh dbpack, or wowbg3_server.py dbpack), and a first start unpacks it (a few seconds). It
holds the four databases and MariaDB's own tables with its passwordless local root, as mariadb-install-db leaves it;
no account of ours, no password, no character. The first start sets the passwords and makes the server's account, as it always did.

  dbpack.py pack DATA_DIR OUT_DIR     OUT_DIR/db.tar.zst (db.tar.xz without the zstandard module) and db.sha256
  dbpack.py unpack PACK_DIR DATA_DIR  checks the sha256, unpacks into DATA_DIR (must not exist or be empty)

Standard library, and zstandard when it is there (the release's python has it).
"""
import hashlib, lzma, os, sys, tarfile
from pathlib import Path

SKIP = ('.pid', '.sock', '.err')
# ibtmp1: InnoDB's temporary tablespace, made again at every start. my.ini: what Windows' installer writes into the
# data folder for a service of its own (the paths of the machine that made it); the server starts with --no-defaults
# and never reads it.
SKIP_NAMES = {'ibtmp1', 'my.ini'}


def _zstd():
    try:
        import zstandard
        return zstandard
    except ImportError:
        return None


def pack(data, out):
    data, out = Path(data), Path(out)
    out.mkdir(parents=True, exist_ok=True)
    z = _zstd()
    name = 'db.tar.zst' if z else 'db.tar.xz'
    for old in ('db.tar.zst', 'db.tar.xz', 'db.sha256'):
        (out / old).unlink(missing_ok=True)
    files = sorted(p for p in data.rglob('*') if p.is_file() and not p.name.endswith(SKIP) and p.name not in SKIP_NAMES)
    with open(out / name, 'wb') as raw:
        comp = z.ZstdCompressor(level=19, threads=-1).stream_writer(raw) if z else lzma.open(raw, 'wb', preset=6)
        with comp, tarfile.open(fileobj=comp, mode='w|') as tar:
            for p in files:
                info = tarfile.TarInfo(p.relative_to(data).as_posix())   # '/' on every system, Windows too
                info.size, info.mode, info.mtime = p.stat().st_size, 0o600, 0   # nothing of the build machine
                with open(p, 'rb') as f:
                    tar.addfile(info, f)
    h = hashlib.sha256((out / name).read_bytes()).hexdigest()
    (out / 'db.sha256').write_text('%s  %s\n' % (h, name))
    print('%s: %d files, %.1f MB, sha256 %s' % (name, len(files), (out / name).stat().st_size / 1e6, h))


class _Hashed:
    """A file read through sha256."""
    def __init__(self, f):
        self.f, self.h = f, hashlib.sha256()

    def read(self, n=-1):
        b = self.f.read(n)
        self.h.update(b)
        return b


def unpack(packdir, data):
    packdir, data = Path(packdir), Path(data)
    want, name = (packdir / 'db.sha256').read_text().split()
    assert name in ('db.tar.zst', 'db.tar.xz'), name
    assert not data.exists() or not any(data.iterdir()), '%s is not empty' % data
    data.mkdir(parents=True, exist_ok=True)
    os.chmod(data, 0o700)
    root = os.path.realpath(data)
    with open(packdir / name, 'rb') as raw:
        hashed = _Hashed(raw)
        if name.endswith('.zst'):
            z = _zstd()
            assert z, 'this pack needs the zstandard module'
            stream = z.ZstdDecompressor().stream_reader(hashed)
        else:
            stream = lzma.open(hashed, 'rb')
        with stream, tarfile.open(fileobj=stream, mode='r|') as tar:
            for info in tar:
                dest = os.path.realpath(os.path.join(root, info.name))
                assert info.isfile() and dest.startswith(root + os.sep), 'not a plain file inside the folder: %r' % info.name
                os.makedirs(os.path.dirname(dest), mode=0o700, exist_ok=True)
                with tar.extractfile(info) as src, open(dest, 'wb') as out:
                    while True:
                        b = src.read(1 << 20)
                        if not b:
                            break
                        out.write(b)
                os.chmod(dest, 0o600)
        while hashed.read(1 << 20):
            pass
    got = hashed.h.hexdigest()
    assert got == want, 'the database pack is damaged (sha256 %s, not %s)' % (got, want)


if __name__ == '__main__':
    if len(sys.argv) == 4 and sys.argv[1] in ('pack', 'unpack'):
        {'pack': pack, 'unpack': unpack}[sys.argv[1]](sys.argv[2], sys.argv[3])
    else:
        sys.exit(__doc__)
