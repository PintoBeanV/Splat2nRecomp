/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp offline battles (OFFLINE_BATTLES_PLAN.md): the game's own online modes, offline, with bots in place of people.
 *
 * Phase 0 (2026-12-17): jumped straight to scene 2 "Versus", the game runs a full Turf War offline with placeholder
 * players of its own ("Player1".."Player8"; 3 v 3 when jumped). They stand still: nothing drives them.
 *
 * How a player is driven (found 2026-12-17, version 5.5.2; logs/off0/...):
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
#include "offbat_nav.h"
#include "offbat_debug.h"

#define PLAYER_POS   0x748
#define PLAYER_FWD   0x5d8
#define PLAYER_AIMC  0x11e8      /* aim component: +0x284 aim direction */
#define PLAYER_CTL   0x358
#define PLAYER_SIZE  0x2FC8
#define PLAYER_INK   0xF80     /* ink tank object (cheats.c): +0 its player, +48 fill (obfuscated), +52 / +60 plain copies 0..1 */
#define INPUT_STEP   0x7100ff3994ull
#define CTRL_G       0x7102cff5e8ull
#define BTN_A  0x1u
#define BTN_B  0x2u
#define BTN_ZL 0x4u
#define BTN_ZR 0x20u
#define BTN_R  0x4000u      /* sub weapon (hold = aim guide, release = throw) */
#define OB_MAX 16
#define TURN_RATE 0.10f      /* radians a frame (~6 degrees) */

static int g_init, g_diag, g_bots, g_test, g_diag_every = 300;
static long long g_last_report = -1;
static uint64_t g_local;
static void (*g_input_step)(Ctx *c);
/* Button queries outside the input step: "held" 0x710107bbc4 and "pressed this frame" 0x710107bc24 (x0 = an object whose
 * [0] is the player, x1 = key whose low 6 bits are the game bit number) return 0 at once for a player whose +0x358 != 0.
 * One-shot actions (the special: right-stick click, game bit 6 = 0x40) are asked here, so a bot answers from its own pad. */
#define BTN_HELD_Q   0x710107bbc4ull
#define BTN_TRIG_Q   0x710107bc24ull
static void (*g_pad_held)(Ctx *c), (*g_pad_trig)(Ctx *c);      /* the game's tests on the pad: 0x71000d5d28 / 0x71000d5d58 */

typedef struct {
    uint64_t obj; long long first, last, n, steps;
    float p0[3];             /* where it was first seen (its spawn) */
    int team;                /* 0 = the local player's team, -1 unknown */
    /* brain */
    uint32_t rng; float goal[3]; long long goal_until, mode_until, check_at; int mode; float check_p[3];
    int stuck; int enemy; float aim_err; float best_gd; int no_prog; int tries, replan; float esc_dir[2]; float esc_to[3]; int esc_back;
    float prev_p[3]; long long prev_fr; uint32_t prev_btn, held, trig, hcnt[32], lastblk[0x28]; float sp_y0, sp_ymax; long long sp_deaths0;
    long long ret_cool, sp_ready_at, sp_press_at, sp_check_at, sp_busy_until; float last_dmg; int32_t sp_pts0; int sp_mode; uint32_t sp_btn; long long sp_pulse_until; int ctl_keep; int32_t ctl_saved; float gauge, gauge_prev, ey_s; int wid, wcls, chg, volley, zr_held; float wr; long long roll_at, flick_at, zr_from, zr_wait_until, shield_until, hurt_at; int sp_req; long long sp_active_until, sp_drain_at; float climb_to[3]; float det[10][3]; int ndet, idet; long long det_wp_at;
    float dbg_ey, dbg_d, dbg_fy; long long react_until; int last_enemy; float anoise, anoise_t; long long anoise_at;
    long long fight_goal_at, fstall_at, fnav_until; float fstall_p[3]; int fside, fstalls; float spin;
    float aoff, aoff_t, apitch; long long aoff_at;
    float cam; int cam_ok; float cam_p[3]; float cam_sx, cam_sy; long long cam_fr;      /* the stick's frame, measured */ float trail[16][3]; int ntrail; long long trail_at;
    int nav_last;            /* walk graph: its previous node (sampling) */
    int ring[8]; float ring_y[8]; int nring; float last_p[3];      /* its last sampled nodes (fall detection) */
    int goal_node, path[8], npath; long long path_at; int via_a, via_b; int explore;
    long long n_esc, n_ret, n_clb, mode_frames[OBD_MODES];      /* debug window counters */
    float last_stick, mv[2], blk_p[3]; long long cam_upd; int was_down, still_n; long long deaths, down_frames, n_regoal; int blk_run, los; int sub_hold; long long sub_cool, sub_check_at, n_sub; float sub_cost, sub_ink0, sub_dir[2], sub_pitch; long long n_unstick; long long n_near, n_mid; long long corner_until, n_reroute; long long n_nolos; long long blk_frames, brain_frames, fight_since, fight_cool;
} Ob;
static Ob g_ob[OB_MAX];
static volatile LONG g_climbs, g_climbs_up, g_details;      /* diag counters */
static int g_spectating;
static float g_perch[3]; static int g_perch_ok;      /* SPLAT_OFFBAT_PERCH test aid */      /* the camera follows a bot (debug window / SPLAT_OFFBAT_VIEW): the local player is parked */
static volatile LONG g_subs;      /* sub weapons thrown (all bots) */
static volatile LONG g_mu_wraps;
void nvn_front_shot_step(int step);      /* runtime/nvn (SSBU_SHOT_STEPS): a screenshot at the next present */
static int g_specials_on;      /* bots use their special (default on; SPLAT_OFFBAT_SPECIALS=0 off) */
static int g_sp_research;      /* SPLAT_OFFBAT_SPECIALS=2: the old E071 pad-emulation research (button query + main update hooks) */
/* E071 solved 2026-12-19: the special is not read from the pad by the player. RS goes controller 0 -> remapper 0x71003e7418
 * (pad bit 0x40 -> action bit 0x2000) -> button-event detector 0x71019bcc20 -> the HUD's special panel (0x710130df90 sets
 * panel +0x5f0) -> HUD update 0x7100a0a70c calls 0x7101011c7c(local player) = player +0x4f0 = 1 ("special requested").
 * The player state update 0x7100ff3994 starts the special (0x7101012f14) when +0x4f0 is set and the REAL gauge
 * 0x71000c04e8(player + 0x11a8) (stored encoded; 0..1: fills while painting, drops ~25 % at a splat) is >= 1. The
 * [player + 0x1000] + 0x30 points and the +0x11C4 flag below are NOT the gauge. Only the local player ever gets the
 * request, so bots set +0x4f0 themselves (after their input step). */
#define SP_REQ_OFF   0x4f0
#define SP_GAUGE_FN  0x71000c04e8ull
static volatile LONG g_specials, g_specials_ok, g_retreats, g_ownswim, g_dmg_pos, g_dmg_heal, g_dmg_n; static float g_dmg_max;
#define BTN_SPECIAL 0x40u      /* right-stick click (game bit 6) */
/* Special: points = [player + 0x1000] + 0x30 (drain while the special runs); player + 0x11C4 = 1 when ready (set by the
 * gauge update 0x7101002410 when points / needed >= 1; found 2026-12-18). Not damage: [player + 0xF58] + 0xB8 (0 or ~65, never
 * heals; checked over a match). The special starts outside the input step and only for a pad-driven player: see
 * input_step_hook (control type kept 0 for 3 frames after the press). */
/* player + 0x10C9 = 1 while it cannot act: splatted (until the respawn), the match intro and end (found 2026-12-18 by a
 * scan: the stick is ignored meanwhile; each run ends with the jump back to spawn) */
static int is_down(uint64_t pl) { return *(const uint8_t *)(uintptr_t)(pl + 0x10C9) != 0; }
static float sp_ready(uint64_t pl) { return *(const uint8_t *)(uintptr_t)(pl + 0x11C4) ? 1.0f : 0.0f; }
static int32_t sp_points(uint64_t pl) { uint64_t c = *(const uint64_t *)(uintptr_t)(pl + 0x1000); return c ? *(const int32_t *)(uintptr_t)(c + 0x30) : -1; }
static float dmg_of(uint64_t pl) { uint64_t c = *(const uint64_t *)(uintptr_t)(pl + 0xF58); return c ? *(const float *)(uintptr_t)(c + 0xB8) : 0; }
static int g_nob;

static long long frame_now(void) { long long nvn_front_frame_next(void); return nvn_front_frame_next(); }
static const float *pos_of(uint64_t pl) { return (const float *)(uintptr_t)(pl + PLAYER_POS); }
static float ink_of(uint64_t pl) {      /* 0..1, -1 = unknown */
    uint64_t t = *(volatile uint64_t *)(uintptr_t)(pl + PLAYER_INK);
    if (!t || *(volatile uint64_t *)(uintptr_t)t != pl) return -1;
    /* +52 and +60 are both 0..1, but in fights +52 stops at 0.32 while +60 goes on down to 0: the lower one is the ink */
    float a = *(volatile float *)(uintptr_t)(t + 52), b = *(volatile float *)(uintptr_t)(t + 60);
    return a < b ? a : b;
}
static uint64_t ctrl_state(void) {
    uint64_t p = *(volatile uint64_t *)(uintptr_t)CTRL_G; if (!p) return 0;
    uint64_t ct = *(volatile uint64_t *)(uintptr_t)p; if (!ct) return 0;
    return *(volatile uint64_t *)(uintptr_t)ct;
}
/* the per-controller pad blocks the merged one (ctrl_state) is built from (0x7101964bfc): [[0x7102cff5b8]] +0x340 list
 * (+0x338 count) and +0x350; the special reads one of these, not the merged block (E071) */
