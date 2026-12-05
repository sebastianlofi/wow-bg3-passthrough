"""wbtest metrics: pictures judged as numbers.

Every comparison is one function here, so a scene's verdict is the same on every system:

  colour pictures   mean and 99th-percentile colour difference (Oklab, scaled so 1.0 is about one just-noticeable
                    step) after a 2-pixel blur (TAA jitter and driver rounding do not count), the share of pixels
                    over a tolerance, and SSIM on lightness;
  data pictures     (depth, ids, vectors) the same statistics on the plain values, each channel scaled by the
                    reference's own range;
  regions           a named mask (made by the layer from its own data, never from the picture): mean lightness,
                    mean colour and coverage inside it.

Needs numpy; Pillow only to read or write PNG and JPEG.
"""
import struct
from pathlib import Path

import numpy as np

# wb_format, in the order of plugins/gpu/wowbg3_gpu.h
FMT = ['NONE', 'RGBA8', 'BGRA8', 'RGBA8_SRGB', 'BGRA8_SRGB', 'RGB10A2', 'RG11B10F', 'RGBA16F', 'RGBA32F', 'R32F', 'RG16F',
       'R8', 'RG8', 'R32U', 'D32F', 'D32F_S8', 'D24_S8', 'D16', 'RGB32F', 'D24X8', 'OTHER']
WBI_HEAD = struct.Struct('<4sIIHHHHHH')      # magic, wb_format, api_format, w, h, depth, layers, mips, samples
# API formats (Vulkan's numbers) a recording may carry as OTHER, by how to read them
API_AS = {37: 'RGBA8', 43: 'RGBA8_SRGB', 44: 'BGRA8', 50: 'BGRA8_SRGB', 64: 'RGB10A2', 122: 'RG11B10F', 97: 'RGBA16F',
          109: 'RGBA32F', 100: 'R32F', 83: 'RG16F', 9: 'R8', 16: 'RG8', 98: 'R32U', 126: 'D32F', 130: 'D32F_S8', 129: 'D24_S8',
          124: 'D16', 125: 'D24X8'}
COLOUR = {'RGBA8', 'BGRA8', 'RGBA8_SRGB', 'BGRA8_SRGB', 'RGB10A2', 'RG11B10F', 'RGBA16F', 'RGBA32F'}
HDR = {'RG11B10F', 'RGBA16F', 'RGBA32F'}


class Picture:
    """px: float32 H x W x C. kind 'colour' (C 3 or 4: display values 0..1, or linear light when hdr) or 'data'."""

    def __init__(self, px, kind='colour', hdr=False, fmt='', path=None):
        self.px, self.kind, self.hdr, self.fmt, self.path = px, kind, hdr, fmt, path

    @property
    def size(self):
        return self.px.shape[1], self.px.shape[0]


def _ufloat(bits, mant):
    """Unsigned small floats (11 or 10 bits: 5 of exponent, 6 or 5 of mantissa) to float32."""
    e = (bits >> mant).astype(np.int32)
    m = (bits & ((1 << mant) - 1)).astype(np.float32)
    out = np.where(e == 0, m / (1 << mant) * 2.0 ** -14, (1 + m / (1 << mant)) * np.exp2((e - 15).astype(np.float32)))
    return np.where(e == 31, np.where(m == 0, np.inf, np.nan), out).astype(np.float32)


