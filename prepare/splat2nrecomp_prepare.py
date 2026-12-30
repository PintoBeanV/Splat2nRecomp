# SPDX-License-Identifier: GPL-3.0-or-later
"""Splat2nRecomp PREPARE step: builds the game on the player's PC from their own copy (RELEASE_PLAN.md section 1).

Run by the first-run wizard of our launcher (games/splat2/save_picker.cpp) and by RecompLauncher's "prepare". Steps, in
order; each is skipped when its output is already there, so a crash, a reboot or a closed window continues where it
stopped:
  extract  your NSP / XCI (+ update, + Octo Expansion DLC) with your keys -> dump/exefs, dump/romfs, dump/dlc_romfs
           (or a .nup: unencrypted, no keys, can hold the update and the DLC too; or an already extracted folder with
           exefs/ + romfs/: linked, not copied)
  check    the game code is Splatoon 2 5.5.2 (build ID 592C7051...): the only version this recomp is made for
  elf      dump/exefs/main + sdk -> dump/elf/*.elf
  lift     main.elf -> C (build/splat2/gen), about a minute
  compile  the C -> objects (build/splat2/obj_O2), the long one: about 30-60 min
  link     objects -> build/splat2/bin/splat2_game.dll
  shaders  the shader containers of the game data -> cache/vk_containers2 (the shader builder makes them next)
  packs    which containers each mode needs (pack_*.txt): boots the game once to read its object table (about 3 min)
Output lines (stdout): "progress <0..1> <text>" (RecompLauncher's format), "step <name> <todo|running|done|skipped|failed>",
"error <text>". Everything else goes to <out>/logs/prepare/prepare.log.
  python -I prepare/splat2nrecomp_prepare.py --game=<nsp|xci|nup|folder> [--update=<nsp>] [--dlc=<nsp>] [--prod-keys=<file>]
         [--title-keys=<file>] [--out=<folder>] [--status] [--force=<step,...>] [--clang=<clang.exe>] [--jobs=N] [--dev-exe]
--status prints each step's state and exits (the wizard uses it to know where to start). --out defaults to the folder
this script's repo is in (the developer layout). --dev-exe also links the host exe (developer builds; a release ships it).
Nothing here is ever sent anywhere; nothing made from the game leaves the --out folder.
"""
import os, sys, subprocess, shutil, struct, time, json

SRC = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))      # the recomp's own files (recompiler/, runtime/, tools/)
BUILD_ID = '592C7051A4E620563D0296096D8F0AC5'
STEPS = ['extract', 'check', 'elf', 'lift', 'compile', 'link', 'shaders', 'packs']
# share of the whole bar each step takes (compile is most of the time)
WEIGHT = {'extract': 8, 'check': 1, 'elf': 1, 'lift': 3, 'compile': 75, 'link': 4, 'shaders': 4, 'packs': 4}
KEEP_O0 = 'c_01b2.c'          # clang needs 20+ min and GBs of RAM on this file's huge functions above -O0 (tools/10)


def args():
    a = {'game': '', 'update': '', 'dlc': '', 'prod-keys': '', 'title-keys': '', 'out': SRC, 'force': '', 'clang': '', 'jobs': '0'}
    flags = set()
    for s in sys.argv[1:]:
        if s.startswith('--') and '=' in s:
            k, v = s[2:].split('=', 1)
            if k not in a: sys.exit('unknown option --%s' % k)
            a[k] = v.strip().strip('"')
        elif s in ('--status', '--dev-exe', '--dry'):
            flags.add(s[2:])
        else:
            sys.exit('unknown argument %s' % s)
    for k in ('out', 'game', 'update', 'dlc', 'prod-keys', 'title-keys', 'clang'):
        if a[k]: a[k] = os.path.abspath(a[k])      # the steps run in other folders
    return a, flags


A, F = args()
OUT = A['out']
P = lambda *p: os.path.join(OUT, *p)
LOGDIR = P('logs', 'prepare')
os.makedirs(LOGDIR, exist_ok=True)
LOG = open(os.path.join(LOGDIR, 'prepare.log'), 'a', encoding='utf-8', errors='replace')


def log(s):
    LOG.write('[%s] %s\n' % (time.strftime('%H:%M:%S'), s)); LOG.flush()


def say(s):
    print(s, flush=True); log(s)


_base = 0.0
def progress(step, frac, text):
    """frac = how far into this step (0..1)"""
    tot = sum(WEIGHT.values())
    before = sum(WEIGHT[s] for s in STEPS[:STEPS.index(step)])
    print('progress %.4f %s' % ((before + WEIGHT[step] * max(0.0, min(1.0, frac))) / tot, text), flush=True)


class Fail(Exception):
    """input = the id of the file the player picked that is wrong (recomplauncher.json inputs): RecompLauncher then goes back to
    that row ('wrong-input <id> <reason>', 2026-12-28) and lets them choose again."""
    def __init__(self, msg, input=None):
        Exception.__init__(self, msg); self.input = input


