# SPDX-License-Identifier: GPL-3.0-or-later
"""Reader for .nup game dumps (NUP v1: unencrypted ExeFS + RomFS trees of a Switch title, its updates and add-ons in one
file; no keys needed). Layout from the format's SPEC.md (github.com/a55uka/nup, v1.0-draft): a 0x80-byte superblock,
a TOC (header 0x30, package records 0x40, dir records 0x18, file records 0x50, a children array, a string pool) and a
blob region of 16-byte-aligned file extents, each raw (codec 0) or one zstd frame (codec 1).

Game-agnostic (Splat3nRecomp uses it too). Use:
    n = Nup(path)                      # checks the superblock and the TOC hash
    for p in n.packages: p.kind, p.title_id, p.version, p.exefs, p.romfs   (kind: 'base' / 'update' / 'addon')
    n.extract(p.romfs, dest, on_bytes=None)   # writes that tree; on_bytes(done, total) for a progress bar
    n.read(path_in_package, p)         # one file's bytes, e.g. n.read('exefs/main', p)
Command line: python -I nup.py <file.nup>   prints the packages (a check that the file reads).
"""
import hashlib, os, struct, sys

KIND = {0: 'base', 1: 'update', 2: 'addon', 3: 'addon_update', 4: 'system'}
NONE = 0xFFFFFFFF


class NupError(Exception):
    pass


class Package:
    def __init__(self, rec):
        (self.title_id, self.root, self.exefs, self.romfs, self.version, kind, self.flags) = struct.unpack_from('<QIIIIBB', rec, 0)
        self.kind = KIND.get(kind, 'kind%d' % kind)
        if self.exefs == NONE: self.exefs = None
        if self.romfs == NONE: self.romfs = None

    def __repr__(self):
        v = self.version
        return '%s %016X v%d.%d.%d%s%s' % (self.kind, self.title_id, v >> 16, (v >> 8) & 0xFF, v & 0xFF,
                                           ' exefs' if self.exefs is not None else '', ' romfs' if self.romfs is not None else '')


