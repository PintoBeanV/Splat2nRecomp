# SPDX-License-Identifier: GPL-3.0-or-later
"""Splat2nRecomp problem report (2026-12-27): one zip with what is needed to fix a player's problem, without their
personal details. Started by the launcher (Options > GAME > Problem report) or by hand:
    python\\python.exe -I prepare\\problem_report.py [--work=<the game's working folder>]

IN the zip: the last run's console output (logs\\play), the setup's log (logs\\prepare\\prepare.log), the last 3 runs of
each save (logs\\saves\\<slot>\\..., only the text logs), the settings (config\\*.ini, *.txt), the version, Windows
version, CPU, RAM, GPU names and driver versions (from the logs), which game parts are built and their sizes.
NEVER in it: saves, the game's files or dump, keys, the shader cache, screenshots.
SCRUBBED in every text and file name: the Windows user name and user folder (-> <user>, <home>), the computer name (-> <pc>),
save names (-> <save 1> ...: they can be a real name), e-mail addresses.
The player reads summary.txt in the zip before sending it (it is plain text)."""
import datetime, getpass, glob, io, os, platform, re, socket, sys, zipfile

MAX_FILE = 4 * 1024 * 1024                              # per text file (the end of a long log is kept)
TEXT = ('.txt', '.log', '.ini', '.json', '.csv', '.tsv')


def arg(name, default=''):
    for a in sys.argv[1:]:
        if a.startswith('--' + name + '='): return a.split('=', 1)[1]
    return default


def scrubber(work):
    subs = []
    names = set()                                        # save names can be a player's real name: <save 1>, <save 2> ...
    for d in (os.path.join(work, 'logs', 'saves'), os.path.join(work, 'saves', 'splat2')):
        if os.path.isdir(d): names.update(x for x in os.listdir(d) if os.path.isdir(os.path.join(d, x)))
    for i, v in enumerate(sorted(names, key=lambda s: (-len(s), s.lower()))):
        if len(v) >= 2: subs.append((re.compile(r'(?<![A-Za-z0-9])' + re.escape(v) + r'(?![A-Za-z0-9])', re.I), '<save %d>' % (i + 1)))
    home = os.path.expanduser('~')
    user = os.environ.get('USERNAME') or getpass.getuser() or ''
    pc = os.environ.get('COMPUTERNAME') or socket.gethostname() or ''
    for v in {home, home.replace('\\', '/'), home.replace('\\', '\\\\')}:
        if v and len(v) > 3: subs.append((re.compile(re.escape(v), re.I), '<home>'))
    for v, tag in ((user, '<user>'), (pc, '<pc>')):
        if v and len(v) >= 2: subs.append((re.compile(r'(?<![A-Za-z0-9])' + re.escape(v) + r'(?![A-Za-z0-9])', re.I), tag))
    mail = re.compile(r'[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}')
    keyish = re.compile(r'(?<![0-9A-Fa-f])[0-9A-Fa-f]{32,}(?![0-9A-Fa-f])')      # 2026-12-30: keys (hactool printed them in older setups' logs)
    def run(s):
        for rx, t in subs: s = rx.sub(t, s)
        return keyish.sub('<hex>', mail.sub('<e-mail>', s))
    return run


def read_text(p):
    with open(p, 'rb') as f:
        f.seek(0, 2); n = f.tell(); f.seek(max(0, n - MAX_FILE)); b = f.read()
    s = b.decode('utf-8', 'replace')
    return ('[... start cut: %d bytes ...]\n' % (n - MAX_FILE) if n > MAX_FILE else '') + s


def size_of(d):
    t = 0
    for r, _, fs in os.walk(d):
        for x in fs:
            try: t += os.path.getsize(os.path.join(r, x))
            except OSError: pass
    return t


def ram_gb():
    try:
        import ctypes
        class M(ctypes.Structure):
            _fields_ = [('l', ctypes.c_ulong), ('load', ctypes.c_ulong), ('total', ctypes.c_ulonglong)] + [('x%d' % i, ctypes.c_ulonglong) for i in range(6)]
        m = M(); m.l = ctypes.sizeof(M); ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m))
        return '%.1f GB' % (m.total / 2 ** 30)
    except Exception: return '?'