def run(argv, name, env=None, cwd=None, on_line=None):
    """runs a program, its output to logs/prepare/<name>.log; on_line(line) sees each line"""
    log('run %s: %s' % (name, ' '.join('"%s"' % x if ' ' in x else x for x in argv)))
    with open(os.path.join(LOGDIR, name + '.log'), 'w', encoding='utf-8', errors='replace') as lf:
        p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, cwd=cwd or OUT,
                             text=True, errors='replace', creationflags=0x08000000)      # CREATE_NO_WINDOW
        for line in p.stdout:
            lf.write(line); lf.flush()
            if on_line: on_line(line.rstrip('\r\n'))
        rc = p.wait()
    if rc:
        tail = open(os.path.join(LOGDIR, name + '.log'), encoding='utf-8', errors='replace').read().splitlines()[-6:]
        raise Fail('%s failed (exit %d): %s (full log: logs/prepare/%s.log)' % (name, rc, ' | '.join(tail), name))


def nonempty(d):
    if not os.path.isdir(d): return False
    for _r, _ds, fs in os.walk(d):
        if fs: return True
    return False


# --------------------------------------------------------------------------- tools we need
def find_clang():
    c = [A['clang'], os.path.join(SRC, 'prepare', 'llvm', 'bin', 'clang.exe'), r'C:\llvm-9.0.0\bin\clang.exe',
         os.path.join(os.environ.get('ProgramFiles', r'C:\Program Files'), 'LLVM', 'bin', 'clang.exe')]
    for x in c:
        if x and os.path.isfile(x): return x
    raise Fail('no C compiler: clang.exe was not found (prepare/llvm, C:\\llvm-9.0.0 or Program Files\\LLVM)')


def find_hactool():
    for x in (os.path.join(SRC, 'prepare', 'bin', 'hactool.exe'), os.path.join(SRC, 'tools', 'bin', 'hactool', 'hactool.exe')):
        if os.path.isfile(x): return x
    raise Fail('hactool.exe is missing (prepare/bin/hactool.exe): it reads your NSP / XCI files')


def jobs():
    n = int(A['jobs'] or 0)
    return n if n > 0 else max(2, (os.cpu_count() or 4) - 2)


# --------------------------------------------------------------------------- the state of each step
# E095 (2026-12-29): the files compiled below -O2. They used to fall back to -O1 after a 300 s time-out, so a slower PC got
# a different mix (an i7-8700: 3 files at -O1, and its game crashed at start; the tested builds have these 7). A fixed list
# gives every PC the same code as the tested build.
KEEP_O1 = 'c_0067.c,c_006f.c,c_0154.c,c_0165.c,c_016b.c,c_01a2.c,c_01a3.c'


def want_levels():
    w = {n: '-O1' for n in KEEP_O1.split(',')}
    w.update({n: '-O0' for n in KEEP_O0.split(',')})
    return w


def built_levels():
    """the levels of the files below -O2 in the current objects: levels.txt (written since E095), or for an older setup's build
    its compile log's 'fallbacks:' line (-O1) and KEEP_O0"""
    f = P('build', 'splat2', 'obj_O2', 'levels.txt')
    if os.path.isfile(f):
        return dict(l.split() for l in open(f, encoding='utf-8') if len(l.split()) == 2)
    got = {n: '-O0' for n in KEEP_O0.split(',')}
    try:
        for l in open(os.path.join(LOGDIR, 'compile_errors.log'), encoding='utf-8', errors='replace'):
            if l.startswith('fallbacks:'): got.update({x.strip(): '-O1' for x in l.split(':', 1)[1].split(',') if x.strip()})
    except OSError: pass
    return got


def wrong_level():
    w, b = want_levels(), built_levels()
    return sorted(n for n in set(w) | set(b) if w.get(n, '-O2') != b.get(n, '-O2'))


# E097 (2026-12-29): a file the 5.5.2 update patches, as it must come out (SHA-256 of the file, no game data). An older setup
# extracted it with the base game's parts still encrypted on PCs without ~/.switch/title.keys: that extract is done again.
ROMFS_SHA256 = {('Pack', 'Map.pack'): '07336bdc092696f231b7f384bf0ea6a03e250931ed0e617c65e3ee0350e200e8'}


def romfs_ok():
    import hashlib
    for parts, want in ROMFS_SHA256.items():
        f = P('dump', 'romfs', *parts)
        if os.path.isfile(f):
            with open(f, 'rb') as fh: got = hashlib.sha256(fh.read()).hexdigest()
            if got != want:
                log('romfs check: %s is not the 5.5.2 file (sha256 %s...): extracted again' % ('/'.join(parts), got[:16]))
                return False
    return True


