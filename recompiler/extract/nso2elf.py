# Splat2nRecomp recompiler/extract/nso2elf.py -- NSO0 -> AArch64 ELF (ET_DYN, vaddr 0) for Ghidra's ELF loader and the lifter.
# SPDX-License-Identifier: GPL-3.0-or-later
# Ported from OpenSmash-Ultimate/ssbu-recomp tools/extract/nso2elf.py (GPL-3.0). Changes: no hard lz4 dependency,
# importable, .bss address taken relative to MOD0 (as the format defines it), checks for the symbol tables' place.
# Usage: python nso2elf.py <in.nso> <out.elf>
import os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nso import Nso

OFF = 0x1000  # file offset of vaddr 0


def nso_to_elf(src, dst):
    n = Nso(src)
    (_, tv, text, _), (_, rv, ro, _), (_, dv, data, _) = n.segs
    mem = n.image
    m = n.mod0(); tags, ndyn = n.dynamic_tags()
    dyn, dynsz = m['dynamic'], ndyn * 16
    symtab, strtab, strsz = tags[6], tags[5], tags[10]
    if 4 in tags: nsym = struct.unpack_from('<I', mem, tags[4] + 4)[0]  # DT_HASH nchain
    else: nsym = (strtab - symtab) // 24
    names = bytearray(b'\0'); secs = [bytes(64)]

    def sec(name, typ, fl, addr, off, size, link=0, info=0, align=1, ent=0):
        ni = len(names); names.extend(name.encode() + b'\0')
        secs.append(struct.pack('<IIQQQQIIQQ', ni, typ, fl, addr, off, size, link, info, align, ent))

    sec('.text', 1, 6, tv, OFF + tv, len(text), align=16)
    # Non-overlapping sections: Ghidra mishandles .dynsym/.dynstr nested inside .rodata.
    if not (rv <= symtab and symtab + nsym * 24 <= strtab and strtab + strsz <= rv + len(ro)):
        raise ValueError('dynsym/dynstr not inside .rodata in the expected order')
    sec('.rodata', 1, 2, rv, OFF + rv, symtab - rv, align=16)
    sec('.dynsym', 11, 2, symtab, OFF + symtab, nsym * 24, link=4, info=1, align=8, ent=24)  # link 4 = .dynstr
    sec('.dynstr', 3, 2, strtab, OFF + strtab, strsz)
    r1 = strtab + strsz
    sec('.rodata.1', 1, 2, r1, OFF + r1, rv + len(ro) - r1)
    if not (dv <= dyn and dyn + dynsz <= dv + len(data)):
        raise ValueError('.dynamic not inside .data')
    sec('.data', 1, 3, dv, OFF + dv, dyn - dv, align=16)
    sec('.dynamic', 6, 3, dyn, OFF + dyn, dynsz, link=4, align=8, ent=16)
    d1 = dyn + dynsz
    sec('.data.1', 1, 3, d1, OFF + d1, dv + len(data) - d1)
    bss_s, bss_e = m['bss_start'], m['bss_end']
    sec('.bss', 8, 3, bss_s, OFF + bss_s, bss_e - bss_s, align=16)
    shstr_i = len(secs); shstr_off = OFF + len(mem)
    sec('.shstrtab', 3, 0, 0, shstr_off, 0)
    secs[-1] = secs[-1][:32] + struct.pack('<Q', len(names)) + secs[-1][40:]
    shoff = (shstr_off + len(names) + 7) & ~7

    def phdr(t, fl, v, fsz, msz, al): return struct.pack('<IIQQQQQQ', t, fl, OFF + v, v, v, fsz, msz, al)
    data_mem = max(len(data), bss_e - dv, len(data) + n.bss_size)
    ph = (phdr(1, 5, tv, len(text), len(text), 0x1000) + phdr(1, 4, rv, len(ro), len(ro), 0x1000) +
          phdr(1, 6, dv, len(data), data_mem, 0x1000) + phdr(2, 6, dyn, dynsz, dynsz, 8))
    eh = b'\x7fELF\x02\x01\x01' + bytes(9) + struct.pack('<HHIQQQIHHHHHH', 3, 183, 1, 0, 0x40, shoff, 0, 0x40, 0x38, 4,
                                                          0x40, len(secs), shstr_i)
    out = bytearray(eh + ph); out += bytes(OFF - len(out)); out += mem; out += names
    out += bytes(shoff - len(out)); out += b''.join(secs)
    open(dst, 'wb').write(out)
    return dict(build_id=n.build_id, nsym=nsym, size=len(out), hashes_ok=all(s[3] is not False for s in n.segs),
                text=len(text), bss=bss_e - bss_s)


if __name__ == '__main__':
    r = nso_to_elf(sys.argv[1], sys.argv[2])
    print(f"{os.path.basename(sys.argv[2])}: {r['size']} bytes, {r['nsym']} dynsyms, hashes {'OK' if r['hashes_ok'] else 'MISMATCH'}")
