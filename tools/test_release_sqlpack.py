#!/usr/bin/env python3
"""The release carries the server's world database, and the first start needs no network.

    python3 tools/test_release_sqlpack.py                    the builder, the unpacker, the server script (no build needed)
    python3 tools/test_release_sqlpack.py RELEASE_FOLDER     and a built WOW-BG3-VERSION folder: its server/sqlpack
                                                             against server/sql.lock, unpacked the way a first start does

The database is vmangos' own (GPL-2.0), shipped as a pack with its licence and a note of its sources. Until 0.2.0
the first start downloaded it; a release that stops carrying the pinned files would leave a player with a first
start that cannot finish, so these tests fail when any link of the chain is taken out (the colour-table rule)."""
import hashlib, importlib.util, io, sys, tarfile, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FOLDER = None  # a built release, from the command line


def load(name, rel):
    spec = importlib.util.spec_from_file_location(name, str(ROOT / rel))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


br = load('build_release', 'release/build-release.py')
fs = load('fetch_sql', 'server/fetch-sql.py')
t7 = load('test_fetch_sql', 'tools/test_fetch_sql.py')


def tiny_pack(d, world=b'CREATE TABLE creature_template (entry int);\n' * 50):
    """A pack and its pins, shaped as the real ones."""
    pins, pack = t7.pack_for(d, world)
    return pins, pack


def test_the_builder_puts_the_pack_in_the_release_with_its_licence():
    with tempfile.TemporaryDirectory() as d:
        pins, pack = tiny_pack(d)
        server = Path(d) / 'release/server'
        server.mkdir(parents=True)
        assert br.add_sqlpack(server, pack, pins) is None
        assert br.sqlpack_problem(server, pins) is None
        names = sorted(p.name for p in (server / 'sqlpack').iterdir())
        assert names == ['LICENSE', 'SOURCE.md', 'vmangos-sql.tar.xz', 'world_full.7z'], names
        assert 'GNU GENERAL PUBLIC LICENSE' in (server / 'sqlpack/LICENSE').read_text()
        note = (server / 'sqlpack/SOURCE.md').read_text()
        assert pins['CORE_SQL_COMMIT'] in note and pins['WORLD_DB_URL'] in note and 'General Public License' in note
        # the pack is the release's own, an unpacked .sql is still refused
        assert br.check_no_game_data(Path(d) / 'release') == []
        (server / 'sql').mkdir()
        (server / 'sql/world.sql').write_text('x')
        assert br.check_no_game_data(Path(d) / 'release') == ['server/sql/world.sql']


def test_a_release_without_the_pinned_database_is_not_built():
    with tempfile.TemporaryDirectory() as d:
        pins, pack = tiny_pack(d)
        server = Path(d) / 'server'
        server.mkdir()
        assert 'no world_full.7z' in br.add_sqlpack(server, Path(d) / 'nowhere', pins)
        assert 'no sqlpack/world_full.7z' in br.sqlpack_problem(server, pins)
        br.add_sqlpack(server, pack, pins)
        for name, word in (('world_full.7z', 'not the pinned world database'), ('vmangos-sql.tar.xz', 'cannot be read'),
                           ('LICENSE', 'not the GPL'), ('SOURCE.md', 'does not name')):
            f = server / 'sqlpack' / name
            keep = f.read_bytes()
            f.write_bytes(b'something else')
            assert word in br.sqlpack_problem(server, pins), (name, br.sqlpack_problem(server, pins))
            f.unlink()
            assert 'no sqlpack/' + name in br.sqlpack_problem(server, pins)
            f.write_bytes(keep)
        # one member that is not the pinned file
        assert 'logs.sql is not the pinned file' in br.sqlpack_problem(server, dict(pins, SQL_SHA256_logs='0' * 64))
    rel = (ROOT / 'release/build-release.py').read_text()
    assert 'add_sqlpack(folder / "server", Path(a.sqlpack)) or sqlpack_problem(folder / "server")' in rel
    assert 'missing.append(f"server/sqlpack: {problem}' in rel
    # the member list is the unpacker's own
    assert br.SQLPACK_MEMBERS == {k: v for k, v in fs.OUTPUTS.items() if k != 'world'} and br.SQLPACK_REST == fs.REST


def test_the_first_start_uses_the_pack_and_no_network():
    src = (ROOT / 'server/fetch-sql.py').read_text()
    for word in ('urllib', 'socket', 'http', 'ssl'):
        assert word not in src, word
    srv = (ROOT / 'server/wowbg3-server.sh').read_text()
    assert 'fetch-sql.py" fetch "$S" --pack "${WOWBG3_SQL_PACK:-$ROOT/sqlpack}"' in srv
    assert 'download' not in srv.lower()
    for doc in ('README.md', 'docs/install.md', 'release/mac/README-player.md'):
        text = (ROOT / doc).read_text().lower()
        assert '48 mb' not in text and 'needs the internet' not in text and 'internet connection for the first start' not in text, doc
        assert 'downloads the wow server' not in text and "can't ship it" not in text, doc
        assert 'vmangos' in text and 'gpl' in text, doc


def test_the_real_pins_name_what_the_pack_is_made_of():
    pins = br.sql_pins()
    assert pins['WORLD_DB_SHA256'] == '56040a3edecd9a9dabe328ba368f609933a2501a3ecabe68080892266f8c4212'
    assert set('SQL_SHA256_' + k for k in fs.OUTPUTS) <= set(pins)
    assert fs.pins() == pins


def test_a_built_release():
    """With RELEASE_FOLDER: the real pack against the real pins, then unpacked as a first start does."""
    if FOLDER is None:
        return
    server = Path(FOLDER) / 'WOW-BG3/server'
    assert server.is_dir(), server
    assert br.sqlpack_problem(server) is None, br.sqlpack_problem(server)
    with tempfile.TemporaryDirectory() as d:
        fs.fetch(Path(d) / 'sql', server / 'sqlpack', fs.Progress(None), fs.pins(str(server / 'sql.lock')))
        assert (Path(d) / 'sql/.complete').read_text().strip() == fs.version(fs.pins())


if __name__ == '__main__':
    if len(sys.argv) > 1:
        FOLDER = sys.argv[1]
    for name, fn in list(globals().items()):
        if name.startswith('test_'):
            fn()
            print('ok', name)
