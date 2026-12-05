#!/usr/bin/env python3
"""gen_rec.py: writes plugins/gpu/wowbg3_gpu_rec_gen.h from the GPU table's entries.

One list (ENTRIES, in the declaration order of wb_gpu in plugins/gpu/wowbg3_gpu.h: the op numbers of a recording)
gives both directions, so the recorder and the replay cannot drift apart:

  WBREC_WRITER   wbp_<entry>: the recording proxy of each entry (calls the backend, writes the record), and
                 wbrec_fill_table, which puts them in a wb_gpu;
  WBREC_READER   rp_call: one record decoded and run on a backend (or printed, for `wbreplay --dump`).

  gen_rec.py            write the header
  gen_rec.py --check    exit 1 when the header on disk is not what this list gives, or the list is not the table

Argument kinds: h handle (any wb_* or one of BG3's: its recording id), u uint32, i int, U uint64, f float, F4 float[4],
I4 int32[4], and the compound ones (img_desc, layout_desc, pipe_desc, compute_desc, writes:N, attaches:N, attach_opt,
regions:N, bytes:N, u32s:N, wrapptr) where N names the count argument, which the compound carries itself.
Flags: make:KIND the entry returns a new handle; free it ends one; norec a question, passed through unrecorded;
host the replay runs rp_<entry> (plugins/replay/wbreplay.c) in its place, on its own stand-in for BG3's object.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / 'plugins/gpu/wowbg3_gpu.h'
OUT = ROOT / 'plugins/gpu/wowbg3_gpu_rec_gen.h'

H, U32, I, U64, F = 'h', 'u', 'i', 'U', 'f'
E = []


def e(name, ret, args, *flags):
    E.append((name, ret, args, set(flags)))


e('buf_make', 'wb_buf', [('uint64_t', 'bytes', U64), ('uint32_t', 'use', U32)], 'make:BUF')
e('buf_map', 'void*', [('wb_buf', 'b', H)], 'norec')
e('buf_free', 'void', [('wb_buf', 'b', H)], 'free')
e('img_make', 'wb_img', [('const wb_img_desc*', 'd', 'img_desc')], 'make:IMG')
e('img_free', 'void', [('wb_img', 'i', H)], 'free')
e('view_make', 'wb_view', [('wb_img', 'i', H), ('wb_format', 'fmt', U32), ('uint32_t', 'mip', U32), ('uint32_t', 'layer', U32)], 'make:VIEW')
e('view_free', 'void', [('wb_view', 'v', H)], 'free')
e('sampler_make', 'wb_sampler', [('int', 'linear', I), ('int', 'clamp', I)], 'make:SAMPLER')
e('buf_wrap', 'wb_buf', [('void*', 'p', 'wrapptr'), ('uint64_t', 'bytes', U64), ('uint32_t', 'use', U32)], 'make:BUF')
e('layout_make', 'wb_layout', [('const wb_layout_desc*', 'd', 'layout_desc')], 'make:LAYOUT')
e('pipe_make', 'wb_pipe', [('const wb_pipe_desc*', 'd', 'pipe_desc')], 'make:PIPE', 'host')
e('compute_make', 'wb_pipe', [('const wb_compute_desc*', 'd', 'compute_desc')], 'make:PIPE')
e('pipe_free', 'void', [('wb_pipe', 'p', H)], 'free')
e('set_make', 'wb_set', [('wb_layout', 'l', H)], 'make:SET')
e('set_write', 'void', [('wb_set', 's', H), ('const wb_write*', 'w', 'writes:n'), ('uint32_t', 'n', 'count')], 'host')
e('bind_pipe', 'void', [('wb_cmd', 'c', H), ('wb_pipe', 'p', H)])
e('bind_set', 'void', [('wb_cmd', 'c', H), ('wb_layout', 'l', H), ('uint32_t', 'index', U32), ('wb_set', 's', H)])
e('push', 'void', [('wb_cmd', 'c', H), ('wb_layout', 'l', H), ('uint32_t', 'stages', U32), ('uint32_t', 'off', U32), ('uint32_t', 'bytes', 'count'), ('const void*', 'data', 'bytes:bytes')])
e('bind_vbuf', 'void', [('wb_cmd', 'c', H), ('uint32_t', 'binding', U32), ('wb_buf', 'b', H), ('uint64_t', 'off', U64)])
e('viewport', 'void', [('wb_cmd', 'c', H), ('float', 'x', F), ('float', 'y', F), ('float', 'w', F), ('float', 'h', F)])
e('scissor', 'void', [('wb_cmd', 'c', H), ('int32_t', 'x', I), ('int32_t', 'y', I), ('uint32_t', 'w', U32), ('uint32_t', 'h', U32)])
e('blend_const', 'void', [('wb_cmd', 'c', H), ('const float*', 'rgba', 'F4')])
e('draw', 'void', [('wb_cmd', 'c', H), ('uint32_t', 'vertices', U32), ('uint32_t', 'instances', U32), ('uint32_t', 'first_vertex', U32), ('uint32_t', 'first_instance', U32)])
e('dispatch', 'void', [('wb_cmd', 'c', H), ('uint32_t', 'x', U32), ('uint32_t', 'y', U32), ('uint32_t', 'z', U32)])
e('pass_begin', 'void', [('wb_cmd', 'c', H), ('const wb_attach*', 'color', 'attaches:ncolor'), ('uint32_t', 'ncolor', 'count'), ('const wb_attach*', 'depth', 'attach_opt')], 'host')
e('pass_end', 'void', [('wb_cmd', 'c', H)])
e('barrier_img', 'void', [('wb_cmd', 'c', H), ('wb_img', 'i', H), ('wb_state', 'from', U32), ('wb_state', 'to', U32)])
e('barrier_buf', 'void', [('wb_cmd', 'c', H), ('wb_buf', 'b', H), ('wb_state', 'from', U32), ('wb_state', 'to', U32)])
e('copy_img', 'void', [('wb_cmd', 'c', H), ('wb_img', 'src', H), ('wb_img', 'dst', H), ('uint32_t', 'w', U32), ('uint32_t', 'h', U32)])
e('copy_img_buf', 'void', [('wb_cmd', 'c', H), ('wb_img', 'src', H), ('wb_buf', 'dst', H), ('uint64_t', 'off', U64), ('uint32_t', 'w', U32), ('uint32_t', 'h', U32)])
e('copy_buf', 'void', [('wb_cmd', 'c', H), ('wb_buf', 'src', H), ('uint64_t', 'soff', U64), ('wb_buf', 'dst', H), ('uint64_t', 'doff', U64), ('uint64_t', 'bytes', U64)])
e('host_restore', 'void', [('wb_cmd', 'c', H)], 'host')
e('query_make', 'wb_query', [('uint32_t', 'n', U32)], 'make:QUERY')
e('timestamp', 'void', [('wb_cmd', 'c', H), ('wb_query', 'q', H), ('uint32_t', 'slot', U32), ('int', 'begin', I)])
e('query_read', 'int', [('wb_query', 'q', H), ('uint32_t', 'first', U32), ('uint32_t', 'n', U32), ('uint64_t*', 'ns', 'out')], 'norec')
e('cmd_make', 'wb_cmd', [('uint64_t', 'host_queue', H)], 'make:CMD', 'host')
e('cmd_begin', 'void', [('wb_cmd', 'c', H)])
e('cmd_submit', 'int', [('uint64_t', 'host_queue', H), ('wb_cmd', 'c', H), ('wb_fence', 'f', H)], 'host')
e('fence_make', 'wb_fence', [('int', 'signalled', I)], 'make:FENCE')
e('fence_wait', 'int', [('wb_fence', 'f', H), ('uint64_t', 'timeout_ns', U64)])
e('fence_reset', 'void', [('wb_fence', 'f', H)])
e('host_img', 'int', [('uint64_t', 'h', H), ('wb_host_img*', 'out', 'out')], 'norec')
e('host_view', 'wb_view', [('uint64_t', 'h', H), ('uint32_t', 'mip', U32), ('uint32_t', 'layer', U32)], 'make:VIEW', 'host')
e('copy_host_img_buf', 'void', [('wb_cmd', 'c', H), ('uint64_t', 'h', H), ('uint32_t', 'api_state', U32), ('wb_buf', 'dst', H), ('uint64_t', 'off', U64), ('uint32_t', 'w', U32), ('uint32_t', 'hgt', U32)], 'host')
e('query_reset', 'void', [('wb_cmd', 'c', H), ('wb_query', 'q', H), ('uint32_t', 'first', U32), ('uint32_t', 'n', U32)])
e('barrier_all', 'void', [('wb_cmd', 'c', H), ('wb_state', 'to', U32)])
e('copy_host_img', 'void', [('wb_cmd', 'c', H), ('uint64_t', 'h', H), ('uint32_t', 'api_state', U32), ('wb_img', 'dst', H), ('uint32_t', 'w', U32), ('uint32_t', 'hgt', U32)], 'host')
e('push_limit', 'uint32_t', [], 'norec')
e('copy_buf_img', 'void', [('wb_cmd', 'c', H), ('wb_buf', 'src', H), ('wb_img', 'dst', H), ('uint32_t', 'w', U32), ('uint32_t', 'hgt', U32)])
e('host_fill', 'void', [('wb_cmd', 'c', H), ('uint64_t', 'h', H), ('uint32_t', 'api_state', U32), ('const float*', 'rgba', 'F4'), ('wb_img', 'pic', H), ('const int32_t*', 'src', 'I4'), ('const int32_t*', 'dst', 'I4')], 'host')
e('copy_buf_host_img', 'void', [('wb_cmd', 'c', H), ('wb_buf', 'src', H), ('uint64_t', 'h', H), ('uint32_t', 'api_state', U32), ('uint32_t', 'w', U32), ('uint32_t', 'hgt', U32)], 'host')
e('present_submit', 'int', [('uint64_t', 'present', H), ('wb_cmd', 'c', H), ('wb_fence', 'f', H)], 'host')
e('host_present_state', 'uint32_t', [], 'norec')
e('bind_set_dyn', 'void', [('wb_cmd', 'c', H), ('wb_layout', 'l', H), ('uint32_t', 'index', U32), ('wb_set', 's', H), ('const uint32_t*', 'offs', 'u32s:n'), ('uint32_t', 'n', 'count')])
e('copy_host_buf', 'void', [('wb_cmd', 'c', H), ('uint64_t', 'src', H), ('uint64_t', 'soff', U64), ('wb_buf', 'dst', H), ('uint64_t', 'doff', U64), ('uint64_t', 'bytes', U64)], 'host')
e('copy_buf_host', 'void', [('wb_cmd', 'c', H), ('wb_buf', 'src', H), ('uint64_t', 'soff', U64), ('uint64_t', 'dst', H), ('uint64_t', 'doff', U64), ('uint64_t', 'bytes', U64)], 'host')
e('clear_img', 'void', [('wb_cmd', 'c', H), ('wb_img', 'i', H), ('const float*', 'rgba', 'F4')])
e('host_state', 'void', [('wb_cmd', 'c', H), ('uint64_t', 'h', H), ('uint32_t', 'api_state', U32), ('wb_state', 'st', U32), ('int', 'back', I)], 'host')
e('host_restore_compute', 'void', [('wb_cmd', 'c', H)], 'host')
e('host_sampled_state', 'uint32_t', [], 'norec')
e('copy_host_img_regions', 'void', [('wb_cmd', 'c', H), ('uint64_t', 'h', H), ('uint32_t', 'api_state', U32), ('wb_buf', 'dst', H), ('const wb_region*', 'r', 'regions:n'), ('uint32_t', 'n', 'count')], 'host')
e('host_bound', 'int', [('wb_cmd', 'c', H), ('int', 'compute', I)], 'norec')
e('host_pipe', 'uint64_t', [('int', 'compute', I)], 'norec')
e('host_shader', 'uint64_t', [('int', 'compute', I), ('wb_stage', 's', U32)], 'norec')
e('host_set', 'uint64_t', [('int', 'compute', I), ('uint32_t', 'set', U32)], 'norec')
e('host_slot', 'int', [('int', 'compute', I), ('uint32_t', 'set', U32), ('uint32_t', 'binding', U32), ('wb_host_slot*', 'out', 'out')], 'norec')
e('host_buf_bytes', 'const uint8_t*', [('uint64_t', 'buf', H), ('uint64_t', 'off', U64), ('uint64_t*', 'left', 'out')], 'norec')
e('host_view_img', 'uint64_t', [('uint64_t', 'view', H)], 'norec')
e('host_view_layer', 'uint32_t', [('uint64_t', 'view', H)], 'norec')
e('host_state_is', 'int', [('uint32_t', 'api_state', U32), ('wb_state', 'st', U32)], 'norec')
e('host_restorable', 'int', [('int', 'compute', I)], 'norec')
e('cmd_begin_present', 'void', [('wb_cmd', 'c', H), ('uint64_t', 'present', H)], 'host')
e('present_waits', 'int', [], 'norec')
e('host_img_as_view', 'uint64_t', [('uint64_t', 'img', H)], 'norec')
e('blit_img', 'void', [('wb_cmd', 'c', H), ('wb_img', 'src', H), ('wb_img', 'dst', H), ('uint32_t', 'w', U32), ('uint32_t', 'hgt', U32)])
e('storage_rw_ok', 'int', [('wb_format', 'f', U32)], 'norec')
e('host_cmd_final', 'int', [('wb_cmd', 'c', H)], 'norec')
e('copy_img_host', 'void', [('wb_cmd', 'c', H), ('wb_img', 'src', H), ('uint64_t', 'h', H), ('uint32_t', 'api_state', U32), ('uint32_t', 'w', U32), ('uint32_t', 'hgt', U32)], 'host')


def table_entries():
    """The function entries of wb_gpu as the header declares them: [(name, return type, argument types)]."""
    text = HEADER.read_text()
    body = text[text.index('typedef struct wb_gpu {'):text.index('} wb_gpu;')]
    body = re.sub(r'/\*.*?\*/', '', body, flags=re.S)
    body = re.sub(r'//[^\n]*', '', body)
    out = []
    for m in re.finditer(r'([\w\s\*]+?)\(\*(\w+)\)\(([^;]*?)\);', body):
        ret = ' '.join(m.group(1).split()).replace(' *', '*')
        args = []
        for a in [x.strip() for x in m.group(3).split(',')] if m.group(3).strip() != 'void' else []:
            a = re.sub(r'\s+', ' ', a)
            mm = re.match(r'(.*?)(\w+)(\[\d*\])?$', a)
            t = mm.group(1).strip()
            if mm.group(3):
                t += '*'
            args.append(t.replace(' *', '*'))
        out.append((m.group(2), ret, args))
    return out


def check_against_header():
    table = table_entries()
    mine = [(n, r, [t for t, _a, _k in a]) for n, r, a, _f in E]
    problems = []
    for i in range(max(len(table), len(mine))):
        t = table[i] if i < len(table) else None
        m = mine[i] if i < len(mine) else None
        if t != m:
            problems.append('entry %d: the table has %s, the list has %s' % (i, t, m))
    return problems


def sig(args):
    return ', '.join('%s %s' % (t, a) for t, a, _k in args) or 'void'


def write_arg(t, a, k):
    if k == H:
        return 'wbw_h(&w_, (uint64_t)%s);' % a
    if k in (U32, I):
        return 'wbw_u32(&w_, (uint32_t)%s);' % a
    if k == U64:
        return 'wbw_u64(&w_, %s);' % a
    if k == F:
        return 'wbw_f32(&w_, %s);' % a
    if k == 'F4':
        return 'wbw_f4(&w_, %s);' % a
    if k == 'I4':
        return 'wbw_i4(&w_, %s);' % a
    if k in ('img_desc', 'layout_desc', 'pipe_desc', 'compute_desc'):
        return 'wbw_%s(&w_, %s);' % (k, a)
    if k.startswith('writes:'):
        n = k.split(':')[1]
        return 'wbw_u32(&w_, %s); for (uint32_t k_ = 0; k_ < %s; k_++) wbw_write(&w_, &%s[k_]);' % (n, n, a)
    if k.startswith('attaches:'):
        n = k.split(':')[1]
        return 'wbw_u32(&w_, %s); for (uint32_t k_ = 0; k_ < %s; k_++) wbw_attach(&w_, &%s[k_]);' % (n, n, a)
    if k == 'attach_opt':
        return 'wbw_u32(&w_, %s ? 1u : 0u); if (%s) wbw_attach(&w_, %s);' % (a, a, a)
    if k.startswith('regions:'):
        n = k.split(':')[1]
        return 'wbw_u32(&w_, %s); for (uint32_t k_ = 0; k_ < %s; k_++) wbw_region(&w_, &%s[k_]);' % (n, n, a)
    if k.startswith('bytes:'):
        n = k.split(':')[1]
        return 'wbw_u32(&w_, %s); wbw_put(&w_, %s, %s);' % (n, a, n)
    if k.startswith('u32s:'):
        n = k.split(':')[1]
        return 'wbw_u32(&w_, %s); wbw_put(&w_, %s, (size_t)%s * 4);' % (n, a, n)
    if k in ('count', 'wrapptr'):
        return ''
    raise SystemExit('no writer for kind %s' % k)


def gen():
    o = ['// wowbg3_gpu_rec_gen.h: generated by tools/wbtest/gen_rec.py from the GPU table\'s entries. Do not edit: change the',
         '// list there and run it again (tools/wbtest/tests/test_wbrec.py fails when this file is not what the list gives).',
         '#ifndef WBREC_GEN_NAMES', '#define WBREC_GEN_NAMES',
         '#define WBREC_ENTRIES %du' % len(E),
         'static const char* const wbrec_op_names[WBREC_ENTRIES] = {%s};' % ', '.join('"%s"' % n for n, *_ in E),
         'static const char* const wbrec_x_names[WBX_COUNT] = {"HOST_IMG", "HOST_BUF", "OWN_IMG", "OWN_BUF", "HOST_PASS", "HOST_PASS_END", "TAP", "HOST_STATE", "SUBMIT", "PRESENT", "HOST_VIEW"};',
         '#endif', '', '#if defined(WBREC_WRITER) && !defined(WBREC_GEN_WRITER)', '#define WBREC_GEN_WRITER']
    for op, (name, ret, args, flags) in enumerate(E):
        call = 'g_wbrec.real->%s(%s)' % (name, ', '.join(a for _t, a, _k in args))
        o.append('static %s wbp_%s(%s) {' % (ret, name, sig(args)))
        if 'norec' in flags:
            o.append('    %s%s;' % ('' if ret == 'void' else 'return ', call))
            o.append('}')
            continue
        make = next((f.split(':')[1] for f in flags if f.startswith('make:')), None)
        body = ' '.join(x for x in (write_arg(*a) for a in args) if x)
        hook = ', '.join(a for _t, a, _k in args)
        if make:
            o += ['    const %s r_ = %s;' % (ret, call),
                  '    if (!r_) return r_;',
                  '    wbrec_lock();',
                  '    WbW w_ = {0};',
                  '    wbw_u64(&w_, wbrec_new(RK_%s, (uint64_t)r_));' % make,
                  '    %s' % body,
                  '    wbrec_made((uint64_t)r_, %du, &w_);' % op,
                  '#ifdef WBREC_POST_%s' % name,
                  '    WBREC_POST_%s(r_%s);' % (name, (', ' + hook) if hook else ''),
                  '#endif',
                  '    wbrec_unlock();',
                  '    return r_;', '}']
            continue
        o += ['#ifdef WBREC_PRE_%s' % name,
              '    WBREC_PRE_%s(%s);' % (name, hook),
              '#endif',
              '    if (g_wbrec.on) {',
              '        wbrec_lock();',
              '        if (g_wbrec.on) { WbW w_ = {0}; %s wbrec_emit(%du, &w_); free(w_.p); }' % (body, op),
              '        wbrec_unlock();',
              '    }']
        if 'free' in flags:
            o.append('    wbrec_lock(); wbrec_dead((uint64_t)%s); wbrec_unlock();' % args[0][1])
        if ret == 'void':
            o.append('    %s;' % call)
        else:
            o.append('    const %s r_ = %s;' % (ret, call))
        o += ['#ifdef WBREC_POST_%s' % name,
              '    WBREC_POST_%s(%s);' % (name, hook),
              '#endif']
        if ret != 'void':
            o.append('    return r_;')
        o.append('}')
    o.append('static void wbrec_fill_table(wb_gpu* t) {')
    for name, *_ in E:
        o.append('    t->%s = wbp_%s;' % (name, name))
    o += ['}', '#endif  // WBREC_WRITER', '', '#if defined(WBREC_READER) && !defined(WBREC_GEN_READER)', '#define WBREC_GEN_READER',
          '// One record run on G (dump: printed instead, with ids as they are). 0: a record this build cannot read.',
          'static int rp_call(uint32_t op, WbR* rd_, const wb_gpu* G, FILE* dump) {',
          '    switch (op) {']
    for op, (name, ret, args, flags) in enumerate(E):
        if 'norec' in flags:
            continue
        make = next((f.split(':')[1] for f in flags if f.startswith('make:')), None)
        o.append('    case %du: {  // %s' % (op, name))
        if make:
            o.append('        const uint64_t id_ = wbr_u64(rd_);')
        prints = []
        counts = {}
        for t, a, k in args:
            if k == 'count':
                counts[a] = t
        for t, a, k in args:
            if k == H:
                o.append('        const %s %s = (%s)wbr_h(rd_);' % (t, a, t))
                prints.append(('%s=%%llx' % a, '(unsigned long long)%s' % a))
            elif k in (U32, I):
                o.append('        const %s %s = (%s)wbr_u32(rd_);' % (t, a, t))
                prints.append(('%s=%%d' % a, '(int)%s' % a))
            elif k == U64:
                o.append('        const uint64_t %s = wbr_u64(rd_);' % a)
                prints.append(('%s=%%llu' % a, '(unsigned long long)%s' % a))
            elif k == F:
                o.append('        const float %s = wbr_f32(rd_);' % a)
                prints.append(('%s=%%g' % a, '(double)%s' % a))
            elif k == 'F4':
                o.append('        float %s[4]; wbr_f4(rd_, %s);' % (a, a))
                prints.append(('%s=%%g,%%g,%%g,%%g' % a, '(double)%s[0], (double)%s[1], (double)%s[2], (double)%s[3]' % (a, a, a, a)))
            elif k == 'I4':
                o.append('        int32_t %s[4]; wbr_i4(rd_, %s);' % (a, a))
                prints.append(('%s=%%d,%%d,%%d,%%d' % a, '%s[0], %s[1], %s[2], %s[3]' % (a, a, a, a)))
            elif k == 'img_desc':
                o.append('        wb_img_desc %s_; wbr_img_desc(rd_, &%s_); const wb_img_desc* %s = &%s_;' % (a, a, a, a))
                prints.append(('%ux%ux%u mips %u layers %u samples %u fmt %u usage %u', '%s_.w, %s_.h, %s_.depth, %s_.mips, %s_.layers, %s_.samples, (unsigned)%s_.fmt, %s_.usage' % ((a,) * 8)))
            elif k == 'layout_desc':
                o.append('        wb_layout_desc %s_; wb_binding b_[WBREC_MAX_BINDINGS]; wbr_layout_desc(rd_, &%s_, b_); const wb_layout_desc* %s = &%s_;' % (a, a, a, a))
                prints.append(('bindings %u push %u stages %u', '%s_.n, %s_.push_bytes, %s_.push_stages' % (a, a, a)))
            elif k == 'pipe_desc':
                o.append('        wb_pipe_desc %s_; WbPipeStore st_; wbr_pipe_desc(rd_, &%s_, &st_); rp_shader(&%s_.vs, &st_.vs); rp_shader(&%s_.fs, &st_.fs); const wb_pipe_desc* %s = &%s_;' % (a, a, a, a, a, a))
                prints.append(('vs %s (%zu) fs %s (%zu) layout=%llx outs %u depth %d/%d cmp %d host_pass=%llx keep %d',
                               'st_.vs.name, %s_.vs.spv_bytes, st_.fs.name, %s_.fs.spv_bytes, (unsigned long long)%s_.layout, %s_.nout, %s_.depth_test, %s_.depth_write, (int)%s_.depth_cmp, (unsigned long long)%s_.target.host_pass, %s_.keep_host_state' % ((a,) * 9)))
            elif k == 'compute_desc':
                o.append('        wb_compute_desc %s_; WbShaderText t_; wbr_compute_desc(rd_, &%s_, &t_); rp_shader(&%s_.cs, &t_); const wb_compute_desc* %s = &%s_;' % (a, a, a, a, a))
                prints.append(('cs %s (%zu) layout=%llx', 't_.name, %s_.cs.spv_bytes, (unsigned long long)%s_.layout' % (a, a)))
            elif k.startswith('writes:'):
                n = k.split(':')[1]
                o.append('        const uint32_t %s = wbr_u32(rd_); if ((uint64_t)%s * WBREC_WRITE_BYTES > rd_->n - rd_->at) return 0;' % (n, n))
                o.append('        wb_write* %s_ = (wb_write*)calloc(%s ? %s : 1, sizeof(wb_write)); for (uint32_t k_ = 0; k_ < %s; k_++) wbr_write(rd_, &%s_[k_]); const wb_write* %s = %s_;' % (a, n, n, n, a, a, a))
                prints.append(('%u writes', n))
            elif k.startswith('attaches:'):
                n = k.split(':')[1]
                o.append('        const uint32_t %s = wbr_u32(rd_); if (%s > 8) return 0;' % (n, n))
                o.append('        wb_attach %s_[8]; for (uint32_t k_ = 0; k_ < %s; k_++) wbr_attach(rd_, &%s_[k_]); const wb_attach* %s = %s_;' % (a, n, a, a, a))
                prints.append(('%u colour', n))
            elif k == 'attach_opt':
                o.append('        wb_attach %s_; const uint32_t has_%s = wbr_u32(rd_); if (has_%s) wbr_attach(rd_, &%s_); const wb_attach* %s = has_%s ? &%s_ : NULL;' % (a, a, a, a, a, a, a))
                prints.append(('depth %u', 'has_%s' % a))
            elif k.startswith('regions:'):
                n = k.split(':')[1]
                o.append('        const uint32_t %s = wbr_u32(rd_); if ((uint64_t)%s * 28 > rd_->n - rd_->at) return 0;' % (n, n))
                o.append('        wb_region* %s_ = (wb_region*)calloc(%s ? %s : 1, sizeof(wb_region)); for (uint32_t k_ = 0; k_ < %s; k_++) wbr_region(rd_, &%s_[k_]); const wb_region* %s = %s_;' % (a, n, n, n, a, a, a))
                prints.append(('%u regions', n))
            elif k.startswith('bytes:'):
                n = k.split(':')[1]
                o.append('        const uint32_t %s = wbr_u32(rd_); if (%s > rd_->n - rd_->at) return 0; const void* %s = rd_->p + rd_->at; rd_->at += %s;' % (n, n, a, n))
                prints.append(('%u bytes', n))
            elif k.startswith('u32s:'):
                n = k.split(':')[1]
                o.append('        const uint32_t %s = wbr_u32(rd_); if ((uint64_t)%s * 4 > rd_->n - rd_->at) return 0; uint32_t %s_[64]; if (%s > 64) return 0; memcpy(%s_, rd_->p + rd_->at, (size_t)%s * 4); rd_->at += (size_t)%s * 4; const uint32_t* %s = %s_;' % (n, n, a, n, a, n, n, a, a))
                prints.append(('%u offsets', n))
            elif k == 'wrapptr':
                o.append('        void* %s = NULL;' % a)
            elif k == 'count':
                pass
            else:
                raise SystemExit('no reader for kind %s' % k)
        o.append('        if (rd_->bad) return 0;')
        fmt = ' '.join(p[0] for p in prints)
        vals = ''.join(', ' + p[1] for p in prints)
        idp = ('id=%llx ', '(unsigned long long)id_, ') if make else ('', '')
        o.append('        if (dump) { fprintf(dump, "%s %s%s\\n", %s%s); }' % (name, idp[0], fmt, idp[1], vals.lstrip(', ')) if (prints or make) else
                 '        if (dump) { fprintf(dump, "%s\\n"); }' % name)
        o[-1] = o[-1].replace(', )', ')')
        target = ('rp_%s(G, ' % name) if 'host' in flags else ('G->%s(' % name)
        if name == 'buf_wrap':
            target = 'rp_buf_wrap(G, '
        callargs = ', '.join(a for _t, a, _k in args)
        if target.endswith(', ') and not callargs:
            target = target[:-2] + '('
            target = target.replace('((', '(')
        if make:
            o.append('        else { rp_bind(id_, RK_%s, (uint64_t)%s%s)); }' % (make, target, callargs))
        elif ret != 'void':
            o.append('        else { (void)%s%s); }' % (target, callargs))
        else:
            o.append('        else { %s%s); }' % (target, callargs))
        for t, a, k in args:
            if k.startswith(('writes:', 'regions:')):
                o.append('        free(%s_);' % a)
        o.append('        return 1; }')
    o += ['    default: return 0;', '    }', '}', '#endif  // WBREC_READER', '', '#if defined(WBREC_NULL_BACKEND) && !defined(WBREC_GEN_NULL)', '#define WBREC_GEN_NULL',
          '// A backend that does nothing and hands out numbers: the reader and the recorder tested without a GPU.',
          'static uint64_t g_null_next = 0x1000;']
    for name, ret, args, flags in E:
        void = ' '.join('(void)%s;' % a for _t, a, _k in args)
        if name in ('buf_make', 'buf_map', 'buf_free'):     # buffers are real memory, so what is copied out of them can be written
            body = {'buf_make': '(void)use; return (wb_buf)(uintptr_t)calloc(1, bytes ? bytes : 1);', 'buf_map': 'return (void*)(uintptr_t)b;',
                    'buf_free': 'free((void*)(uintptr_t)b);'}[name]
            o.append('static %s null_%s(%s) { %s }' % (ret, name, sig(args), body))
            continue
        if ret == 'void':
            body = void
        elif any(f.startswith('make:') for f in flags):
            body = '%s return (%s)(g_null_next += 16);' % (void, ret)
        elif ret in ('void*', 'const uint8_t*'):
            body = '%s return NULL;' % void
        elif name in ('cmd_submit', 'present_submit', 'fence_wait', 'present_waits'):   # a backend that runs at once
            body = '%s return 1;' % void
        else:
            body = '%s return 0;' % void
        o.append('static %s null_%s(%s) { %s }' % (ret, name, sig(args), body.strip()))
    o.append('static const wb_gpu wb_gpu_null = {"null", 1, %s};' % ', '.join('null_' + n for n, *_ in E))
    o += ['#endif  // WBREC_NULL_BACKEND', '']
    return '\n'.join(o)


def main():
    problems = check_against_header()
    text = gen()
    if '--check' in sys.argv:
        if not OUT.is_file() or OUT.read_text() != text:
            problems.append('%s is not what gen_rec.py gives: run tools/wbtest/gen_rec.py' % OUT.relative_to(ROOT))
        for p in problems:
            print(p)
        return 1 if problems else 0
    if problems:
        for p in problems:
            print(p)
        return 1
    OUT.write_text(text)
    print('wrote %s (%d entries)' % (OUT.relative_to(ROOT), len(E)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
