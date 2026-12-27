# Seed list part 2 (perf pass 2026-12-27, E091): the code hashes of the shader stages drawn on the developers' PC.
# The shader builder's "drawn variations" pass needs them, and a new PC has no stage records to look them up from, so
# the release ships this small list (plain 64-bit hashes: no shader code, no game data) next to pipes.bin.
# Run: python -I tools\87_seed_hb.py [cache\vk] [out file]   (tools/87_release_pack.ps1 runs it)
import os, struct, sys

cache = sys.argv[1] if len(sys.argv) > 1 else os.path.join('cache', 'vk')
out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(cache, 'drawn_hb.bin')
REC = 152                                    # sizeof(PipeRec) in runtime/nvn/nvn_vk_m4.c
data = open(os.path.join(cache, 'pipes.bin'), 'rb').read()
magic = data[:4]
seen, hbs, miss = set(), set(), 0
for o in range(0, len(data) - REC + 1, REC):
    if data[o:o + 4] != magic or struct.unpack_from('<I', data, o + 4)[0]:      # another version's record / compute
        continue
    for s, vh in enumerate(struct.unpack_from('<QQ', data, o + 8)):
        if not vh or (s, vh) in seen:
            continue
        seen.add((s, vh))
        try:
            with open(os.path.join(cache, 'stage', '%d_%016x.st' % (s, vh)), 'rb') as f:
                r = f.read(48)
            hb = struct.unpack_from('<Q', r, 40)[0] if len(r) == 48 else 0
            if hb:
                hbs.add(hb)
            else:
                miss += 1
        except OSError:
            miss += 1
with open(out, 'wb') as f:
    f.write(b'SPDRHB01' + struct.pack('<I', len(hbs)))
    for hb in sorted(hbs):
        f.write(struct.pack('<Q', hb))
print('drawn code hashes: %d (from %d stage variants, %d without a record) -> %s' % (len(hbs), len(seen), miss, out))