def decode(fmt, w, h, raw):
    """The first mip of the first layer of texels in a wb_format's own layout."""
    n = w * h
    if fmt in ('RGBA8', 'RGBA8_SRGB', 'BGRA8', 'BGRA8_SRGB'):
        a = np.frombuffer(raw, np.uint8, n * 4).reshape(h, w, 4).astype(np.float32) / 255.0
        return a[..., [2, 1, 0, 3]] if fmt.startswith('BGRA') else a
    if fmt == 'RGB10A2':
        v = np.frombuffer(raw, '<u4', n).reshape(h, w)
        return np.stack([(v & 1023) / 1023.0, ((v >> 10) & 1023) / 1023.0, ((v >> 20) & 1023) / 1023.0, (v >> 30) / 3.0], -1).astype(np.float32)
    if fmt == 'RG11B10F':
        v = np.frombuffer(raw, '<u4', n).reshape(h, w)
        return np.stack([_ufloat(v & 0x7FF, 6), _ufloat((v >> 11) & 0x7FF, 6), _ufloat(v >> 22, 5)], -1)
    if fmt == 'RGBA16F':
        return np.frombuffer(raw, '<f2', n * 4).reshape(h, w, 4).astype(np.float32)
    if fmt == 'RGBA32F':
        return np.frombuffer(raw, '<f4', n * 4).reshape(h, w, 4).copy()
    if fmt == 'RGB32F':
        return np.frombuffer(raw, '<f4', n * 3).reshape(h, w, 3).copy()
    if fmt == 'RG16F':
        return np.frombuffer(raw, '<f2', n * 2).reshape(h, w, 2).astype(np.float32)
    if fmt == 'R8':
        return np.frombuffer(raw, np.uint8, n).reshape(h, w, 1).astype(np.float32) / 255.0
    if fmt == 'RG8':
        return np.frombuffer(raw, np.uint8, n * 2).reshape(h, w, 2).astype(np.float32) / 255.0
    if fmt == 'R32U':
        return np.frombuffer(raw, '<u4', n).reshape(h, w, 1).astype(np.float32)
    if fmt in ('R32F', 'D32F', 'D32F_S8'):               # a depth image's copy is its depth alone
        return np.frombuffer(raw, '<f4', n).reshape(h, w, 1).copy()
    if fmt in ('D24_S8', 'D24X8'):
        return ((np.frombuffer(raw, '<u4', n) & 0xFFFFFF) / float(0xFFFFFF)).astype(np.float32).reshape(h, w, 1)
    if fmt == 'D16':
        return (np.frombuffer(raw, '<u2', n) / 65535.0).astype(np.float32).reshape(h, w, 1)
    raise ValueError('wbi: no reader for format %s' % fmt)


def read_wbi(path):
    b = Path(path).read_bytes()
    magic, f, api, w, h, _depth, _layers, _mips, _samples = WBI_HEAD.unpack_from(b)
    if magic != b'WBI1':
        raise ValueError('%s: not a .wbi' % path)
    fmt = FMT[f] if f < len(FMT) else 'OTHER'
    if fmt == 'OTHER':
        if api not in API_AS:
            raise ValueError('%s: API format %d has no reader' % (path, api))
        fmt = API_AS[api]
    px = decode(fmt, w, h, b[WBI_HEAD.size:])
    return Picture(px, 'colour' if fmt in COLOUR else 'data', fmt in HDR, fmt, str(path))


def write_wbi(path, px, fmt='RGBA8'):
    """For tests and tools: RGBA8, RGBA16F, RGBA32F, R8, R32F."""
    h, w = px.shape[:2]
    body = {'RGBA8': lambda: (np.clip(px, 0, 1) * 255 + 0.5).astype(np.uint8), 'R8': lambda: (np.clip(px, 0, 1) * 255 + 0.5).astype(np.uint8),
            'RGBA16F': lambda: px.astype('<f2'), 'RGBA32F': lambda: px.astype('<f4'), 'R32F': lambda: px.astype('<f4')}[fmt]().tobytes()
    Path(path).write_bytes(WBI_HEAD.pack(b'WBI1', FMT.index(fmt), 0, w, h, 1, 1, 1, 1) + body)


def read(path):
    """A .wbi, or any picture Pillow reads (taken as display values)."""
    path = Path(path)
    if path.suffix == '.wbi':
        return read_wbi(path)
    from PIL import Image
    with Image.open(path) as im:
        a = np.asarray(im.convert('RGBA' if 'A' in im.getbands() else 'RGB'), np.float32) / 255.0
    return Picture(a, 'colour', False, path.suffix[1:].upper(), str(path))


