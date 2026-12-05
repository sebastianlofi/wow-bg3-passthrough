#!/usr/bin/env python3
"""test_dbpack.py: the ready-made database a first start unpacks (server/dbpack.py).

  a packed folder comes back byte for byte, without the files a running MariaDB leaves (pid, socket, ibtmp1);
  a damaged pack and a pack with a path outside the folder are refused;
  the first start uses the pack when the release carries one and still imports the SQL when it does not;
  the release carries dbpack.py beside wowbg3-server.sh and wowbg3_server.py;
  a pack goes into the Linux, Windows and macOS releases only when the pinned MariaDB made it and its names were
  checked lowercase (pack.info); the macOS build makes one (release/mac/build-all.sh).

Run: python3 tools/test_dbpack.py
"""
import hashlib, importlib.util, io, lzma, sys, tarfile, tempfile, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('dbpack', str(ROOT / 'server/dbpack.py'))
dbpack = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dbpack)


class DbPack(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.t = Path(self.tmp.name)
        d = self.t / 'db'
        (d / 'mangos').mkdir(parents=True)
        (d / 'mangos/creature.MAD').write_bytes(b'rows' * 5000)
        (d / 'ibdata1').write_bytes(bytes(range(256)) * 64)
        (d / 'ibtmp1').write_bytes(b'x')
        (d / 'host.pid').write_text('1')
        self._out = io.StringIO()
        self._std, sys.stdout = sys.stdout, self._out

    def tearDown(self):
        sys.stdout = self._std
        self.tmp.cleanup()

    def test_round_trip(self):
        dbpack.pack(self.t / 'db', self.t / 'pack')
        dbpack.unpack(self.t / 'pack', self.t / 'out')
        got = sorted(p.relative_to(self.t / 'out').as_posix() for p in (self.t / 'out').rglob('*') if p.is_file())
        self.assertEqual(got, ['ibdata1', 'mangos/creature.MAD'])
        for f in got:
            self.assertEqual((self.t / 'out' / f).read_bytes(), (self.t / 'db' / f).read_bytes())

    def test_damaged_pack_is_refused(self):
        dbpack.pack(self.t / 'db', self.t / 'pack')
        name = (self.t / 'pack/db.sha256').read_text().split()[1]
        (self.t / 'pack/db.sha256').write_text('%s  %s\n' % ('0' * 64, name))
        with self.assertRaises(AssertionError):
            dbpack.unpack(self.t / 'pack', self.t / 'out')

    def test_a_path_outside_the_folder_is_refused(self):
        (self.t / 'pack').mkdir()
        raw = io.BytesIO()
        with lzma.open(raw, 'wb') as x, tarfile.open(fileobj=x, mode='w|') as tar:
            info = tarfile.TarInfo('../evil')
            info.size = 1
            tar.addfile(info, io.BytesIO(b'x'))
        (self.t / 'pack/db.tar.xz').write_bytes(raw.getvalue())
        (self.t / 'pack/db.sha256').write_text('%s  db.tar.xz\n' % hashlib.sha256(raw.getvalue()).hexdigest())
        with self.assertRaises(AssertionError):
            dbpack.unpack(self.t / 'pack', self.t / 'out')
        self.assertFalse((self.t / 'evil').exists())

    def test_the_first_start_uses_the_pack_and_keeps_the_import(self):
        srv = (ROOT / 'server/wowbg3-server.sh').read_text()
        self.assertIn('[ -f "$ROOT/dbpack/db.sha256" ]', srv)
        self.assertIn('dbpack.py" unpack "$ROOT/dbpack" "$V/db"', srv)
        self.assertIn('import_sql sql "$S"', srv)
        self.assertIn('--cross-bootstrap', srv)   # no account named after the build machine in a pack
        self.assertIn('BINARY TABLE_NAME <> LOWER(TABLE_NAME)', srv)   # one pack for every system: lowercase names
        self.assertIn('names=lowercase', srv)

    def test_the_release_carries_the_unpacker(self):
        self.assertIn('"dbpack.py"', (ROOT / 'release/build-release.py').read_text())
        self.assertIn('dbpack.py', (ROOT / 'server/pack-portable.sh').read_text())
        self.assertIn('"$repo/server/dbpack.py"', (ROOT / 'server/build-windows.sh').read_text())

    def test_the_pack_goes_into_every_release(self):
        src = (ROOT / 'release/build-release.py').read_text()
        self.assertIn('        if a.dbpack:\n            wrong = add_dbpack(', src)
        self.assertNotIn('if mac:\n            pass', src)
        mac = (ROOT / 'release/mac/build-all.sh').read_text()
        self.assertIn('wowbg3-server.sh" dbpack', mac)
        self.assertIn('--dbpack', mac)
        self.assertIn('make-sqlpack.py', mac)
        self.assertIn('--sqlpack', mac)

    def test_the_release_takes_a_good_pack_and_refuses_a_wrong_one(self):
        spec = importlib.util.spec_from_file_location('build_release', str(ROOT / 'release/build-release.py'))
        br = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(br)
        pack = self.t / 'pack'
        dbpack.pack(self.t / 'db', pack)
        (pack / 'SOURCE.md').write_text('note')
        (pack / 'sql.version').write_text('not this lock\n')
        self.assertIn('pack.info is missing', br.add_dbpack(self.t / 'server', pack))
        (pack / 'pack.info').write_text('mariadb=%s-MariaDB\nsystem=linux\nlower_case_table_names=0\nnames=lowercase\n'
                                        % br.mariadb_version())
        self.assertIn('other SQL', br.add_dbpack(self.t / 'server', pack))
        (pack / 'sql.version').write_text(br.sql_version() + '\n')
        self.assertIsNone(br.add_dbpack(self.t / 'server', pack))
        got = sorted(p.name for p in (self.t / 'server/dbpack').iterdir())
        name = (pack / 'db.sha256').read_text().split()[1]
        self.assertEqual(got, sorted(['LICENSE', 'SOURCE.md', 'db.sha256', 'pack.info', 'sql.version', name]))
        good = (pack / 'pack.info').read_text()
        (pack / 'pack.info').write_text(good.replace('names=lowercase\n', ''))
        self.assertIn('not checked lowercase', br.add_dbpack(self.t / 'server4', pack))
        (pack / 'pack.info').write_text(good.replace(br.mariadb_version(), '10.11.9'))
        self.assertIn('not the pinned', br.add_dbpack(self.t / 'server5', pack))
        (pack / 'pack.info').write_text(good)
        self.assertEqual(br.check_no_game_data(self.t / 'server'), [])
        (pack / name).write_bytes(b'damaged')
        self.assertIn('does not match', br.add_dbpack(self.t / 'server2', pack))
        (pack / 'SOURCE.md').unlink()
        self.assertIn('missing', br.add_dbpack(self.t / 'server3', pack))


if __name__ == '__main__':
    unittest.main()
