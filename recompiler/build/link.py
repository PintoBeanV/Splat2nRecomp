# SPDX-License-Identifier: GPL-3.0-or-later
# Link step (game-agnostic): lifted objects + runtime/game_shim.c -> <game>_game.dll, host sources -> <game>pc.exe.
# Port of the link part of ssbu-recomp tools/lifter/build.py (GPL-3.0), trimmed: MSVC link through clang, no nocrt,
# no SDL/Vulkan yet. The exe loads the DLL at run time (runtime/gamedll.c), so the two link independently.
#   python link.py --game splat2 --obj build/splat2/obj_O1 --gen build/splat2/gen --out build/splat2/bin
#                  --clang C:/llvm-9.0.0/bin/clang.exe [--host-only] [--compile-only]
import argparse, concurrent.futures, os, subprocess, sys, time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
RUNTIME = os.path.join(ROOT, 'runtime')
HOST_RUNTIME = ['hostrt.c', 'testing.c', 'input_glyph.c', 'nx_formats.c', 'gamedll.c', 'boot.c', 'hle_libc.c', 'hle_os.c', 'hle_time.c', 'os_threads.c', 'hle_fs.c', 'mods.c', 'hle_applet.c', 'hle_misc.c', 'hle_bcat.c', 'hle_audio.c', 'audio_out.c', 'hle_pl.c', 'hle_fontll.c', 'hle_hid.c', 'input_host.c',
                # NVN on Vulkan, ported from ssbu-recomp (runtime/nvn/README.md); the nvn_vk_*.c parts are #included by nvn_vk.c
                'nvn/nvn_gl.c', 'nvn/nvn_c4.c', 'nvn/nvn_c5.c', 'nvn/mx_translate.c', 'nvn/tex_decode.c', 'nvn/gfx_options.c',
                'nvn/nvn_vk.c', 'nvn/display.c', 'nvn/menu_stub.c', 'nvn/nvn_port.c', 'nvn/nvn_stub.c']
TABLE_MACROS = ['-Dfn_table=(*game_fn_table_p)', '-Dfn_table_count=(*game_fn_table_count_p)',
                '-Ddyn_syms=(*game_dyn_syms_p)', '-Ddyn_sym_count=(*game_dyn_sym_count_p)']


def newer(out, deps):
    return not os.path.exists(out) or os.path.getmtime(out) < max(os.path.getmtime(d) for d in deps)


