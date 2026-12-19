/* Splat2nRecomp games/splat2/load_hold.c (2026-12-15, user: "extend the game's own loading screen state to cover shader
 * loading and other processes", PERF_PLAN step H)
 * The GAME's loading screen is kept up (its own layout and animation, nothing of ours drawn) while the render side still
 * has work it would otherwise do in the first gameplay frames: textures on the ahead-of-use list and shader jobs.
 * How the game ends a loading screen (decompiled, analysis/decomp):
 *   - Cmn::SceneLoadDispMgr (ctor 0x710015db7c, singleton at [0x7102d68d58]) is a state machine at +0x240: Sleep,
 *     DispLoading, MissionMissLoading, WorldAreaJumpLoading, LastBossStageJumpOctaLoading, TrainOctaLoading
 *     (0x710015dbd0). Each state's per-frame function (0x710015ddd8 ...) starts its layout on its first frame and, once the
 *     byte at this+0x290 is set, plays the layout out and goes back to Sleep (the train state: at once).
 *   - 0x710015e380 sets that byte (its only caller: the scene loader 0x71000b2620, on the SceneLoad thread, at the end of
 *     the load); the loader then waits for Sleep (0x710015e38c, 10 ms steps) before the scene's actors start.
 * So the hook waits INSIDE 0x710015e380, on the loader thread, before the byte is set: the main thread keeps running the
 * loading screen and the render thread keeps making textures ahead (loading frames get 25 ms each) while the workers
 * finish the shader jobs. Gameplay starts later instead of stuttering in its first frames.
 * Ends when nothing is pending, when no texture was made ahead for 250 ms (and no shader job is queued), when nothing moved for 1 s, or after SPLAT_LOAD_HOLD_MS (default 10000). While it waits, the
 * render side counts every frame as a loading frame (nvn_vk_load_hold: tex_ahead takes every kind, 25 ms a frame).
 * SPLAT_LOAD_HOLD=0: off (the game's function runs at once). Log: splat_loadhold lines (each hold) + an exit summary. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <windows.h>
#include "hostrt.h"

#define LOAD_END 0x710015e380ull
int nvn_vk_load_work(int *tex, int *jobs);
void nvn_vk_load_hold(int on);
long long nvn_vk_load_taken(void);
static int g_lh_max_ms = 10000;
static LONG64 g_lh_n, g_lh_held, g_lh_ms, g_lh_max, g_lh_timeouts;

static void lh_end(Ctx *c) {
    LARGE_INTEGER f, t0, t;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    int tex0 = 0, jobs0 = 0, n = nvn_vk_load_work(&tex0, &jobs0), tex = tex0, jobs = jobs0;
    long long taken0 = nvn_vk_load_taken(), last = taken0;
    double ms = 0, moved = 0;
    const char *why = "nothing pending";
    g_lh_n++;
    if (n > 0) nvn_vk_load_hold(1);
    while (n > 0) {
        Sleep(10);
        QueryPerformanceCounter(&t); ms = (double)(t.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
        n = nvn_vk_load_work(&tex, &jobs);
        long long tk_ = nvn_vk_load_taken();
        if (tk_ != last) { last = tk_; moved = ms; }
        if (n <= 0) { why = "all done"; break; }
        /* the game makes a few textures every frame (a trickle that never ends): done when no texture was made ahead for
         * 250 ms and no shader job is queued */
        if (!jobs && ms - moved > 250) { why = "textures drained"; break; }
        if (ms - moved > 1000) { why = "no progress for 1 s"; g_lh_timeouts++; break; }
        if (ms > g_lh_max_ms) { why = "time limit"; g_lh_timeouts++; break; }
    }
    nvn_vk_load_hold(0);
    if (ms > 0) {
        g_lh_held++; g_lh_ms += (LONG64)ms; if ((LONG64)ms > g_lh_max) g_lh_max = (LONG64)ms;
        printf("splat_loadhold: the game's loading screen kept %.0f ms: %d textures + %d shader jobs pending at its end, %lld textures made meanwhile, %d + %d left (%s)\n",
               ms, tex0, jobs0, nvn_vk_load_taken() - taken0, tex, jobs, why);
    }
    c->x[8] = 1; wr8(c->x[0] + 0x290, 1);      /* the game's function: strb w8=1, [x0, #0x290]; ret (12 bytes, no prologue to hook: replaced) */
}
static void lh_report(const char *dir) {
    (void)dir;
    printf("splat_loadhold: %lld loading screens ended, %lld kept longer: %lld ms in all, longest %lld ms, %lld stopped early\n",
           (long long)g_lh_n, (long long)g_lh_held, (long long)g_lh_ms, (long long)g_lh_max, (long long)g_lh_timeouts);
}
void splat2_load_hold_init(void) {
    const char *e = getenv("SPLAT_LOAD_HOLD");
    if (e && *e == '0') { printf("splat_loadhold: off (SPLAT_LOAD_HOLD=0)\n"); return; }
    const char *m = getenv("SPLAT_LOAD_HOLD_MS"); if (m && atoi(m) > 0) g_lh_max_ms = atoi(m);
    if (!rt_replace_direct(LOAD_END, lh_end)) { printf("splat_loadhold: NOT on (function %llx not found)\n", (unsigned long long)LOAD_END); return; }
    printf("splat_loadhold: on (the game's loading screen stays until textures + shader jobs are done, at most %d ms; SPLAT_LOAD_HOLD=0 = off)\n", g_lh_max_ms);
    rt_at_exit(lh_report);
}