def main():
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    work = os.path.abspath(arg('work', os.getcwd()))
    scrub = scrubber(work)
    files = []
    files += glob.glob(os.path.join(work, 'logs', 'play', '*'))
    # the setup's own logs only: not hactool's (unpack_*, info_*, exefs, romfs, ...), which printed key values in older setups
    files += [f for f in glob.glob(os.path.join(work, 'logs', 'prepare', '*.log'))
              if os.path.basename(f).lower() in ('prepare.log', 'compile.log', 'compile_errors.log', 'actordb_run.log', 'link.log', 'lift.log', 'shaders.log', 'packs.log')]
    files += glob.glob(os.path.join(work, 'logs', 'prepare', 'actordb_run', '*.log'))
    for slot in glob.glob(os.path.join(work, 'logs', 'saves', '*')):
        files += [f for r in sorted(glob.glob(os.path.join(slot, '*')))[-3:] for f in glob.glob(os.path.join(r, '*'))]
    files += glob.glob(os.path.join(work, 'config', '*.ini')) + glob.glob(os.path.join(work, 'config', '*.txt'))
    files = [f for f in files if os.path.isfile(f) and f.lower().endswith(TEXT)]

    gpu = set()
    for f in files:
        if f.lower().endswith(('stdout.txt', 'stderr.txt')):
            for line in read_text(f).splitlines():
                if re.search(r'(?i)vulkan.*(device|gpu|driver)|deviceName|driverVersion', line): gpu.add(scrub(line.strip())[:200])
    ver = '?'
    p = os.path.join(here, 'VERSION.txt')                # the recomp's own version (not the game's 5.5.2)
    if os.path.isfile(p): ver = open(p, encoding='utf-8', errors='replace').read().strip()[:20] or '?'
    else:                                                # the dev tree: the version header
        h = os.path.join(here, 'games', 'splat2', 'splat2_version.h')
        m = os.path.isfile(h) and re.search(r'SPLAT2NRECOMP_VERSION\s+"([^"]+)"', open(h, encoding='utf-8', errors='replace').read())
        if m: ver = m.group(1) + ' (dev tree)'
    parts = {'game code (splat2_game.dll)': os.path.join(work, 'build', 'splat2', 'bin', 'splat2_game.dll'),
             'game data (dump\\romfs)': os.path.join(work, 'dump', 'romfs'),
             'Octo Expansion (dump\\dlc_romfs)': os.path.join(work, 'dump', 'dlc_romfs'),
             'shaders (cache\\vk_containers2)': os.path.join(work, 'cache', 'vk_containers2')}
    lines = ['Splat2nRecomp problem report', 'made: ' + datetime.datetime.now().strftime('%Y-%m-%d %H:%M'),
             'version: ' + ver, 'Windows: ' + platform.platform(), 'CPU: ' + (platform.processor() or '?') + ', %s logical' % os.cpu_count(),
             'RAM: ' + ram_gb(), 'run from RecompLauncher: ' + ('yes' if os.environ.get('RECOMPLAUNCHER_DATA') or work != here else 'no'), '',
             'game parts:']
    for k, p in parts.items():
        ok = os.path.isfile(p) or (os.path.isdir(p) and os.listdir(p))
        lines.append('  %s: %s' % (k, ('yes, %.1f MB' % ((os.path.getsize(p) if os.path.isfile(p) else size_of(p)) / 2 ** 20)) if ok else 'no'))
    lines += ['', 'graphics (from the logs):'] + ['  ' + g for g in sorted(gpu)[:12]] + ([] if gpu else ['  (no run logged yet)'])
    lines += ['', 'files in this report (your user name, folders, PC name and save names replaced by <user>, <home>, <pc>, <save N>):']
    lines += ['  ' + scrub(os.path.relpath(f, work)) for f in files]
    lines += ['', 'Not in this report: your saves, the game files, your keys, the shader cache, screenshots.',
              'Look the files over if you like (plain text), then attach the zip to your bug report.']

    out_dir = os.path.join(work, 'problem_reports'); os.makedirs(out_dir, exist_ok=True)
    out = os.path.join(out_dir, 'Splat2nRecomp-problem-report-%s.zip' % datetime.datetime.now().strftime('%Y-%m-%d_%H%M'))
    with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED) as z:
        z.writestr('summary.txt', '\n'.join(lines) + '\n')
        for f in files:
            try: z.writestr(scrub(os.path.relpath(f, work)).replace('\\', '/'), scrub(read_text(f)))
            except OSError as e: print('skipped', os.path.basename(f), e)
    print('problem report: %s (%d files, %.0f KB)' % (out, len(files), os.path.getsize(out) / 1024))
    if '--open' in sys.argv: os.startfile(out_dir)


if __name__ == '__main__':
    main()
