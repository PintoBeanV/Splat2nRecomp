# SPDX-License-Identifier: GPL-3.0-or-later
# Splat2nRecomp recompiler/build/compile.py: compile lifted C (recomp.py `full` output) to objects, in parallel.
# Based on the compile step of OpenSmash-Ultimate/ssbu-recomp tools/lifter/build.py (GPL-3.0): same flags, largest
# files first, retry of failed files with fewer jobs (clang crashes without a message when it runs out of memory).
# Game-agnostic: everything comes from the command line.
#
#   python compile.py --gen <dir> --obj <dir> --clang <clang.exe> [--jobs 16] [--opt=-O1] [--log <file>]
#                     [--o0 c_01b2.c,c_01a2.c]   files kept at -O0 (huge functions clang optimises very slowly)
#
# Incremental: a file is recompiled when its .c is newer than its .obj, or when the runtime headers' CONTENT changed
# (2026-12-29: <obj>/headers.sha1; their dates change with every install of a new release, so dates made a player's
# update recompile all 571 files). An obj folder without headers.sha1 keeps its objects (they are newer than their .c).
import argparse
import hashlib
import concurrent.futures
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
RUNTIME = os.path.abspath(os.path.join(HERE, '..', '..', 'runtime'))
HEADERS = ['runtime.h', 'neon.h', 'fpexact.h']


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--gen', required=True)
    ap.add_argument('--obj', required=True)
    ap.add_argument('--clang', required=True)
    ap.add_argument('--jobs', type=int, default=16)
    ap.add_argument('--opt', default='-O1')
    ap.add_argument('--log', default=None)
    ap.add_argument('--force', action='store_true')
    ap.add_argument('--o0', default='', help='comma-separated files compiled at -O0 whatever --opt says')
    ap.add_argument('--o1', default='', help='comma-separated files compiled at -O1 whatever --opt says (a fixed list: the same code on every PC)')
    ap.add_argument('--timeout', type=int, default=0, help='seconds; a file that takes longer at --opt is compiled again at --fallback')
    ap.add_argument('--fallback', default='-O1', help='optimisation level for a file that hit --timeout')
    ap.add_argument('--nocrt', action='store_true', help='no Visual Studio / Windows SDK headers: runtime/nocrt/include (a player PC; same code)')
    a = ap.parse_args()
    os.makedirs(a.obj, exist_ok=True)
    logf = open(a.log, 'w', encoding='utf-8') if a.log else sys.stdout
    keep_o0 = set(x.strip() for x in a.o0.split(',') if x.strip())
    keep_o1 = set(x.strip() for x in a.o1.split(',') if x.strip()) - keep_o0
    flags = ['-c', a.opt, '-w', '-fno-strict-aliasing', '-I', RUNTIME, '-I', a.gen]
    if a.nocrt: flags[2:2] = ['-nostdlibinc', '-I', os.path.join(RUNTIME, 'nocrt', 'include')]      # after the -O (keep_o0 swaps it)
    hk = hashlib.sha1()
    hdirs = [(RUNTIME, HEADERS)]
    if a.nocrt:
        inc = os.path.join(RUNTIME, 'nocrt', 'include')
        hdirs.append((inc, sorted(n for n in os.listdir(inc) if n.endswith('.h'))))
    for d, names in hdirs:
        for h in names:
            hk.update(h.encode() + b'\0'); hk.update(open(os.path.join(d, h), 'rb').read())
    hkey = hk.hexdigest()
    stamp = os.path.join(a.obj, 'headers.sha1')
    old_key = open(stamp).read().strip() if os.path.isfile(stamp) else ''
    headers_changed = bool(old_key) and old_key != hkey
    if headers_changed: print('runtime headers changed: every file is compiled again', flush=True)
    if headers_changed:      # no old object may survive a failed compile (it would be trusted later)
        for n in os.listdir(a.obj):
            if n.endswith('.obj'): os.remove(os.path.join(a.obj, n))
    sources = sorted(n for n in os.listdir(a.gen) if n.endswith('.c'))
    todo = []
    for n in sources:
        obj = os.path.join(a.obj, n[:-2] + '.obj')
        if a.force or headers_changed or not os.path.exists(obj) or os.path.getmtime(obj) < os.path.getmtime(os.path.join(a.gen, n)):
            todo.append(n)
    todo.sort(key=lambda n: -os.path.getsize(os.path.join(a.gen, n)))
    print('sources: %d   to compile: %d   jobs: %d   %s' % (len(sources), len(todo), a.jobs, a.opt), flush=True)

    times = {}
    fallbacks = []

    def one(name):
        t = time.time()
        obj = os.path.join(a.obj, name[:-2] + '.obj')
        f = [('-O0' if name in keep_o0 else '-O1' if name in keep_o1 else x) if x == a.opt else x for x in flags]
        cmd = [a.clang] + f + [os.path.join(a.gen, name), '-o', obj]
        try:
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.timeout if a.timeout > 0 and a.opt in f else None)
        except subprocess.TimeoutExpired:      # 2026-11-27: a huge file at -O2: compiled at the fallback level instead
            fallbacks.append(name)
            f = [a.fallback if x == a.opt else x for x in f]
            r = subprocess.run([a.clang] + f + [os.path.join(a.gen, name), '-o', obj], capture_output=True, text=True)
        return name, r.returncode, (r.stderr or '')[-3000:], time.time() - t

    def run(names, jobs, label):
        failed = []
        with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
            futs = [pool.submit(one, n) for n in names]
            for i, fut in enumerate(concurrent.futures.as_completed(futs), 1):   # report as files finish, not in order
                name, code, err, secs = fut.result()
                times[name] = secs
                if code:
                    failed.append(name)
                    why = '' if err.strip() else ' (exit 0x%08X, no message: clang crashed, usually out of memory)' % (code & 0xffffffff)
                    logf.write('FAILED%s %s%s\n%s\n' % (label, name, why, err))
                    logf.flush()
                if i % 25 == 0 or i == len(names):
                    print('  %d/%d   %.0fs elapsed' % (i, len(names), time.time() - t0), flush=True)
        return failed

    t0 = time.time()
    failed = run(todo, a.jobs, '')
    for retry in (max(1, a.jobs // 4), 1):
        if failed and retry < a.jobs:
            print('retrying %d failed file(s) with %d job(s)' % (len(failed), retry), flush=True)
            failed = run(failed, retry, ' again')
    slow = sorted(times.items(), key=lambda kv: -kv[1])[:5]
    logf.write('slowest: %s\n' % ', '.join('%s %.0fs' % kv for kv in slow))
    print('compiled: %d   failed: %d   elapsed: %.0fs' % (len(todo) - len(failed), len(failed), time.time() - t0))
    print('slowest: %s' % ', '.join('%s %.0fs' % kv for kv in slow))
    if fallbacks:
        print('compiled at %s after the %d s time-out: %s' % (a.fallback, a.timeout, ', '.join(sorted(fallbacks))))
        logf.write('fallbacks: %s\n' % ', '.join(sorted(fallbacks)))
    if failed:
        print('failed: %s' % ', '.join(failed[:10]))
    with open(stamp, 'w') as f: f.write(hkey + '\n')      # failed files have no object: the next run compiles them
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