# ---- colour ----
def _display(pic):
    """RGB display values 0..1 of a colour picture; linear light is first folded into 0..1 (x / (1 + x))."""
    rgb = np.nan_to_num(pic.px[..., :3], nan=0.0, posinf=65504.0, neginf=0.0)
    if pic.hdr:
        lin = np.maximum(rgb, 0.0)
        lin = lin / (1.0 + lin)
        return np.where(lin <= 0.0031308, lin * 12.92, 1.055 * np.power(np.maximum(lin, 1e-9), 1 / 2.4) - 0.055).astype(np.float32)
    return np.clip(rgb, 0.0, 1.0)


def oklab(rgb):
    """sRGB display values to Oklab, times 100 on every axis (so a distance of 1.0 is about one noticeable step)."""
    lin = np.where(rgb <= 0.04045, rgb / 12.92, np.power((rgb + 0.055) / 1.055, 2.4))
    l = 0.4122214708 * lin[..., 0] + 0.5363325363 * lin[..., 1] + 0.0514459929 * lin[..., 2]
    m = 0.2119034982 * lin[..., 0] + 0.6806995451 * lin[..., 1] + 0.1073969566 * lin[..., 2]
    s = 0.0883024619 * lin[..., 0] + 0.2817188376 * lin[..., 1] + 0.6299787005 * lin[..., 2]
    l, m, s = np.cbrt(l), np.cbrt(m), np.cbrt(s)
    return (np.stack([0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s,
                      1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
                      0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s], -1) * 100.0).astype(np.float32)


def blur(a, sigma=2.0):
    """Gaussian blur of H x W x C, edges repeated."""
    if sigma <= 0:
        return a
    r = max(1, int(sigma * 3 + 0.5))
    k = np.exp(-0.5 * (np.arange(-r, r + 1) / sigma) ** 2).astype(np.float32)
    k /= k.sum()
    out = a.astype(np.float32)
    for axis in (0, 1):
        pad = [(0, 0)] * out.ndim
        pad[axis] = (r, r)
        p = np.pad(out, pad, mode='edge')
        acc = np.zeros_like(out)
        for i, kv in enumerate(k):
            sl = [slice(None)] * out.ndim
            sl[axis] = slice(i, i + out.shape[axis])
            acc += kv * p[tuple(sl)]
        out = acc
    return out


def ssim(x, y, peak=100.0):
    """Mean structural similarity of two H x W arrays (Gaussian window, sigma 1.5)."""
    c1, c2 = (0.01 * peak) ** 2, (0.03 * peak) ** 2
    x, y = x[..., None], y[..., None]
    mx, my = blur(x, 1.5), blur(y, 1.5)
    vx, vy, cxy = blur(x * x, 1.5) - mx * mx, blur(y * y, 1.5) - my * my, blur(x * y, 1.5) - mx * my
    s = ((2 * mx * my + c1) * (2 * cxy + c2)) / ((mx * mx + my * my + c1) * (vx + vy + c2))
    return float(s.mean())


