/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2PC offline battles (OFFLINE_BATTLES_PLAN.md): the game's own online modes, offline, with bots in place of people.
 *
 * Phase 0 (2026-12-17): jumped straight to scene 2 "Versus", the game runs a full Turf War offline with placeholder
 * players of its own ("Player1".."Player8"; 3 v 3 when jumped). They stand still: nothing drives them.
 *
 * How a player is driven (found 2026-12-17, version 5.5.2; logs/off0/*):
 *   - Player object (0x2FC8 bytes): +0x358 control type (0 = the pad drives it = the local player; placeholders 1 or 2),
 *     +0x35c player index, +0x748 position (copies +0x754, +0xeb0), +0x5d8 forward (aim) vector x y z, +0x5e8 its side
 *     vector, +0x498 stick block (x, y, magnitude x2; written by the input step), +0xef0 controller wrapper ([0] = the
 *     player). All component classes are the same for local and placeholder players.
 *   - The per-player input step 0x7100ff3994 (x0 = player) runs for EVERY player each frame. With +0x358 != 0 it skips
 *     the pad. The pad is ONE global controller: state = [[[0x7102cff5e8]]]; +0x10 = buttons held (game bits: A 0x1,
 *     B 0x2, ZL 0x4, X 0x8, ZR 0x20, L 0x2000, R 0x4000; stick-as-button bits too, e.g. up 0x100000); +0xa0 left
 *     stick x y; +0xa8 right stick x y (+x turns the aim toward -x: yaw = atan2(fx, fz) goes down).
 *   - So a bot = a placeholder whose input step runs with +0x358 = 0 and the bot's own buttons and sticks in the global
 *     controller state, both restored right after (the local player's input is untouched). The game's own movement,
 *     swimming, shooting and painting then run for it (verified: all 5 placeholders walk, logs/off0/ctl0).
 *   - Dead ends: copying +0x540/+0x558/+0x10c8, swapping the image global 0x7102d8ad68 (points to the local player),
 *     lending the local controller wrapper: no effect.
 *
 * Switches:
 *   SPLAT_OFFBAT_BOTS=1      every non-local player is a bot (brain v0 below).
 *   SPLAT_OFFBAT_DIAG=1      player list + positions every 300 frames (stdout "offbat:").
 *   SPLAT_OFFBAT_TEST=<f>    test aid: the local player's left stick held forward from frame f (hid_force_pad).
 *   SPLAT_OFFBAT_LDUMP=f1,f2 research: the local player object (and 0x1000 bytes of every pointee) at two frames
 *                            -> logs\offbat_local_<f>.bin.
 *   SPLAT_OFFBAT_WATCH=<field>,<off>,<len>,<frame> research: write watch on [[local + field] + off] (field 0 = the
 *                            player itself) -> logs\run\watch.log.
 *
 * Called from cheats.c's wrap of the player update 0x7101002410: offbat_player_tick(pl) before it,
 * offbat_player_after(pl) after it.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <windows.h>
#include "../../runtime/hostrt.h"

#define PLAYER_POS   0x748
#define PLAYER_FWD   0x5d8
#define PLAYER_CTL   0x358
#define PLAYER_SIZE  0x2FC8
#define INPUT_STEP   0x7100ff3994ull
#define CTRL_G       0x7102cff5e8ull
#define BTN_A  0x1u
#define BTN_B  0x2u
#define BTN_ZL 0x4u
#define BTN_ZR 0x20u
#define OB_MAX 16

static int g_init, g_diag, g_bots, g_test;
static long long g_last_report = -1;
static uint64_t g_local;
static void (*g_input_step)(Ctx *c);

typedef struct {
    uint64_t obj; long long first, last, n, steps;
    float p0[3];             /* where it was first seen (its spawn) */
    int team;                /* 0 = the local player's team, -1 unknown */
    /* brain */
    uint32_t rng; float goal[3]; long long goal_until, mode_until, check_at; int mode; float check_p[3];
    int stuck; int enemy; float aim_err;
} Ob;
static Ob g_ob[OB_MAX];
static int g_nob;