def done(step):
    if step == 'extract':
        ok = os.path.isfile(P('dump', 'exefs', 'main')) and nonempty(P('dump', 'romfs')) and romfs_ok()
        return ok and (not A['dlc'] or nonempty(P('dump', 'dlc_romfs')))
    if step == 'check':
        return os.path.isfile(P('dump', 'exefs', 'main')) and build_id(P('dump', 'exefs', 'main')) == BUILD_ID and os.path.isfile(P('dump', '.checked'))
    if step == 'elf':
        return os.path.isfile(P('dump', 'elf', 'main.elf')) and os.path.isfile(P('dump', 'elf', 'sdk.elf'))
    if step == 'lift':
        return os.path.isfile(P('build', 'splat2', 'gen', 'table.c'))
    if step == 'compile':
        return os.path.isfile(P('build', 'splat2', 'obj_O2', 'complete.txt')) and not wrong_level()
    if step == 'link':
        dll, ok = P('build', 'splat2', 'bin', 'splat2_game.dll'), P('build', 'splat2', 'obj_O2', 'complete.txt')
        return os.path.isfile(dll) and os.path.isfile(ok) and os.path.getmtime(dll) >= os.path.getmtime(ok)
    if step == 'shaders':
        return os.path.isfile(P('cache', 'vk_containers2', 'common.txt'))
    if step == 'packs':
        return os.path.isfile(P('cache', 'vk_containers2', 'pack_start.txt'))
    return False


def build_id(nso):
    try:
        with open(nso, 'rb') as f: h = f.read(0x60)
        return h[0x40:0x50].hex().upper() if h[:4] == b'NSO0' else ''
    except OSError:
        return ''


# --------------------------------------------------------------------------- extract
def hactool_home():
    """E097 (2026-12-29): hactool has no option for the BASE game's title key with --basenca: it reads <home>/.switch/title.keys.
    A PC without that file (every player PC) got the base parts of patched files undecrypted (Map.pack -> the game crashed at
    start). The player's own title.keys goes into a private home folder in the data folder, removed when setup ends."""
    h = P('dump', 'work', 'keyhome')
    if A['title-keys'] and os.path.isfile(A['title-keys']):
        os.makedirs(os.path.join(h, '.switch'), exist_ok=True)
        shutil.copyfile(A['title-keys'], os.path.join(h, '.switch', 'title.keys'))
    return h


def hactool(argv, name):
    # --disablekeywarns / --suppresskeys: no key values in the logs (hactool prints unknown keys' values and NCA keys)
    h = hactool_home()
    env = dict(os.environ, HOME=h, USERPROFILE=h)
    run([find_hactool(), '-k', A['prod-keys'], '--disablekeywarns', '--suppresskeys'] + argv, name, env=env)


def tickets(d):
    """title keys from the tickets inside an NSP (common tickets only)"""
    keys = {}
    for n in os.listdir(d):
        if not n.endswith('.tik'): continue
        b = open(os.path.join(d, n), 'rb').read()
        if len(b) < 0x2C0: continue
        if b[0x281] != 0: say('error the ticket %s is personalised: dump the game again with "remove console specific data" on' % n)
        keys[b[0x2A0:0x2B0].hex()] = b[0x180:0x190].hex()
    return keys


def title_keys_file():
    keys = {}
    if A['title-keys'] and os.path.isfile(A['title-keys']):
        for l in open(A['title-keys'], encoding='utf-8', errors='replace'):
            if '=' in l:
                k, v = [x.strip() for x in l.split('=', 1)]
                if len(k) == 32 and len(v) == 32: keys[k.lower()] = v
    return keys


def ncas(d, tk, name):
    """[(path, content type, rights id, size)] of the NCAs in d (cnmt left out)"""
    out = []
    for n in sorted(os.listdir(d)):
        if not n.endswith('.nca') or n.endswith('.cnmt.nca'): continue
        info_name = 'info_%s_%s' % (name, n[:8])
        hactool(['-i', os.path.join(d, n)], info_name)
        t = open(os.path.join(LOGDIR, info_name + '.log'), encoding='utf-8', errors='replace').read()
        ct = rid = ''
        for l in t.splitlines():
            if 'Content Type:' in l: ct = l.split(':', 1)[1].strip()
            if 'Rights ID:' in l: rid = l.split(':', 1)[1].strip().lower()
        out.append((os.path.join(d, n), ct, rid if rid.strip('0') else '', os.path.getsize(os.path.join(d, n))))
    return out


def unpack(container, name, work):
    """NSP (PFS0) or XCI (secure partition) -> a folder of NCAs"""
    d = os.path.join(work, name)
    if os.path.isfile(os.path.join(d, '.unpacked')): return d
    if os.path.isdir(d): shutil.rmtree(d)
    os.makedirs(d)
    if container.lower().endswith('.xci'): hactool(['-t', 'xci', '--securedir=' + d, container], 'unpack_' + name)
    else: hactool(['-t', 'pfs0', '--outdir=' + d, container], 'unpack_' + name)
    if not any(n.endswith('.nca') for n in os.listdir(d)): raise Fail('%s: no NCA files inside %s' % (name, container))
    open(os.path.join(d, '.unpacked'), 'w').close()
    return d


def junction(link, target):
    if os.path.exists(link): return
    os.makedirs(os.path.dirname(link), exist_ok=True)
    subprocess.run(['cmd', '/c', 'mklink', '/J', link, target], capture_output=True)
    if not os.path.isdir(link): shutil.copytree(target, link)


def nup_open(path):
    sys.path.insert(0, os.path.join(SRC, 'recompiler', 'extract'))
    import nup
    try:
        return nup.Nup(path), nup.NupError
    except nup.NupError as e:
        raise Fail('%s: %s' % (os.path.basename(path), e))


