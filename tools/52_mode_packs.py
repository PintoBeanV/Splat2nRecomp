"""Splat2nRecomp tools/52_mode_packs.py: which shader containers each game MODE needs (the runtime's per-mode shader packs).

Needs tools/51 (cache/vk_containers2 with sources.txt, common.txt) and the ActorDb (cache/editor/ActorDb.byml, tools/45).
Reads every map (dump/romfs/Map, dump/dlc_romfs/Map: Yaz0 -> SARC -> BYML), takes its objects' UnitConfigName (and any
ModelName parameter), turns them into model names through the ActorDb (Name -> ResName), adds the map's own Fld_ model,
and collects the containers of those models' files (sources.txt). Modes:
  start : common.txt + player / weapons / gear / ink + the Plaza (_Plz) and the tutorial (_Ttr) maps
  hero  : Hero Mode (_Msn: missions, bosses; the hub)            minus what start has
  octo  : Octo Expansion (every map in dlc_romfs, every container from DLC files) minus what start has
Multiplayer maps (_Vss, _Cop, test maps) are left out: this build is single-player only.
Writes cache/vk_containers2/pack_<mode>.txt (container file names), pack_<hero|octo>_triggers.txt (the levels' own
terrain models: the game opening one starts that pack; maps themselves come from Pack/Map.pack, no file of their own) and logs/52_mode_packs.txt (per map); prints a summary.
  python -I tools/52_mode_packs.py
"""
import os, re, struct, hashlib, collections
import oead

ROOT = os.environ.get('SPLAT_DATA_ROOT') or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))      # prepare/splat2nrecomp_prepare.py: the player's data folder
STORE = os.path.join(ROOT, 'cache', 'vk_containers2')
BIG = 12288

def unpack(d):
    if d[:4] == b'Yaz0': d = oead.yaz0.decompress(d)
    return bytes(d)

def walk_objs(node, out):
    """Every UnitConfigName / ModelName string anywhere in a map BYML."""
    if isinstance(node, (oead.byml.Hash, dict)):
        for k, v in node.items():
            if k in ('UnitConfigName', 'ModelName') and isinstance(v, str) and v: out.add(v)
            else: walk_objs(v, out)
    elif isinstance(node, (oead.byml.Array, list)):
        for v in node: walk_objs(v, out)

def map_objects(path):
    names = set()
    s = oead.Sarc(unpack(open(path, 'rb').read()))
    for f in s.get_files():
        d = bytes(f.data)
        if d[:2] in (b'BY', b'YB'):
            try: walk_objs(oead.byml.from_binary(d), names)
            except Exception: pass
    return names

def mode_of(name, dlc):
    if dlc: return 'octo'
    if re.search(r'_(Plz|Ttr)$', name): return 'start'
    if re.search(r'_(Msn|Wld)$', name) or 'World' in name: return 'hero'
    return None      # multiplayer (_Vss, _Cop), test maps: left out

# models -> containers
model_cont = collections.defaultdict(set)
model_file = collections.defaultdict(set)      # model name -> its game files (the runtime's pack triggers)
for l in open(os.path.join(STORE, 'sources.txt'), encoding='utf-8'):
    cont, game_file = l.rstrip('\n').split('\t')
    if game_file.startswith('Model/'):
        base = game_file.split('/')[-1].split('.')[0].lower()
        model_cont[base].add(cont); model_file[base].add(game_file)
common = set(x.strip() for x in open(os.path.join(STORE, 'common.txt')) if x.strip())
dlc_conts = set()
for l in open(os.path.join(ROOT, 'logs', '51_bnsh_extract.txt'), encoding='utf-8'):
    if l.startswith('---'): break
    m = re.match(r'([0-9a-f]{16})\s+\d+\s+(\S+)', l)
    if m and 'dlc_romfs' in m.group(2): dlc_conts.add(m.group(1) + '.bnsh')
actor = {}
ADB = os.path.join(ROOT, 'cache', 'editor', 'ActorDb.byml')
if os.path.isfile(ADB):
    for e in oead.byml.from_binary(open(ADB, 'rb').read()):
        n, r = str(e.get('Name', '')), str(e.get('ResName', ''))
        if n: actor[n] = r
else:      # E096 (2026-12-29): the object table could not be read on this PC: objects whose name is their model still count
    print('  no object table (cache/editor/ActorDb.byml): packs from the object names alone (less complete)')

def conts_of(models):
    out = set()
    for m in models:
        out |= model_cont.get(m.lower(), set())
    return out

packs = collections.defaultdict(set)
triggers = collections.defaultdict(set)      # a level's own terrain model: opening it starts that mode's pack
log, unknown = [], collections.Counter()
for sub, dlc in (('romfs', 0), ('dlc_romfs', 1)):
    d = os.path.join(ROOT, 'dump', sub, 'Map')
    if not os.path.isdir(d): continue
    for fn in sorted(os.listdir(d)):
        if not fn.endswith('.szs'): continue
        name = fn[:-4]
        mode = mode_of(name, dlc)
        if not mode: continue
        try: objs = map_objects(os.path.join(d, fn))
        except Exception as ex: log.append(f'BAD {sub}/{fn}: {ex}'); continue
        models = set()
        for o in objs:
            r = actor.get(o)
            if r: models.add(r)
            elif o.lower() in model_cont: models.add(o)      # a ModelName that is already a model
            else: unknown[o] += 1
        stem = re.sub(r'_[A-Za-z]+$', '', name)              # Fld_EasyHide00_Msn -> Fld_EasyHide00 (the map's own model)
        models |= {name, stem}
        if mode != 'start':
            for m in (name, stem): triggers[mode] |= model_file.get(m.lower(), set())
        c = conts_of(models)
        packs[mode] |= c
        log.append(f'{mode:5} {sub}/{name}: {len(objs)} object types, {len(models)} models, {len(c)} containers')

