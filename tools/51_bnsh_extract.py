"""Splat2nRecomp tools/51_bnsh_extract.py: every shader container ("BNSH") of the game's data, for the first-run preparation.

Walks dump/romfs and dump/dlc_romfs: Yaz0 (.szs) -> SARC (nested too) -> any file; every "BNSH" header with byte-order
mark 0xFEFF at +0x0C (embedded in .bfsha / .bfres / effect files, or a file of its own) is cut out at its file size (u32
at +0x1C). Each distinct container (by content) is written as <blake2b-64 hex>.bnsh to cache/vk_containers2, the folder the
runtime's preparation reads (runtime/nvn/nvn_vk_m4.c prep_main). Nothing here goes to git (cache/ is ignored).

  python -I tools/51_bnsh_extract.py [--out cache/vk_containers2] [--dry]
Full list: logs/51_bnsh_extract.txt. Prints a short summary.
"""
import os, sys, struct, time, shutil
import oead, hashlib

ROOT = os.environ.get('SPLAT_DATA_ROOT') or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))      # prepare/splat2nrecomp_prepare.py: the player's data folder
SRC = [os.path.join(ROOT, 'dump', 'romfs'), os.path.join(ROOT, 'dump', 'dlc_romfs')]
out_dir = os.path.join(ROOT, 'cache', 'vk_containers2')
dry = '--dry' in sys.argv
if '--out' in sys.argv: out_dir = os.path.abspath(sys.argv[sys.argv.index('--out') + 1])

seen = {}          # content hash -> (size, first source)
srcs = {}          # content hash -> every top-level file (path under romfs/ or dlc_romfs/) that holds it
dups = 0
log = []

def scan(data, where):
    global dups
    i = data.find(b'BNSH')
    while i >= 0:
        if i + 0x20 <= len(data) and data[i + 0x0C:i + 0x0E] == b'\xff\xfe':
            size = struct.unpack_from('<I', data, i + 0x1C)[0]
            if 0x60 <= size <= len(data) - i:
                blob = bytes(data[i:i + size])
                k = hashlib.blake2b(blob, digest_size=8).hexdigest()
                srcs.setdefault(k, set()).add(cur_top)
                if k in seen: dups += 1
                else:
                    seen[k] = (size, where, blob if not dry else None)
                    log.append(f'{k} {size:>9} {where}+{i:#x}')
                i = data.find(b'BNSH', i + size)
                continue
        i = data.find(b'BNSH', i + 4)

def walk(data, where, depth=0):
    if data[:4] == b'Yaz0':
        try: data = oead.yaz0.decompress(data)
        except Exception as e: log.append(f'BAD yaz0 {where}: {e}'); return
    if data[:4] == b'SARC' and depth < 6:
        try: s = oead.Sarc(data)
        except Exception as e: log.append(f'BAD sarc {where}: {e}'); return
        for f in s.get_files(): walk(bytes(f.data), f'{where}/{f.name}', depth + 1)
        return
    if b'BNSH' in data: scan(data, where)

t0 = time.time(); nfiles = 0
for src in SRC:
    if not os.path.isdir(src): continue
    for dp, _, fns in os.walk(src):
        for fn in fns:
            if fn.endswith(('.bfstm', '.bars', '.barslist', '.bfsar', '.bnvib', '.bprm')): continue   # audio / params: no shaders
            p = os.path.join(dp, fn)
            nfiles += 1
            cur_top = os.path.relpath(p, src).replace('\\', '/')      # as the game opens it, after its mount ("content:/Model/X.szs")
            with open(p, 'rb') as fp: walk(fp.read(), os.path.relpath(p, ROOT).replace('\\', '/'))
# 2026-12-23: the containers built into the game's executable (ui2d_BuildinShader_Nvn_Binary, font_BuildinShader_Nvn_Binary):
# drawn from the first frame on; not in any romfs file, so a first-time build never made them (tools/79). They count as
# common (first-start list); their sources.txt line names main.elf, which the game never opens (harmless).
elf = os.path.join(ROOT, 'dump', 'elf', 'main.elf')
if os.path.exists(elf):
    cur_top = 'main.elf'
    with open(elf, 'rb') as fp: scan(fp.read(), 'dump/elf/main.elf')