def nup_dlc(n, err, quiet=False):
    """the Octo Expansion add-on of a .nup (the biggest add-on with game data), or None"""
    adds = [p for p in n.packages if p.kind == 'addon' and p.romfs is not None]
    return max(adds, key=lambda p: n.size_of(p.romfs)) if adds else None


def nup_extract_dlc(path):
    n, err = nup_open(path)
    try:
        p = nup_dlc(n, err)
        if not p: raise Fail('%s has no add-on (Octo Expansion) inside' % os.path.basename(path), input='dlc')
        if os.path.isdir(P('dump', 'dlc_romfs')): shutil.rmtree(P('dump', 'dlc_romfs'))
        n.extract(p.romfs, P('dump', 'dlc_romfs'), lambda d, t: progress('extract', 0.85 + 0.14 * d / max(1, t), 'Extracting Octo Expansion'))
    except err as e:
        raise Fail('%s: %s' % (os.path.basename(path), e))
    finally:
        n.close()


def step_extract_nup(g):
    """a .nup: base + the newest update (+ Octo Expansion), unencrypted: no keys, no hactool"""
    n, err = nup_open(g)
    try:
        base = [p for p in n.packages if p.kind == 'base']
        upds = sorted([p for p in n.packages if p.kind == 'update'], key=lambda p: p.version)
        code = upds[-1] if upds and upds[-1].exefs is not None else (base[0] if base else None)
        if code is None or code.exefs is None: raise Fail('%s has no game code (exefs) inside' % os.path.basename(g), input='game')
        if not base and not (upds and upds[-1].flags & 1):
            raise Fail('%s has no base game inside (only an update): make the .nup from the game and its update together' % os.path.basename(g), input='game')
        need = sum(n.size_of(p.romfs) for p in base + upds[-1:] if p.romfs is not None) + (4 << 30)
        free = shutil.disk_usage(OUT).free
        if free < need: raise Fail('not enough free disk space on this drive: %.0f GB free, about %.0f GB needed' % (free / 2**30, need / 2**30))
        for sub in ('exefs', 'romfs'):
            if os.path.isdir(P('dump', sub)): shutil.rmtree(P('dump', sub))
        progress('extract', 0.05, 'Extracting the game code')
        n.extract(code.exefs, P('dump', 'exefs'))
        # the game data: the base tree, then the update's files over it (a .nup keeps whole RomFS trees; an update's
        # tree may hold only what it changed (?), so the base goes first either way)
        layers = [p for p in base + upds[-1:] if p.romfs is not None]
        for k, p in enumerate(layers):
            lo, hi = 0.10 + 0.70 * k / len(layers), 0.10 + 0.70 * (k + 1) / len(layers)
            what = 'the game data' if p.kind == 'base' else 'the update'
            n.extract(p.romfs, P('dump', 'romfs'), lambda d, t, lo=lo, hi=hi, what=what: progress('extract', lo + (hi - lo) * d / max(1, t), 'Extracting %s' % what))
        if not os.path.isfile(P('dump', 'exefs', 'main')): raise Fail('the game code (exefs/main) did not come out of the .nup')
        if not nonempty(P('dump', 'romfs')): raise Fail('the game data (romfs) did not come out of the .nup')
        dlc = A['dlc'] or ''
        if dlc and dlc.lower().endswith('.nup') and os.path.abspath(dlc) != os.path.abspath(g): pass      # its own file: below
        elif nup_dlc(n, err):
            progress('extract', 0.85, 'Extracting Octo Expansion')
            p = nup_dlc(n, err)
            if os.path.isdir(P('dump', 'dlc_romfs')): shutil.rmtree(P('dump', 'dlc_romfs'))
            n.extract(p.romfs, P('dump', 'dlc_romfs'), lambda d, t: progress('extract', 0.85 + 0.14 * d / max(1, t), 'Extracting Octo Expansion'))
    except err as e:
        raise Fail('%s: %s' % (os.path.basename(g), e))
    finally:
        n.close()
    if A['dlc'] and A['dlc'].lower().endswith('.nup') and os.path.abspath(A['dlc']) != os.path.abspath(g):
        nup_extract_dlc(A['dlc'])
    log('extract (nup): done')


def extract_dlc_only():
    """the game is extracted already, only Octo Expansion is new (the launcher's Options > Add Octo Expansion): the game
    code is unchanged, so nothing is compiled again; the game file itself is not needed"""
    d = A['dlc']
    if not os.path.isfile(d): raise Fail('the Octo Expansion file %s is not there' % d, input='dlc')
    if d.lower().endswith('.nup'):
        progress('extract', 0.5, 'Opening Octo Expansion'); nup_extract_dlc(d); return 'extract_dlc'
    if not A['prod-keys'] or not os.path.isfile(A['prod-keys']): raise Fail('an NSP needs your prod.keys (--prod-keys=<file>)', input='prod')
    work = P('dump', 'work'); tk = title_keys_file()
    progress('extract', 0.5, 'Opening Octo Expansion')
    dd = unpack(d, 'dlc', work); tk.update(tickets(dd))
    c = sorted([x for x in ncas(dd, tk, 'dlc') if x[1] in ('Data', 'PublicData')], key=lambda x: -x[3])
    if not c: raise Fail('the DLC file has no data content', input='dlc')
    if c[0][2] and c[0][2] not in tk: raise Fail('no title key for the DLC: give your title.keys', input='title')
    if os.path.isdir(P('dump', 'dlc_romfs')): shutil.rmtree(P('dump', 'dlc_romfs'))
    hactool((['--titlekey=' + tk[c[0][2]]] if c[0][2] else []) + ['--romfsdir=' + P('dump', 'dlc_romfs'), c[0][0]], 'dlc_romfs')
    shutil.rmtree(work, ignore_errors=True)
    return 'extract_dlc'