def run(argv):
    r = subprocess.run(argv, capture_output=True, text=True, errors='replace')
    return r.returncode, (r.stdout + r.stderr)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--game', required=True)
    ap.add_argument('--obj', required=True)
    ap.add_argument('--gen', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--clang', required=True)
    ap.add_argument('--exe', default='', help='host exe file name (default <game>pc.exe)')
    ap.add_argument('--host-only', action='store_true')
    ap.add_argument('--compile-only', action='store_true', help='compile shim + host files, link nothing (quick check)')
    ap.add_argument('--dll-only', action='store_true', help='the game DLL only (a release ships the host exe built; prepare/splat2nrecomp_prepare.py)')
    ap.add_argument('--release', action='store_true', help='host exe for a release: -DRECOMP_RELEASE (no Mods, Testing tab, debug keys); use its own --out')
    ap.add_argument('--nocrt', action='store_true', help='with --dll-only: no Visual Studio / Windows SDK (runtime/nocrt + lld-link); a player PC')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    hobj = os.path.join(a.out, 'obj_host')
    os.makedirs(hobj, exist_ok=True)
    NVN = os.path.join(RUNTIME, 'nvn')
    headers = [os.path.join(RUNTIME, h) for h in os.listdir(RUNTIME) if h.endswith('.h')] + [os.path.abspath(__file__)]
    nvn_inc = [os.path.join(NVN, h) for h in os.listdir(NVN) if h.endswith('.h') or h.startswith('nvn_vk_') or h == 'loading_anim.c']
    dll = os.path.join(a.out, a.game + '_game.dll')
    exe = os.path.join(a.out, a.exe or a.game + 'pc.exe')
    rc = 0

    # 1. shim
    shim_obj = os.path.join(hobj, '_shim.obj')
    shim_src = os.path.join(RUNTIME, 'game_shim.c')
    if newer(shim_obj, [shim_src] + headers):
        nocrt_inc = ['-nostdlibinc', '-I', os.path.join(RUNTIME, 'nocrt', 'include')] if a.nocrt else []
        code, out = run([a.clang, '-c', '-O1', '-w', '-fno-strict-aliasing'] + nocrt_inc + ['-I', RUNTIME, '-I', a.gen, shim_src, '-o', shim_obj])
        if code:
            print('FAILED game_shim.c\n' + out[-3000:]); return 1

    if a.dll_only:      # only the shim (step 1) + the game DLL (step 3)
        gobjs = sorted(os.path.join(a.obj, n) for n in os.listdir(a.obj) if n.endswith('.obj')) + [shim_obj]
        if a.nocrt:      # the few C runtime pieces the game code calls (runtime/nocrt/nocrt.c); linked by lld-link, no default libs
            nocrt_src, nocrt_obj = os.path.join(RUNTIME, 'nocrt', 'nocrt.c'), os.path.join(hobj, '_nocrt.obj')
            if newer(nocrt_obj, [nocrt_src]):
                code, out = run([a.clang, '-c', '-O2', '-fno-builtin', '-nostdlibinc', nocrt_src, '-o', nocrt_obj])
                if code:
                    print('FAILED nocrt.c\n' + out[-3000:]); return 1
            gobjs.append(nocrt_obj)
            if not newer(dll, gobjs):
                print('%s is up to date' % os.path.basename(dll)); return 0
            rsp = os.path.join(hobj, 'dll_nocrt.rsp')
            with open(rsp, 'w') as f:
                f.write('\n'.join('"%s"' % o.replace('\\', '/') for o in gobjs))
            lld = os.path.join(os.path.dirname(a.clang), 'lld-link.exe')
            print('linking %s (no CRT) from %d objects...' % (os.path.basename(dll), len(gobjs)), flush=True)
            t0 = time.time()
            code, out = run([lld, '/DLL', '/NOENTRY', '/NODEFAULTLIB', '/OPT:REF', '/INCREMENTAL:NO', '/MACHINE:X64', '/OUT:' + dll, '@' + rsp])
            if code:
                print('FAILED to link the game DLL\n' + out[-4000:]); return 1
            print('linked %s: %.0f MB in %.0f s' % (os.path.basename(dll), os.path.getsize(dll) / 1048576.0, time.time() - t0))
            return 0
        if not newer(dll, gobjs):
            print('%s is up to date' % os.path.basename(dll)); return 0
        rsp = os.path.join(hobj, 'dll.rsp')
        with open(rsp, 'w') as f:
            f.write('\n'.join('"%s"' % o.replace('\\', '/') for o in gobjs))
        print('linking %s from %d objects (%.0f MB)...' % (os.path.basename(dll), len(gobjs), sum(os.path.getsize(o) for o in gobjs) / 1048576.0), flush=True)
        t0 = time.time()
        code, out = run([a.clang, '-shared', '@' + rsp, '-o', dll, '-Wl,/INCREMENTAL:NO', '-Wl,/OPT:REF'])
        if code:
            print('FAILED to link the game DLL\n' + out[-4000:]); return 1
        print('linked %s: %.0f MB in %.0f s' % (os.path.basename(dll), os.path.getsize(dll) / 1048576.0, time.time() - t0))
        return 0

    # 2. host objects
    game_dir = os.path.join(ROOT, 'games', a.game)
    # U1 options menu: menu.cpp + Dear ImGui (deps/imgui-1.91.9b, MIT) as C++14 when ImGui is there, else menu_stub.c
    IMGUI = os.path.join(ROOT, 'deps', 'imgui-1.91.9b')
    use_imgui = os.path.isfile(os.path.join(IMGUI, 'imgui.h'))
    host_list = [n for n in HOST_RUNTIME if not (use_imgui and n == 'nvn/menu_stub.c')]
    srcs = [os.path.join(RUNTIME, n) for n in host_list] + sorted(os.path.join(game_dir, n) for n in os.listdir(game_dir) if n.endswith('.c'))
    flags = ['-c', '-O1', '-g', '-Wall', '-fno-strict-aliasing', '-D_CRT_SECURE_NO_WARNINGS', '-I', RUNTIME, '-I', os.path.join(RUNTIME, 'nvn')] + TABLE_MACROS + (['-DRECOMP_RELEASE'] if a.release else [])
    vkh = os.path.join(os.path.dirname(RUNTIME), 'deps', 'Vulkan-Headers', 'include')   # tools/16_fetch_gfx_deps.ps1
    if os.path.isdir(vkh): flags += ['-I', vkh]
    jobs, objs = [], []
    for s in srcs:
        o = os.path.join(hobj, os.path.basename(s)[:-2] + '.obj')
        objs.append(o)
        if newer(o, [s] + headers + (nvn_inc if os.path.basename(os.path.dirname(os.path.normpath(s))) == 'nvn' else [])):
            jobs.append((s, o))
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        for (s, o), (code, out) in zip(jobs, pool.map(lambda j: run([a.clang] + flags + [j[0], '-o', j[1]]), jobs)):
            warn = [l for l in out.splitlines() if 'warning:' in l or 'error:' in l]
            if code:
                failed += 1
                print('FAILED %s\n%s' % (os.path.basename(s), out[-3000:]))
            elif warn:
                print('%s: %d warnings, first: %s' % (os.path.basename(s), len(warn), warn[0]))
    if use_imgui:   # (ssbu-recomp tools/lifter/build.py CXX_FLAGS)
        cxx = os.path.join(os.path.dirname(a.clang), 'clang++.exe')
        cxx_flags = ['-c', '-x', 'c++', '-std=c++14', '-O1', '-g', '-w', '-fno-exceptions', '-fno-rtti', '-D_CRT_SECURE_NO_WARNINGS',
                     '-DIMGUI_USER_CONFIG="menu_imconfig.h"', '-I', NVN, '-I', RUNTIME, '-I', IMGUI] + (['-DRECOMP_RELEASE'] if a.release else [])
        cjobs = []
        for s in [os.path.join(NVN, 'menu.cpp')] + [os.path.join(IMGUI, n) for n in ('imgui.cpp', 'imgui_draw.cpp', 'imgui_tables.cpp', 'imgui_widgets.cpp')]:
            o = os.path.join(hobj, os.path.splitext(os.path.basename(s))[0] + '_cpp.obj')
            objs.append(o)
            if newer(o, [s] + headers + nvn_inc):
                cjobs.append((s, o))
        with concurrent.futures.ThreadPoolExecutor(8) as pool:
            for (s, o), (code, out) in zip(cjobs, pool.map(lambda j: run([cxx] + cxx_flags + [j[0], '-o', j[1]]), cjobs)):
                if code:
                    failed += 1
                    print('FAILED %s\n%s' % (os.path.basename(s), out[-3000:]))
        jobs += cjobs
    # game C++ files (games/<game>/*.cpp: Direct2D screens such as the save picker)
    gcxx = os.path.join(os.path.dirname(a.clang), 'clang++.exe')
    gjobs = []
    for n in sorted(os.listdir(game_dir)):
        if not n.endswith('.cpp'): continue
        s = os.path.join(game_dir, n); o = os.path.join(hobj, n[:-4] + '_gcpp.obj')
        objs.append(o)
        if newer(o, [s] + headers): gjobs.append((s, o))
    gflags = ['-c', '-x', 'c++', '-std=c++14', '-O1', '-g', '-w', '-fno-exceptions', '-fno-rtti', '-D_CRT_SECURE_NO_WARNINGS', '-I', RUNTIME, '-I', NVN] + (['-DRECOMP_RELEASE'] if a.release else [])
    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        for (s, o), (code, out) in zip(gjobs, pool.map(lambda j: run([gcxx] + gflags + [j[0], '-o', j[1]]), gjobs)):
            if code:
                failed += 1
                print('FAILED %s\n%s' % (os.path.basename(s), out[-3000:]))
    jobs += gjobs
    print('host files: %d compiled, %d failed%s' % (len(jobs), failed, '' if use_imgui else ' (no deps/imgui-1.91.9b: menu off)'))
    if failed:
        return 1
    if a.compile_only:
        return 0

    # 3. game DLL
    if not a.host_only:
        gobjs = sorted(os.path.join(a.obj, n) for n in os.listdir(a.obj) if n.endswith('.obj')) + [shim_obj]
        if newer(dll, gobjs):
            rsp = os.path.join(hobj, 'dll.rsp')
            with open(rsp, 'w') as f:
                f.write('\n'.join('"%s"' % o.replace('\\', '/') for o in gobjs))
            print('linking %s from %d objects (%.0f MB)...' % (os.path.basename(dll), len(gobjs), sum(os.path.getsize(o) for o in gobjs) / 1048576.0))
            sys.stdout.flush()
            t0 = time.time()
            code, out = run([a.clang, '-shared', '@' + rsp, '-o', dll, '-Wl,/INCREMENTAL:NO', '-Wl,/OPT:REF'])
            if code:
                print('FAILED to link the game DLL\n' + out[-4000:]); return 1
            print('linked %s: %.0f MB in %.0f s' % (os.path.basename(dll), os.path.getsize(dll) / 1048576.0, time.time() - t0))
        else:
            print('%s is up to date' % os.path.basename(dll))

    # 4. host exe
    if newer(exe, objs):
        base = os.path.splitext(exe)[0]
        code, out = run([a.clang] + objs + ['-o', exe, '-Wl,/DEBUG', '-Wl,/PDB:' + base + '.pdb', '-Wl,/PDBALTPATH:%_PDB%', '-Wl,/MAP:' + base + '.map',
                                            '-Wl,/OPT:REF', '-Wl,/INCREMENTAL:NO', '-luser32', '-lbcrypt', '-lgdi32', '-lpsapi', '-lopengl32', '-lwinmm', '-lshell32', '-lole32', '-lgdiplus', '-ld2d1', '-ldwrite', '-lwindowscodecs', '-luuid'])
        if code:
            print('FAILED to link the exe\n' + out[-4000:]); return 1
        print('linked %s' % os.path.basename(exe))
    else:
        print('%s is up to date' % os.path.basename(exe))
    # 5. SDL3.dll next to the exe (input_host.c loads it at run time for gamepads; deps from tools/16)
    sdl = os.path.join(ROOT, 'deps', 'SDL3', 'lib', 'x64', 'SDL3.dll')
    if os.path.isfile(sdl) and newer(os.path.join(os.path.dirname(exe), 'SDL3.dll'), [sdl]):
        import shutil
        shutil.copy2(sdl, os.path.dirname(exe))
        print('copied SDL3.dll')
    # 6. input prompt glyphs (runtime/input_glyph.c): Kenney Input Prompts 1.5 (CC0) fonts + name maps, when the pack is there
    kp = os.path.join(ROOT, 'kenney_input-prompts_1.5')
    if os.path.isdir(kp):
        import shutil
        dst_root = os.path.join(os.path.dirname(exe), 'assets', 'kenney_input')
        n = 0
        for fam in ('Keyboard & Mouse', 'Xbox Series', 'PlayStation Series', 'Nintendo Switch'):
            src = os.path.join(kp, fam, 'Fonts')
            if not os.path.isdir(src):
                continue
            dst = os.path.join(dst_root, fam, 'Fonts')
            os.makedirs(dst, exist_ok=True)
            for f in os.listdir(src):
                if (f.endswith('.ttf') or f.endswith('_map.txt')) and newer(os.path.join(dst, f), [os.path.join(src, f)]):
                    shutil.copy2(os.path.join(src, f), dst); n += 1
            srcd = os.path.join(kp, fam, 'Double')          # 128 px PNGs: the game's own prompts (games/splat2/prompt_font.c)
            if os.path.isdir(srcd):
                dstd = os.path.join(dst_root, fam, 'Double')
                os.makedirs(dstd, exist_ok=True)
                for f in os.listdir(srcd):
                    if f.endswith('.png') and not f.endswith('_outline.png') and newer(os.path.join(dstd, f), [os.path.join(srcd, f)]):
                        shutil.copy2(os.path.join(srcd, f), dstd); n += 1
        lic = os.path.join(kp, 'License.txt')
        if os.path.isfile(lic) and newer(os.path.join(dst_root, 'License.txt'), [lic]):
            shutil.copy2(lic, dst_root); n += 1
        if n:
            print('copied %d input prompt files (Kenney, CC0)' % n)
    return rc


if __name__ == '__main__':
    sys.exit(main())
