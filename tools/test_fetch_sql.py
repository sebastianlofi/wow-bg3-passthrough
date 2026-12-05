#!/usr/bin/env python3
"""Tests of server/fetch-sql.py (the first start unpacks the release's database pack) and of release/make-sqlpack.py
(the build makes that pack): no network, no game data. A tiny 7z and a tiny core archive are made here; the real
ones are checked against sql.lock's hashes when the pack is made."""
import hashlib, importlib.util, io, lzma, struct, sys, tarfile, tempfile, urllib.error
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('fetch_sql', str(ROOT / 'server/fetch-sql.py'))
f = importlib.util.module_from_spec(spec)
spec.loader.exec_module(f)


def num(v):
    """7z's variable-length number."""
    if v < 0x80:
        return bytes([v])
    if v < 0x4000:
        return bytes([0x80 | (v >> 8), v & 0xFF])
    return bytes([0xFF]) + struct.pack('<Q', v)


def make_7z(data, lzma2=False):
    """One file, one coder, plain header: as 7-Zip writes a single file with -m0=LZMA (or LZMA2)."""
    if lzma2:
        packed = lzma.compress(data, lzma.FORMAT_RAW, filters=[{'id': lzma.FILTER_LZMA2, 'dict_size': 1 << 16}])
        coder = bytes([0x21 | 0x20, 0x21]) + num(1) + bytes([8])  # flag: id size 1, has props; dict 2^16 (bits 8)
    else:
        alone = lzma.compress(data, lzma.FORMAT_ALONE, filters=[{'id': lzma.FILTER_LZMA1, 'dict_size': 1 << 16}])
        props, packed = alone[:5], alone[13:]
        coder = bytes([0x03 | 0x20]) + b'\x03\x01\x01' + num(5) + props
    head = (b'\x01\x04'                                          # Header, MainStreamsInfo
            + b'\x06' + num(0) + num(1) + b'\x09' + num(len(packed)) + b'\x00'
            + b'\x07\x0b' + num(1) + b'\x00' + num(1) + coder
            + b'\x0c' + num(len(data)) + b'\x00'
            + b'\x00\x00')                                     # (no files info needed by the reader), end
    start = struct.pack('<QQI', len(packed), len(head), 0)
    return b"7z\xbc\xaf\x27\x1c\x00\x04" + struct.pack('<I', 0) + start + packed + head


def test_7z_lzma_and_lzma2():
    data = b''.join(b'INSERT INTO t VALUES (%d);\n' % i for i in range(20000))
    with tempfile.TemporaryDirectory() as d:
        for two in (False, True):
            p = Path(d) / 'a.7z'
            p.write_bytes(make_7z(data, two))
            out = io.BytesIO()
            assert f.unpack_7z(p, out.write) == len(data)
            assert out.getvalue() == data, two
        p.write_bytes(b'PK\x03\x04 not a 7z')
        try:
            f.unpack_7z(p, io.BytesIO().write)
            assert False
        except ValueError:
            pass


def lock_for(world, rest):
    """A sql.lock for these files, as the real one pins the real ones. rest: the pack's other files by path."""
    h = lambda b: hashlib.sha256(b).hexdigest()
    seven = make_7z(world)
    p = {'WORLD_DB_URL': 'https://example.invalid/db/world_full.7z', 'WORLD_DB_SHA256': h(seven), 'WORLD_DB_SIZE': str(len(seven)),
         'CORE_SQL_URL': 'https://example.invalid/core.tar.gz', 'CORE_SQL_COMMIT': 'abc123', 'CORE_SQL_SIZE': '0',
         'SQL_SHA256_world': h(world)}
    for key, rel in f.OUTPUTS.items():
        if key != 'world':
            p['SQL_SHA256_' + key] = h(rest[rel])
    return p, seven


REST = {'characters.sql': b'-- chars\n', 'logon.sql': b'-- logon\n', 'logs.sql': b'-- logs\n',
        'migrations/world_db_updates.sql': b'A\nB\n', 'migrations/characters_db_updates.sql': b'C\n',
        'migrations/logon_db_updates.sql': b'', 'migrations/logs_db_updates.sql': b''}


def pack_for(d, world, rest=REST, extra=None):
    """A pack folder as release/make-sqlpack.py writes it, and its pins."""
    p, seven = lock_for(world, rest)
    pack = Path(d) / 'sqlpack'
    pack.mkdir(exist_ok=True)
    (pack / 'world_full.7z').write_bytes(seven)
    with tarfile.open(pack / f.REST, 'w:xz') as t:
        for name, body in sorted({**rest, **(extra or {})}.items()):
            info = tarfile.TarInfo(name)
            info.size = len(body)
            t.addfile(info, io.BytesIO(body))
    return p, pack