def step_extract():
    g = A['game']
    if A['dlc'] and os.path.isfile(P('dump', 'exefs', 'main')) and nonempty(P('dump', 'romfs')) and romfs_ok() and not os.path.isdir(g or '\\nowhere'):
        return extract_dlc_only()
    if not g: raise Fail('no game given (--game=<your Splatoon 2 NSP, XCI or extracted folder>)', input='game')
    if os.path.isdir(g):      # an extracted folder: exefs/ + romfs/ (+ dlc_romfs/)
        if not os.path.isfile(os.path.join(g, 'exefs', 'main')) or not nonempty(os.path.join(g, 'romfs')):
            raise Fail('the folder %s has no exefs\\main and romfs\\ (an extracted game, with the 5.5.2 update applied)' % g, input='game')
        for sub in ('exefs', 'romfs', 'dlc_romfs'):
            if os.path.isdir(os.path.join(g, sub)): junction(P('dump', sub), os.path.abspath(os.path.join(g, sub)))
        if A['dlc'] and os.path.isdir(A['dlc']): junction(P('dump', 'dlc_romfs'), os.path.abspath(A['dlc']))
        return
    if not os.path.isfile(g): raise Fail('the game file %s is not there' % g, input='game')
    have_game = os.path.isfile(P('dump', 'exefs', 'main')) and nonempty(P('dump', 'romfs')) and romfs_ok()
    if have_game and A['dlc'] and A['dlc'].lower().endswith('.nup'):      # only Octo Expansion is new, from a .nup
        progress('extract', 0.5, 'Opening Octo Expansion')
        nup_extract_dlc(A['dlc'])
        return 'extract_dlc'
    if g.lower().endswith('.nup'):
        if have_game and A['dlc'] and os.path.abspath(A['dlc']) == os.path.abspath(g):      # the same .nup, now with its DLC
            nup_extract_dlc(g); return 'extract_dlc'
        if A['update'] and os.path.abspath(A['update']) != os.path.abspath(g):
            raise Fail('a .nup game takes its update from inside the same .nup: make one .nup from the game and its 5.5.2 update', input='update')
        return step_extract_nup(g)
    if not A['prod-keys'] or not os.path.isfile(A['prod-keys']): raise Fail('an NSP / XCI needs your prod.keys (--prod-keys=<file>)', input='prod')
    work = P('dump', 'work')
    tk = title_keys_file()
    if os.path.isfile(P('dump', 'exefs', 'main')) and nonempty(P('dump', 'romfs')) and romfs_ok() and A['dlc']:
        # the game is there already, only Octo Expansion is new: the game code is unchanged (no new compile)
        progress('extract', 0.5, 'Opening Octo Expansion')
        d = unpack(A['dlc'], 'dlc', work); tk.update(tickets(d))
        c = sorted([x for x in ncas(d, tk, 'dlc') if x[1] in ('Data', 'PublicData')], key=lambda x: -x[3])
        if not c: raise Fail('the DLC file has no data content', input='dlc')
        if c[0][2] and c[0][2] not in tk: raise Fail('no title key for the DLC: give your title.keys', input='title')
        if os.path.isdir(P('dump', 'dlc_romfs')): shutil.rmtree(P('dump', 'dlc_romfs'))
        hactool((['--titlekey=' + tk[c[0][2]]] if c[0][2] else []) + ['--romfsdir=' + P('dump', 'dlc_romfs'), c[0][0]], 'dlc_romfs')
        shutil.rmtree(work, ignore_errors=True)
        return 'extract_dlc'
    if not os.path.isfile(g): raise Fail('the game file %s is not there' % g, input='game')
    if not A['update'] or not os.path.isfile(A['update']): raise Fail('the 5.5.2 update NSP is needed (--update=<file>)', input='update')
    need = sum(os.path.getsize(x) for x in (g, A['update'], A['dlc']) if x and os.path.isfile(x)) * 2 + (4 << 30)      # the unpacked files + the extracted game, then the build
    free = shutil.disk_usage(OUT).free
    if free < need:
        raise Fail('not enough free disk space on this drive: %.0f GB free, about %.0f GB needed while setting up (less afterwards)' % (free / 2**30, need / 2**30))
    progress('extract', 0.02, 'Opening your game file')
    parts = {'base': unpack(g, 'base', work)}
    progress('extract', 0.10, 'Opening the update')
    parts['update'] = unpack(A['update'], 'update', work)
    dlc_nup = bool(A['dlc']) and A['dlc'].lower().endswith('.nup')      # an NSP game with a .nup DLC: the DLC is read by nup.py
    if A['dlc'] and not dlc_nup:
        progress('extract', 0.15, 'Opening Octo Expansion')
        parts['dlc'] = unpack(A['dlc'], 'dlc', work)
    for d in parts.values(): tk.update(tickets(d))
    progress('extract', 0.20, 'Reading the contents')
    found = {k: ncas(d, tk, k) for k, d in parts.items()}

    def pick(k, types):
        c = sorted([x for x in found[k] if x[1] in types], key=lambda x: -x[3])
        if not c: raise Fail('%s: no %s content (found: %s)' % (k, '/'.join(types), ', '.join(x[1] for x in found[k]) or 'nothing'))
        return c[0]

    def tkarg(n):
        if not n[2]: return []
        if n[2] not in tk: raise Fail('no title key for %s (rights ID %s): give your title.keys' % (os.path.basename(n[0]), n[2]), input='title')
        return ['--titlekey=' + tk[n[2]]]

    base, upd = pick('base', ('Program',)), pick('update', ('Program',))
    for sub in ('exefs', 'romfs'):
        if os.path.isdir(P('dump', sub)): shutil.rmtree(P('dump', sub))
    progress('extract', 0.25, 'Extracting the game code')
    hactool(tkarg(upd) + ['--exefsdir=' + P('dump', 'exefs'), upd[0]], 'exefs')
    progress('extract', 0.30, 'Extracting the game data with the update (takes a while)')
    hactool(tkarg(upd) + ['--basenca=' + base[0], '--romfsdir=' + P('dump', 'romfs'), upd[0]], 'romfs')
    if not os.path.isfile(P('dump', 'exefs', 'main')): raise Fail('the game code (exefs/main) did not come out: is the update the right file?', input='update')
    if not nonempty(P('dump', 'romfs')): raise Fail('the game data (romfs) did not come out')
    if dlc_nup:
        progress('extract', 0.85, 'Extracting Octo Expansion'); nup_extract_dlc(A['dlc'])
    elif A['dlc']:
        progress('extract', 0.85, 'Extracting Octo Expansion')
        dlc = pick('dlc', ('Data', 'PublicData'))
        if os.path.isdir(P('dump', 'dlc_romfs')): shutil.rmtree(P('dump', 'dlc_romfs'))
        hactool(tkarg(dlc) + ['--romfsdir=' + P('dump', 'dlc_romfs'), dlc[0]], 'dlc_romfs')
    shutil.rmtree(work, ignore_errors=True)      # the unpacked NCAs (~9 GB): not needed any more
    log('extract: done; work folder removed')


