#!/usr/bin/env python3
"""The frame recorder and the replay reader without a GPU (plugins/gpu/wowbg3_gpu_rec*.{c,h}, plugins/replay/):
the generated proxy is what the GPU table gives (tools/wbtest/gen_rec.py --check), a small frame recorded through
it over a backend that does nothing reads back record for record (wbrec_selftest.expected), every blob is what its
name says, and a damaged recording is refused. Needs a C compiler ($CC, else cc)."""
import hashlib, os, shutil, subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
CC = os.environ.get('CC') or shutil.which('cc') or shutil.which('clang') or shutil.which('gcc')
FLAGS = ['-std=c11', '-D_GNU_SOURCE', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function']


def build(d):
    assert CC, 'no C compiler (set CC)'
    out = {}
    for name in ('wbreplay', 'wbrec_selftest'):
        out[name] = str(Path(d) / name)
        r = subprocess.run([CC] + FLAGS + ['-o', out[name], str(ROOT / 'plugins/replay' / (name + '.c')), '-lpthread'], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr[-2000:]
    return out


def test_the_proxy_is_generated_from_the_table():
    r = subprocess.run([sys.executable, str(HERE.parent / 'gen_rec.py'), '--check'], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr


def test_a_recorded_frame_reads_back_record_for_record():
    with tempfile.TemporaryDirectory() as d:
        exe = build(d)
        r = subprocess.run([exe['wbrec_selftest'], str(Path(d) / 'rec')], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        rec = Path(d) / 'rec/selftest'
        dump = subprocess.run([exe['wbreplay'], '--dump', str(rec)], capture_output=True, text=True)
        assert dump.returncode == 0, dump.stderr
        want = (HERE / 'wbrec_selftest.expected').read_text()
        assert dump.stdout == want, 'the dump differs from wbrec_selftest.expected:\n' + dump.stdout
        # objects made before the frame are its preamble; one freed before it is not; a set holds its last writes
        lines = dump.stdout.splitlines()
        assert lines[1].startswith('layout_make id=1') and not any('id=5 ' in l for l in lines) and 'set_write s=7 2 writes' in lines
        assert lines[-1].startswith('PRESENT') and sum(l.startswith('draw ') for l in lines) == 2
        # the pass of the layer's own left a tap: the record, and the picture as wbtest reads it
        assert 'TAP 0 id=3 mip 0 layer 0 000-' in dump.stdout
        taps = sorted((rec / 'live').glob('*.wbi'))
        assert len(taps) == 1 and taps[0].stat().st_size == 24 + 960 * 540 * 8, taps
        try:
            sys.path.insert(0, str(HERE.parents[1]))
            from wbtest import metrics
            pic = metrics.read(taps[0])
            assert pic.size == (960, 540) and pic.fmt == 'RGBA16F' and pic.hdr
        except ImportError:
            pass                                          # no numpy here: the file's size was checked above
        # blobs are named by what they hold
        for b in (rec / 'blobs').iterdir():
            assert hashlib.sha1(b.read_bytes()).hexdigest() == b.name
        assert subprocess.run([exe['wbreplay'], '--null', str(rec)], capture_output=True).returncode == 0
        # a blob that is not what its name says, a missing one, a cut file: refused
        blob = sorted((rec / 'blobs').iterdir())[0]
        keep = blob.read_bytes()
        blob.write_bytes(b'something else')
        assert subprocess.run([exe['wbreplay'], '--null', str(rec)], capture_output=True).returncode != 0
        blob.unlink()
        assert subprocess.run([exe['wbreplay'], '--null', str(rec)], capture_output=True).returncode != 0
        blob.write_bytes(keep)
        frame = (rec / 'frame.wbrec').read_bytes()
        (rec / 'frame.wbrec').write_bytes(frame[:len(frame) - 7])
        assert subprocess.run([exe['wbreplay'], '--null', str(rec)], capture_output=True).returncode != 0
        (rec / 'frame.wbrec').write_bytes(b'NOTWBREC' + frame[8:])
        assert subprocess.run([exe['wbreplay'], '--dump', str(rec)], capture_output=True).returncode == 2


def test_tap_labels_resolve_to_the_builds_shaders():
    sys.path.insert(0, str(HERE.parents[1]))
    from wbtest import spvnames
    names = spvnames.table()
    assert len(names) >= 17 and 'wowbg3_wd_frag' in names.values() and 'wowbg3_ground_frag' in names.values()
    sha = next(k for k, v in names.items() if v == 'wowbg3_wd_frag')
    assert spvnames.name_of('004-' + sha, names) == '004-wowbg3_wd_frag' and spvnames.name_of('004-000000000000', names) == '004-000000000000'


def test_the_format_note_names_every_recorder_record():
    note = (HERE.parent / 'RECORDING.md').read_text()
    gen = (ROOT / 'plugins/gpu/wowbg3_gpu_rec_gen.h').read_text()
    names = gen.split('wbrec_x_names[WBX_COUNT] = {')[1].split('}')[0].replace('"', '').split(', ')
    for n in names:
        assert '| %s |' % n in note, n


if __name__ == '__main__':
    for name, fn in list(globals().items()):
        if name.startswith('test_'):
            fn()
            print('ok', name)