def difference(ref, got, tol=2.0, sigma=2.0):
    """Numbers for got against ref, and the per-pixel difference map (for the crop).

    colour: mean, p99, max (Oklab x 100), over (share of pixels above tol), ssim
    data:   the same on values scaled by the reference's range per channel (tol then is a share of that range)"""
    if ref.px.shape[:2] != got.px.shape[:2]:
        return {'error': 'size %dx%d, want %dx%d' % (got.size + ref.size)}, None
    if ref.kind != got.kind:
        return {'error': 'kind %s, want %s' % (got.kind, ref.kind)}, None
    if ref.kind == 'colour':
        a, b = blur(oklab(_display(ref)), sigma), blur(oklab(_display(got)), sigma)
        d = np.sqrt(((a - b) ** 2).sum(-1))
        out = {'ssim': round(ssim(a[..., 0], b[..., 0]), 5)}
    else:
        c = min(ref.px.shape[2], got.px.shape[2])
        ra, ga = np.nan_to_num(ref.px[..., :c]), np.nan_to_num(got.px[..., :c])
        span = np.maximum(ra.reshape(-1, c).max(0) - ra.reshape(-1, c).min(0), 1e-12)
        d = (np.abs(ra - ga) / span).max(-1) * 100.0          # percent of the reference's range
        out = {}
    out.update(mean=round(float(d.mean()), 4), p99=round(float(np.percentile(d, 99)), 4), max=round(float(d.max()), 4),
               over=round(float((d > tol).mean()), 6))
    return out, d


# ---- regions ----
def mask_of(pic, at=0.5):
    """A mask picture (any channel count; the first counts) as booleans."""
    return pic.px[..., 0] > at


def region(pic, mask):
    """What a picture holds inside a mask: coverage (share of the frame), mean lightness and colour (Oklab x 100)."""
    cover = float(mask.mean())
    if pic.kind != 'colour' or not mask.any():
        return {'coverage': round(cover, 6), 'lightness': None, 'a': None, 'b': None}
    lab = oklab(_display(pic))[mask]
    m = lab.mean(0)
    return {'coverage': round(cover, 6), 'lightness': round(float(m[0]), 3), 'a': round(float(m[1]), 3), 'b': round(float(m[2]), 3)}


def region_difference(ref, got):
    """coverage (absolute, share of the frame), lightness (absolute, Oklab L x 100), colour (distance of the means' a, b)."""
    out = {'coverage': round(abs(ref['coverage'] - got['coverage']), 6)}
    if ref['lightness'] is None or got['lightness'] is None:
        out.update(lightness=None, colour=None)
    else:
        out.update(lightness=round(abs(ref['lightness'] - got['lightness']), 3),
                   colour=round(float(np.hypot(ref['a'] - got['a'], ref['b'] - got['b'])), 3))
    return out


# ---- the crop an agent may open when a check fails ----
def worst_tile(d, tile=128):
    """Top-left corner of the tile x tile window with the highest mean difference."""
    h, w = d.shape
    th, tw = min(tile, h), min(tile, w)
    ii = np.pad(d.astype(np.float64), ((1, 0), (1, 0))).cumsum(0).cumsum(1)
    step = max(1, tile // 4)
    ys, xs = list(range(0, h - th + 1, step)) or [0], list(range(0, w - tw + 1, step)) or [0]
    best, at = -1.0, (0, 0)
    for y in ys:
        for x in xs:
            s = ii[y + th, x + tw] - ii[y, x + tw] - ii[y + th, x] + ii[y, x]
            if s > best:
                best, at = s, (x, y)
    return at[0], at[1], tw, th


def write_crop(path, ref, got, d, tile=128, scale=8.0):
    """reference | result | difference of the worst tile, side by side, as a small PNG. Returns the tile's box."""
    from PIL import Image
    x, y, tw, th = worst_tile(d, tile)

    def rgb8(pic):
        if pic.kind == 'colour':
            a = _display(pic)[y:y + th, x:x + tw]
        else:
            v = np.nan_to_num(pic.px[y:y + th, x:x + tw, :1])
            lo, hi = float(v.min()), float(v.max())
            a = np.repeat((v - lo) / max(hi - lo, 1e-12), 3, -1)
        return (np.clip(a, 0, 1) * 255 + 0.5).astype(np.uint8)
    heat = np.clip(d[y:y + th, x:x + tw] * scale / 100.0, 0, 1)
    hm = (np.stack([heat, heat * 0.35, 1 - heat], -1) * 255).astype(np.uint8)
    Image.fromarray(np.concatenate([rgb8(ref), rgb8(got), hm], 1)).save(path)
    return [x, y, tw, th]