def step_check():
    bid = build_id(P('dump', 'exefs', 'main'))
    if bid != BUILD_ID:
        raise Fail('this game code is not Splatoon 2 5.5.2 (build ID %s, expected %s): give the 5.5.2 update' % (bid or 'unreadable', BUILD_ID), input='update')
    open(P('dump', '.checked'), 'w').write(bid + '\n')


def step_elf():
    os.makedirs(P('dump', 'elf'), exist_ok=True)
    for i, m in enumerate(('main', 'sdk')):
        progress('elf', i / 2.0, 'Unpacking the game code (%s)' % m)
        run([sys.executable, '-I', os.path.join(SRC, 'recompiler', 'extract', 'nso2elf.py'), P('dump', 'exefs', m), P('dump', 'elf', m + '.elf')], 'nso2elf_' + m)


def step_lift():
    env = dict(os.environ, RECOMP_GAME=os.path.join(SRC, 'games', 'splat2', 'game.json'), RECOMP_ELF=P('dump', 'elf', 'main.elf'))
    gen = P('build', 'splat2', 'gen'); os.makedirs(gen, exist_ok=True)

    def on(l):
        if l.startswith('discovery'): progress('lift', 0.4, 'Translating the game code to C')
    progress('lift', 0.05, 'Translating the game code to C')
    run([sys.executable, '-I', os.path.join(SRC, 'recompiler', 'lifter', 'recomp.py'), 'full', gen, str(jobs())], 'lift', env=env, cwd=SRC, on_line=on)


