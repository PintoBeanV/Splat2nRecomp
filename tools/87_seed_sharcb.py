# Seed list part 3 (perf pass 2026-12-27, E091): the shader stages of the engine's own .sharcb archives ("BAHS": agl and
# Blitz post-process, lighting and ocean shaders). tools/51 cuts only BNSH containers, so the shader builder never made
# them and a new PC compiled ~100 of them in play (the first Plaza load stuttered ~5 s).
# A .sharcb blob is a 0x30-byte header (0x12345678, then zeros) + the code, but the code's length is not in that header.
# This finds the exact lengths on the developers' PC: the stage hash of every prefix (runtime/nvn/nvn_vk_m4.c ssrc_hb:
# vertex fnv(code)+'ryu3', fragment +'rs1'+'ryu2', then the version) is compared with the codes drawn here (drawn_hb.bin).
# Output: sharcb_stages.txt, one line per stage: "<stage> <romfs|dlc_romfs> <file inside, '/' between archive levels>
# <offset> <length> <constant data length>" (hex; the constant data starts at the next 0x100 after the code): places in the player's own game files, no code. tools/51 cuts them out at the first-run
# preparation (raw_stages.bin) and the builder makes them.
# Run: python -I tools\87_seed_sharcb.py [cache\vk] [out file]   (tools/87_release_pack.ps1 runs it)
import os, sys, struct, oead

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
cache = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'cache', 'vk')
out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(cache, 'sharcb_stages.txt')
M, P = (1 << 64) - 1, 0x100000001B3
VERSION = 6 + 1000 * 19                      # MX_VK_VERSION + 1000 * mx_translate_variant() of the release build


def fnv(h, b):
    for x in b: h = ((h ^ x) * P) & M
    return h


V = VERSION.to_bytes(4, 'little')
d = open(os.path.join(cache, 'drawn_hb.bin'), 'rb').read()
n = struct.unpack_from('<I', d, 8)[0]
want = set(struct.unpack_from('<%dQ' % n, d, 12))
found = {}                                   # hb -> (stage, root, path, offset, length)


def scan(b, root, where):
    marks = [i for i in range(0, len(b) - 0x30, 0x10) if b[i:i + 4] == b'\x78\x56\x34\x12' and not any(b[i + 4:i + 0x30])]
    for k, m in enumerate(marks):
        end = marks[k + 1] if k + 1 < len(marks) else min(len(b), m + 0x30 + 0x40000)
        code = b[m + 0x30:end]
        for s in (0, 1):
            h = 0xcbf29ce484222325 ^ s
            for i, x in enumerate(code):
                h = ((h ^ x) * P) & M
                if (i + 1) & 15 == 0:
                    tries = [(h, 0)]
                    e = m + 0x30 + i + 1; a = (e + 0xff) & ~0xff      # constant data: at the next 0x100 after the code
                    if a < end and not any(b[e:a]) and any(b[a:a + 4]):
                        tries += [(fnv(h ^ L, b[a:a + L]), L) for L in range(4, 0x44, 4) if a + L <= end]
                    for hh, L in tries:
                        f = fnv(fnv(hh, b'ryu3'), V) if s == 0 else fnv(fnv(fnv(hh, b'rs1'), b'ryu2'), V)
                        if f in want and f not in found: found[f] = (s, root, where, m + 0x30, i + 1, L)


def walk(data, root, where, depth=0):
    if data[:4] == b'Yaz0':
        try: data = bytes(oead.yaz0.decompress(data))
        except Exception: return
    if data[:4] == b'SARC' and depth < 6:
        try:
            for f in oead.Sarc(data).get_files(): walk(bytes(f.data), root, where + '/' + f.name, depth + 1)
        except Exception: pass
        return
    if data[:4] == b'BAHS': scan(data, root, where)


for root in ('romfs', 'dlc_romfs'):
    top = os.path.join(ROOT, 'dump', root)
    for dp, _, fs in os.walk(top):
        for f in fs:
            if f.endswith('.szs') or f.endswith('.sharcb'):
                p = os.path.join(dp, f)
                walk(open(p, 'rb').read(), root, os.path.relpath(p, top).replace('\\', '/'))
with open(out, 'w', newline='\n') as o:
    for s, root, where, off, ln, cl in sorted(found.values(), key=lambda t: (t[1], t[2], t[3], t[0])):
        o.write('%d %s %s %x %x %x\n' % (s, root, where, off, ln, cl))
print('sharcb stages: %d drawn codes found in the .sharcb archives -> %s' % (len(found), out))
