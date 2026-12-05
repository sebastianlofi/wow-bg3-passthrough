"""wbtest spvnames: a tap's shader by name. The recorder labels a tap with the first 12 hex digits of the SHA-1 of
the pass's shader (its SPIR-V as the layer carries it); the names are the arrays' in plugins/*/*_spv.h."""
import hashlib
import re
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ARRAY = re.compile(r'(?:static\s+)?const\s+uint32_t\s+(\w+)\s*\[\s*\]\s*=\s*\{(.*?)\};', re.S)


def table(root=ROOT):
    """{sha1 prefix (12 hex): array name} of every SPIR-V array in the plugins' generated headers."""
    out = {}
    for h in sorted(Path(root, 'plugins').rglob('*_spv.h')):
        for name, body in ARRAY.findall(h.read_text()):
            words = [int(w, 16) for w in re.findall(r'0x[0-9a-fA-F]+', body)]
            if words:
                out[hashlib.sha1(struct.pack('<%dI' % len(words), *words)).hexdigest()[:12]] = name
    return out


def name_of(label, names=None):
    """'003-d2743c6c303e' -> '003-wowbg3_wd_frag' where the shader is one of the build's."""
    names = table() if names is None else names
    n, _, sha = label.partition('-')
    return '%s-%s' % (n, names.get(sha, sha)) if sha else label


if __name__ == '__main__':
    for sha, name in sorted(table().items(), key=lambda kv: kv[1]):
        print(sha, name)