def step_compile():
    gen, obj = P('build', 'splat2', 'gen'), P('build', 'splat2', 'obj_O2')
    t0 = time.time()

    def on(l):
        s = l.strip().split()
        if len(s) >= 1 and '/' in s[0] and s[0].replace('/', '').isdigit():
            i, n = [int(x) for x in s[0].split('/')]
            f = i / float(max(1, n))
            left = (time.time() - t0) * (1 - f) / f if f > 0.02 else -1
            eta = ' - about %d min left' % max(1, round(left / 60)) if left >= 0 else ''
            progress('compile', f, 'Compiling the game (%d of %d files)%s' % (i, n, eta))
    for n in wrong_level():      # E095: an older setup's build: only the files at another level are compiled again
        o = os.path.join(obj, n[:-2] + '.obj')
        if os.path.isfile(o): os.remove(o); log('compile: %s was built at another level than %s: compiled again' % (n, want_levels().get(n, '-O2')))
    progress('compile', 0.0, 'Compiling the game (the long part: about 30-60 min)')
    run([sys.executable, '-I', os.path.join(SRC, 'recompiler', 'build', 'compile.py'), '--gen', gen, '--obj', obj, '--clang', find_clang(),
         '--jobs', str(jobs()), '--opt=-O2', '--o0=' + KEEP_O0, '--o1=' + KEEP_O1, '--nocrt', '--log', os.path.join(LOGDIR, 'compile_errors.log')], 'compile', on_line=on)
    with open(os.path.join(obj, 'levels.txt'), 'w', encoding='utf-8') as f: f.write(''.join('%s %s\n' % kv for kv in sorted(want_levels().items())))
    with open(os.path.join(obj, 'complete.txt'), 'w') as f: f.write('complete %s -O2\n' % time.strftime('%Y-%m-%dT%H:%M:%S'))


def step_link():
    progress('link', 0.1, 'Linking the game (a few minutes)')
    argv = [sys.executable, '-I', os.path.join(SRC, 'recompiler', 'build', 'link.py'), '--game', 'splat2', '--obj', P('build', 'splat2', 'obj_O2'),
            '--gen', P('build', 'splat2', 'gen'), '--out', P('build', 'splat2', 'bin'), '--clang', find_clang(), '--exe', 'splat2nrecomp.exe']
    if 'dev-exe' not in F: argv += ['--dll-only', '--nocrt']      # no Visual Studio / Windows SDK on a player PC (runtime/nocrt)
    run(argv, 'link')


def step_shaders():
    progress('shaders', 0.1, 'Finding the shaders in the game data')
    env = dict(os.environ, SPLAT_DATA_ROOT=OUT)
    run([sys.executable, '-I', os.path.join(SRC, 'tools', '51_bnsh_extract.py'), '--out', P('cache', 'vk_containers2')], 'shaders', env=env)


def actordb():
    """the game's object table (Mush/ActorDb.release.byml is encrypted in the dump; the game decrypts it when a level loads):
    one hidden, muted start of the game into a level with RT_DUMP_DECRYPT=1, as tools/45 does, then tools/45_pick_actordb.py
    keeps it as cache/editor/ActorDb.byml. Up to 4 minutes; stops as soon as the table is there."""
    exe = P('build', 'splat2', 'bin', 'splat2nrecomp.exe')
    if not os.path.isfile(exe): exe = os.path.join(SRC, 'build', 'splat2', 'bin', 'splat2nrecomp.exe')      # --out = RecompLauncher's data folder: the exe stays in the install
    if not os.path.isfile(exe): raise Fail('the game program is missing (%s): the install is incomplete' % exe)
    dec = P('cache', 'decrypted'); shutil.rmtree(dec, ignore_errors=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith(('SPLAT_', 'SSBU_', 'RT_'))}      # not the launcher's menu, nothing of the wizard's own
    # E094 (2026-12-28): with --out = RecompLauncher's data folder the game runs there, and without RT_INSTALL_DIR it found
    # no runtime\fonts_open (shared font 0 NOT FOUND -> exit 7 after ~6 s). Splat2nRecomp.exe sets it for Play; set it here too.
    env['RT_INSTALL_DIR'] = SRC
    env.update(RT_DUMP_DECRYPT='1', SPLAT_SCENE='Mission', SPLAT_SCENE_MAP='Fld_EasyHide00_Msn', SPLAT_HIDE='1', SPLAT_AUDIO='0', SPLAT_WATCHDOG='230', SPLAT_SAVE='_prepare')
    os.makedirs(P('logs', 'prepare', 'actordb_run'), exist_ok=True)
    out = open(os.path.join(LOGDIR, 'actordb_run.log'), 'w', encoding='utf-8', errors='replace')
    log('actordb: %s (hidden, muted, level Fld_EasyHide00_Msn)' % exe)
    p = subprocess.Popen([exe, '--phase', '0', '--logs', P('logs', 'prepare', 'actordb_run')], cwd=OUT, env=env, stdout=out, stderr=subprocess.STDOUT, creationflags=0x08000000)
    t0, got = time.time(), False
    pick = [sys.executable, '-I', os.path.join(SRC, 'tools', '45_pick_actordb.py'), dec, P('cache', 'editor', 'ActorDb.byml')]
    try:
        while time.time() - t0 < 240:
            time.sleep(5)
            progress('packs', 0.1 + 0.5 * min(1.0, (time.time() - t0) / 150.0), 'Reading the game\'s object table (the game starts once, hidden: up to 4 min)')
            if time.time() - t0 > 20 and os.path.isdir(dec) and subprocess.run(pick, capture_output=True, creationflags=0x08000000).returncode == 0:
                got = True; break
            if p.poll() is not None: break
        if not got and os.path.isdir(dec) and subprocess.run(pick, capture_output=True, creationflags=0x08000000).returncode == 0: got = True
    finally:
        if p.poll() is None: p.kill(); p.wait()
        out.close()
        shutil.rmtree(dec, ignore_errors=True)      # only the table is kept
        shutil.rmtree(P('saves', '_prepare'), ignore_errors=True)      # the throwaway save of that start
    if not got:      # 2026-12-29: say why (the game's own summary: a crash, a missing file), so the player's error box shows it
        why = ''
        try:
            for l in open(P('logs', 'prepare', 'actordb_run', 'summary.log'), encoding='utf-8', errors='replace'):
                if l.startswith(('CRASH', 'exit code')) or 'NOT FOUND' in l: why += ' | ' + l.strip()[:160]
        except OSError: pass
        for l in open(os.path.join(LOGDIR, 'actordb_run.log'), encoding='utf-8', errors='replace'):
            if 'NOT FOUND' in l and 'NOT FOUND' not in why: why += ' | ' + l.strip()[:160]
        raise Fail('the game did not show its object table%s (full log: logs/prepare/actordb_run.log)' % why)
    log('actordb: done in %.0f s' % (time.time() - t0))


