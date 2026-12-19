# Splat2nRecomp recompiler/extract/nso.py -- game-agnostic NSO0 reader (Switch executable format, see switchbrew "NSO").
# SPDX-License-Identifier: GPL-3.0-or-later
# Uses the `lz4` module when installed, else a pure-Python LZ4 block decoder.
import hashlib, struct

try:
    import lz4.block as _lz4
    def lz4_block_decompress(src, size): return _lz4.decompress(src, uncompressed_size=size)
    LZ4_IMPL = 'lz4 module'
except ImportError:
    LZ4_IMPL = 'pure Python'
    def lz4_block_decompress(src, size):
        out = bytearray(); i = 0; n = len(src)
        while i < n:
            tok = src[i]; i += 1
            ll = tok >> 4
            if ll == 15:
                while True:
                    b = src[i]; i += 1; ll += b
                    if b != 255: break
            out += src[i:i + ll]; i += ll
            if i >= n: break
            off = src[i] | (src[i + 1] << 8); i += 2
            ml = tok & 15
            if ml == 15:
                while True:
                    b = src[i]; i += 1; ml += b
                    if b != 255: break
            ml += 4
            st = len(out) - off
            if off >= ml: out += out[st:st + ml]
            else: out += (out[st:] * (ml // off + 1))[:ml]
        if len(out) != size: raise ValueError(f'lz4: got {len(out)} bytes, expected {size}')
        return bytes(out)


class Nso:
    """Decompressed NSO. segs: list of (name, vaddr, bytes, hash_ok). image: text+rodata+data laid out by vaddr."""
    def __init__(self, path):
        d = open(path, 'rb').read()
        if d[:4] != b'NSO0': raise ValueError(f'{path}: not an NSO0 file')
        flags = struct.unpack_from('<I', d, 0xC)[0]
        self.segs = []
        for i, name in enumerate(('text', 'rodata', 'data')):
            foff, vaddr, size = struct.unpack_from('<III', d, 0x10 + 0x10 * i)
            csize = struct.unpack_from('<I', d, 0x60 + 4 * i)[0]
            comp = flags & (1 << i)
            raw = d[foff:foff + (csize if comp else size)]
            if comp: raw = lz4_block_decompress(raw, size)
            ok = hashlib.sha256(raw).digest() == d[0xA0 + 0x20 * i:0xC0 + 0x20 * i] if flags & (1 << (i + 3)) else None
            self.segs.append((name, vaddr, raw, ok))
        self.bss_size = struct.unpack_from('<I', d, 0x3C)[0]
        self.build_id = d[0x40:0x60].hex().upper()
        end = self.segs[2][1] + len(self.segs[2][2])
        self.image = bytearray(end)
        for _, v, raw, _ in self.segs: self.image[v:v + len(raw)] = raw

    def seg(self, name):
        return next(s for s in self.segs if s[0] == name)

    def mod0(self):
        """Returns dict: mod0, dynamic, bss_start, bss_end, eh_start, eh_end (absolute image offsets)."""
        img = self.image
        m = struct.unpack_from('<I', img, 4)[0]
        if img[m:m + 4] != b'MOD0': raise ValueError('no MOD0 header')
        dyn, bs, be, es, ee = struct.unpack_from('<iiiii', img, m + 4)
        return dict(mod0=m, dynamic=m + dyn, bss_start=m + bs, bss_end=m + be, eh_start=m + es, eh_end=m + ee)

    def dynamic_tags(self):
        """Returns (first-value-per-tag dict, number of entries including DT_NULL)."""
        p = self.mod0()['dynamic']; tags = {}; n = 0
        while True:
            t, v = struct.unpack_from('<qQ', self.image, p + 16 * n); n += 1
            if t == 0: break
            tags.setdefault(t, v)
        return tags, n