# start: common + player / weapons / gear / ink models + the start maps
for base, cs in model_cont.items():
    if re.match(r'(wsp_|wmn_|wsb_|wsh_|wbl_|wcs_|wdr_|wst_|player|gear|hed_|clt_|shs_|btm_|ink|paint|hair|rivalhair|fld_playermake|tnk_|vr_sky|npc_idol|rival|obj_namazu|obj_goal|obj_worldoctrock|obj_plaza|obj_tvmov|npc_tentacles|obj_tentacles|fld_room_|npc_weaponsshop|npc_gearshop|npc_tshirtsshop|npc_shoesshop|fld_locallobby|fld_vslobby|obj_box01s|obj_airballmsnworld|enm_railkingpilot|obj_itemnull|obj_ancientdocumentdummy|'
                r'lightanim|overlaymap|obj_inkrail|obj_missile|obj_jumppoint|obj_gatemanhole|obj_generalbox|obj_sphere|npc_judge)', base): packs['start'] |= cs
    # (2026-12-08, the user visited every Plaza area: shops + keepers, lobbies, Off the Hook, the news screen clips and its
    # cutscene models, the amiibo stand, ink tanks, skies were compiled at draw (200 stage compiles, 181 s): added above)
    # (2026-12-07, checked against a tutorial + Plaza run's file opens: hair / creation models and objects the game's code
    # loads without a map entry were missing; what is still missing is prepared when its file opens: area mode)
packs['start'] |= common
packs['octo'] |= dlc_conts
for base, cs in model_cont.items():      # octo triggers: also every model only the DLC has (its levels' own names are few)
    if cs and cs <= dlc_conts and not re.match(r'(hair|rivalhair|player|wsp_|wmn_)', base): triggers['octo'] |= model_file[base]
packs['hero'] -= packs['start']
packs['octo'] -= packs['start']

def count(path):
    blob = open(path, 'rb').read(); n = len(blob)
    u32 = lambda o: struct.unpack_from('<I', blob, o)[0]; u64 = lambda o: struct.unpack_from('<Q', blob, o)[0]
    blk = u32(0x14) >> 16; nvar, vars_ = u32(blk + 0x1C), u64(blk + 0x20); codes = {}
    for v in range(nvar):
        for pi in (2, 1, 0):
            prog = u64(vars_ + v * 0x40 + pi * 8)
            if not prog or prog + 0x70 > n: continue
            got = 0
            for st in range(6):
                c = u64(prog + 8 + st * 8)
                if not c or c + 0x20 > n: continue
                d, cl = u64(c + 16), u32(c + 24)
                if d and cl and d + cl <= n: codes[hashlib.blake2b(blob[d:d + cl], digest_size=8).digest()] = cl; got = 1
            if got: break
    return nvar, codes

summary = []
for mode in ('start', 'hero', 'octo'):
    cs = sorted(packs[mode])
    with open(os.path.join(STORE, f'pack_{mode}.txt'), 'w', newline='\n') as f: f.write('\n'.join(cs) + '\n')
    if mode != 'start':
        with open(os.path.join(STORE, f'pack_{mode}_triggers.txt'), 'w', newline='\n') as f: f.write('\n'.join(sorted(triggers[mode])) + '\n')
    nv, codes = 0, {}
    for c in cs:
        a, b = count(os.path.join(STORE, c)); nv += a; codes.update(b)
    big = [v for v in codes.values() if v > BIG]
    summary.append(f'  {mode:5}: {len(triggers[mode]):3} trigger files, {len(cs):5} containers, {nv:6} variations, {len(codes):6} distinct stages ({len(big)} over {BIG // 1024} KB, {sum(codes.values()) >> 20} MB of code)')
allp = packs['start'] | packs['hero'] | packs['octo']
total = len([f for f in os.listdir(STORE) if f.endswith('.bnsh')])
log.append('--- object types with no ActorDb entry and no model of that name (top 40):')
log += [f'{n:5} {o}' for o, n in unknown.most_common(40)]
os.makedirs(os.path.join(ROOT, 'logs'), exist_ok=True)
with open(os.path.join(ROOT, 'logs', '52_mode_packs.txt'), 'w', encoding='utf-8') as f: f.write('\n'.join(log) + '\n')
print(f'52_mode_packs: {sum(1 for l in log if l[:5].strip() in ("start", "hero", "octo"))} maps read; packs written to cache/vk_containers2/pack_*.txt')
print('\n'.join(summary))
print(f'  in no pack: {total - len(allp)} of {total} containers (multiplayer maps, unused objects: left to their first draw)')
print(f'  object types without a model: {len(unknown)} (list: logs/52_mode_packs.txt)')
