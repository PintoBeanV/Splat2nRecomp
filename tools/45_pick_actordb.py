# SPDX-License-Identifier: GPL-3.0-or-later
# Splat2nRecomp tools/45 helper: among decrypted files, the BYML list whose entries have ClassName and ResName -> out path.
#   python -I tools/45_pick_actordb.py <dir> <out.byml>
import os, sys
import oead

def main():
    src, out = sys.argv[1], sys.argv[2]
    for f in sorted(os.listdir(src)) if os.path.isdir(src) else []:
        d = open(os.path.join(src, f), 'rb').read()
        if d[:2] not in (b'YB', b'BY'): continue      # either byte order (ActorDb is big-endian)
        try: b = oead.byml.from_binary(d)
        except Exception: continue
        if isinstance(b, oead.byml.Array) and len(b) > 100 and isinstance(b[0], oead.byml.Hash) and 'ClassName' in b[0] and 'ResName' in b[0]:
            os.makedirs(os.path.dirname(out), exist_ok=True)
            open(out, 'wb').write(d)
            print('ActorDb: %d object types -> %s' % (len(b), out)); return 0
    print('ActorDb: not found'); return 1

if __name__ == '__main__':
    sys.exit(main())
