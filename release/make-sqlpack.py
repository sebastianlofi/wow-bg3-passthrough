#!/usr/bin/env python3
"""make-sqlpack.py: the release's database pack (WOW-BG3/server/sqlpack), made at build time from vmangos' public
sources as server/sql.lock pins them. The only place anything is downloaded; nothing of this runs on a player's PC.

  make-sqlpack.py OUT_DIR [--cache DIR]
        OUT_DIR/<the world dump's 7z> (its bytes are pinned) and OUT_DIR/vmangos-sql.tar.xz (characters.sql,
        logon.sql, logs.sql and migrations/*_db_updates.sql, each pinned; vmangos core's sql/ at the core commit the
        server is built from, its migrations merged as its own sql/migrations/merge.sh does). The downloads stay in
        DIR (default OUT_DIR/../sqlpack-downloads). Then the pack is unpacked once with server/fetch-sql.py, the way
        a first start does, so a pack that would fail there is never written.

Standard library only.
"""
import argparse, fnmatch, importlib.util, io, os, re, ssl, sys, tarfile, tempfile, urllib.error, urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('fetch_sql', str(ROOT / 'server/fetch-sql.py'))
fs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fs)
Failed, CHUNK, sha256_file = fs.Failed, fs.CHUNK, fs.sha256_file

CA_FILES = ('/etc/ssl/certs/ca-certificates.crt', '/etc/pki/tls/certs/ca-bundle.crt', '/etc/ssl/cert.pem')
OFFLINE = 'could not download: %s'
CORE_FILES = ('characters', 'logon', 'logs')
UPDATES = ('characters', 'logon', 'logs', 'world')


def mb(n):
    return '%.1f MB' % (n / 1e6)


# ---- downloads ----
def _contexts():
    yield ssl.create_default_context()
    for ca in CA_FILES:
        if os.path.isfile(ca):
            yield ssl.create_default_context(cafile=ca)


def download(url, dest, size, label, prog, opener=None):
    """url to dest (via dest.part), how far in the progress line. A failed connection is Failed(3)."""
    host = re.sub(r'^\w+://([^/]+).*', r'\1', url)
    last = None
    for ctx in ([None] if opener else _contexts()):
        try:
            req = urllib.request.Request(url, headers={'User-Agent': 'wow-bg3-build'})
            resp = opener(req) if opener else urllib.request.urlopen(req, timeout=60, context=ctx)
            total = int(resp.headers.get('Content-Length') or 0) or size
            got = 0
            part = Path(str(dest) + '.part')
            with resp, open(part, 'wb') as f:
                while True:
                    b = resp.read(CHUNK)
                    if not b:
                        break
                    f.write(b)
                    got += len(b)
                    prog.say('%s: %s of %s' % (label, mb(got), mb(total)) if total else '%s: %s' % (label, mb(got)))
            os.replace(part, dest)
            return
        except ssl.SSLCertVerificationError as e:   # this container's certificates: try the next file
            last = e
        except urllib.error.URLError as e:
            if isinstance(getattr(e, 'reason', None), ssl.SSLCertVerificationError):
                last = e
                continue
            raise Failed(3, OFFLINE % ('%s: %s' % (host, getattr(e, 'reason', e))))
        except OSError as e:
            raise Failed(3, OFFLINE % ('%s: %s' % (host, e)))
    raise Failed(3, OFFLINE % ('%s: no certificate here could check its TLS certificate (%s)' % (host, last)))


# ---- vmangos core's sql/ ----
def core_sql(tar_path, out_dir, commit, prog):
    """Into out_dir: characters, logon, logs.sql and the merged migrations (sql/migrations/merge.sh: every *_NAME.sql, in
    `sort` order of their paths, one after another) from GitHub's archive of the core."""
    found, migrations = {}, {n: {} for n in UPDATES}
    with tarfile.open(tar_path, 'r:gz') as t:
        if commit and t.pax_headers.get('comment') not in (None, commit):
            raise Failed(4, 'the vmangos core archive is of commit %s, not %s' % (t.pax_headers.get('comment'), commit))
        for m in t:
            if not m.isfile():
                continue
            rel = m.name.split('/', 1)[1] if '/' in m.name else m.name
            if rel in ['sql/%s.sql' % n for n in CORE_FILES]:
                found[rel[4:-4]] = t.extractfile(m).read()
            elif rel.startswith('sql/migrations/'):
                base = rel.rsplit('/', 1)[1]
                for n in UPDATES:
                    if fnmatch.fnmatch(base, '*_%s.sql' % n):
                        migrations[n]['./' + rel[len('sql/migrations/'):]] = t.extractfile(m).read()
            prog.say('Reading vmangos SQL: %s' % rel[:60])
    missing = [n for n in CORE_FILES if n not in found]
    if missing:
        raise Failed(4, 'the vmangos core archive has no sql/%s.sql' % ', '.join(missing))
    for n, body in found.items():
        (out_dir / ('%s.sql' % n)).write_bytes(body)
    (out_dir / 'migrations').mkdir(exist_ok=True)
    for n, files in migrations.items():
        with open(out_dir / 'migrations' / ('%s_db_updates.sql' % n), 'wb') as f:
            for k in sorted(files, key=lambda s: s.encode()):
                f.write(files[k])