def step_packs():
    if not os.path.isfile(P('cache', 'editor', 'ActorDb.byml')):
        progress('packs', 0.1, 'Reading the game\'s object table (the game starts once, hidden: up to 4 min)')
        try:
            actordb()
        except Fail as e:
            # E096 (2026-12-29): on one PC (i7-8700) that hidden start crashes early. The table is only for sorting the shaders
            # by mode, so setup goes on without it.
            # 2026-12-30: tools/52 then sorts by the object names alone (Hero Mode ~80 % of its containers, the rest stays
            # in "Multiplayer & other"), so the Shaders screen's Hero / Octo rows are not empty
            say('warning %s' % e)
            say('warning the shaders are sorted by game mode without the object table (a little less complete)')
    progress('packs', 0.7, 'Sorting the shaders by game mode')
    run([sys.executable, '-I', os.path.join(SRC, 'tools', '52_mode_packs.py')], 'packs', env=dict(os.environ, SPLAT_DATA_ROOT=OUT))


RAN = set()      # steps run in this call ('extract_dlc' = only the DLC was extracted: the game code is unchanged)
DEPS = {'extract': [], 'check': ['extract'], 'elf': ['extract'], 'lift': ['elf'], 'compile': ['lift'], 'link': ['compile'],
        'shaders': ['extract', 'extract_dlc', 'extract_romfs'], 'packs': ['shaders', 'link']}
def step_extract_kept_code():
    """E097: when the game code comes out the same as before (only the game data was bad), the code steps are not stale"""
    import hashlib
    def h():
        f = P('dump', 'exefs', 'main')
        return hashlib.sha256(open(f, 'rb').read()).hexdigest() if os.path.isfile(f) else ''
    before = h()
    r = step_extract()
    if r is None and before and h() == before and done('check') and done('elf'): return 'extract_romfs'
    return r


RUN = {'extract': step_extract_kept_code, 'check': step_check, 'elf': step_elf, 'lift': step_lift, 'compile': step_compile, 'link': step_link,
       'shaders': step_shaders, 'packs': step_packs}


def main():
    forced = [s for s in A['force'].split(',') if s]
    for s in forced:
        if s not in STEPS: sys.exit('unknown step %s (steps: %s)' % (s, ', '.join(STEPS)))
    if 'status' in F:
        st = {s: ('done' if done(s) and s not in forced else 'todo') for s in STEPS}
        for s in STEPS: print('step %s %s' % (s, st[s]))
        print('ready %d' % all(v == 'done' for v in st.values()))
        return 0
    log('==== prepare start: out %s, game %s, update %s, dlc %s, forced %s' % (OUT, A['game'], A['update'], A['dlc'] or '-', forced or '-'))
    for s in STEPS:
        # a step runs again when it is not done, is forced, or a step it depends on ran in this call (its output is stale)
        stale = any(d in RAN for d in DEPS[s])
        if done(s) and s not in forced and not stale:
            print('step %s skipped' % s, flush=True); progress(s, 1.0, 'Already done: %s' % s)
            continue
        if s == 'compile' and os.path.isfile(P('build', 'splat2', 'obj_O2', 'complete.txt')):
            os.remove(P('build', 'splat2', 'obj_O2', 'complete.txt'))      # an interrupted compile is not complete
        print('step %s running' % s, flush=True)
        t0 = time.time()
        if 'dry' in F:
            log('dry: would run %s' % s)
        else:
            try:
                RAN.add(RUN[s]() or s)
            except Fail as e:
                print('step %s failed' % s, flush=True)
                say('error %s' % e)
                if e.input: say('wrong-input %s %s' % (e.input, e))      # RecompLauncher: back to that file's row
                return 1
        log('%s: %.0f s' % (s, time.time() - t0))
        print('step %s done' % s, flush=True)
        progress(s, 1.0, 'Done: %s' % s)
    print('progress 1.0 Splat2nRecomp is ready', flush=True)
    log('==== prepare finished')
    return 0


if __name__ == '__main__':
    try:
        rc = main()
    finally:
        shutil.rmtree(P('dump', 'work', 'keyhome'), ignore_errors=True)      # E097: the copy of the player's title keys
    sys.exit(rc)