def count(blob):
    """Variations and stage codes of one container, read as nvn_vk_m4.c cont_walk reads it (offsets not relocated)."""
    n = len(blob); u32 = lambda o: struct.unpack_from('<I', blob, o)[0]; u64 = lambda o: struct.unpack_from('<Q', blob, o)[0]
    blk = u32(0x14) >> 16
    if blk + 0x28 > n or blob[blk:blk + 4] != b'grsc': return -1, ()
    nvar, vars_ = u32(blk + 0x1C), u64(blk + 0x20)
    if nvar <= 0 or vars_ + nvar * 0x40 > n: return -1, ()
    codes = []
    for v in range(nvar):
        for pi in (2, 1, 0):
            prog = u64(vars_ + v * 0x40 + pi * 8)
            if not prog or prog + 0x70 > n: continue
            got = 0
            for st in range(6):
                c = u64(prog + 8 + st * 8)
                if not c or c + 0x20 > n: continue
                data, clen = u64(c + 16), u32(c + 24)
                if data and clen and data + clen <= n: codes.append(hashlib.blake2b(blob[data:data + clen], digest_size=8).digest()); got = 1
            if got: break
    return nvar, codes

stages = set(); nvars = 0; bad = 0; per = []
for k, (size, where, blob) in seen.items():
    if blob is None: break
    nv, cs = count(blob)
    if nv < 0: bad += 1; continue
    nvars += nv; stages.update(cs); per.append((nv, len(set(cs)), where))
per.sort(reverse=True)
log.append('--- largest by variations: variations, distinct stage codes, source')
log += [f'{a:7} {b:7} {w}' for a, b, w in per[:200]]

total = sum(v[0] for v in seen.values())
os.makedirs(os.path.join(ROOT, 'logs'), exist_ok=True)
with open(os.path.join(ROOT, 'logs', '51_bnsh_extract.txt'), 'w', encoding='utf-8') as f: f.write('\n'.join(log) + '\n')
if not dry:
    tmp = out_dir + '_tmp'
    shutil.rmtree(tmp, ignore_errors=True); os.makedirs(tmp)
    for k, (size, where, blob) in seen.items():
        with open(os.path.join(tmp, k + '.bnsh'), 'wb') as f: f.write(blob)
    # common.txt: the first-run list of the runtime's area mode (SPLAT_PREP_AREA): every container that is not a model's
    # own archive (layouts, effects, Shader/, System/); a model's container is prepared when the game loads it
    common = [k + '.bnsh' for k, (size, where, blob) in seen.items() if not where.split('romfs/', 1)[-1].startswith('Model/')]
    with open(os.path.join(tmp, 'common.txt'), 'w', newline='\n') as f: f.write('\n'.join(common) + '\n')
    # sources.txt: "<container file>\t<game file>" for every game file that holds it; the runtime's area mode prepares a
    # container when the game opens one of its files (hle_fs.c open hook)
    with open(os.path.join(tmp, 'sources.txt'), 'w', newline='\n') as f:
        for k, tops in sorted(srcs.items()):
            for t in sorted(tops): f.write(f'{k}.bnsh\t{t}\n')
    if os.path.isdir(out_dir): shutil.rmtree(out_dir)
    os.replace(tmp, out_dir)
by_kind = {}
for size, where, _ in seen.values():
    ext = os.path.splitext(where.split('/')[-1])[1] or '(none)'
    by_kind.setdefault(ext, [0, 0]); by_kind[ext][0] += 1; by_kind[ext][1] += size
print(f'51_bnsh_extract: {nfiles} files read in {time.time() - t0:.0f} s')
print(f'  {len(seen)} distinct containers, {total >> 20} MB ({dups} duplicates skipped)')
if not dry: print(f'  {nvars} variations, {len(stages)} distinct stage codes, {bad} containers not understood (no grsc block)')
if per: print('  most variations: ' + '; '.join(f'{a} var/{b} stages {w.split("/")[-2] if "/" in w else w}' for a, b, w in per[:3]))
for ext, (n, sz) in sorted(by_kind.items(), key=lambda x: -x[1][1])[:10]: print(f'  {ext:10} {n:5} containers {sz >> 20:5} MB')
if len(seen) > 4096: print(f'  WARNING: {len(seen)} > 4096: the runtime lists at most 4096 container files (nvn_vk_m4.c PREP_MAX_FILES)')
print('  written to ' + (out_dir if not dry else '(dry run, nothing written)') + '; list: logs/51_bnsh_extract.txt')