def test_fetch_unpacks_checked_sql_from_the_pack():
    world = b'CREATE TABLE creature_template (entry int);\n' * 500
    with tempfile.TemporaryDirectory() as d:
        p, pack = pack_for(d, world)
        out = Path(d) / 'sql'
        f.fetch(out, pack, f.Progress(str(Path(d) / 'progress')), p)
        assert (out / 'world.sql').read_bytes() == world
        assert (out / 'migrations/world_db_updates.sql').read_bytes() == b'A\nB\n'
        assert (out / 'migrations/characters_db_updates.sql').read_bytes() == b'C\n'
        assert (out / 'migrations/logs_db_updates.sql').read_bytes() == b''
        assert (out / '.complete').read_text().strip() == f.version(p)
        assert (Path(d) / 'progress').is_file()


def test_a_missing_pack_is_a_clear_error():
    with tempfile.TemporaryDirectory() as d:
        p, pack = pack_for(d, b'x')
        (pack / f.REST).unlink()
        try:
            f.fetch(Path(d) / 'sql', pack, f.Progress(None), p)
            assert False
        except f.Failed as e:
            assert e.code == 4 and f.REST in str(e) and 'Unpack the release again' in str(e), e
        assert not (Path(d) / 'sql/.complete').exists()
        assert f.main(['fetch', str(Path(d) / 'sql'), '--pack', str(Path(d) / 'none'), '--error', str(Path(d) / 'err'),
                       '--lock', str(ROOT / 'server/sql.lock')]) == 4
        assert 'world database' in (Path(d) / 'err').read_text()


def test_a_different_file_never_reaches_the_database():
    with tempfile.TemporaryDirectory() as d:
        p, pack = pack_for(d, b'right\n')
        bad = dict(p, SQL_SHA256_world_updates='0' * 64)
        try:
            f.fetch(Path(d) / 'sql', pack, f.Progress(None), bad)
            assert False
        except f.Failed as e:
            assert e.code == 4 and 'world_db_updates' in str(e), e
        assert not (Path(d) / 'sql/.complete').exists()


def test_only_the_expected_names_leave_the_tar():
    with tempfile.TemporaryDirectory() as d:
        p, pack = pack_for(d, b'w\n', extra={'../outside.sql': b'no', 'other.txt': b'no'})
        f.fetch(Path(d) / 'out/sql', pack, f.Progress(None), p)
        assert not (Path(d) / 'out/outside.sql').exists() and not (Path(d) / 'out/sql/other.txt').exists()


def test_the_build_merges_migrations_as_vmangos_does():
    """release/make-sqlpack.py core_sql: every *_NAME.sql in sort order of its path, whatever the archive's order."""
    spec = importlib.util.spec_from_file_location('make_sqlpack', str(ROOT / 'release/make-sqlpack.py'))
    mk = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mk)
    core = {'sql/characters.sql': b'-- chars\n', 'sql/logon.sql': b'-- logon\n', 'sql/logs.sql': b'-- logs\n',
            'sql/migrations/20210620000000_world.sql': b'B\n', 'sql/migrations/20210515000000_world.sql': b'A\n',
            'sql/migrations/20220101000000_characters.sql': b'C\n', 'sql/migrations/README': b'x', 'src/game/World.cpp': b'code'}
    with tempfile.TemporaryDirectory() as d:
        tar = Path(d) / 'core.tar.gz'
        with tarfile.open(tar, 'w:gz', format=tarfile.PAX_FORMAT, pax_headers={'comment': 'abc123'}) as t:
            for name, body in core.items():
                info = tarfile.TarInfo('core-abc123/%s' % name)
                info.size = len(body)
                t.addfile(info, io.BytesIO(body))
        world = b'CREATE TABLE t (a int);\n'
        p, seven = lock_for(world, REST)
        served = {p['WORLD_DB_URL']: seven, p['CORE_SQL_URL']: tar.read_bytes()}

        class Resp(io.BytesIO):
            def __init__(self, body):
                super().__init__(body)
                self.headers = {'Content-Length': str(len(body))}
        calls = []

        def opener(req):
            calls.append(req.full_url)
            if req.full_url not in served:
                raise urllib.error.URLError('Name or service not known')
            return Resp(served[req.full_url])
        mk.make(Path(d) / 'pack', Path(d) / 'dl', p, opener, say=lambda s: None)
        assert len(calls) == 2
        out = Path(d) / 'sql'
        f.fetch(out, Path(d) / 'pack', f.Progress(None), p)
        assert (out / 'migrations/world_db_updates.sql').read_bytes() == b'A\nB\n'
        # again: the downloads are kept, no network needed; a wrong commit's archive is refused
        mk.make(Path(d) / 'pack2', Path(d) / 'dl', p, lambda req: (_ for _ in ()).throw(AssertionError('network')), say=lambda s: None)
        try:
            mk.make(Path(d) / 'pack3', Path(d) / 'dl', dict(p, CORE_SQL_COMMIT='def456'), opener, say=lambda s: None)
            assert False
        except mk.Failed as e:     # the build's own load of fetch-sql.py
            assert e.code == 4 and 'def456' in str(e), e


if __name__ == '__main__':
    for name, fn in list(globals().items()):
        if name.startswith('test_'):
            fn()
            print('ok', name)
