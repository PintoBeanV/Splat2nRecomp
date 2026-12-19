# Splat2nRecomp recompiler/extract/pchtxt2tsv.py -- IPSwitch .pchtxt -> label TSV (address, label, comment) for Ghidra.
# SPDX-License-Identifier: GPL-3.0-or-later
# Offsets in a pchtxt are image offsets of the decompressed NSO (offset_shift only matters for IPS output).
# Usage: python pchtxt2tsv.py <in.pchtxt> <out.tsv> <image base hex> [prefix] [expected build id]
import re, sys

src, dst, base = sys.argv[1], sys.argv[2], int(sys.argv[3], 16)
prefix = sys.argv[4] if len(sys.argv) > 4 else 'PCH'
want_bid = sys.argv[5].upper() if len(sys.argv) > 5 else None
bid, name, state, idx, rows = None, None, '', 0, []
for line in open(src, encoding='utf-8', errors='replace'):
    s = line.strip()
    m = re.match(r'@nsobid-([0-9A-Fa-f]+)', s)
    if m: bid = m.group(1).upper(); continue
    if s.startswith('//') and len(s) > 3 and not s.startswith('///'):
        t = s[2:].strip()
        if t and not t.lower().startswith(('licensed', 'https', 'do not', 'even for', 'these patches', 'consider', 'special thanks')):
            name, idx = t, 0
        continue
    if s in ('@enabled', '@disabled'): state = s[1:]; continue
    m = re.match(r'^([0-9A-Fa-f]{8})\s+([0-9A-Fa-f]+|"[^"]*")', s)
    if m and name:
        off = int(m.group(1), 16); idx += 1
        tag = re.sub(r'\W+', '_', re.sub(r'\[.*?\]', '', name)).strip('_')
        rows.append((base + off, f'{prefix}_{tag}_{idx}', f'{prefix}: {name} ({state}) patch {m.group(2)[:40]}'))
if want_bid and (not bid or not want_bid.startswith(bid[:32]) and not bid.startswith(want_bid[:32])):
    sys.exit(f'build id mismatch: pchtxt {bid}, expected {want_bid}')
with open(dst, 'w', encoding='utf-8') as f:
    for a, l, c in rows: f.write(f'{a:X}\t{l}\t{c}\n')
print(f'{len(rows)} patch sites from {len(set(r[1].rsplit("_", 1)[0] for r in rows))} patches -> {dst}')