static int ctrl_blocks(uint64_t *out, int max) {
    uint64_t g = *(volatile uint64_t *)(uintptr_t)0x7102cff5b8ull; if (!g) return 0;
    uint64_t m = *(volatile uint64_t *)(uintptr_t)g; if (!m) return 0;
    int n = 0; uint32_t cnt = *(volatile uint32_t *)(uintptr_t)(m + 0x338); uint64_t lst = *(volatile uint64_t *)(uintptr_t)(m + 0x340);
    for (uint32_t i = 0; lst && i < cnt && i < 9 && n < max; i++) { uint64_t b = *(volatile uint64_t *)(uintptr_t)(lst + 8 * i); if (b) out[n++] = b; }
    uint64_t b = *(volatile uint64_t *)(uintptr_t)(m + 0x350); if (b && n < max) { b = *(volatile uint64_t *)(uintptr_t)b; if (b) out[n++] = b; }
    return n;
}
static uint32_t rnd(Ob *o) { o->rng = o->rng * 1664525u + 1013904223u; return o->rng >> 8; }
static float frand(Ob *o) { return (float)(rnd(o) & 0xffff) / 65535.0f; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static float wrap_pi(float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; return a; }

static Ob *ob_find(uint64_t pl) { for (int i = 0; i < g_nob; i++) if (g_ob[i].obj == pl) return &g_ob[i]; return NULL; }
static int g_skill_ally = 5, g_skill_enemy = 5;      /* Options > GAME (game.ini) or SPLAT_OFFBAT_ALLY_SKILL / _ENEMY_SKILL */
static int skill_of(const Ob *o) { const Ob *l = g_local ? ob_find(g_local) : NULL; return (l && l->team == o->team) ? g_skill_ally : g_skill_enemy; }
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

/* ---- Brain v1 (2026-12-18): walk graph navigation (offbat_nav.c), fight what is near, swim now and then ----
 * Goals are known cells on the far side of the stage (A* over ways players really took), or, a quarter of the time and
 * while the graph is small, a straight run to a random point (exploring: that is how the graph grows). Stuck on a way:
 * the way is marked bad, a jump, a new goal. */
enum { M_PAINT, M_SWIM, M_CLIMB_INK, M_CLIMB_SWIM, M_ESCAPE, M_REFILL, M_SPIN, M_DETAIL, M_RETREAT };
static float frand(Ob *o);
/* Escape: back to the newest trail point at least 40 away (it walked there, so the way is open); a random direction
 * when it has no such point. ~2 s at most. */
static void start_escape(Ob *o, const float *p, long long fr) {
    o->esc_back = 0;
    int have = o->ntrail < 16 ? o->ntrail : 16;
    for (int k = 1; k <= have; k++) {
        const float *t = o->trail[(o->ntrail - k) & 15]; float ex = t[0] - p[0], ez = t[2] - p[2];
        if (ex * ex + ez * ez >= 40.0f * 40.0f) { memcpy(o->esc_to, t, sizeof o->esc_to); o->esc_back = 1; break; }
    }
    if (!o->esc_back) { float a = frand(o) * 6.2831853f; o->esc_dir[0] = sinf(a); o->esc_dir[1] = cosf(a); }
    o->mode = M_ESCAPE; o->mode_until = fr + 120; o->n_esc++;
}
typedef struct { float home[3], ax, az, len2, tmin, tmax, lmin, lmax; } Side;      /* l = across the axis, units */
static int in_play(const float *q, void *u) {      /* 0.1 .. 0.8 of the way from home to the enemy base (not into a spawn) */
    const Side *s = u; float t = ((q[0] - s->home[0]) * s->ax + (q[2] - s->home[2]) * s->az) / s->len2;
    float l = ((q[0] - s->home[0]) * s->az - (q[2] - s->home[2]) * s->ax) / sqrtf(s->len2);
    return t > s->tmin && t < s->tmax && l >= s->lmin && l <= s->lmax;
}
/* Paint map (influence map): what each team has painted, as the bots know it. A firing bot marks the cells 20..60
 * ahead of its aim for its team and takes them from the other team. Goals go where its team has not painted. */
#define PM_N 64
#define PM_CELL 32.0f
static float g_pm[2][PM_N][PM_N];
static int pm_idx(float v) { int i = (int)floorf(v / PM_CELL) + PM_N / 2; return i < 0 ? 0 : i >= PM_N ? PM_N - 1 : i; }
static void pm_paint(int team, const float *p, float fx, float fz) {
    if (team < 0 || team > 1) return;
    float l = sqrtf(fx * fx + fz * fz); if (l < 1e-3f) return; fx /= l; fz /= l;
    for (float d = 20.0f; d <= 60.0f; d += 20.0f) {
        int i = pm_idx(p[0] + fx * d), j = pm_idx(p[2] + fz * d);
        g_pm[team][i][j] += (1.0f - g_pm[team][i][j]) * 0.08f; g_pm[1 - team][i][j] *= 0.92f;
    }
}
static float pm_want(int team, const float *q) {      /* 0 = ours already .. 2 = the enemy's */
    int i = pm_idx(q[0]), j = pm_idx(q[2]);
    return (1.0f - g_pm[team][i][j]) + g_pm[1 - team][i][j];
}
static float pm_want_area(int team, const float *q) {      /* the 3 x 3 cells around q (96 units): big blank areas score high */
    float sum = 0; for (int di = -1; di <= 1; di++) for (int dj = -1; dj <= 1; dj++) { float r[3] = {q[0] + di * PM_CELL, q[1], q[2] + dj * PM_CELL}; sum += pm_want(team, r); }
    return sum / 9.0f;
}
static void pm_reset(void) { memset(g_pm, 0, sizeof g_pm); }
float offbat_pm_get(int team, int i, int j) { return (team < 0 || team > 1 || i < 0 || i >= PM_N || j < 0 || j >= PM_N) ? 0 : g_pm[team][i][j]; }

/* Pitch to hit a target dy above (negative = below) at horizontal distance d: at its body (~6 up from the feet), plus a
 * little lift for the ink's drop over distance (shots arc down); as the aim's y (sine of the angle). */
/* line of fire over the learned ground: from its gun (p, +8) to the enemy's body (q, +8), is any known floor in between
 * higher than the line (the edge of a ledge it stands below)? Unknown ground counts as open. */
static int los_clear(const float *p, const float *q) {
    float hx = q[0] - p[0], hz = q[2] - p[2], hd = sqrtf(hx * hx + hz * hz);
    if (hd < 45.0f) return 1;      /* close: always worth a shot */
    for (int k = 1; k < 10; k++) {
        float t = k / 10.0f, r[3] = {p[0] + hx * t, 0, p[2] + hz * t};
        if (hd * t < 20.0f || hd * (1 - t) < 20.0f) continue;      /* its own ground / the enemy's own ground */
        float ly = p[1] + 8.0f + (q[1] - p[1]) * t;
        if (nav_floor_in(r, ly + 3.0f, ly + 25.0f)) return 0;      /* ground just above the line: a ledge edge (higher = a bridge) */
    }
    return 1;
}
static float pitch_to(float dy, float d) {
    float a = atan2f(dy + 1.0f, d) + (d > 95.0f ? (d - 95.0f) * 0.0008f : 0.0f);      /* at its body; a little lob only at the edge of range
                                                                                  * (2026-12-19: past 70 x0.0015 overshot: user saw skill-10 bots aim above him) */
    a = clampf(a, -1.0f, 1.0f);
    return sinf(a);
}

static float crowd(const Ob *o, const float *q, long long fr) {      /* 1 per teammate (or its goal) within 140 of q */
    float c = 0;
    for (int i = 0; i < g_nob; i++) {
        const Ob *m = &g_ob[i]; if (m == o || m->team != o->team || fr - m->last > 5) continue;
        const float *mp = pos_of(m->obj); float dx = mp[0] - q[0], dz = mp[2] - q[2];
        if (dx * dx + dz * dz < 140.0f * 140.0f) c += 1.0f;
        if (m->obj != g_local) { dx = m->goal[0] - q[0]; dz = m->goal[2] - q[2]; if (dx * dx + dz * dz < 140.0f * 140.0f) c += 1.0f; }
    }
    return c;
}
static int pick_spread(Ob *o, const Side *sd, long long fr) {      /* a few tries in the area: the least crowded one */
    int best = -1; float bc = 1e9f;
    for (int k = 0; k < 5; k++) { int c = nav_random(&o->rng, in_play, (void *)sd); if (c < 0) continue; float q[3]; nav_pos(c, q); float cr = crowd(o, q, fr) + frand(o) * 0.5f; if (cr < bc) { bc = cr; best = c; } }
    return best;
}
static void new_goal(Ob *o, const float *p, const float *home, const float *away, long long fr) {
    float ax = away[0] - home[0], az = away[2] - home[2];
    Side sd = {{home[0], home[1], home[2]}, ax, az, ax * ax + az * az + 1e-3f, 0.1f, 0.7f, -1e9f, 1e9f};
    /* lanes: teammates keep to different sides most of the time (so they don't move as a pack) */
    int lane = 0, mates = 0;
    for (int i = 0; i < g_nob; i++) if (g_ob[i].team == o->team && g_ob[i].obj != g_local) { if (&g_ob[i] < o) lane++; mates++; }
    Side wide = sd;
    if (mates >= 2 && frand(o) < 0.85f) {
        if (mates == 2) { if (lane == 0) sd.lmax = -20.0f; else sd.lmin = 20.0f; }
        else { if (lane == 0) sd.lmax = -60.0f; else if (lane == mates - 1) sd.lmin = 60.0f; else { sd.lmin = -120.0f; sd.lmax = 120.0f; } }
    }
    float tp = ((p[0] - home[0]) * ax + (p[2] - home[2]) * az) / sd.len2;      /* where it is now */
    if (o->stuck >= 2) { if (tp > 0.45f) sd.tmax = tp - 0.15f; else sd.tmin = tp + 0.15f; }      /* stuck: back the other way */
    o->goal_node = -1; o->npath = 0; o->path_at = 0; o->via_a = o->via_b = -1;
    o->explore = nav_count() < 300 || frand(o) < 0.05f;
    if (!o->explore) {
        int g = -1; float r = frand(o);
        if (o->stuck < 2 && r < 0.07f) {      /* hunt (rarely): the node under the nearest live enemy */
            float bd = 1e30f; const float *bq = NULL;
            for (int i = 0; i < g_nob; i++) {
                if (g_ob[i].team == o->team || g_ob[i].team < 0 || fr - g_ob[i].last > 5) continue;
                const float *q = pos_of(g_ob[i].obj); if (fabsf(q[0]) > 2000 || fabsf(q[2]) > 2000) continue;      /* dead: parked */
                float dx = q[0] - p[0], dz = q[2] - p[2], d = dx * dx + dz * dz; if (d < bd) { bd = d; bq = q; }
            }
            for (int i = 0; bq && i < g_nob; i++) {      /* a teammate nearer to it hunts it: not this one */
                if (&g_ob[i] == o || g_ob[i].team != o->team || g_ob[i].obj == g_local || fr - g_ob[i].last > 5) continue;
                const float *m = pos_of(g_ob[i].obj); float dx = bq[0] - m[0], dz = bq[2] - m[2];
                if (dx * dx + dz * dz < bd) bq = NULL;
            }
            if (bq) g = nav_node_at(bq);
        } else if (o->stuck < 2 && r < 0.55f) {      /* the contested middle */
            Side m = sd; m.tmin = 0.35f; m.tmax = 0.65f; g = pick_spread(o, &m, fr);
        }
        long long age = fr - o->first;
        if (g < 0 && o->stuck < 2 && age < 1800) {      /* opening: push the middle */
            Side m = sd; m.tmin = 0.35f; m.tmax = 0.6f; g = pick_spread(o, &m, fr);
        }
        if (g < 0) {      /* utility: the best of a few reachable spots: unpainted (or the enemy's) near, over far */
            float bs = -1e9f; int late = age > 9000;
            for (int k = 0; k < (late ? 16 : 10); k++) {
                int c = nav_random(&o->rng, in_play, &sd); if (c < 0) continue;
                float q[3]; nav_pos(c, q); float ddx = q[0] - p[0], ddz = q[2] - p[2];
                float sc = (0.4f * pm_want(o->team, q) + 0.6f * pm_want_area(o->team, q)) * (nav_ink(c) ? 1.0f : 0.1f) * (late ? 3.0f : 1.5f) - sqrtf(ddx * ddx + ddz * ddz) / 400.0f + frand(o) * 0.3f - 0.6f * crowd(o, q, fr);
                if (sc > bs) { bs = sc; g = c; }
            }
        }
        if (g < 0) g = nav_random(&o->rng, in_play, &wide);
        if (g >= 0) { o->goal_node = g; nav_pos(g, o->goal); }
        else o->explore = 1;
    }
    if (o->explore) {
        float t = sd.tmin + (sd.tmax - sd.tmin) * frand(o), side = (frand(o) * 2 - 1) * 0.5f;
        o->goal[0] = home[0] + ax * t - az * side; o->goal[2] = home[2] + az * t + ax * side; o->goal[1] = p[1];
    }
    o->goal_until = fr + 360 + (rnd(o) % 360); o->stuck = 0; o->best_gd = 0; o->no_prog = 0;
    if (o->mode != M_ESCAPE) o->tries = 0;
}
/* Detail painting: a lawn-mower pattern over a small patch ahead: 5 rows 14 apart, 60 long, only over inkable floor at
 * about its own height. Returns 0 if too little of it is inkable. */
static int plan_detail(Ob *o, const float *p, float ax, float az) {
    float l = sqrtf(ax * ax + az * az); if (l < 1e-3f) { float a = frand(o) * 6.2831853f; ax = sinf(a); az = cosf(a); l = 1; }
    ax /= l; az /= l; float px = -az, pz = ax; o->ndet = 0; o->idet = 0;
    for (int k = 0; k < 5; k++) {
        float off = (float)(k - 2) * 14.0f;
        for (int e = 0; e < 2; e++) {
            float along = ((k & 1) ? (e ? 0.0f : 60.0f) : (e ? 60.0f : 0.0f)) + 6.0f;
            float q[3] = {p[0] + ax * along + px * off, p[1], p[2] + az * along + pz * off};
            int n = nav_node_at(q); float np[3];
            if (n < 0 || !nav_ink(n)) continue;
            nav_pos(n, np); if (fabsf(np[1] - p[1]) > 8.0f) continue;
            memcpy(o->det[o->ndet++], q, sizeof q);
        }
    }
    return o->ndet >= 6;
}
/* Weapon classes (Phase 4, 2026-12-19; playstyles: OFFLINE_BATTLES_PLAN.md Phase 4). The player object keeps its main
 * weapon id at +0x448 (found by giving each slot a known main). Range = WeaponInfo_Main "Range" (the matchmaking range;
 * variants share their family's); the bot fires from 0.88 x that (110 for the Splattershot, 125, as tuned). */
#define PL_MAIN_ID 0x448
enum { W_SHOOTER, W_BLASTER, W_ROLLER, W_BRUSH, W_CHARGER, W_SLOSHER, W_SPLATLING, W_DUALIES, W_BRELLA };
static const short g_wrange[][2] = {
    {0, 80}, {10, 110}, {20, 117}, {30, 110}, {40, 125}, {50, 133}, {60, 125}, {70, 170}, {80, 180}, {90, 225},
    {200, 110}, {210, 133}, {220, 170}, {230, 110}, {240, 167}, {250, 192}, {300, 135}, {310, 170}, {400, 200},
    {1000, 95}, {1010, 118}, {1020, 185}, {1030, 140}, {1100, 70}, {1110, 105},
    {2000, 185}, {2010, 260}, {2020, 280}, {2030, 310}, {2040, 330}, {2050, 210}, {2060, 210},
    {3000, 145}, {3010, 110}, {3020, 147}, {3030, 150}, {3040, 207},
    {4000, 150}, {4010, 210}, {4020, 245}, {4030, 245}, {4040, 180},
    {5000, 95}, {5010, 125}, {5020, 160}, {5030, 170}, {5040, 140}, {6000, 125}, {6010, 150}, {6020, 118} };
/* charge to full (frames) for Chargers and Splatlings, and a Splatling's volley after a full charge (about as long as
 * the charge; Inkipedia: firing time grows with the charge). Squiffer 45, Splat Charger / Splatterscope 60, E-liter 92,
 * Bamboozler 20, Goo Tuber 90; Mini 30, Heavy 60, Hydra 120, Ballpoint 60, Nautilus 50 (?: from memory, tune by play). */
static int wcharge_of(int id) {
    switch (id / 10 * 10) {
    case 2000: return 45; case 2010: case 2020: return 60; case 2030: case 2040: return 92; case 2050: return 20; case 2060: return 90;
    case 4000: return 30; case 4010: return 60; case 4020: return 120; case 4030: return 60; case 4040: return 50; }
    return 0;
}
static int wclass_of(int id) {
    if (id < 200) return W_SHOOTER; if (id < 300) return W_BLASTER; if (id < 1000) return W_SHOOTER;
    if (id < 1100) return W_ROLLER; if (id < 2000) return W_BRUSH; if (id < 3000) return W_CHARGER;
    if (id < 4000) return W_SLOSHER; if (id < 5000) return W_SPLATLING; if (id < 6000) return W_DUALIES; return W_BRELLA;
}
static float wrange_of(int id) {
    int fam = id < 1000 ? id / 10 * 10 : id / 10 * 10;
    for (unsigned i = 0; i < sizeof g_wrange / sizeof g_wrange[0]; i++) if (g_wrange[i][0] == fam) return (float)g_wrange[i][1];
    return 125.0f;
}
static void brain(Ob *o, uint64_t pl, long long fr, float *lx, float *ly, float *rx, float *ry, uint32_t *btn) {
    const float *p = pos_of(pl);
    float home[3], away[3];
    *lx = *ly = *rx = *ry = 0; *btn = 0;
    if (!base_of(o->team, home) || !base_of(1 - o->team, away)) return;
    if (!o->rng) o->rng = (uint32_t)(pl >> 4) * 2654435761u + 1;
    {   int id = *(const int32_t *)(uintptr_t)(pl + PL_MAIN_ID);
        if (id != o->wid || o->wr == 0) { o->wid = id; o->wcls = wclass_of(id); o->wr = wrange_of(id) * 0.88f;
            o->chg = wcharge_of(id); o->volley = o->chg * 6 / 5 + 10; o->zr_held = 0;
            if (g_diag) printf("offbat_wpn: bot %d main %d class %d fire range %.0f%c", (int)(o - g_ob), id, o->wcls, o->wr, 10); } }
    {   /* respawned (or super-jumped): a jump of 50+ between frames ends whatever it was doing */
        float jx = p[0] - o->prev_p[0], jz = p[2] - o->prev_p[2];
        if (o->prev_fr && fr - o->prev_fr < 10 && jx * jx + jz * jz > 50.0f * 50.0f) {
            o->mode = M_PAINT; o->mode_until = fr + 200; o->tries = 0; o->stuck = 0; o->goal_until = 0; o->enemy = -1; o->ndet = o->idet = 0;
        }
        memcpy(o->prev_p, p, sizeof o->prev_p); o->prev_fr = fr;
    }
    {   /* down (splatted / intro / end): count deaths, forget the fight and any detour; nothing to steer */
        int dn = is_down(pl);
        if (dn && !o->was_down && fr - o->first > 900) o->deaths++;
        if (dn) { o->down_frames++; o->blk_run = 0; o->enemy = -1; o->fight_since = 0; if (o->mode == M_ESCAPE || o->mode == M_RETREAT || o->mode == M_DETAIL) { o->mode = M_PAINT; o->mode_until = fr + 200; } }
        o->was_down = dn;
    }
    if (!is_down(pl)) {   /* blocked: it pushes the stick but hardly moves (over 8 frames: < 2 units). Counted for the debug window and used
         * below (fights: other side, then escape) */
        o->brain_frames++;
        for (int i = 0; i < g_nob; i++) { const Ob *m = &g_ob[i]; if (m == o || m->team != o->team || fr - m->last > 5 || is_down(m->obj)) continue;      /* grouping */
            const float *mp = pos_of(m->obj); float mx = mp[0] - p[0], mz = mp[2] - p[2]; if (mx * mx + mz * mz < 60.0f * 60.0f) { o->n_near++; break; } }
        { float hx = p[0] - o->p0[0], hz = p[2] - o->p0[2]; if (o->p0[0] * o->p0[0] + o->p0[2] * o->p0[2] > 1.0f) {      /* in the middle third of home..centre..enemy base */
            float t = (hx * -o->p0[0] + hz * -o->p0[2]) / (2.0f * (o->p0[0] * o->p0[0] + o->p0[2] * o->p0[2])); if (t > 0.33f && t < 0.67f) o->n_mid++; } }
        if (fr % 8 == 0) {
            float bx2 = p[0] - o->blk_p[0], bz2 = p[2] - o->blk_p[2];
            if (o->last_stick > 0.5f && bx2 * bx2 + bz2 * bz2 < 2.0f * 2.0f && o->mode != M_CLIMB_INK && o->mode != M_SPIN &&
                (p[0] - o->p0[0]) * (p[0] - o->p0[0]) + (p[2] - o->p0[2]) * (p[2] - o->p0[2]) > 40.0f * 40.0f) o->blk_run += 8; else o->blk_run = 0;      /* not on the spawn pad (countdown, respawn) */
            if (o->blk_run >= 192) {      /* ~3 s pushing without moving, whatever it is doing: start over */
                if (o->via_a >= 0) nav_bad(o->via_a, o->via_b);
                o->blk_run = 0; o->enemy = -1; o->fight_cool = fr + 180; o->ntrail = 0; o->goal_until = 0; o->path_at = 0;
                o->mode = M_PAINT; o->mode_until = fr + 200; o->n_unstick++; start_escape(o, p, fr);
            }
            if (o->blk_run == 16 && o->enemy < 0 && o->via_a >= 0) { nav_bad(o->via_a, o->via_b); o->path_at = 0; o->corner_until = fr + 60; o->n_reroute++; }
            if (o->blk_run == 24 && g_diag) {
                float a2[3] = {p[0] + o->mv[0] * 20.0f, p[1], p[2] + o->mv[1] * 20.0f}; int na = nav_node_at(a2), nh = nav_node_at(p); float qa[3] = {0, -999, 0}, qh[3] = {0, -999, 0};
                if (na >= 0) nav_pos(na, qa); if (nh >= 0) nav_pos(nh, qh);
                int pb[8], pl2 = (nh >= 0 && na >= 0 && nh != na) ? nav_path(nh, na, pb, 8) : -5;
                printf("offbat_blk: bot %d fr %lld at (%.0f %.0f %.0f) mode %d enemy %d btn %x pmw %.2f here %d ahead %d dy %.0f camage %lld plen %d%c", (int)(o - g_ob), fr - o->first,
                p[0], p[1], p[2], o->mode, o->enemy, o->held, pm_want(o->team, p), nh, na, na >= 0 ? qa[1] - p[1] : -999.0f, fr - o->cam_upd, pl2, 10); }
            memcpy(o->blk_p, p, sizeof o->blk_p);
        }
        if (o->blk_run > 0) o->blk_frames++;
    }
    {   /* SPLAT_OFFBAT_SCAN=<k> research: bot k-1's player object every 8 frames with its speed and stick -> logs\run\scan.bin */
        static int sk = -2; static FILE *sf; if (sk == -2) { const char *e = getenv("SPLAT_OFFBAT_SCAN"); sk = e ? atoi(e) : 0; }
        if (sk > 0 && o == &g_ob[sk - 1] && fr % 8 == 0) {
            static float lp[3];
            if (!sf) sf = fopen("logs\\run\\scan.bin", "wb");
            float hdr[4] = {(float)fr, sqrtf((p[0] - lp[0]) * (p[0] - lp[0]) + (p[2] - lp[2]) * (p[2] - lp[2])) / 8.0f, o->last_stick, (float)(o->held)};
            memcpy(lp, p, sizeof lp);
            if (sf) { fwrite(hdr, sizeof hdr, 1, sf); fwrite((const void *)(uintptr_t)pl, 1, PLAYER_SIZE, sf); fflush(sf); }
        }
    }
    float gx = o->goal[0] - p[0], gz = o->goal[2] - p[2];
    if (o->enemy >= 0 && fr >= o->fight_goal_at) {      /* fighting: the goal is the enemy, reached over the walk graph */
        const float *q = pos_of(g_ob[o->enemy].obj); int n = nav_node_at(q);
        if (n >= 0) { if (n != o->goal_node) o->path_at = 0; o->goal_node = n; nav_pos(n, o->goal); o->goal_until = fr + 120; o->explore = 0; }
        o->fight_goal_at = fr + 30;
        gx = o->goal[0] - p[0]; gz = o->goal[2] - p[2];
    }
    if (o->mode != M_ESCAPE && o->enemy < 0 && (!o->goal_until || fr >= o->goal_until || gx * gx + gz * gz < 30.0f * 30.0f || o->stuck >= 3)) new_goal(o, p, home, away, fr);
    uint32_t b = 0;
    float bx = p[0] - home[0], bz = p[2] - home[2];      /* on the spawn pad the game holds players still at times */
    int navigating = o->enemy < 0 && !is_down(pl) && (o->mode == M_PAINT || o->mode == M_SWIM) && bx * bx + bz * bz > 40.0f * 40.0f;      /* last frame's state */
    if (!navigating) { memcpy(o->check_p, p, sizeof o->check_p); o->check_at = fr + 25; o->best_gd = 0; o->no_prog = 0; }
    if (fr >= o->check_at) {      /* stuck check every 45 frames, only while it is walking somewhere */
        float mx = p[0] - o->check_p[0], mz = p[2] - o->check_p[2];
        float gd = sqrtf(gx * gx + gz * gz);      /* progress toward the goal (no progress in 4 checks = stuck too) */
        if (gd < o->best_gd - 10.0f || o->best_gd <= 0) { o->best_gd = gd; o->no_prog = 0; } else o->no_prog++;
        int still = mx * mx + mz * mz < 5.0f * 5.0f;
        if (o->check_at && !still && o->no_prog >= 8) { o->no_prog = 0; o->goal_until = 0; o->stuck = 0; o->n_regoal++; }      /* moving but not getting
                                                                                                    * nearer: another goal, no turning back */
        else if (o->check_at && still && ++o->still_n < 2) {}      /* once: the blocked handler shoots the way clear first */
        else if (o->check_at && still) {
            o->still_n = 0; o->stuck++; if (o->via_a >= 0) nav_bad(o->via_a, o->via_b); o->path_at = 0;
            o->tries++; o->no_prog = 0;
            int cl = o->tries == 1 ? nav_climb_dir(nav_node_at(p), gx, gz) : -1;
            if (cl >= 0) { nav_pos(cl, o->climb_to); o->mode = M_CLIMB_INK; o->mode_until = fr + 25; o->n_clb++; InterlockedIncrement(&g_climbs); }      /* an inkable wall: ink it, swim up */
            else if (o->tries == 1) { o->tries = 2; start_escape(o, p, fr); b |= BTN_B; }      /* no ink sticks there: don't try */
            else {      /* go back the way it came (where it walked is passable), then a new goal */
                start_escape(o, p, fr); b |= BTN_B;
                if (o->tries > 4) o->tries = 1;
            }
        } else { o->stuck = 0; if (!still) o->still_n = 0; }
        memcpy(o->check_p, p, sizeof o->check_p); o->check_at = fr + 25;
    }
    /* where to go next: a few cells ahead on the planned way, else straight at the goal */
    float wx = o->goal[0], wz = o->goal[2];
    if (o->goal_node >= 0) {
        int cur = nav_node_at(p);
        if (cur >= 0 && (fr >= o->path_at || (o->npath > 0 && (cur == o->path[0] || cur == o->path[1])))) {
            o->npath = nav_path(cur, o->goal_node, o->path, 8); o->path_at = fr + 30;
            o->via_a = o->npath > 0 ? cur : -1; o->via_b = o->npath > 0 ? o->path[0] : -1;
            if (o->npath < 0) {      /* no known way there: another goal (a few tries), else run straight at it */
                o->path_at = fr + 30;      /* no search again before then */
                if (++o->replan < 4) { o->goal_until = 0; o->npath = 0; } else { o->explore = 1; o->goal_node = -1; o->replan = 0; }
            } else o->replan = 0;
        }
        if (o->npath > 0) {
            int k = o->npath > 1 ? 1 : 0; float q0[3]; nav_pos(o->path[0], q0);
            if (k && fr < o->corner_until) k = 0;
            else if (k) { float q1[3]; nav_pos(o->path[1], q1); float ax = q0[0] - p[0], az = q0[2] - p[2], bx2 = q1[0] - q0[0], bz2 = q1[2] - q0[2];
                          float la = sqrtf(ax * ax + az * az), lb = sqrtf(bx2 * bx2 + bz2 * bz2);
                          if (la > 4.0f && lb > 1e-3f && (ax * bx2 + az * bz2) / (la * lb) < 0.7f) k = 0; }      /* a corner: its near cell first */
            float q[3]; nav_pos(o->path[k], q); wx = q[0]; wz = q[2];
        }
        if (o->npath > 0 && cur >= 0 && o->enemy < 0 && (o->mode == M_PAINT || o->mode == M_SWIM || o->mode == M_DETAIL) && nav_climb(cur, o->path[0])) {
            float q[3]; nav_pos(o->path[0], q); float hx = q[0] - p[0], hz = q[2] - p[2];
            if (hx * hx + hz * hz < 26.0f * 26.0f) { memcpy(o->climb_to, q, sizeof q); o->mode = M_CLIMB_INK; o->mode_until = fr + 25; o->n_clb++; InterlockedIncrement(&g_climbs); }      /* the way goes up an inkable wall */
        }
    }
    gx = wx - p[0]; gz = wz - p[2];
    /* noticing enemies like a player: all around up to 120, up to 200 in front (+-60 deg of its facing), the one it
     * fights up to 220; a fight that drags on (~5 s) is dropped for a while (then only enemies nearer than 70) */
    float ex = 0, ey = 0, ez = 0, best = 1e30f; o->last_enemy = o->enemy; o->enemy = -1;
    {   const float *ff = (const float *)(uintptr_t)(pl + PLAYER_FWD); float fl2 = sqrtf(ff[0] * ff[0] + ff[2] * ff[2]) + 1e-6f;
        int cool = fr < o->fight_cool; float sm = 0.75f + 0.05f * (float)skill_of(o);      /* skill: sight x0.8 .. x1.25 */
        for (int i = 0; i < g_nob; i++) {
            if (g_ob[i].team == o->team || g_ob[i].team < 0 || fr - g_ob[i].last > 5) continue;
            if (g_ob[i].obj == g_local && g_spectating) continue;      /* the parked spectator is not there */
            const float *q = pos_of(g_ob[i].obj); float dx = q[0] - p[0], dz = q[2] - p[2], d = dx * dx + dz * dz;
            if (fabsf(q[1] - p[1]) >= 120) continue;
            float dd = sqrtf(d) + 1e-6f, front = (dx * ff[0] + dz * ff[2]) / (dd * fl2);
            float lim = (cool ? 70.0f : i == o->last_enemy ? 220.0f : front > 0.5f ? 200.0f : 120.0f) * sm
                        * (o->wr > 110.0f && !cool ? o->wr / 110.0f : 1.0f);      /* long weapons look further */
            if (d > 100.0f * 100.0f) {      /* a nearer teammate is on it already: leave it (no pack) */
                int taken = 0;
                for (int j = 0; j < g_nob && !taken; j++) { const Ob *m = &g_ob[j]; if (m == o || m->team != o->team || m->enemy != i || fr - m->last > 5) continue;
                    const float *mp = pos_of(m->obj); float mx = q[0] - mp[0], mz = q[2] - mp[2]; if (mx * mx + mz * mz < d) taken = 1; }
                if (taken) continue;
            }
            if (d < lim * lim && d < best) { best = d; ex = dx; ey = q[1] - p[1]; ez = dz; o->enemy = i; }
        }
        if (o->enemy < 0) o->fight_since = 0;
        else if (!o->fight_since) o->fight_since = fr;
        else if (fr - o->fight_since > 300 && best > 90.0f * 90.0f) { o->fight_cool = fr + 240; o->enemy = -1; o->fight_since = 0; o->goal_until = 0; }
        if (o->enemy < 0) best = 200.0f * 200.0f;
    }
    if (fr >= o->trail_at) {      /* where it went (its own ink); only when it moved, so standing stuck keeps the way back */
        const float *t = o->trail[(o->ntrail - 1) & 15]; float tx = p[0] - t[0], tz = p[2] - t[2];
        if (!o->ntrail || tx * tx + tz * tz > 12.0f * 12.0f) { memcpy(o->trail[o->ntrail & 15], p, 3 * sizeof(float)); o->ntrail++; }
        o->trail_at = fr + 15;
    }      /* where it went (its own ink) */
    float ink = ink_of(pl);
    if (o->mode != M_REFILL && ink >= 0 && ink < 0.10f) { o->mode = M_REFILL; o->mode_until = fr + 400; }
    if (o->mode == M_REFILL && (ink > 0.85f || fr >= o->mode_until)) { o->mode = M_PAINT; o->mode_until = fr + 240; }
    /* a fight going badly (hurt, nearly dry, or outnumbered): turn into a squid and swim off through its own ink */
    if (o->enemy >= 0 && o->mode != M_RETREAT && o->mode != M_CLIMB_SWIM && o->mode != M_CLIMB_INK && fr >= o->ret_cool) {
        int foes = 0, mates = 0;
        for (int i = 0; i < g_nob; i++) {
            if (&g_ob[i] == o || g_ob[i].team < 0 || fr - g_ob[i].last > 5) continue;
            const float *q = pos_of(g_ob[i].obj); float qx = q[0] - p[0], qz = q[2] - p[2];
            if (qx * qx + qz * qz < 160.0f * 160.0f) { if (g_ob[i].team == o->team) mates++; else foes++; }
        }
        int skr = skill_of(o), margin = skr >= 8 ? 1 : skr <= 2 ? 99 : 2;      /* skill: 1-2 only retreat when dry, 8-10 already one down */
        if ((ink >= 0 && ink < 0.20f) || foes >= mates + margin) {
            o->mode = M_RETREAT; o->mode_until = fr + 80 + rnd(o) % 60; o->ret_cool = o->mode_until + 200; o->n_ret++; InterlockedIncrement(&g_retreats);
        }
    }
    if (o->mode == M_RETREAT && fr >= o->mode_until) { o->mode = (ink >= 0 && ink < 0.4f) ? M_REFILL : M_PAINT; o->mode_until = fr + (o->mode == M_REFILL ? 300 : 200); }
    if (o->mode == M_REFILL || o->mode == M_RETREAT) {}
    else if (fr >= o->mode_until && o->mode == M_CLIMB_INK) { o->mode = M_CLIMB_SWIM; o->mode_until = fr + 120; }
    else if (o->mode == M_CLIMB_SWIM && p[1] >= o->climb_to[1] - 4.0f) { o->mode = M_PAINT; o->mode_until = fr + 200; o->path_at = 0; InterlockedIncrement(&g_climbs_up); }      /* up */
    else if (o->mode == M_DETAIL && (o->idet >= o->ndet || fr >= o->mode_until)) { o->mode = M_PAINT; o->mode_until = fr + 200; }
    else if (fr >= o->mode_until && o->mode == M_ESCAPE) { o->mode = M_PAINT; o->mode_until = fr + 200; new_goal(o, p, home, away, fr); }
    else if (fr >= o->mode_until) {      /* paint-walk most of the time, swim (refill, speed) now and then, and now and
                                          * then stop and spray all around */
        float r = frand(o);
        if (o->mode == M_SWIM && ink > 0.5f && r < 0.15f) { o->mode = M_SPIN; o->mode_until = fr + 70; o->spin = frand(o) < 0.5f ? 1.0f : -1.0f; }
        else if (o->mode == M_SWIM && ink > 0.5f && r < 0.40f && plan_detail(o, p, gx, gz)) { o->mode = M_DETAIL; o->mode_until = fr + 420; o->det_wp_at = fr + 50; InterlockedIncrement(&g_details); }
        else { o->mode = (o->mode == M_PAINT) ? M_SWIM : M_PAINT;
               o->mode_until = fr + (o->mode == M_PAINT ? 240 + rnd(o) % 180 : 60 + rnd(o) % 40); }
    }
    float dx = gx, dz = gz, fx, fz, fy = 0;      /* where to go, where to face */
    if (o->mode == M_REFILL) {      /* swim back along its trail (painted by itself) until the tank is full again */
        int k = o->ntrail > 8 ? 8 : o->ntrail - 1;
        const float *t = o->trail[(o->ntrail - 1 - (k > 0 ? k : 0)) & 15];
        dx = t[0] - p[0]; dz = t[2] - p[2];
        if (dx * dx + dz * dz < 12.0f * 12.0f) { dx = dz = 0; }      /* there: stay submerged */
        fx = dx; fz = dz; b |= BTN_ZL;
        if (o->enemy >= 0 && ink > 0.3f) { fx = ex; fz = ez; fy = pitch_to(ey, sqrtf(best)); b = (b & ~BTN_ZL) | BTN_ZR; }
    }
    else if (o->mode == M_RETREAT) {      /* squid: back along its trail (its own ink: fast, hidden, refills), else away */
        int k = o->ntrail > 6 ? 6 : o->ntrail - 1;
        const float *t = o->trail[(o->ntrail - 1 - (k > 0 ? k : 0)) & 15];
        dx = t[0] - p[0]; dz = t[2] - p[2];
        if (o->ntrail < 2 || dx * dx + dz * dz < 12.0f * 12.0f) { dx = -ex; dz = -ez; if (o->enemy < 0) { dx = home[0] - p[0]; dz = home[2] - p[2]; } }
        fx = dx; fz = dz; b |= BTN_ZL;
    }
    else if (o->mode == M_ESCAPE) {
        if (o->esc_back) { float ex2 = o->esc_to[0] - p[0], ez2 = o->esc_to[2] - p[2], l = sqrtf(ex2 * ex2 + ez2 * ez2);
                           if (l < 8.0f) o->mode_until = fr; else { o->esc_dir[0] = ex2 / l; o->esc_dir[1] = ez2 / l; } }
        dx = o->esc_dir[0]; dz = o->esc_dir[1]; fx = dx; fz = dz;
        if (ink > 0.08f) { fy = -0.45f; b |= BTN_ZR; } }      /* paint the way out (enemy ink is slow to wade through) */
    else if (o->mode == M_CLIMB_INK) {      /* stand at the wall, paint it from the floor up */
        float cx2 = o->climb_to[0] - p[0], cz2 = o->climb_to[2] - p[2];
        fx = cx2; fz = cz2; fy = 0.2f + 0.5f * (float)((o->mode_until - fr) % 25) / 25.0f; b |= BTN_ZR; dx = dz = 0;
    }
    else if (o->mode == M_CLIMB_SWIM) { dx = o->climb_to[0] - p[0]; dz = o->climb_to[2] - p[2]; fx = dx; fz = dz; fy = 0; b |= BTN_ZL; }
    else if (o->enemy >= 0) {
        float d = sqrtf(best);
        /* like a player: a moment to react to a new enemy before firing, and an aim error that shrinks while tracking */
        if (o->enemy != o->last_enemy) o->ey_s = ey; else o->ey_s += (ey - o->ey_s) * 0.15f;      /* its height, followed with a short lag (a jump does not yank the aim up) */
        int sk = skill_of(o); float am = 1.0f + (float)(5 - sk) * 0.3f; if (am < 0.2f) am = 0.2f;      /* skill 1..10 (Options > GAME): reaction 32..2 frames (+0..10), aim error x2.2..x0.2 (its steady floor x4.8..x0.04) */
        if (o->enemy != o->last_enemy) { int rt = 12 + (5 - sk) * 5; o->react_until = fr + (rt < 2 ? 2 : rt) + rnd(o) % 11; o->anoise = (frand(o) * 2 - 1) * 0.25f * am; o->anoise_at = 0; }
        if (fr >= o->anoise_at) { float tr = (float)(fr - (o->react_until - 15)); float amp = 0.25f * expf(-tr / 50.0f) * am + 0.04f * am * am;
                                  o->anoise_t = (frand(o) * 2 - 1) * amp; o->anoise_at = fr + 12; }
        o->anoise += (o->anoise_t - o->anoise) * 0.15f;
        { float c = cosf(o->anoise), sn = sinf(o->anoise); fx = ex * c + ez * sn; fz = ez * c - ex * sn; }
        fy = pitch_to(o->ey_s, d);
        o->dbg_ey = ey; o->dbg_d = d; o->dbg_fy = fy;
        /* move: far or blocked = along the walk graph toward it (wx/wz is the planned waypoint); near = strafe across
         * its line of fire, the other way when the strafe stalls; too near = back off along its own trail */
        if (fr >= o->fstall_at) {
            float mx = p[0] - o->fstall_p[0], mz = p[2] - o->fstall_p[2];
            if (o->fstall_at && mx * mx + mz * mz < 4.0f * 4.0f) { o->fside = -o->fside; if (++o->fstalls >= 2) { o->fnav_until = fr + 45; o->fstalls = 0; } }
            else o->fstalls = 0;
            memcpy(o->fstall_p, p, sizeof o->fstall_p); o->fstall_at = fr + 20;
        }
        if (!o->fside) o->fside = 1;
        if (o->blk_run >= 24 && o->blk_run < 32) { o->fside = -o->fside; o->fnav_until = fr + 60; }      /* blocked: other way, by the graph */
        if (o->blk_run >= 56) { o->blk_run = 0; o->fight_cool = fr + 120; start_escape(o, p, fr); }      /* still: get out */
        float eq[3] = {p[0] + ex, p[1] + ey, p[2] + ez};
        int los = (fr & 3) ? o->los : (o->los = los_clear(p, eq));
        /* the weapon sets the distances: fire range R (110 for the Splattershot), close in past 0.73 R, strafe down
         * to 0.36 R, nearer = back off. Rollers and brushes close in instead (flick in range, run over up close). */
        const float R = o->wr > 0 ? o->wr : 110.0f; const int wc = o->wcls;
        const int melee = wc == W_ROLLER || wc == W_BRUSH;
        int above = ey > 10.0f && d < R * 1.18f;      /* on a ledge over it: spray up at it like a player, back off for an angle */
        if ((!los && !above) || d > R) o->fnav_until = fr + 20;      /* nothing to hit from here: get there (up the ramp) */
        if (melee && fr >= o->fnav_until) { dx = ex; dz = ez; }      /* straight at it */
        else if (d > R * 0.73f || fr < o->fnav_until) { dx = wx - p[0]; dz = wz - p[2]; }
        else if (d > R * 0.36f) { float s = (float)o->fside; dx = -ez * s + ex * 0.2f; dz = ex * s + ez * 0.2f; }
        else { int k = o->ntrail > 2 ? 2 : o->ntrail - 1; const float *t = o->trail[(o->ntrail - 1 - (k > 0 ? k : 0)) & 15];
               dx = t[0] - p[0]; dz = t[2] - p[2]; if (dx * dx + dz * dz < 4.0f) { dx = -ex; dz = -ez; } }
        if (above && !los && d < 70.0f) { dx = -ex; dz = -ez; }      /* right under the edge: step back */
        if (fr >= o->react_until && (los || above) && d <= R) {
            if (melee) {      /* roller / brush: up close keep the trigger held and run it over; in range, flick (tap) */
                if (d < 26.0f) b |= BTN_ZR;
                else if (fr >= o->flick_at) { b |= BTN_ZR; if (fr >= o->flick_at + 2) o->flick_at = fr + (wc == W_BRUSH ? 8 : 34); }
                fy = clampf(fy + (wc == W_ROLLER ? 0.12f : 0.05f), -1.0f, 1.0f);      /* a fling is an arc */
            } else {
                b |= BTN_ZR;
                if (wc == W_SLOSHER) fy = clampf(fy + 0.10f + d * 0.0006f, -1.0f, 1.0f);      /* an arc: a bit over its head */
                if (wc == W_BLASTER) fy = clampf(fy - 0.04f, -1.0f, 1.0f);      /* the burst: at its body / feet, never past it */
                if (wc == W_CHARGER) { fy = sinf(clampf(atan2f(o->ey_s + 1.0f, d), -1.0f, 1.0f));      /* a straight line: no lob */
                                       if (d > R * 0.4f) dx = dz = 0; }      /* stand and charge; too near = the trail back (above) */
                if (wc == W_SPLATLING && fr < o->zr_wait_until) { float sd = (float)o->fside; dx = -ez * sd; dz = ex * sd; }      /* the volley: strafe */
                if (wc == W_BRELLA && fr < o->shield_until) { dx = ex; dz = ez; }      /* shield up: push in behind it */
                if (wc == W_DUALIES && d < R * 0.6f && fr >= o->roll_at && o->last_dmg > 0) {      /* hit: dodge roll sideways */
                    float sd = (float)o->fside; dx = -ez * sd; dz = ex * sd; b |= BTN_B; o->roll_at = fr + 90 + rnd(o) % 60; }
            }
        }
        else if (!los || d > R) {      /* on the way: paint the ground ahead instead of the wall in between */
            o->n_nolos += !los; if (ink > 0.35f && (dx != 0 || dz != 0)) { fx = dx; fz = dz; fy = -0.35f; b |= BTN_ZR; }
        }
    }
    else if (o->mode == M_DETAIL) {      /* go over a small patch row by row, shooting near its feet: fills the gaps */
        const float *t = o->det[o->idet < o->ndet ? o->idet : o->ndet - 1];
        dx = t[0] - p[0]; dz = t[2] - p[2];
        if (dx * dx + dz * dz < 6.0f * 6.0f || fr >= o->det_wp_at) { o->idet++; o->det_wp_at = fr + 50; }
        if (fr >= o->aoff_at) { o->aoff_t = (frand(o) * 2 - 1) * 0.35f; o->aoff_at = fr + 15 + rnd(o) % 20; }
        o->aoff += (o->aoff_t - o->aoff) * 0.15f;
        float c = cosf(o->aoff), sn = sinf(o->aoff); fx = dx * c + dz * sn; fz = dz * c - dx * sn; fy = -0.45f; b |= BTN_ZR;
    }
    else if (o->mode == M_SPIN) {      /* stand and spray all around */
        /* stand and paint an arc: one side, then the other (about +-60 deg around the way it is going) */
        dx = dz = 0; long long left = o->mode_until - fr; float side = left > 35 ? o->spin : -o->spin;
        o->aoff += (side * 1.05f - o->aoff) * 0.08f;
        float a = atan2f(o->goal[0] - p[0], o->goal[2] - p[2]) + o->aoff;
        fx = sinf(a); fz = cosf(a); fy = -0.25f; b |= BTN_ZR;
    } else {
        /* paint and swim: shoot ahead a little down (the shots land nearer and paint the way), then swim through the
         * fresh ink (faster, and it refills the tank) */
        /* sweep the aim side to side (about +-50 deg) and a little up and down while walking: paints a wide path */
        /* like a player: look a bit to one side or the other for a moment (sometimes straight on), easing over */
        if (fr >= o->aoff_at) {
            o->aoff_t = frand(o) < 0.35f ? 0 : (frand(o) * 2 - 1) * 0.8f; o->apitch = -0.3f + 0.3f * frand(o);
            o->aoff_at = fr + 20 + rnd(o) % 40;
        }
        o->aoff += (o->aoff_t - o->aoff) * 0.12f;
        float c = cosf(o->aoff), sn = sinf(o->aoff);
        fx = dx * c + dz * sn; fz = dz * c - dx * sn; fy = o->apitch;
        int ph = (int)((fr + (long long)(o->rng & 63)) % 80);
        /* far to go over its own team's ink (ground under it and ahead): swim, faster than walking and refills */
        float gl = sqrtf(dx * dx + dz * dz), ahead[3] = {p[0], p[1], p[2]};
        if (gl > 1e-3f) { ahead[0] += dx / gl * 48.0f; ahead[2] += dz / gl * 48.0f; }
        if (gl > 90.0f && pm_want(o->team, p) < 0.5f && pm_want(o->team, ahead) < 0.5f) {
            fx = dx; fz = dz; fy = 0; b |= BTN_ZL; InterlockedIncrement(&g_ownswim);
        } else
        b |= (o->mode == M_SWIM || ph >= 45) ? BTN_ZL : BTN_ZR;
    }
    /* blocked (pushing, not moving; mostly wading in enemy ink): shoot the ground just ahead of the way it wants to go
     * instead of pushing on, as a player would; no squid (it cannot swim in enemy ink) */
    if (o->blk_run >= 16 && (o->mode == M_REFILL || o->mode == M_RETREAT)) { dx = dz = 0; }      /* refilling into a wall: stop, sit and refill */
    else if (o->blk_run >= 16 && ink > 0.25f && o->mode != M_CLIMB_INK && o->mode != M_CLIMB_SWIM && (dx != 0 || dz != 0)) {
        fx = dx; fz = dz; fy = -0.5f; b = (b & ~BTN_ZL) | BTN_ZR;
    }
    {   /* keep apart from teammates (no pack walking): a push away from any closer than 30 */
        float l = sqrtf(dx * dx + dz * dz);
        if (l > 1e-3f) {
            float ux2 = dx / l, uz2 = dz / l, px = 0, pz = 0;
            for (int i = 0; i < g_nob; i++) {
                if (&g_ob[i] == o || g_ob[i].team != o->team || fr - g_ob[i].last > 5) continue;
                const float *m = pos_of(g_ob[i].obj); float rx2 = p[0] - m[0], rz2 = p[2] - m[2], d2 = rx2 * rx2 + rz2 * rz2;
                if (d2 < 30.0f * 30.0f && d2 > 1e-3f && fabsf(m[1] - p[1]) < 20) { float d = sqrtf(d2), w = (30.0f - d) / 30.0f; px += rx2 / d * w; pz += rz2 / d * w; }
            }
            dx = ux2 + px * 0.8f; dz = uz2 + pz * 0.8f;
        }
    }
    /* sub weapon (R: hold = aim guide, release = throw; a Burst Bomb costs 40 % of the tank): in a fight at or past main
     * range (or up onto a ledge), and now and then, with a full tank, far ahead into ground still to paint. The cost is
     * learned from the first throw (the tank drop). */
    if (!o->sub_cost) o->sub_cost = 0.40f;
    if (o->sub_hold == 0 && fr >= o->sub_cool && ink >= 0 && !is_down(pl) && o->mode != M_CLIMB_INK && o->mode != M_CLIMB_SWIM && o->mode != M_REFILL && o->mode != M_RETREAT) {
        float d = sqrtf(best);
        if (o->enemy >= 0 && d > 55.0f && d < 140.0f && ink >= o->sub_cost + 0.05f && o->los && fr >= o->react_until && frand(o) < 0.01f * (float)skill_of(o)) {
            float l = d + 1e-3f; o->sub_dir[0] = ex / l; o->sub_dir[1] = ez / l;
            o->sub_pitch = clampf(atan2f(ey, d) + 0.15f + (d - 55.0f) * 0.003f, -0.3f, 0.9f);      /* a lob: further = higher */
            o->sub_hold = 10;
        } else if (o->enemy < 0 && o->mode == M_PAINT && ink > 0.9f && (gx * gx + gz * gz) > 120.0f * 120.0f && frand(o) < 0.003f) {
            float l = sqrtf(gx * gx + gz * gz); o->sub_dir[0] = gx / l; o->sub_dir[1] = gz / l; o->sub_pitch = 0.35f;
            o->sub_hold = 10;
        }
        if (o->sub_hold) { o->sub_ink0 = ink; if (g_diag) printf("offbat_sub %lld: bot %d %s d %.0f ey %.0f pitch %.2f%c", fr, (int)(o - g_ob) + 1, o->enemy >= 0 ? "fight" : "paint", o->enemy >= 0 ? d : 0.0f, o->enemy >= 0 ? ey : 0.0f, o->sub_pitch, 10); }
    }
    if (o->sub_hold > 0) {
        fx = o->sub_dir[0]; fz = o->sub_dir[1]; fy = sinf(o->sub_pitch); b = (b & ~(BTN_ZR | BTN_ZL)) | BTN_R;
        if (--o->sub_hold == 0) { o->sub_check_at = fr + 25; o->sub_cool = fr + 360 + rnd(o) % 300; }
    }
    if (o->sub_check_at && fr >= o->sub_check_at) {
        float drop = o->sub_ink0 - ink; o->sub_check_at = 0;
        if (drop > 0.15f) { o->n_sub++; InterlockedIncrement(&g_subs); if (drop < 0.9f) o->sub_cost = drop; }
    }
    /* aim: the right stick only turns the camera (the local player's), so the bot's aim is turned directly, at most
     * TURN_RATE a frame. The input step takes the aim from the player's aim component: [player + 0x11e8] + 0x284 (x y z;
     * +0x128 = a second value it copies to +0x5f4) -> +0x5d8 (and +0x5f8). Writing +0x5d8 itself did nothing. */
    {   /* SPLAT_OFFBAT_PITCHTEST=<k> research: bot k-1 stands and fires: up 0.8 (t 2400-2520), down -0.8 (2520-2640),
         * level (2640-2760) */
        static int pk = -2; if (pk == -2) { const char *e = getenv("SPLAT_OFFBAT_PITCHTEST"); pk = e ? atoi(e) : 0; }
        long long t = fr - o->first;
        if (pk > 0 && o == &g_ob[pk - 1] && t >= 2340 && t < 2760) {
            dx = dz = 0; b = BTN_ZR; fy = t < 2400 ? 0.0f : t < 2520 ? 0.8f : t < 2640 ? -0.8f : 0.0f; fx = o->goal[0] - p[0]; fz = o->goal[2] - p[2];
            if (t % 30 == 0) printf("offbat_pitchtest: t %lld fr %lld fy %.1f%c", t, fr, fy, 10);
            if (!(t & 3)) {      /* the player and its components (blocks whose [0] points back at it), 0x400 each */
                static FILE *pf; static int comp[64], nc = -1;
                if (nc < 0) { nc = 0; for (int k = 0; k + 8 <= PLAYER_SIZE && nc < 64; k += 8) { uint64_t v = *(const uint64_t *)(uintptr_t)(pl + k); MEMORY_BASIC_INFORMATION mi;
                    if (v < 0x10000 || !VirtualQuery((void *)(uintptr_t)v, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) continue;
                    if ((uintptr_t)mi.BaseAddress + mi.RegionSize < v + 0x400) continue;
                    if (*(const uint64_t *)(uintptr_t)v == pl) comp[nc++] = k; } }
                if (!pf) pf = fopen("logs\\run\\pitchscan.bin", "wb");
                if (pf) { float hd[2] = {(float)t, fy}; int32_t n2 = nc; fwrite(hd, sizeof hd, 1, pf); fwrite(&n2, 4, 1, pf); fwrite((const void *)(uintptr_t)pl, 1, PLAYER_SIZE, pf);
                    for (int c = 0; c < nc; c++) { int32_t off = comp[c]; fwrite(&off, 4, 1, pf); fwrite((const void *)(uintptr_t)*(const uint64_t *)(uintptr_t)(pl + comp[c]), 1, 0x400, pf); } fflush(pf); }
            }
        }
    }
    const float *f = (const float *)(uintptr_t)(pl + PLAYER_FWD);
    float fl = sqrtf(f[0] * f[0] + f[2] * f[2]), ux = fl > 1e-3f ? f[0] / fl : 0, uz = fl > 1e-3f ? f[2] / fl : 1;
    float err = wrap_pi(atan2f(fx, fz) - atan2f(ux, uz));
    o->aim_err = err;
    float turn = clampf(err, -TURN_RATE, TURN_RATE), yaw = atan2f(ux, uz) + turn, nx = sinf(yaw), nz = cosf(yaw);
    {   /* SPLAT_OFFBAT_UPTEST=<k> (with PERCH): bot k-1 is held 55-80 from the perch and 25+ below it, firing at the perched
         * player (SPLAT_OFFBAT_UPTEST_FLAT=1: level, for comparison) */
        static int uk = -2, flat; static float sp[3]; static int sp_ok;
        if (uk == -2) { const char *e = getenv("SPLAT_OFFBAT_UPTEST"); uk = e ? atoi(e) : 0; flat = getenv("SPLAT_OFFBAT_UPTEST_FLAT") ? 1 : 0; }
        static int pick = -1;      /* the first bot of the other team from the local player */
        if (uk > 0 && pick < 0 && g_perch_ok) { int lt = -2; for (int i = 0; i < g_nob; i++) if (g_ob[i].obj == g_local) lt = g_ob[i].team;
            for (int i = 0; i < g_nob && pick < 0; i++) if (g_ob[i].obj != g_local && g_ob[i].team >= 0 && lt >= 0 && g_ob[i].team != lt) pick = i;
            if (pick >= 0) printf("offbat_uptest: enemy bot %d%c", pick + 1, 10); }
        if (uk > 0 && pick >= 0 && o == &g_ob[pick] && g_perch_ok && fr - o->first >= 2400 && !is_down(pl)) {
            if (!sp_ok) { float bd = 1e9f; for (int i = 0; i < nav_count(); i++) { float q[3]; nav_pos(i, q); float hx2 = q[0] - g_perch[0], hz2 = q[2] - g_perch[2], hd = sqrtf(hx2 * hx2 + hz2 * hz2);
                              if (g_perch[1] - q[1] >= 25.0f && hd >= 50.0f && hd <= 90.0f && fabsf(hd - 65.0f) < bd && los_clear(q, g_perch)) { bd = fabsf(hd - 65.0f); memcpy(sp, q, sizeof sp); sp_ok = 1; } }
                          printf("offbat_uptest: spot %.0f %.0f %.0f ok %d%c", sp[0], sp[1], sp[2], sp_ok, 10); if (!sp_ok) sp_ok = -1; }
            if (sp_ok > 0) {
                static const int po[3] = {PLAYER_POS, 0x754, 0xeb0}; for (int k = 0; k < 3; k++) { float *q = (float *)(uintptr_t)(pl + po[k]); q[0] = sp[0]; q[1] = sp[1] + 1.0f; q[2] = sp[2]; }
                fx = g_perch[0] - sp[0]; fz = g_perch[2] - sp[2]; float hd = sqrtf(fx * fx + fz * fz);
                fy = flat ? 0.0f : pitch_to(g_perch[1] + 8.0f - sp[1], hd); dx = dz = 0; b = BTN_ZR;
                if ((fr - o->first) % 60 == 0) { uint64_t ac = *(const uint64_t *)(uintptr_t)(pl + PLAYER_AIMC);
                    printf("offbat_uptest: t %lld fy %.2f dy %.0f d %.0f | aim128 %.3f pl5f4 %.3f pl604 %.3f fwd_y %.2f%c", fr - o->first, fy, g_perch[1] - sp[1], hd,
                           ac ? *(const float *)(uintptr_t)(ac + 0x128) : -9.0f, *(const float *)(uintptr_t)(pl + 0x5f4), *(const float *)(uintptr_t)(pl + 0x604), *(const float *)(uintptr_t)(pl + 0x5dc), 10); }
            }
        }
    }
    {   /* SPLAT_OFFBAT_SUBTEST=<k> research: bot k-1 holds R for 15 frames every 240 (t >= 2400), ink logged */
        static int sk = -2; if (sk == -2) { const char *e = getenv("SPLAT_OFFBAT_SUBTEST"); sk = e ? atoi(e) : 0; }
        long long t = fr - o->first;
        if (sk > 0 && o == &g_ob[sk - 1] && t >= 2400) {
            long long ph = (t - 2400) % 240;
            if (ph < 60) { dx = dz = 0; b = ph < 15 ? BTN_R : 0; }
            if (ph == 0 || ph == 14 || ph == 20 || ph == 40 || ph == 59) printf("offbat_subtest: t %lld ph %lld ink %.2f%c", t, ph, ink, 10);
        }
    }
    static int ryk = -2; if (ryk == -2) { const char *e = getenv("SPLAT_OFFBAT_RYTEST"); ryk = e ? atoi(e) : 0; }
    int rytest = ryk > 0 && o == &g_ob[ryk - 1] && fr - o->first >= 2900 && fr - o->first < 3400;
    if (rytest) { dx = dz = 0; b = BTN_ZR; }
    if (rytest && fr - o->first == 2950 && getenv("SPLAT_OFFBAT_WATCHOFF")) {      /* who reads this player field while it fires */
        uint64_t wo = strtoull(getenv("SPLAT_OFFBAT_WATCHOFF"), NULL, 16), wb = pl;
        if (getenv("SPLAT_OFFBAT_WATCHAIM")) wb = *(const uint64_t *)(uintptr_t)(pl + PLAYER_AIMC);
        rt_watch_arm(wb + wo, 4, 400); printf("offbat: watching +%llx%c", (unsigned long long)wo, 10);
    }
    uint64_t aim = rytest ? 0 : *(const uint64_t *)(uintptr_t)(pl + PLAYER_AIMC);
    /* pitch: a human's aim stays level (+0x284 y = 0) and the look up/down is an angle at aim +0x128 (radians, + = up;
     * the game copies it to player +0x5f4 / +0x604), which is what the shot uses (0x7101092768). Writing the pitch into
     * +0x284 tilted the body but the shots still flew level (user F9 flags 2026-12-18). */
    static int oldp = -1; if (oldp < 0) oldp = getenv("SPLAT_OFFBAT_OLDPITCH") ? 1 : 0;
    if (aim && oldp) { float *a = (float *)(uintptr_t)(aim + 0x284), h = sqrtf(1.0f - fy * fy); a[0] = nx * h; a[1] = fy; a[2] = nz * h; }
    else if (aim) { float *a = (float *)(uintptr_t)(aim + 0x284); a[0] = nx; a[1] = 0; a[2] = nz; *(float *)(uintptr_t)(aim + 0x128) = asinf(clampf(fy, -0.99f, 0.99f)); }
    if (getenv("SPLAT_OFFBAT_CAMPITCH")) {      /* research: the hidden camera's pitch (angle from straight down; 0.96 .. 1.92 seen) */
        float cp = 1.5707963f + asinf(clampf(fy, -0.99f, 0.99f)); cp = clampf(cp, 0.96f, 1.92f);
        *(float *)(uintptr_t)(pl + 0x958) = cp; *(float *)(uintptr_t)(pl + 0xb54) = cp;
    }
    /* left stick. The game reads it in a frame of its own (a camera-like yaw that does NOT follow the aim we write; it
     * lags and jumps now and then), so the frame is measured: every 8 frames, the way the bot really moved against the
     * stick it held gives the frame's yaw (world angle = yaw + atan2(-sx, sy)); smoothed. Until the first measurement,
     * the aim is used (right at spawn they agree). */
    if (fr - o->cam_fr >= 8) {
        float vx = p[0] - o->cam_p[0], vz = p[2] - o->cam_p[2], sm = o->cam_sx * o->cam_sx + o->cam_sy * o->cam_sy;
        if (o->cam_fr && sm > 0.8f && vx * vx + vz * vz > 6.0f * 6.0f && vx * vx + vz * vz < 60.0f * 60.0f) {
            float c = atan2f(vx, vz) - atan2f(-o->cam_sx, o->cam_sy);
            if (!o->cam_ok) { o->cam = wrap_pi(c); o->cam_ok = 1; } else o->cam = wrap_pi(o->cam + 0.5f * wrap_pi(c - o->cam));
            o->cam_upd = fr;
            if (g_diag) { const float *ff = (const float *)(uintptr_t)(pl + PLAYER_FWD); printf("offbat_cam: bot %d fr %lld meas %.0f est %.0f face %.0f%c", (int)(o - g_ob), fr, wrap_pi(c) * 57.3f, o->cam * 57.3f, atan2f(ff[0], ff[2]) * 57.3f, 10); }
        }
        memcpy(o->cam_p, p, sizeof o->cam_p); o->cam_fr = fr; o->cam_sx = o->cam_sy = 0;
    }
    float dl = sqrtf(dx * dx + dz * dz);
    if (dl > 1e-3f) {
        dx /= dl; dz /= dl;
        float th = atan2f(dx, dz) - (o->cam_ok ? o->cam : atan2f(nx, nz));
        *lx = -sinf(th); *ly = cosf(th);
    }
    o->last_stick = sqrtf(*lx * *lx + *ly * *ly); o->mv[0] = dx; o->mv[1] = dz;
    if (fr - o->cam_fr == 0 || (o->cam_sx == 0 && o->cam_sy == 0)) { o->cam_sx = *lx; o->cam_sy = *ly; }      /* the stick of this sample */
    {   float dm = dmg_of(pl); InterlockedIncrement(&g_dmg_n); if (dm > 0) InterlockedIncrement(&g_dmg_pos);
        if (dm > 0 && dm < o->last_dmg - 0.5f) InterlockedIncrement(&g_dmg_heal); if (dm > g_dmg_max) g_dmg_max = dm; if (dm > o->last_dmg + 0.5f) o->hurt_at = fr; o->last_dmg = dm; }
    if (g_specials_on) {   /* special: ready = use it in a fight once it has reacted, or after a while anyway (many specials paint) */
        float ready = o->gauge;      /* the real gauge (player + 0x11a8, 0..1); the game starts the special at >= 1 */
        /* used = the points drain (the ready flag stays set while the special runs); then no more presses for a while */
        if (o->sp_check_at && p[1] > o->sp_ymax) o->sp_ymax = p[1];
        if (o->sp_check_at && fr >= o->sp_check_at) { int died = o->deaths != o->sp_deaths0 || is_down(pl); int ok = !died && o->gauge < 0.9f; int rq = *(volatile uint8_t *)(uintptr_t)(pl + SP_REQ_OFF); *(volatile uint8_t *)(uintptr_t)(pl + SP_REQ_OFF) = 0;      /* a request not taken by now is dropped (it would fire later) */ if (ok) { InterlockedIncrement(&g_specials_ok); o->sp_busy_until = fr + 480; o->sp_active_until = fr + 600; } o->sp_check_at = 0;
            if (g_diag) printf("offbat_spuse: %s%s mode %d btn %x pts %d -> %d bot %d fr %lld rise %.0f g11a8 %.3f req %d%c", ok ? "ok" : "no", died ? "(splatted)" : "", o->sp_mode, o->sp_btn, o->sp_pts0, sp_points(pl), (int)(o - g_ob), fr - 120, o->sp_ymax - o->sp_y0, o->gauge, rq, 10); }
        if (ready >= 0.99f && fr >= o->sp_busy_until && o->mode != M_CLIMB_SWIM && o->mode != M_RETREAT && o->mode != M_CLIMB_INK) {
            if (!o->sp_ready_at) o->sp_ready_at = fr;
            int use = (o->enemy >= 0 && fr >= o->react_until && best < 150.0f * 150.0f) || fr - o->sp_ready_at > 900 + (long long)(5 - skill_of(o)) * 120 + (long long)(o->rng % 600);
            if (getenv("SPLAT_OFFBAT_FULLSP")) use = 1;
            if (use && fr >= o->sp_press_at) { if (g_sp_research) { b |= BTN_SPECIAL; o->sp_pulse_until = fr + 10; } else o->sp_req = 1; o->sp_press_at = fr + 150; o->sp_check_at = fr + 120; o->sp_pts0 = sp_points(pl); o->sp_y0 = o->sp_ymax = p[1]; o->sp_deaths0 = o->deaths; o->sp_mode = o->mode; o->sp_btn = b; InterlockedIncrement(&g_specials); }
        } else if (ready < 0.99f) o->sp_ready_at = 0;
        /* a few presses in a row (on, off, on ...): one single-frame press was often missed */
        if (fr < o->sp_pulse_until) { b &= ~(BTN_ZR | BTN_ZL); b |= BTN_SPECIAL; }      /* held ~10 frames, hands off the triggers */
        /* while the special runs (its gauge drains): ZR fires most specials (Inkjet, Sting Ray, Baller, Bubble Blower, Tenta
         * Missiles), R throws the bomb launchers' bombs; Splashdown, Ink Armor and Ink Storm need nothing more */
        {   /* SPLAT_OFFBAT_SPTEST=<k> test aid (with SPLAT_OFFBAT_VIEW=<k>, SSBU_SHOT_STEPS=1): bot k asks for its special at
             * frames 2400 and 6000 whatever its gauge; a shot (step_<frame>.bmp) and a line every 10 frames for 90 frames */
            static int spt = -2; if (spt == -2) { const char *e = getenv("SPLAT_OFFBAT_SPTEST"); spt = e ? atoi(e) : 0; }
            if (spt > 0 && o == &g_ob[spt - 1]) {
                if (fr == 2400 || fr == 6000) { o->sp_req = 1; o->sp_check_at = fr + 40; o->sp_pts0 = sp_points(pl); o->sp_y0 = o->sp_ymax = p[1]; o->sp_deaths0 = o->deaths;
                    printf("offbat_sptest: request fr %lld pts %d flag %d%c", fr, sp_points(pl), *(uint8_t *)(uintptr_t)(pl + 0x11c4), 10); }
                long long d = fr >= 6000 ? fr - 6000 : fr - 2400;
                if (d >= 0 && d <= 90 && d % 10 == 0) { nvn_front_shot_step((int)fr); printf("offbat_sptest: fr %lld y %.0f down %d pts %d%c", fr, p[1], is_down(pl), sp_points(pl), 10); }
            }
        }
        if (fr < o->sp_active_until) {
            if (o->gauge < o->gauge_prev - 1e-6f) o->sp_drain_at = fr;
            if (fr - o->sp_drain_at < 20) { b |= BTN_ZR; if ((fr / 15) % 3 == 0) b |= BTN_R; else b &= ~BTN_R; }
        }
    }
    {   /* SPLAT_OFFBAT_RYTEST=<k> research: bot k-1's right stick up (t 3000-3060) then down (3200-3260); its player
         * object and aim component every 2 frames (t 2900-3400) -> logs\run\rytest.bin */
        static int rk = -2; static FILE *rf; if (rk == -2) { const char *e = getenv("SPLAT_OFFBAT_RYTEST"); rk = e ? atoi(e) : 0; }
        if (rk > 0 && o == &g_ob[rk - 1]) {
            long long t = fr - o->first;
            if (t >= 3000 && t < 3060) *ry = 1.0f; else if (t >= 3200 && t < 3260) *ry = -1.0f;
            if (t >= 2900 && t < 3400 && !(t & 1)) {
                if (!rf) rf = fopen("logs\\run\\rytest.bin", "wb");
                uint64_t ac = *(const uint64_t *)(uintptr_t)(pl + PLAYER_AIMC); float hd[2] = {(float)t, *ry};
                if (rf && ac) { fwrite(hd, sizeof hd, 1, rf); fwrite((const void *)(uintptr_t)pl, 1, PLAYER_SIZE, rf); fwrite((const void *)(uintptr_t)ac, 1, 0x400, rf); fflush(rf); }
            }
        }
    }
    {   /* the trigger, per weapon: the brain asks for "fire" (ZR held); chargers and splatlings charge and then let go
         * (a charger fires on release; a splatling fires its volley, during which the trigger stays off); brellas tap
         * (one shotgun blast per press) and hold it (the shield) for a while after being hit in a fight */
        const int wc = o->wcls;
        if ((wc == W_CHARGER || wc == W_SPLATLING) && o->chg > 0) {
            if (fr < o->zr_wait_until) b &= ~BTN_ZR;
            else if (b & BTN_ZR) {
                if (!o->zr_held) { o->zr_held = 1; o->zr_from = fr; }
                int need = o->chg + (wc == W_CHARGER ? 4 : 0);
                if (o->enemy < 0 && wc == W_CHARGER) need = o->chg / 3;      /* painting: quick part charges */
                if (fr - o->zr_from >= need) { o->zr_held = 0; o->zr_wait_until = fr + (wc == W_SPLATLING ? o->volley : 3); b &= ~BTN_ZR; }
            } else o->zr_held = 0;
        } else if (wc == W_BRELLA) {
            if (o->enemy >= 0 && fr - o->hurt_at < 20 && fr >= o->shield_until + 120) o->shield_until = fr + 50;
            if (fr < o->shield_until) b |= BTN_ZR;
            else if (b & BTN_ZR) { if (fr - o->zr_from >= 22) o->zr_from = fr; else if (fr - o->zr_from >= 3) b &= ~BTN_ZR; }
        }
    }
    *btn = b;
    if (b & BTN_ZR) pm_paint(o->team, p, nx, nz);
    {   /* SPLAT_OFFBAT_TRACE=<k> (test aid): bot k (1-based in seen order) every 10 frames: position, wanted direction,
         * facing, stick, mode, next waypoint */
        static int tk = -2; if (tk == -2) { const char *e = getenv("SPLAT_OFFBAT_TRACE"); tk = e ? atoi(e) : 0; }
        if (tk > 0 && o == &g_ob[tk - 1] && fr % 10 == 0) {
            float w[3] = {0, 0, 0}; if (o->npath > 0) nav_pos(o->path[o->npath < 3 ? o->npath - 1 : 2], w);
            if (o->enemy >= 0) printf("offbat_aim %lld: ey %.0f d %.0f fy %.2f mode %d los %d zr %d en_local %d pos %.0f %.0f %.0f np %d%c", fr, o->dbg_ey, o->dbg_d, o->dbg_fy, o->mode, o->los, (b & BTN_ZR) != 0, g_ob[o->enemy].obj == g_local, p[0], p[1], p[2], o->npath, 10);
            printf("offbat_trace %lld: cam %.0f%s p %.1f %.1f %.1f want %.2f %.2f face %.2f %.2f stick %.2f %.2f m%d e%d np%d wp %.0f %.0f %.0f btn %x%c",
                   fr, o->cam * 57.2958f, o->cam_ok ? "" : "?", p[0], p[1], p[2], dx, dz, nx, nz, *lx, *ly, o->mode, o->enemy, o->npath, w[0], w[1], w[2], b, 10);
            const float *ac = aim ? (const float *)(uintptr_t)(aim + 0x120) : NULL; const float *pf = (const float *)(uintptr_t)(pl + 0x5d8);
            if (ac) printf("offbat_trace2 %lld: f %.2f %.2f %.2f f5e8 %.2f %.2f %.2f f5f4 %.2f ac120 %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f%c", fr, pf[0], pf[1], pf[2], pf[4], pf[5], pf[6], pf[7],
                           ac[0], ac[1], ac[2], ac[3], ac[4], ac[5], ac[6], ac[7], 10);
        }
    }
}

static Ob *btn_q_bot(Ctx *c) {
    uint64_t w = c->x[0]; if (!g_bots || w < 0x10000) return NULL;
    uint64_t pl = *(const uint64_t *)(uintptr_t)w;
    if (!pl || pl == g_local) return NULL;
    Ob *o = ob_find(pl); return (o && o->team >= 0) ? o : NULL;
}
/* The wrappers are replaced (their start is not a plain prologue, so no callable copy); this is their code: control type
 * != 0 -> 0; else test(pad, key & ~0x3f) || test(pad, key & 0x3f), pad = [[0x7102cff5e8]]. A bot: its own pad bits. */
static void btn_q(Ctx *c, void (*test)(Ctx *), int trig) {
    uint64_t w = c->x[0], key = c->x[1], pl = w >= 0x10000 ? *(const uint64_t *)(uintptr_t)w : 0;
    Ob *o = btn_q_bot(c); uint64_t st = ctrl_state();
    if (!test || !st || !pl || (!o && *(const uint32_t *)(uintptr_t)(pl + PLAYER_CTL) != 0)) { c->x[0] = 0; return; }
    volatile uint32_t *h = (volatile uint32_t *)(uintptr_t)(st + 0x10), *t = (volatile uint32_t *)(uintptr_t)(st + 0x94);
    uint32_t h0 = *h, t0 = *t; if (o) { *h = o->held; *t = o->trig; }
    uint64_t pad = *(const uint64_t *)(uintptr_t)CTRL_G; pad = pad ? *(const uint64_t *)(uintptr_t)pad : 0;
    uint64_t r = 0;
    if (pad) {
        Ctx c2 = *c; c2.x[0] = pad; c2.x[1] = key & ~0x3full; c2.x[30] = 0; test(&c2); r = c2.x[0] & 1;
        if (!r) { c2 = *c; c2.x[0] = pad; c2.x[1] = key & 0x3full; c2.x[30] = 0; test(&c2); r = c2.x[0] & 1; }
    }
    if (o) { *h = h0; *t = t0; }
    if (g_diag && !o && r && pl == g_local) {      /* research: which keys say yes for the local pad */
        static uint64_t seen[2][64]; int k = (int)(key & 63);
        if (!seen[trig][k]) { seen[trig][k] = 1; printf("offbat_key: %s key %llx yes (pad held %x)%c", trig ? "trig" : "held", (unsigned long long)key, h0, 10); }
    }
    c->x[0] = r; (void)trig;
}
static void btn_held_q_hook(Ctx *c) { btn_q(c, g_pad_held, 0); }
static void btn_trig_q_hook(Ctx *c) { btn_q(c, g_pad_trig, 1); }

/* the player's main update (0x7100ff25bc) runs after the input step; if the special start is checked there, it sees a
 * bot as not pad-driven and the local player's pad. While a bot is pressing its special, it gets its own pad and
 * control type 0 for that update too (E071 test). */
static void (*g_main_update)(Ctx *c);
static void main_update_hook(Ctx *c) {
    uint64_t pl = c->x[0], st; Ob *o = ob_find(pl);
    if (!g_sp_research || !o || pl == g_local || !((o->lastblk[0] | o->lastblk[0x22]) & BTN_SPECIAL) || !(st = ctrl_state())) { g_main_update(c); return; }      /* held or just released */
    uint8_t saved[0xa0]; memcpy(saved, (const void *)(uintptr_t)(st + 0x10), sizeof saved);
    memcpy((void *)(uintptr_t)(st + 0x10), o->lastblk, sizeof o->lastblk);
    uint64_t cb[10]; int ncb = ctrl_blocks(cb, 10); static uint8_t cs[10][0xa0];
    for (int k = 0; k < ncb; k++) { if (cb[k] == st) { cb[k] = 0; continue; } memcpy(cs[k], (const void *)(uintptr_t)(cb[k] + 0x10), 0xa0); memcpy((void *)(uintptr_t)(cb[k] + 0x10), o->lastblk, sizeof o->lastblk); }
    volatile int32_t *ctl = (volatile int32_t *)(uintptr_t)(pl + PLAYER_CTL); int32_t c0 = *ctl; *ctl = 0;
    g_main_update(c);
    *ctl = c0; memcpy((void *)(uintptr_t)(st + 0x10), saved, sizeof saved);
    for (int k = 0; k < ncb; k++) if (cb[k]) memcpy((void *)(uintptr_t)(cb[k] + 0x10), cs[k], 0xa0);
    InterlockedIncrement(&g_mu_wraps);
}
static void input_step_hook(Ctx *c) {
    uint64_t pl = c->x[0];
    Ob *o = ob_find(pl);
    if (o) o->steps++;
    if (o && o->steps == 120 && getenv("SPLAT_OFFBAT_WSCAN")) {      /* research: where the player keeps its main weapon id */
        static const int want[] = {210, 300, 1010, 1110, 3000, 5010, 230, 310};
        printf("offbat_wscan: ob %d local %d:", (int)(o - g_ob), pl == g_local);
        for (int off = 0; off < 0x8000; off += 4) { int32_t v = *(const int32_t *)(uintptr_t)(pl + off);
            for (int j = 0; j < 8; j++) if (v == want[j]) { printf(" %x=%d", off, v); break; } }
        printf("%c", 10); fflush(stdout);
    }
    uint64_t st;
    if (!g_bots || !o || !g_local || pl == g_local || o->team < 0 || !(st = ctrl_state())) { g_input_step(c); return; }
    float lx, ly, rx, ry; uint32_t btn;
    if (g_specials_on) {   /* the real special gauge (0..1), from the game's own getter (the value is stored encoded) */
        static void (*gfn)(Ctx *); if (!gfn) gfn = rt_guest_fn(SP_GAUGE_FN);
        if (gfn) { Ctx c2 = *c; c2.x[0] = pl + 0x11a8; c2.x[30] = 0; gfn(&c2); o->gauge_prev = o->gauge; o->gauge = c2.v[0].f[0];
            if (g_diag && frame_now() % 1800 == 0) printf("offbat_gauge: bot %d g11a8 %.3f pts %d flag %d%c", (int)(o - g_ob), o->gauge, sp_points(pl), *(uint8_t *)(uintptr_t)(pl + 0x11c4), 10); }
    }
    brain(o, pl, frame_now(), &lx, &ly, &rx, &ry, &btn);
    /* the bot's pad in the global controller state, only for this step */
    /* held = +0x10; pressed-this-frame ("trigger", what one-shot actions like the special read) = +0x94 */
    /* the whole pad block (0x7101962e48 builds it): +0x10 held, +0x14 + 4 b = frames bit b is held, +0x94 pressed,
     * +0x98 released, +0x9c repeat, +0xa0 sticks. All of it is the bot's during its step (the special reads more than
     * held/pressed: E071), then the local player's is put back. */
    uint8_t saved[0xa0]; memcpy(saved, (const void *)(uintptr_t)(st + 0x10), sizeof saved);
    uint64_t cb[10]; int ncb = g_sp_research ? ctrl_blocks(cb, 10) : 0; static uint8_t csaved[10][0xa0];
    for (int k = 0; k < ncb; k++) { if (cb[k] == st) { cb[k] = 0; continue; } memcpy(csaved[k], (const void *)(uintptr_t)(cb[k] + 0x10), 0xa0); }
    uint32_t blk[0x28]; memset(blk, 0, sizeof blk); float bs[4] = {lx, ly, rx, ry};
    o->trig = btn & ~o->prev_btn; o->held = btn;
    for (int k = 0; k < 32; k++) o->hcnt[k] = (btn >> k & 1) ? o->hcnt[k] + 1 : 0;
    blk[0] = btn; for (int k = 0; k < 32 && k + 1 < 0x21; k++) blk[1 + k] = o->hcnt[k];
    blk[0x21] = o->trig; blk[0x22] = o->prev_btn & ~btn; blk[0x23] = o->trig; memcpy(&blk[0x24], bs, sizeof bs);
    memcpy((void *)(uintptr_t)(st + 0x10), blk, sizeof blk); o->prev_btn = btn; memcpy(o->lastblk, blk, sizeof blk);
    for (int k = 0; k < ncb; k++) if (cb[k]) memcpy((void *)(uintptr_t)(cb[k] + 0x10), blk, sizeof blk);
    volatile int32_t *ctl = (volatile int32_t *)(uintptr_t)(pl + PLAYER_CTL);
    if (o->ctl_keep > 0 && --o->ctl_keep == 0) *ctl = o->ctl_saved;      /* the special's few pad-driven frames are over */
    int32_t ctl0 = o->ctl_keep > 0 ? o->ctl_saved : *ctl;
    *ctl = 0;
    g_input_step(c);
    /* the special is started outside this step and only for a pad-driven player (+0x358 == 0): keep the bot pad-driven
     * for a few frames after pressing it (its button queries answer from its own pad meanwhile) */
    if (o->sp_req) { *(volatile uint8_t *)(uintptr_t)(pl + SP_REQ_OFF) = 1; o->sp_req = 0; }      /* E071: "special requested" */
    if ((o->trig & BTN_SPECIAL) && g_sp_research) { o->ctl_saved = ctl0; o->ctl_keep = 4; }
    else if (o->ctl_keep <= 0) *ctl = ctl0;
    if (g_diag && (o->steps % 300) == 7) {      /* research: why a bot ignores its pad */
        static void (*nopad)(Ctx *); if (!nopad) nopad = rt_guest_fn(0x710135cee4ull);
        Ctx c2 = *c; c2.x[0] = pl; c2.x[30] = 0; uint64_t np = 9; if (nopad) { nopad(&c2); np = c2.x[0] & 1; }
        const float *sb = (const float *)(uintptr_t)(pl + 0x498);
        printf("offbat_why: %llx state %d +0x354 %x +0x430 %d +0x10e0 %d nopad %llu stick in %.2f %.2f -> block %.2f %.2f btn %x ink %.2f%c", (unsigned long long)(pl & 0xffffff),
            *(int *)(uintptr_t)(pl + 0x10e4), *(uint32_t *)(uintptr_t)(pl + 0x354), *(uint8_t *)(uintptr_t)(pl + 0x430), *(uint8_t *)(uintptr_t)(pl + 0x10e0),
            (unsigned long long)np, lx, ly, sb[0], sb[1], btn, ink_of(pl), 10); fflush(stdout);
    }
    memcpy((void *)(uintptr_t)(st + 0x10), saved, sizeof saved);
    for (int k = 0; k < ncb; k++) if (cb[k]) memcpy((void *)(uintptr_t)(cb[k] + 0x10), csaved[k], 0xa0);
}

static void report(long long fr) {
    int live = 0;
    for (int i = 0; i < g_nob; i++) if (fr - g_ob[i].last < 5) live++;
    { int nf, nn; nav_stats(&nf, &nn); printf("offbat: frame %lld: %d players updating (%d seen) paths %d/%d failed climbs %ld/%ld up details %ld specials %ld/%ld used retreats %ld ownswim %ld dmg>0 %ld/%ld heal %ld max %.0f", fr, live, g_nob, nn, nf + nn, g_climbs_up, g_climbs, g_details, g_specials_ok, g_specials, g_retreats, g_ownswim, g_dmg_pos, g_dmg_n, g_dmg_heal, g_dmg_max); }
    for (int i = 0; i < g_nob; i++) {
        if (fr - g_ob[i].last >= 5) continue;
        const float *p = pos_of(g_ob[i].obj);
        const float *f = (const float *)(uintptr_t)(g_ob[i].obj + PLAYER_FWD);
        printf(" | m%d tr%d np%d g(%.0f %.0f)%s", g_ob[i].mode, g_ob[i].tries, g_ob[i].npath, g_ob[i].goal[0], g_ob[i].goal[2], g_ob[i].explore ? "x" : "");
        if (g_ob[i].npath > 0) { float w[3]; int cn = nav_node_at(g_ob[i].last_p); nav_pos(cn, w); printf(" at[%.0f %.0f %.0f]", w[0], w[1], w[2]);
            for (int k = 0; k < g_ob[i].npath && k < 3; k++) { nav_pos(g_ob[i].path[k], w); printf("->[%.0f %.0f %.0f]", w[0], w[1], w[2]); } }
        printf(" %s%llx t%d ink %.2f/%.2f (%.0f %.0f %.0f) moved %.0f yaw %.0f err %.0f%s", g_ob[i].obj == g_local ? "*" : "", (unsigned long long)(g_ob[i].obj & 0xffffff), g_ob[i].team, ink_of(g_ob[i].obj),
               *(volatile uint64_t *)(uintptr_t)(g_ob[i].obj + PLAYER_INK) ? *(volatile float *)(uintptr_t)(*(volatile uint64_t *)(uintptr_t)(g_ob[i].obj + PLAYER_INK) + 60) : -1.0f,
               p[0], p[1], p[2], fabsf(p[0] - g_ob[i].p0[0]) + fabsf(p[2] - g_ob[i].p0[2]), atan2f(f[0], f[2]) * 57.3f, g_ob[i].aim_err * 57.3f, g_ob[i].enemy >= 0 ? " fighting" : "");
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
    {   /* SPLAT_OFFBAT_PADWATCH=<frame> research: watch the pad's button words (state +0x10 .. +0x98) from that frame
         * (with SPLAT_WATCH_READ=1 / SPLAT_WATCH_MASK: who reads them) */
        static long long pw = -2; if (pw == -2) { const char *e = getenv("SPLAT_OFFBAT_PADWATCH"); pw = e ? atoll(e) : -1; }
        uint64_t st; if (pw >= 0 && fr >= pw && (st = ctrl_state())) { rt_watch_arm(st + 0x10, 0x88, 60); pw = -1; }
    }
    {   /* SPLAT_OFFBAT_FULLSP=1 research: the local player's special points kept high ([pl + 0x1000] + 0x30) */
        static int fs = -1; if (fs < 0) fs = getenv("SPLAT_OFFBAT_FULLSP") ? 1 : 0;
        if (fs < 0) {} else if (fs == 1 && getenv("SPLAT_OFFBAT_FULLSP")[0] == '2') fs = 2;
        static long long fsat = -1; if (fsat < 0) { const char *e = getenv("SPLAT_OFFBAT_FULLSP_AT"); fsat = e ? atoll(e) : 1200; }
        if (fs == 2 && fr == fsat) for (int i = 0; i < g_nob; i++) { uint64_t c = *(const uint64_t *)(uintptr_t)(g_ob[i].obj + 0x1000); if (c && (g_ob[i].obj != g_local || getenv("SPLAT_OFFBAT_FULLSP_LOCAL"))) *(int32_t *)(uintptr_t)(c + 0x30) = 1000; }
        if (fs == 2 && fr % 60 == 0 && fr >= fsat - 60 && fr <= fsat + 1200 && pl == g_local) { char ln[400]; int n = snprintf(ln, sizeof ln, "offbat_sp %lld:", fr);
            for (int i = 0; i < g_nob && n < 360; i++) n += snprintf(ln + n, sizeof ln - (size_t)n, " %d:%d/%d", i, sp_points(g_ob[i].obj), *(uint8_t *)(uintptr_t)(g_ob[i].obj + 0x11c4));
            printf("%s%c", ln, 10); }
        if (fs && pl == g_local) { uint64_t c = *(const uint64_t *)(uintptr_t)(pl + 0x1000); if (c && fs == 1) *(int32_t *)(uintptr_t)(c + 0x30) = 1000;
            if (fr % (fs == 2 ? 60 : 300) == 0) printf("offbat_fullsp: fr %lld pts %d ready11c4 %d fa0+2c %.2f%c", fr, c ? *(int32_t *)(uintptr_t)(c + 0x30) : -1, *(uint8_t *)(uintptr_t)(pl + 0x11c4), sp_ready(pl), 10); }
    }
    if (fld == -2) { fld = -1; const char *e = getenv("SPLAT_OFFBAT_WATCH"); if (e) sscanf(e, "%i,%i,%i,%lld", &fld, &wo, &wl, &wf); }
    if (fld < 0 || pl != g_local || fr < wf) return;
    uint64_t q = fld ? *(const uint64_t *)(uintptr_t)(pl + fld) : pl;
    rt_watch_arm(q + (uint64_t)wo, (uint64_t)wl, 12);
    printf("offbat: frame %lld: watching %llx + 0x%x (player +0x%x)%c", fr, (unsigned long long)q, wo, fld, 10); fflush(stdout);
    fld = -1;
}

static void at_exit_save(const char *d) { (void)d; nav_save(); }

/* Settings (launcher Options > GAME, 2026-12-19): config\game.ini next to graphics/audio, section [offline_battles]:
 * team_size 3|4, ally_skill / enemy_skill 1..10, specials 0|1, names 0|1. Environment variables still win. */
static char g_cfg_path[MAX_PATH];
static const char *cfg_path(void) {
    if (!g_cfg_path[0]) { char exe[MAX_PATH], tmp[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH); char *q = strrchr(exe, '\\'); if (q) *q = 0;
        snprintf(tmp, sizeof tmp, "%s\\..\\config\\game.ini", exe); if (!_fullpath(g_cfg_path, tmp, MAX_PATH)) snprintf(g_cfg_path, sizeof g_cfg_path, "%s", tmp); }
    return g_cfg_path;
}
int offbat_cfg_get(const char *key, int def) { return (int)GetPrivateProfileIntA("offline_battles", key, def, cfg_path()); }
void offbat_cfg_set(const char *key, int v) { char b[16]; snprintf(b, sizeof b, "%d", v); WritePrivateProfileStringA("offline_battles", key, b, cfg_path()); }
static int env_or_cfg(const char *env, const char *key, int def) { const char *e = getenv(env); return e ? atoi(e) : offbat_cfg_get(key, def); }
static int clamp_skill(int k) { return k < 1 ? 1 : k > 10 ? 10 : k; }

/* 4 v 4 (2026-12-19): the Versus dummy match 0x71001b30fc fills 6 player slots, or 8 when the debug flag
 * "EnableMaxPlayerTest" is on. The flag is looked up by name through 0x710170c38c(debug params, SafeString *name, 1),
 * which returns a pointer to the bool or NULL. With bots on we answer that one name with true (SPLAT_OFFBAT_PLAYERS=6:
 * the old 3 v 3). */
#define DBG_FLAG_LOOKUP 0x710170c38cull
static void (*g_dbg_lookup)(Ctx *c);
static uint8_t g_true = 1;
static void dbg_lookup_hook(Ctx *c) {
    uint64_t ss = c->x[1]; const char *nm = ss ? *(const char *const *)(uintptr_t)(ss + 8) : NULL;
    if (nm && !strcmp(nm, "EnableMaxPlayerTest")) { static int said; if (!said) { said = 1; printf("offbat: 8 players (EnableMaxPlayerTest answered true)%c", 10); fflush(stdout); }
        c->x[0] = (uint64_t)(uintptr_t)&g_true; return; }
    g_dbg_lookup(c);
}
/* Bot names (2026-12-19; user decision in OFFLINE_BATTLES_PLAN.md section 5: a word bank of two words, "Spicy" +
 * "Seaweed" -> "Spicy Seaweed", never real players' names). 0x71001b2764(slot info, ...) fills an empty player slot
 * ("Player%d" at +0x16, UTF-16, at most 16 characters + end; the slot number at +0x10); after it runs, the slot gets a
 * name from the two lists (a new mix every boot, no word used twice in a match). SPLAT_OFFBAT_NAMES=0: "PlayerN". */
#define SLOT_FILL 0x71001b2764ull
static void (*g_slot_fill)(Ctx *c);
static const char *const g_name_a[] = { "Spicy", "Salty", "Fizzy", "Soggy", "Zesty", "Inky", "Briny", "Sunny", "Lucky",
    "Speedy", "Sneaky", "Sleepy", "Bouncy", "Crispy", "Mighty", "Fresh", "Tiny", "Wobbly", "Snappy", "Glossy" };
static const char *const g_name_b[] = { "Seaweed", "Squid", "Urchin", "Shrimp", "Clam", "Kelp", "Mackerel", "Coral",
    "Barnacle", "Prawn", "Krill", "Minnow", "Starfish", "Sardine", "Pollock", "Tuna", "Oyster", "Anchovy", "Eel", "Mussel" };
static int g_looks = 1, g_octo_pct = 0, g_names = 1, g_weapons = 1;
/* Bot weapons (Phase 4, 2026-12-19): main weapon ids from Mush/WeaponInfo_Main (sub + special come with the main, from the
 * game's own set builder 0x71000e90a0(set, main id); the slot's set is 16 bytes at +0x4c). First wave = the classes a
 * hold-to-fire brain can use: Shooters, Blasters, Rollers, Brushes, Sloshers, Dualies (Chargers, Splatlings and Brellas
 * need their own fire logic first). amiibo / Octo Expansion-only mains left out. */
#define WSET_FN 0x71000e90a0ull
static const int g_wave1[] = {
    0, 1, 2, 10, 11, 12, 20, 21, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62, 70, 71, 72, 80, 81, 90, 91, 300, 301, 302,
    310, 311, 312, 400, 401,                                                                /* Shooters */
    200, 201, 202, 210, 211, 220, 221, 222, 230, 231, 240, 241, 242, 250, 251,              /* Blasters */
    1000, 1001, 1010, 1011, 1012, 1020, 1021, 1022, 1030, 1031,                             /* Rollers */
    1100, 1101, 1102, 1110, 1111, 1112,                                                     /* Brushes */
    3000, 3001, 3002, 3010, 3011, 3020, 3021, 3022, 3030, 3031, 3040, 3041,                 /* Sloshers */
    5000, 5001, 5002, 5010, 5011, 5012, 5020, 5021, 5022, 5030, 5031, 5040, 5041,           /* Dualies */
    2000, 2001, 2002, 2010, 2011, 2012, 2020, 2021, 2022, 2030, 2031, 2040, 2041, 2050, 2051, 2052, 2060, 2061,      /* Chargers (wave 2) */
    4000, 4001, 4002, 4010, 4011, 4012, 4020, 4021, 4030, 4031, 4040, 4041,                 /* Splatlings */
    6000, 6001, 6010, 6011, 6012, 6020, 6021, 6022 };                                       /* Brellas */
static int g_slot_main[8];      /* the main weapon given to each slot (-1 = the game's own) */      /* bot looks: the game's own random looks + gear (Options > GAME) */
static void slot_fill_hook(Ctx *c) {
    uint64_t info = c->x[0];
    /* slot 0 is the local player (2026-12-19: its player object got slot 0's weapon): leave it to the game entirely */
    if (!info || *(const int32_t *)(uintptr_t)(info + 0x10) == 0) { g_slot_fill(c); return; }
    if (g_looks) {      /* the filler's random mode (x2 = 0: random hair, skin, eyes, legwear, gear); x3 = 1 Inkling, 2 Octoling */
        static unsigned rs = 0; if (!rs) rs = (unsigned)GetTickCount() * 2654435761u | 1u;
        rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5;      /* xorshift32 */
        c->x[2] = 0; c->x[3] = (rs % 100u) < (unsigned)g_octo_pct ? 2 : 1;
    }
    {   /* gear: the slots (+0x64 head, +0x84 clothes, +0xa4 shoes; 0x20 each: id, level, slots, main ability, 3 subs) must
         * hold shop / SplatNet gear, ids 1000..19999 (below: defaults; 20000 and up: amiibo, Hero / Octo sets, unused):
         * the whole roll is redone until they do (at most 12 times) */
        Ctx keep = *c; int tries = 0;
        for (;;) {
            g_slot_fill(c);
            if (!g_looks || !info) break;
            int ok = 1; for (int k = 0; k < 3; k++) { uint32_t id = *(const uint32_t *)(uintptr_t)(info + 0x64 + 0x20 * k); if (id < 1000 || id >= 20000) ok = 0; }
            if (ok || ++tries >= 12) break;
            *c = keep;
        }
    }
    if (!info) return;
    {   int slot = *(const int32_t *)(uintptr_t)(info + 0x10);
        if (g_weapons && slot >= 0 && slot < 8) {
            static void (*wfn)(Ctx *); if (!wfn) wfn = rt_guest_fn(WSET_FN);
            static unsigned rw = 0; if (!rw) rw = (unsigned)GetTickCount() * 2246822519u | 1u;
            rw ^= rw << 13; rw ^= rw >> 17; rw ^= rw << 5;
            int id = g_wave1[rw % (sizeof g_wave1 / sizeof g_wave1[0])];
            const char *fx = getenv("SPLAT_OFFBAT_WEAPON_LIST");      /* test aid: "id,id,..." per slot */
            if (fx) { int k = 0; const char *q = fx; while (*q && k < slot) { if (*q++ == ',') k++; } if (*q) id = atoi(q); }
            if (wfn) { Ctx c2 = *c; c2.x[0] = info + 0x4c; c2.x[1] = (uint64_t)(uint32_t)id; c2.x[30] = 0; wfn(&c2); g_slot_main[slot] = id; }
            printf("offbat_weapon: slot %d main %d set %d %d %d %d%c", slot, id, ((const int32_t *)(uintptr_t)(info + 0x4c))[0], ((const int32_t *)(uintptr_t)(info + 0x4c))[1],
                   ((const int32_t *)(uintptr_t)(info + 0x4c))[2], ((const int32_t *)(uintptr_t)(info + 0x4c))[3], 10); fflush(stdout);
        }
    }
    if (getenv("SPLAT_OFFBAT_LOOKLOG")) { const uint32_t *w = (const uint32_t *)(uintptr_t)(info + 0x3c);
        printf("offbat_look: slot %d type %u hair %u skin %u eye %u tank %u btm %u | gear", *(const int32_t *)(uintptr_t)(info + 0x10), w[0], w[1], w[2], w[3],
               *(const uint32_t *)(uintptr_t)(info + 0xc4), *(const uint32_t *)(uintptr_t)(info + 0xc8));
        for (int k = 0; k < 3; k++) { const uint32_t *g = (const uint32_t *)(uintptr_t)(info + 0x64 + 0x20 * k); printf(" |"); for (int j = 0; j < 8; j++) printf(" %x", g[j]); }
        printf("%c", 10); fflush(stdout); }
    if (!g_names) return;
    enum { NA = sizeof g_name_a / sizeof g_name_a[0], NB = sizeof g_name_b / sizeof g_name_b[0] };
    static unsigned ra = 0xffffffffu, rb; if (ra == 0xffffffffu) { unsigned t = (unsigned)GetTickCount(); ra = t % NA; rb = (t / NA) % NB; }
    int slot = *(const int32_t *)(uintptr_t)(info + 0x10); if (slot < 0) slot = 0;
    char nm[40]; const char *wa = g_name_a[(ra + (unsigned)slot * 3u) % NA], *wb = g_name_b[(rb + (unsigned)slot * 7u) % NB];
    snprintf(nm, sizeof nm, "%s %s", wa, wb);
    if (strlen(nm) > 16) snprintf(nm, sizeof nm, "%s", wb);      /* too long for the game's name field */
    uint16_t *w = (uint16_t *)(uintptr_t)(info + 0x16); int k = 0;
    for (; nm[k] && k < 16; k++) w[k] = (uint16_t)(uint8_t)nm[k];
    w[k] = 0;
}
/* The Deca Tower (Phase 5, 2026-12-19). Offline, the tower's lobby (scene Lobby/Versus) asks "To play this game mode,
 * you need to connect to the Internet. Cool?"; "Cool" sends the game to DayChange (the title screen: no network). With
 * offline battles on (game.ini [offline_battles] tower=1, the default), scene_jump.c turns that change into a Versus
 * match on a stage from here, with bots; after it the game comes back to the lobby by itself, and "Not cool" leaves.
 * Stages: the 23 Turf War stages (MapInfo ids 0-22, the newest layouts), walk graphs from tools/70 (cache\offbat_nav). */
static int g_tower = 0; static char g_tower_map[48];
static const char *const g_tw_stages[] = {
    "Fld_Ditch02_Vss", "Fld_Unduck00_Vss", "Fld_Venue02_Vss", "Fld_Wave00_Vss", "Fld_Upland00_Vss", "Fld_Nagasaki00_Vss",
    "Fld_Tuzura00_Vss", "Fld_Amida01_Vss", "Fld_Pillar00_Vss", "Fld_Maze02_Vss", "Fld_Kawa00_Vss", "Fld_SkatePark02_Vss",
    "Fld_Line00_Vss", "Fld_Warehouse01_Vss", "Fld_Tunnel02_Vss", "Fld_UpDown01_Vss", "Fld_Court00_Vss", "Fld_Quarry01_Vss",
    "Fld_Athletic01_Vss", "Fld_Carousel00_Vss", "Fld_Nakasu02_Vss", "Fld_Office01_Vss", "Fld_Mirror00_Vss" };
static const char *tower_pick(void);
const char *splat2_offbat_tower_stage(void) {      /* scene_jump.c: the lobby's "Cool" -> a match; NULL = leave it alone */
    if (!g_tower) return NULL;
    {   /* user 2026-12-19: the tower must show the real lobby menus offline, not jump into a match at "Cool"; the jump
         * stays as a test aid only (SPLAT_OFFBAT_TOWER_QUICK=1) */
        static int q = -1; if (q < 0) { const char *e = getenv("SPLAT_OFFBAT_TOWER_QUICK"); q = e && atoi(e); } if (!q) return NULL; }
    return tower_pick();
}
const char *splat2_offbat_tower_match(void) {      /* scene_jump.c: the lobby's own matchmaking (Match/Versus) -> our bot match */
    return g_tower ? tower_pick() : NULL;
}
static const char *tower_pick(void) {
    enum { NS = sizeof g_tw_stages / sizeof g_tw_stages[0] };
    const char *fx = getenv("SPLAT_OFFBAT_TOWER_STAGE");      /* test aid: always this stage */
    static unsigned r = 0; if (!r) r = (unsigned)GetTickCount() * 2654435761u | 1u;
    const char *m; int guard = 0;
    do { r ^= r << 13; r ^= r >> 17; r ^= r << 5; m = g_tw_stages[r % NS]; } while (!strcmp(m, g_tower_map) && ++guard < 8);      /* not the same twice */
    if (fx && *fx) m = fx;
    snprintf(g_tower_map, sizeof g_tower_map, "%s", m);
    g_bots = 1;      /* the tower's matches are bot matches */
    printf("offbat: Deca Tower: offline match on %s%c", g_tower_map, 10); fflush(stdout);
    return g_tower_map;
}
static const char *offbat_stage(void) { return g_tower_map[0] ? g_tower_map : getenv("SPLAT_SCENE_MAP"); }
void splat2_offbat_init(void) {
    const char *e = getenv("SPLAT_OFFBAT_BOTS");
    g_tower = env_or_cfg("SPLAT_OFFBAT_TOWER", "tower", 0) != 0;      /* off by default (user 2026-12-19), see offline_lobby.c */
    if ((!e || !atoi(e)) && !g_tower) return;
    g_looks = env_or_cfg("SPLAT_OFFBAT_LOOKS", "looks", 1) != 0;
    g_weapons = env_or_cfg("SPLAT_OFFBAT_WEAPONS", "weapons", 1) != 0; for (int i = 0; i < 8; i++) g_slot_main[i] = -1;
    {   /* Octolings among the bots: "octolings" = -1 auto (none until the save's Octo Expansion clear is mapped), else 0..100 % */
        int op = env_or_cfg("SPLAT_OFFBAT_OCTO", "octolings", -1); g_octo_pct = op < 0 ? 0 : op > 100 ? 100 : op; }
    g_names = env_or_cfg("SPLAT_OFFBAT_NAMES", "names", 1) != 0;
    if (g_names || g_looks || g_weapons) { g_slot_fill = rt_hook_direct(SLOT_FILL, slot_fill_hook); printf("offbat: bot names %s, looks %s (Octolings %d %%), hook %s%c", g_names ? "on" : "off", g_looks ? "random" : "default", g_octo_pct, g_slot_fill ? "on" : "NOT available", 10); }
    { int n = env_or_cfg("SPLAT_OFFBAT_PLAYERS", "team_size", 4); if (n == 6 || n == 3) return; }      /* 3 = 3 v 3 (the ini), 6 = 6 players (env) */
    g_dbg_lookup = rt_hook_direct(DBG_FLAG_LOOKUP, dbg_lookup_hook);
    printf("offbat: 4 v 4 hook %s%c", g_dbg_lookup ? "on" : "NOT available", 10); fflush(stdout);
}
void offbat_player_tick(uint64_t pl) {
    if (!g_init) {
        g_init = 1;
        const char *e;
        g_diag = (e = getenv("SPLAT_OFFBAT_DIAG")) && atoi(e); if (g_diag && atoi(e) > 1) g_diag_every = atoi(e);
        g_bots = ((e = getenv("SPLAT_OFFBAT_BOTS")) && atoi(e)) || g_bots;      /* || the Deca Tower may have switched them on already */
        g_test = (e = getenv("SPLAT_OFFBAT_TEST")) ? atoi(e) : 0;
        if (g_bots || g_diag || g_tower) {
            g_input_step = rt_hook_direct(INPUT_STEP, input_step_hook);
            g_pad_held = rt_guest_fn(0x71000d5d28ull); g_pad_trig = rt_guest_fn(0x71000d5d58ull);
            g_specials_on = env_or_cfg("SPLAT_OFFBAT_SPECIALS", "specials", 1) != 0; g_sp_research = (e = getenv("SPLAT_OFFBAT_SPECIALS")) && atoi(e) == 2;
            g_skill_ally = clamp_skill(env_or_cfg("SPLAT_OFFBAT_ALLY_SKILL", "ally_skill", 5)); g_skill_enemy = clamp_skill(env_or_cfg("SPLAT_OFFBAT_ENEMY_SKILL", "enemy_skill", 5));
            printf("offbat: skill allies %d enemies %d, specials %s%c", g_skill_ally, g_skill_enemy, g_specials_on ? "on" : "off", 10);
            int hq = g_sp_research && g_pad_held && g_pad_trig && rt_replace_direct(BTN_HELD_Q, btn_held_q_hook) && rt_replace_direct(BTN_TRIG_Q, btn_trig_q_hook);
            printf("offbat: button query hooks %s%c", hq ? "on" : "off", 10);
            if (g_sp_research) { g_main_update = rt_hook_direct(0x7100ff25bcull, main_update_hook); printf("offbat: main update hook %s%c", g_main_update ? "on" : "NOT available", 10); }
            printf("offbat: bots %s, input step hook %s%c", g_bots ? "on" : "off", g_input_step ? "on" : "NOT available", 10); fflush(stdout);
            if (!g_input_step) g_bots = g_tower = 0;
            if (g_bots || g_tower) rt_at_exit(at_exit_save);
        }
    }
    if (!pl || !(g_bots || g_diag || g_test)) return;
    long long fr = frame_now();
    {   Ob *k = ob_find(pl); if (k && k->ctl_keep > 0) goto known; }      /* a bot pad-driven for its special is not the local player */
    if (*(volatile int32_t *)(uintptr_t)(pl + PLAYER_CTL) == 0 && g_local != pl) {
        g_local = pl; g_nob = 0;      /* a new local player = a new scene: forget the old list */
        if (g_bots) { nav_save(); nav_load(offbat_stage()); pm_reset(); }
        printf("offbat: frame %lld: local player %llx%c", fr, (unsigned long long)pl, 10); fflush(stdout);
    }
known:;
    Ob *o = ob_find(pl);
    if (!o) {
        if (g_nob == OB_MAX) return;
        o = &g_ob[g_nob++]; memset(o, 0, sizeof *o);
        o->obj = pl; o->first = fr; o->team = -1; o->enemy = -1; o->nav_last = -1; o->goal_node = -1; o->via_a = o->via_b = -1;
        memcpy(o->p0, pos_of(pl), sizeof o->p0);
    }
    if (o->team < 0 && g_local) o->team = team_of_spawn(o->p0);
    o->last = fr; o->n++;
    if (g_bots && (o->n & 3) == 0) {      /* every player teaches the walk graph */
        const float *p = pos_of(pl);
        float jx = p[0] - o->last_p[0], jz = p[2] - o->last_p[2];
        if (o->nring && jx * jx + jz * jz > 60.0f * 60.0f) {      /* teleported (respawn, super jump) */
            int k0 = (o->nring - 1) & 7; float drop = 0;
            for (int k = 1; k < 8 && k < o->nring; k++) { float d = o->ring_y[(o->nring - 1 - k) & 7] - o->ring_y[k0]; if (d > drop) drop = d; }
            if (drop > 40.0f)      /* it fell before: the ways into the fall are not ways */
                for (int k = 1; k < 6 && k < o->nring; k++) for (int t = 0; t < 4; t++) nav_bad(o->ring[(o->nring - 1 - k) & 7], o->ring[(o->nring - k) & 7]);
            o->nav_last = -1; o->nring = 0;
        }
        nav_observe(&o->nav_last, p);
        if (o->nav_last >= 0) { o->ring[o->nring & 7] = o->nav_last; o->ring_y[o->nring & 7] = p[1]; o->nring++; }
        memcpy(o->last_p, p, sizeof o->last_p);
    }
    if (g_bots && pl == g_local && fr % 1800 == 0) nav_save();
    if (pl == g_local) {   /* SPLAT_OFFBAT_LWATCH=<hex off>,<frame>[,a] research: watch the local player's field (,a = in its aim component) */
        static int on = -1; static unsigned wo; static long long wf; static char wa;
        if (on < 0) { const char *e = getenv("SPLAT_OFFBAT_LWATCH"); on = e && sscanf(e, "%x,%lld,%c", &wo, &wf, &wa) >= 2; }
        if (on && fr == wf) {
            uint64_t base = wa == 'a' ? *(const uint64_t *)(uintptr_t)(pl + PLAYER_AIMC) : wa == 's' ? *(const uint64_t *)(uintptr_t)(pl + 0x1000) : pl, len = 4;
            if (wa >= '0' && wa <= '9') { uint64_t cb[10]; int n = ctrl_blocks(cb, 10); printf("offbat: pad blocks: merged %llx", (unsigned long long)ctrl_state());
                for (int k = 0; k < n; k++) printf(" [%d] %llx", k, (unsigned long long)cb[k]); printf("%c", 10);
                base = wa - '0' < n ? cb[wa - '0'] : ctrl_state(); if (wa == '9') base = ctrl_state(); len = 0xa0; }
            rt_watch_arm(base + wo, len, 4000); printf("offbat: local watch %llx +%x armed%c", (unsigned long long)base, wo, 10); }
    }
    if (pl == g_local) {   /* test runs: SPLAT_OFFBAT_EXIT_AT_END=1 quits once the match is over (every player down together for
                            * 2 s after frame 9000: the end screen); SPLAT_OFFBAT_EXIT_FRAME=<n> quits at frame n */
        static int ea = -1; static long long ef = -1, all_since;
        if (ea < 0) { ea = getenv("SPLAT_OFFBAT_EXIT_AT_END") ? 1 : 0; const char *e = getenv("SPLAT_OFFBAT_EXIT_FRAME"); ef = e ? atoll(e) : 0; }
        int quit = ef > 0 && fr >= ef;
        if (ea && fr > 9000 && g_nob >= 2) {
            int all = 1; for (int i = 0; i < g_nob && all; i++) if (fr - g_ob[i].last <= 5 && !is_down(g_ob[i].obj)) all = 0;
            if (!all) all_since = 0; else if (!all_since) all_since = fr; else if (fr - all_since >= 120) quit = 1;
        }
        if (quit) { if (g_bots) nav_save();
            {   /* per team: splats taken and the paint estimate (cells over half ours), for comparing skill settings */
                const Ob *lo = ob_find(g_local); int lt = lo ? lo->team : -1, dth[2] = {0, 0}; float pc[2] = {0, 0};
                for (int i = 0; i < g_nob; i++) if ((g_ob[i].team == 0 || g_ob[i].team == 1) && g_ob[i].obj != g_local) dth[g_ob[i].team] += (int)g_ob[i].deaths;      /* bots only */
                for (int t = 0; t < 2; t++) for (int i2 = 0; i2 < PM_N; i2++) for (int j2 = 0; j2 < PM_N; j2++) pc[t] += g_pm[t][i2][j2] > 0.5f;
                printf("offbat_result: team 0%s bots splatted %d, painted cells %.0f | team 1%s bots splatted %d, painted cells %.0f | skill allies %d enemies %d%c",
                    lt == 0 ? " (human)" : "", dth[0], pc[0], lt == 1 ? " (human)" : "", dth[1], pc[1], g_skill_ally, g_skill_enemy, 10); }
            printf("offbat: test run over at frame %lld, exiting%c", fr, 10); fflush(stdout); Sleep(100); ExitProcess(0); }
    }
    {   /* SPLAT_OFFBAT_PERCH=1 (test aid): from frame 1500 the local player is held on the highest walk-graph point within
         * 400 of the map centre (Humpback: the middle hill) facing down at the field; its splats are counted (bots shooting up) */
        static int on = -1; static float hp[3]; static int downs, was;
        if (on < 0) on = getenv("SPLAT_OFFBAT_PERCH") ? 1 : 0;
        if (on && pl == g_local && fr > 1500) {
            if (on == 1) { float best = -1e9f, pr = getenv("SPLAT_OFFBAT_PERCH_R") ? (float)atof(getenv("SPLAT_OFFBAT_PERCH_R")) : 150.0f; for (int i = 0; i < nav_count(); i++) { float q[3]; nav_pos(i, q); if (q[0] * q[0] + q[2] * q[2] < pr * pr && q[1] > best) { best = q[1]; memcpy(hp, q, sizeof hp); } }
                           on = 2; memcpy(g_perch, hp, sizeof hp); g_perch_ok = 1; printf("offbat_perch: at %.0f %.0f %.0f%c", hp[0], hp[1], hp[2], 10); }
            if (getenv("SPLAT_OFFBAT_LSCAN") && !(fr & 3)) {      /* research: the perched player's object every 4 frames */
                static FILE *lf; if (!lf) lf = fopen("logs\\run\\lscan.bin", "wb");
                static int comp[96], nc = -1;      /* plus every pointed-to block of 0x400 that is readable */
                if (nc < 0) { nc = 0; for (int k = 0; k + 8 <= PLAYER_SIZE && nc < 96; k += 8) { uint64_t v = *(const uint64_t *)(uintptr_t)(pl + k); MEMORY_BASIC_INFORMATION mi;
                    if (v < 0x10000 || (v & 7) || !VirtualQuery((void *)(uintptr_t)v, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !(mi.Protect & (PAGE_READWRITE))) continue;
                    if ((uintptr_t)mi.BaseAddress + mi.RegionSize < v + 0x400) continue;
                    comp[nc++] = k; } printf("offbat_lscan: %d blocks%c", nc, 10); }
                if (lf) { float hd[2] = {(float)fr, (float)is_down(pl)}; int32_t n2 = nc; fwrite(hd, sizeof hd, 1, lf); fwrite(&n2, 4, 1, lf); fwrite((const void *)(uintptr_t)pl, 1, PLAYER_SIZE, lf);
                          for (int c = 0; c < nc; c++) { int32_t off = comp[c]; fwrite(&off, 4, 1, lf); fwrite((const void *)(uintptr_t)*(const uint64_t *)(uintptr_t)(pl + comp[c]), 1, 0x400, lf); } fflush(lf); }
            }
            int dn = is_down(pl);
            if (dn && !was) { downs++; printf("offbat_perch: splatted #%d at frame %lld%c", downs, fr, 10); }
            was = dn;
            static int uk = -2; if (uk == -2) { const char *e = getenv("SPLAT_OFFBAT_UPTEST"); uk = e ? atoi(e) : 0; }
            int tk = -1; (void)uk;
            if (tk < 0) { int lt = -1; float bd = 1e30f; for (int i = 0; i < g_nob; i++) if (g_ob[i].obj == pl) lt = g_ob[i].team;      /* else: the nearest enemy */
                          for (int i = 0; i < g_nob; i++) { if (g_ob[i].obj == pl || g_ob[i].team == lt || fr - g_ob[i].last > 5 || is_down(g_ob[i].obj)) continue;
                              const float *q = pos_of(g_ob[i].obj); float ddx = q[0] - hp[0], ddz = q[2] - hp[2], dd = ddx * ddx + ddz * ddz; if (dd < bd) { bd = dd; tk = i; } } }
            if (tk >= 0) { uint64_t aimc = *(const uint64_t *)(uintptr_t)(pl + PLAYER_AIMC); const float *bq = pos_of(g_ob[tk].obj);
                if (aimc) { float v[3] = {bq[0] - hp[0], bq[1] - hp[1] - 10.0f, bq[2] - hp[2]}, l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) + 1e-6f; float *a = (float *)(uintptr_t)(aimc + 0x284); a[0] = v[0] / l; a[1] = v[1] / l; a[2] = v[2] / l; } }
            if (!dn && on != 3 && !getenv("SPLAT_OFFBAT_PERCH_POINT")) { static const int po[3] = {PLAYER_POS, 0x754, 0xeb0}; for (int k = 0; k < 3; k++) { float *q = (float *)(uintptr_t)(pl + po[k]); q[0] = hp[0]; q[1] = hp[1] + 2.0f; q[2] = hp[2]; } }
        }
    }
    {   /* SPLAT_OFFBAT_VIEW=<k> (test aid): the local player is put behind bot k (1-based in seen order) every frame, so the
         * camera, which follows the local player, shows that bot */
        static int vk0 = -2; if (vk0 == -2) { const char *e = getenv("SPLAT_OFFBAT_VIEW"); vk0 = e ? atoi(e) : 0; }
        int vk = g_obd_follow >= 0 ? g_obd_follow : vk0;      /* the debug window's choice first */
        if (pl == g_local) g_spectating = vk > 0 && vk < g_nob && g_ob[vk].obj != g_local && fr > 1500;
        if (vk > 0 && pl == g_local && vk < g_nob && g_ob[vk].obj != g_local && fr > 1500) {
            const float *bp = pos_of(g_ob[vk].obj), *bf = (const float *)(uintptr_t)(g_ob[vk].obj + PLAYER_FWD);
            static const int offs[3] = {PLAYER_POS, 0x754, 0xeb0};
            /* over the shoulder: 55 behind, 22 up, looking the way the bot aims (its pitch too, a bit down) */
            float hl = sqrtf(bf[0] * bf[0] + bf[2] * bf[2]) + 1e-6f, hx = bf[0] / hl, hz = bf[2] / hl;
            static int high = -1; if (high < 0) high = getenv("SPLAT_OFFBAT_VIEWHIGH") ? 1 : 0;
            static int side = -1; if (side < 0) side = getenv("SPLAT_OFFBAT_VIEWSIDE") ? 1 : 0;
            float back = high ? 90.0f : 55.0f, up = high ? 60.0f : 22.0f;
            if (side) {      /* research: from its side, 110 away, looking at it (shot arcs cross the picture) */
                for (int k = 0; k < 3; k++) { float *q = (float *)(uintptr_t)(pl + offs[k]); q[0] = bp[0] + hz * 110.0f; q[1] = bp[1] + 10.0f; q[2] = bp[2] - hx * 110.0f; }
                uint64_t aim2 = *(const uint64_t *)(uintptr_t)(pl + PLAYER_AIMC);
                if (aim2) { float *a = (float *)(uintptr_t)(aim2 + 0x284); float v[3] = {-hz, -0.05f, hx}, l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); a[0] = v[0] / l; a[1] = v[1] / l; a[2] = v[2] / l; }
                goto view_done;
            }
            for (int k = 0; k < 3; k++) { float *q = (float *)(uintptr_t)(pl + offs[k]); q[0] = bp[0] - hx * back; q[1] = bp[1] + up; q[2] = bp[2] - hz * back; }
            uint64_t aim = *(const uint64_t *)(uintptr_t)(pl + PLAYER_AIMC);
            if (aim) { float v[3] = {hx, high ? -0.67f : bf[1] - 0.25f, hz}, l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); float *a = (float *)(uintptr_t)(aim + 0x284); a[0] = v[0] / l; a[1] = v[1] / l; a[2] = v[2] / l; }
            view_done:;
        }
    }
    if (g_test) { void hid_force_pad(int on, int lx, int ly, uint64_t buttons); static int on; if (fr >= g_test && !on) { on = 1; hid_force_pad(1, 0, 30000, 0); } }
    if (g_diag && fr / g_diag_every != g_last_report / g_diag_every) { g_last_report = fr; report(fr); }
    {   /* debug window (SPLAT_OFFBAT_DEBUG=1): a copy of what this player's brain knows, for the window thread */
        static int dbg = -1; if (dbg < 0) { dbg = getenv("SPLAT_OFFBAT_DEBUG") && atoi(getenv("SPLAT_OFFBAT_DEBUG")); if (dbg) offbat_debug_start(); }
        Ob *o2 = ob_find(pl); int k = o2 ? (int)(o2 - g_ob) : -1;
        if (dbg && o2 && k < OBD_MAX) {
            ObDbg d; memset(&d, 0, sizeof d);
            d.valid = fr - o2->last <= 5; d.local = pl == g_local; d.team = o2->team; d.mode = o2->mode; d.fighting = o2->enemy >= 0;
            d.enemy = o2->enemy; d.stuck = o2->stuck; d.no_prog = o2->no_prog; d.btn = d.local ? 0 : o2->held;
            memcpy(d.p, pos_of(pl), sizeof d.p); memcpy(d.f, (const void *)(uintptr_t)(pl + PLAYER_FWD), sizeof d.f); if (!getenv("SPLAT_OFFBAT_OLDPITCH")) d.f[1] = sinf(*(const float *)(uintptr_t)(pl + 0x604));      /* the pitch angle the shots use */
            memcpy(d.goal, o2->goal, sizeof d.goal); d.ink = ink_of(pl);
            d.npath = o2->npath > 0 ? (o2->npath < 8 ? o2->npath : 8) : 0;
            for (int t = 0; t < d.npath; t++) nav_pos(o2->path[t], d.path[t]);
            d.ntrail = o2->ntrail < 16 ? o2->ntrail : 16; memcpy(d.trail, o2->trail, sizeof d.trail);
            if (!d.local) o2->mode_frames[o2->enemy >= 0 ? 9 : (o2->mode >= 0 && o2->mode < 9 ? o2->mode : 0)]++;
            memcpy(d.mode_frames, o2->mode_frames, sizeof d.mode_frames); d.escapes = o2->n_esc; d.retreats = o2->n_ret; d.climbs = o2->n_clb; d.blk_run = o2->blk_run; d.blk_frames = o2->blk_frames; d.brain_frames = o2->brain_frames; d.down = is_down(pl); d.deaths = o2->deaths; d.down_frames = o2->down_frames; d.regoals = o2->n_regoal; d.reroutes = o2->n_reroute; d.nolos = o2->n_nolos; d.nearm = o2->n_near; d.unstick = o2->n_unstick; d.subs = o2->n_sub; d.mid = o2->n_mid;
            g_obd[k] = d; if (g_nob > g_obd_n || g_nob < g_obd_n) g_obd_n = g_nob < OBD_MAX ? g_nob : OBD_MAX; g_obd_frame = fr;
        }
    }
    ldump(pl, fr);
    watch(pl, fr);
}
void offbat_player_after(uint64_t pl) { (void)pl; }