static long long frame_now(void) { long long nvn_front_frame_next(void); return nvn_front_frame_next(); }
static const float *pos_of(uint64_t pl) { return (const float *)(uintptr_t)(pl + PLAYER_POS); }
static uint64_t ctrl_state(void) {
    uint64_t p = *(volatile uint64_t *)(uintptr_t)CTRL_G; if (!p) return 0;
    uint64_t ct = *(volatile uint64_t *)(uintptr_t)p; if (!ct) return 0;
    return *(volatile uint64_t *)(uintptr_t)ct;
}
static uint32_t rnd(Ob *o) { o->rng = o->rng * 1664525u + 1013904223u; return o->rng >> 8; }
static float frand(Ob *o) { return (float)(rnd(o) & 0xffff) / 65535.0f; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static float wrap_pi(float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; return a; }

static Ob *ob_find(uint64_t pl) { for (int i = 0; i < g_nob; i++) if (g_ob[i].obj == pl) return &g_ob[i]; return NULL; }
static int team_of_spawn(const float *p0) {      /* the local player's team spawns next to it */
    Ob *l = ob_find(g_local); if (!l) return -1;
    float dx = p0[0] - l->p0[0], dz = p0[2] - l->p0[2];
    return dx * dx + dz * dz < 150.0f * 150.0f ? 0 : 1;
}
static int base_of(int team, float *out) {      /* a team's spawn (average of its players' first positions) */
    int n = 0; out[0] = out[1] = out[2] = 0;
    for (int i = 0; i < g_nob; i++) if (g_ob[i].team == team) { for (int k = 0; k < 3; k++) out[k] += g_ob[i].p0[k]; n++; }
    if (!n) return 0;
    for (int k = 0; k < 3; k++) out[k] /= (float)n;
    return 1;
}

/* ---- Brain v0 (2026-12-17): paint toward the enemy side, fight what is near, swim now and then ----
 * No map knowledge yet: goals are random points between the two bases; when stuck, a jump, then a new goal. */
enum { M_PAINT, M_SWIM };
static void brain(Ob *o, uint64_t pl, long long fr, float *lx, float *ly, float *rx, float *ry, uint32_t *btn) {
    const float *p = pos_of(pl);
    float home[3], away[3];
    *lx = *ly = *rx = *ry = 0; *btn = 0;
    if (!base_of(o->team, home) || !base_of(1 - o->team, away)) return;
    if (!o->rng) o->rng = (uint32_t)(pl >> 4) * 2654435761u + 1;
    float gx = o->goal[0] - p[0], gz = o->goal[2] - p[2];
    if (fr >= o->goal_until || gx * gx + gz * gz < 40.0f * 40.0f || o->stuck >= 2) {      /* a new goal */
        float t = 0.3f + 0.6f * frand(o), side = (frand(o) * 2 - 1) * 0.35f;
        float ax = away[0] - home[0], az = away[2] - home[2];
        o->goal[0] = home[0] + ax * t - az * side; o->goal[2] = home[2] + az * t + ax * side; o->goal[1] = p[1];
        o->goal_until = fr + 300 + (rnd(o) % 300); o->stuck = 0;
        gx = o->goal[0] - p[0]; gz = o->goal[2] - p[2];
    }
    uint32_t b = 0;
    if (fr >= o->check_at) {      /* stuck check every 45 frames */
        float mx = p[0] - o->check_p[0], mz = p[2] - o->check_p[2];
        if (o->check_at && mx * mx + mz * mz < 8.0f * 8.0f) { o->stuck++; b |= BTN_B; } else o->stuck = 0;
        memcpy(o->check_p, p, sizeof o->check_p); o->check_at = fr + 45;
    }
    float ex = 0, ez = 0, best = 140.0f * 140.0f; o->enemy = -1;      /* the nearest enemy in range */
    for (int i = 0; i < g_nob; i++) {
        if (g_ob[i].team == o->team || g_ob[i].team < 0 || fr - g_ob[i].last > 5) continue;
        const float *q = pos_of(g_ob[i].obj); float dx = q[0] - p[0], dz = q[2] - p[2], d = dx * dx + dz * dz;
        if (d < best && fabsf(q[1] - p[1]) < 60) { best = d; ex = dx; ez = dz; o->enemy = i; }
    }
    if (fr >= o->mode_until) {      /* paint-walk most of the time, swim (refill, speed) now and then */
        o->mode = (o->mode == M_PAINT) ? M_SWIM : M_PAINT;
        o->mode_until = fr + (o->mode == M_PAINT ? 240 + rnd(o) % 180 : 60 + rnd(o) % 40);
    }
    float dx = gx, dz = gz, fx, fz;      /* where to go, where to face */
    if (o->enemy >= 0) {
        fx = ex; fz = ez;
        float d = sqrtf(best), s = (fr / 50) & 1 ? 1.0f : -1.0f;      /* keep ~70 units away, strafe a little */
        dx = ex * (d - 70.0f) / d - ez * 0.5f * s; dz = ez * (d - 70.0f) / d + ex * 0.5f * s;
        b |= BTN_ZR;
    } else {
        fx = dx; fz = dz;
        b |= o->mode == M_SWIM ? BTN_ZL : BTN_ZR;
    }
    /* left stick: the world direction in the player's own frame (forward = +0x5d8; screen right = forward x up) */
    const float *f = (const float *)(uintptr_t)(pl + PLAYER_FWD);
    float fl = sqrtf(f[0] * f[0] + f[2] * f[2]), ux = fl > 1e-3f ? f[0] / fl : 0, uz = fl > 1e-3f ? f[2] / fl : 1;
    float dl = sqrtf(dx * dx + dz * dz);
    if (dl > 1e-3f) { dx /= dl; dz /= dl; *ly = dx * ux + dz * uz; *lx = dz * ux - dx * uz; }
    /* right stick: turn toward the facing goal (+x lowers yaw) */
    float err = wrap_pi(atan2f(fx, fz) - atan2f(ux, uz));
    o->aim_err = err;
    *rx = clampf(-err * 2.5f, -1.0f, 1.0f);
    *btn = b;
}

static void input_step_hook(Ctx *c) {
    uint64_t pl = c->x[0];
    Ob *o = ob_find(pl);
    if (o) o->steps++;
    uint64_t st;
    if (!g_bots || !o || !g_local || pl == g_local || o->team < 0 || !(st = ctrl_state())) { g_input_step(c); return; }
    float lx, ly, rx, ry; uint32_t btn;
    brain(o, pl, frame_now(), &lx, &ly, &rx, &ry, &btn);
    /* the bot's pad in the global controller state, only for this step */
    uint32_t sb = *(volatile uint32_t *)(uintptr_t)(st + 0x10); float ss[4]; memcpy(ss, (const void *)(uintptr_t)(st + 0xa0), sizeof ss);
    float bs[4] = {lx, ly, rx, ry};
    *(volatile uint32_t *)(uintptr_t)(st + 0x10) = btn; memcpy((void *)(uintptr_t)(st + 0xa0), bs, sizeof bs);
    volatile int32_t *ctl = (volatile int32_t *)(uintptr_t)(pl + PLAYER_CTL); int32_t ctl0 = *ctl;
    *ctl = 0;
    g_input_step(c);
    *ctl = ctl0;
    *(volatile uint32_t *)(uintptr_t)(st + 0x10) = sb; memcpy((void *)(uintptr_t)(st + 0xa0), ss, sizeof ss);
}

static void report(long long fr) {
    int live = 0;
    for (int i = 0; i < g_nob; i++) if (fr - g_ob[i].last < 5) live++;
    printf("offbat: frame %lld: %d players updating (%d seen)", fr, live, g_nob);
    for (int i = 0; i < g_nob; i++) {
        if (fr - g_ob[i].last >= 5) continue;
        const float *p = pos_of(g_ob[i].obj);
        printf(" | %s%llx t%d s%lld (%.0f %.0f %.0f) moved %.0f%s", g_ob[i].obj == g_local ? "*" : "", (unsigned long long)(g_ob[i].obj & 0xffffff), g_ob[i].team, g_ob[i].steps,
               p[0], p[1], p[2], fabsf(p[0] - g_ob[i].p0[0]) + fabsf(p[2] - g_ob[i].p0[2]), g_ob[i].enemy >= 0 ? " fighting" : "");
    }
    printf("%c", 10); fflush(stdout);
}

static void ldump(uint64_t pl, long long fr) {
    static long long f1 = -2, f2; if (f1 == -2) { f1 = -1; const char *e = getenv("SPLAT_OFFBAT_LDUMP"); if (e) sscanf(e, "%lld,%lld", &f1, &f2); }
    if (pl != g_local || (fr != f1 && fr != f2)) return;
    char nm[64]; snprintf(nm, sizeof nm, "logs\\offbat_local_%lld.bin", fr);
    FILE *f = fopen(nm, "wb"); if (!f) return;
    fwrite((const void *)(uintptr_t)pl, 1, PLAYER_SIZE, f);
    static char buf[0x1000];      /* then every pointee: u64 field offset, u64 address, 0x1000 bytes (zeros when unreadable) */
    for (int o = 0; o < PLAYER_SIZE; o += 8) {
        uint64_t q = *(const uint64_t *)(uintptr_t)(pl + o); MEMORY_BASIC_INFORMATION mi; memset(buf, 0, sizeof buf);
        if (q >= 0x10000 && !(q & 7) && VirtualQuery((const void *)(uintptr_t)q, &mi, sizeof mi) && mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            uint64_t end = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize; memcpy(buf, (const void *)(uintptr_t)q, (size_t)(end - q < sizeof buf ? end - q : sizeof buf)); }
        uint64_t h[2] = {(uint64_t)o, q}; fwrite(h, 8, 2, f); fwrite(buf, 1, sizeof buf, f);
    }
    fclose(f);
}

static void watch(uint64_t pl, long long fr) {
    static int fld = -2, wo, wl; static long long wf;
    if (fld == -2) { fld = -1; const char *e = getenv("SPLAT_OFFBAT_WATCH"); if (e) sscanf(e, "%i,%i,%i,%lld", &fld, &wo, &wl, &wf); }
    if (fld < 0 || pl != g_local || fr < wf) return;
    uint64_t q = fld ? *(const uint64_t *)(uintptr_t)(pl + fld) : pl;
    rt_watch_arm(q + (uint64_t)wo, (uint64_t)wl, 12);
    printf("offbat: frame %lld: watching %llx + 0x%x (player +0x%x)%c", fr, (unsigned long long)q, wo, fld, 10); fflush(stdout);
    fld = -1;
}

void offbat_player_tick(uint64_t pl) {
    if (!g_init) {
        g_init = 1;
        const char *e;
        g_diag = (e = getenv("SPLAT_OFFBAT_DIAG")) && atoi(e);
        g_bots = (e = getenv("SPLAT_OFFBAT_BOTS")) && atoi(e);
        g_test = (e = getenv("SPLAT_OFFBAT_TEST")) ? atoi(e) : 0;
        if (g_bots || g_diag) {
            g_input_step = rt_hook_direct(INPUT_STEP, input_step_hook);
            printf("offbat: bots %s, input step hook %s%c", g_bots ? "on" : "off", g_input_step ? "on" : "NOT available", 10); fflush(stdout);
            if (!g_input_step) g_bots = 0;
        }
    }
    if (!pl || !(g_bots || g_diag || g_test)) return;
    long long fr = frame_now();
    if (*(volatile int32_t *)(uintptr_t)(pl + PLAYER_CTL) == 0 && g_local != pl) {
        g_local = pl; g_nob = 0;      /* a new local player = a new scene: forget the old list */
        printf("offbat: frame %lld: local player %llx%c", fr, (unsigned long long)pl, 10); fflush(stdout);
    }
    Ob *o = ob_find(pl);
    if (!o) {
        if (g_nob == OB_MAX) return;
        o = &g_ob[g_nob++]; memset(o, 0, sizeof *o);
        o->obj = pl; o->first = fr; o->team = -1; o->enemy = -1;
        memcpy(o->p0, pos_of(pl), sizeof o->p0);
    }
    if (o->team < 0 && g_local) o->team = team_of_spawn(o->p0);
    o->last = fr; o->n++;
    if (g_test) { void hid_force_pad(int on, int lx, int ly, uint64_t buttons); static int on; if (fr >= g_test && !on) { on = 1; hid_force_pad(1, 0, 30000, 0); } }
    if (g_diag && fr / 300 != g_last_report / 300) { g_last_report = fr; report(fr); }
    ldump(pl, fr);
    watch(pl, fr);
}
void offbat_player_after(uint64_t pl) { (void)pl; }