class Nup:
    def __init__(self, path):
        self.path = path
        self.f = open(path, 'rb')
        sb = self.f.read(0x80)
        if len(sb) < 0x80 or sb[:4] != b'NUP\x01':
            raise NupError('not a NUP v1 file (magic %r)' % sb[:4])
        hsize, _hver, toc_off, toc_size = struct.unpack_from('<HHQQ', sb, 4)
        toc_hash = sb[0x18:0x38]
        self.blob_off, file_size, npkg, flags = struct.unpack_from('<QQII', sb, 0x38)
        if hsize < 0x80 or toc_off != hsize: raise NupError('bad header size / TOC offset')
        if flags: raise NupError('unknown NUP flags %#x (a newer format?)' % flags)
        if file_size != os.path.getsize(path): raise NupError('the file is cut short (%d of %d bytes): copy it again' % (os.path.getsize(path), file_size))
        self.f.seek(toc_off); toc = self.f.read(toc_size)
        if len(toc) != toc_size or hashlib.sha256(toc).digest() != toc_hash: raise NupError('the table of contents is damaged (hash mismatch)')
        if toc[:4] != b'TOC\x01': raise NupError('bad TOC magic')
        n2, self.ndir, self.nfile, pool_off, pool_size = struct.unpack_from('<IQQQQ', toc, 4)
        if n2 != npkg or npkg < 1: raise NupError('package count mismatch')
        o = 0x30
        self.packages = [Package(toc[o + i * 0x40: o + (i + 1) * 0x40]) for i in range(npkg)]
        o += npkg * 0x40
        self.dirs = [struct.unpack_from('<IIII', toc, o + i * 0x18) for i in range(self.ndir)]      # name_off, name_len, first_child, count
        o += self.ndir * 0x18
        self.files = []
        for i in range(self.nfile):
            no, nl, size, eo, es = struct.unpack_from('<IIQQQ', toc, o + i * 0x50)
            self.files.append((no, nl, size, eo, es, toc[o + i * 0x50 + 0x20: o + i * 0x50 + 0x40], toc[o + i * 0x50 + 0x40]))
        o += self.nfile * 0x50
        self.children_off = o
        self.toc = toc
        self.pool = toc[pool_off: pool_off + pool_size]

    def _name(self, off, ln):
        return self.pool[off: off + ln].decode('utf-8')

    def _children(self, d):
        _no, _nl, first, cnt = self.dirs[d]
        return struct.unpack_from('<%dI' % cnt, self.toc, self.children_off + first * 4) if cnt else ()

    def walk(self, d, prefix=''):
        """(relative path, file index) of every file under dir d"""
        for c in self._children(d):
            if c < self.ndir:
                yield from self.walk(c, prefix + self._name(*self.dirs[c][:2]) + '/')
            else:
                fi = c - self.ndir
                yield prefix + self._name(*self.files[fi][:2]), fi

    def _data(self, fi, verify=True):
        _no, _nl, size, eo, es, sha, codec = self.files[fi]
        if size == 0: return b''
        self.f.seek(eo); raw = self.f.read(es)
        if len(raw) != es: raise NupError('a file extent runs past the end of the file')
        if codec == 0: data = raw
        elif codec == 1:
            try:
                import zstandard
            except ImportError:
                raise NupError('reading a .nup needs the Python package zstandard (pip install zstandard)')
            data = zstandard.ZstdDecompressor().decompress(raw, max_output_size=size)
        else: raise NupError('unsupported codec %d (a newer format?)' % codec)
        if len(data) != size or (verify and hashlib.sha256(data).digest() != sha):
            raise NupError('a file inside is damaged (size or hash mismatch)')
        return data

    def find(self, rel, pkg):
        """the file index of <rel> (e.g. 'exefs/main') inside a package's root, or None"""
        d = pkg.root
        parts = rel.strip('/').split('/')
        for i, part in enumerate(parts):
            hit = None
            for c in self._children(d):
                nm = self._name(*(self.dirs[c][:2] if c < self.ndir else self.files[c - self.ndir][:2]))
                if nm == part: hit = c; break
            if hit is None: return None
            if i == len(parts) - 1: return hit - self.ndir if hit >= self.ndir else None
            if hit >= self.ndir: return None
            d = hit
        return None

    def read(self, rel, pkg):
        fi = self.find(rel, pkg)
        if fi is None: raise NupError('%s is not in package %r' % (rel, pkg))
        return self._data(fi)

    def size_of(self, d):
        return sum(self.files[fi][2] for _p, fi in self.walk(d))

    def extract(self, d, dest, on_bytes=None, overwrite=True):
        """writes every file under dir d into dest (paths kept); on_bytes(done, total)"""
        items = list(self.walk(d))
        total, done = sum(self.files[fi][2] for _p, fi in items), 0
        for rel, fi in items:
            out = os.path.join(dest, *rel.split('/'))
            if not overwrite and os.path.exists(out): continue
            os.makedirs(os.path.dirname(out), exist_ok=True)
            with open(out, 'wb') as o: o.write(self._data(fi))
            done += self.files[fi][2]
            if on_bytes: on_bytes(done, total)
        return len(items)

    def close(self):
        self.f.close()


if __name__ == '__main__':
    if len(sys.argv) != 2: sys.exit('usage: python -I nup.py <file.nup>')
    n = Nup(sys.argv[1])
    print('%d packages, %d dirs, %d files' % (len(n.packages), n.ndir, n.nfile))
    for p in n.packages:
        print(' ', p, ' exefs %d files' % sum(1 for _ in n.walk(p.exefs)) if p.exefs is not None else '', ' romfs %.1f MB' % (n.size_of(p.romfs) / 2**20) if p.romfs is not None else '')