def make(out_dir, cache, p, opener=None, say=print):
    out_dir, cache = Path(out_dir), Path(cache)
    out_dir.mkdir(parents=True, exist_ok=True)
    cache.mkdir(parents=True, exist_ok=True)
    prog = fs.Progress(None)
    # 1. The world dump, kept as downloaded (its bytes are pinned).
    world7z = cache / fs.world_name(p)
    if not world7z.is_file() or sha256_file(world7z) != p['WORLD_DB_SHA256']:
        say('downloading %s' % p['WORLD_DB_URL'])
        download(p['WORLD_DB_URL'], world7z, int(p.get('WORLD_DB_SIZE', 0)), 'world database', prog, opener)
        got = sha256_file(world7z)
        if got != p['WORLD_DB_SHA256']:
            os.replace(world7z, str(world7z) + '.bad')
            raise Failed(4, 'the world database download is not the pinned file (sha256 %s, want %s)' % (got, p['WORLD_DB_SHA256']))
    # 2. vmangos core's archive: GitHub makes it on request, so its files are checked, not its bytes.
    core = cache / ('vmangos-core-%s.tar.gz' % p['CORE_SQL_COMMIT'][:12])
    if not core.is_file():
        say('downloading %s' % p['CORE_SQL_URL'])
        download(p['CORE_SQL_URL'], core, int(p.get('CORE_SQL_SIZE', 0)), 'vmangos SQL', prog, opener)
    with tempfile.TemporaryDirectory(dir=str(cache)) as tmp:
        tmp = Path(tmp)
        try:
            core_sql(core, tmp, p.get('CORE_SQL_COMMIT'), prog)
        except (tarfile.TarError, EOFError, OSError) as e:
            os.replace(core, str(core) + '.bad')
            raise Failed(4, 'the vmangos core archive could not be read (%s); run again to download it again' % e)
        bad = []
        for key, rel in fs.OUTPUTS.items():
            if key != 'world' and sha256_file(tmp / rel) != p['SQL_SHA256_' + key]:
                bad.append('%s (sha256 %s)' % (rel, sha256_file(tmp / rel)))
        if bad:
            os.replace(core, str(core) + '.bad')
            raise Failed(4, 'not the pinned SQL: %s' % '; '.join(bad))
        # One tar.xz of those files by their unpacked paths: sorted, no times, owners or modes of this machine.
        rest = out_dir / fs.REST
        with tarfile.open(str(rest) + '.tmp', 'w:xz', format=tarfile.PAX_FORMAT, preset=6) as t:
            for rel in sorted(r for k, r in fs.OUTPUTS.items() if k != 'world'):
                info = tarfile.TarInfo(rel)
                info.size, info.mode, info.mtime = (tmp / rel).stat().st_size, 0o644, 0
                with open(tmp / rel, 'rb') as f:
                    t.addfile(info, f)
        os.replace(str(rest) + '.tmp', rest)
    tmp7 = out_dir / (fs.world_name(p) + '.tmp')
    with open(world7z, 'rb') as a, open(tmp7, 'wb') as b:
        for piece in iter(lambda: a.read(CHUNK), b''):
            b.write(piece)
    os.replace(tmp7, out_dir / fs.world_name(p))
    # 3. The proof a first start would give: unpack it and check every file.
    with tempfile.TemporaryDirectory(dir=str(cache)) as tmp:
        fs.fetch(Path(tmp) / 'sql', out_dir, prog, p)
    say('pack ready in %s: %s (%s), %s (%s); SQL version %s' % (
        out_dir, fs.world_name(p), mb((out_dir / fs.world_name(p)).stat().st_size), fs.REST, mb(rest.stat().st_size), fs.version(p)))


def main(argv=None):
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument('out')
    a.add_argument('--cache')
    a.add_argument('--lock', default=str(fs.LOCK))
    args = a.parse_args(argv)
    try:
        make(args.out, args.cache or Path(args.out).resolve().parent / 'sqlpack-downloads', fs.pins(args.lock))
        return 0
    except (Failed, ValueError) as e:
        print('make-sqlpack: %s' % e, file=sys.stderr)
        return getattr(e, 'code', 4)


if __name__ == '__main__':
    sys.exit(main())
