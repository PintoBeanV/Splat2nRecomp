/* SPDX-License-Identifier: GPL-3.0-or-later
 * nn::hid state (game-agnostic): one Pro Controller (NpadStyleFullKey) connected as Npad No.1 (id 0), at rest.
 * Struct layouts: open-ead nnheaders hid.h. NpadBaseState (0x28): +0 u64 samplingNumber, +8 u64 buttons,
 * +0x10 stick L {s32 x, y}, +0x18 stick R, +0x20 u32 attributes (bit 0 IsConnected, 1 IsWired).
 * DebugPadState 0x20, MouseState 0x28, KeyboardState 0x30 (u64, u32 modifiers, u32 pad, 256-bit keys).
 * ControllerSupportResultInfo: +0 s8 playerCount, +4 s32 selectedId, +8 s32 result.
 * Buttons and sticks come from input_host.c (SDL3 gamepad + keyboard/mouse) through hid_set_pad(). Motion: at rest. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <windows.h>
#include "hostrt.h"

#define A0 (c->x[0])
#define A1 (c->x[1])
#define A2 (c->x[2])
#define A3 (c->x[3])
#define RET(v) (c->x[0] = (uint64_t)(v))

#define NPAD_NO1 0u
#define STYLE_FULLKEY 1u
#define ATTR_CONNECTED_WIRED 3u

static volatile LONG64 g_sampling;
static volatile DWORD g_p1_tid;
static volatile LONG64 g_p1_reads;                       /* player 1's pad reads (one per game frame): the sensor's clock in a recording / replay */
static volatile uint64_t g_buttons;              /* set by the input layer (input_host.c) */
static volatile int32_t g_stick[4];
void hid_set_pad(uint64_t buttons, int lx, int ly, int rx, int ry) {
    g_buttons = buttons; g_stick[0] = lx; g_stick[1] = ly; g_stick[2] = rx; g_stick[3] = ry;
}

/* Test aid (2026-11-28): a game module may OR buttons into player 1's pad (e.g. scripted fire for a memory scan).
 * Called once per GetNpadStates read of player 1, on the game's thread. */
static uint64_t (*g_hid_button_hook)(void);
void hid_set_button_hook(uint64_t (*fn)(void)) { g_hid_button_hook = fn; }
/* A game module's per-frame hook (2026-11-30): called once per player-1 GetNpadStates (one per game frame), on the game's
 * thread, with its Ctx, before the pad is filled. The hook may call guest code (call_guest) if it puts the registers back. */
static void (*g_hid_frame_hook)(Ctx *c);
void hid_set_frame_hook(void (*fn)(Ctx *c)) { g_hid_frame_hook = fn; }
/* test aid for a game module: hold player 1's left stick at (lx, ly) and press `buttons` over the live input (on = 0: release) */
static volatile int g_force_stick, g_force_lx, g_force_ly; static volatile uint64_t g_force_btn;
void hid_force_pad(int on, int lx, int ly, uint64_t buttons) { g_force_lx = lx; g_force_ly = ly; g_force_btn = buttons; g_force_stick = on; }
/* ---------------------------------------------------------------- input recording / replay (2026-11-28)
 * For repeatable playtests (frame-rate runs over a real route): SPLAT_INPUT_RECORD=<file> writes what player 1 does,
 * SPLAT_INPUT_REPLAY=<file> plays it back instead of the live input.
 * The clock is the game's own pad read (one GetNpadStates per game frame), but it only starts counting at an ANCHOR the
 * game layer gives (hid_input_anchor: e.g. the first player update after a scene change), so loading screens of a
 * different length do not shift the route. hid_input_mark(name) = a scene change: a new segment; the replay keeps segments
 * in order and waits at each one for its anchor. Before the first anchor of a segment the replay sends nothing (other aids,
 * like SPLAT_AUTOPRESS, still work there and are switched off by the first anchor).
 * File (text): "#mark <name>" then one line per frame: buttons(hex) lx ly rx ry gyro_yaw gyro_pitch (revolutions).
 * 2026-12-04 drift check: "#pos <frame> x y z" every 60 frames = the player's position the game layer reports
 * (hid_input_player); a replay prints input_drift lines where it is off (first over 1 / 10 / 50 units, every 600 frames). */
static SRWLOCK g_rec_lock = SRWLOCK_INIT;
static FILE *g_rec_f; static int g_rec_mode = -1;          /* 1 record, 2 replay */
static int g_rec_live;                                     /* anchored: counting frames */
static double g_rec_gyro[2];                               /* record: gyro consumed since the last pad read */
typedef struct { uint64_t b; int32_t st[4]; float gy[2]; } RecFrame;
typedef struct { int at; float p[3]; } RecPos;
typedef struct { char name[48]; RecFrame *f; int n, cap; RecPos *pos; int npos, poscap; } RecSeg;
static RecSeg *g_seg; static int g_nseg, g_cur_seg = -1, g_rep_pos;
static double g_rep_gyro[2];
static LONG64 g_mark_reads;                               /* player 1's pad reads at the last mark */
static int g_rec_n, g_rep_ck, g_drift_lvl;                 /* record: frames of this segment; replay: next checkpoint, drift reported so far */
static struct { uint64_t obj; long long n; float p[3]; } g_pl[4];      /* player objects updated in this segment (the busiest one is the player) */
/* Anchor rule 2 (2026-12-04; recordings with "#anchor 2"): the previous scene's player object can still update for a while
 * after the mark (hub -> mission: until the hub is torn down), and anchoring on it made the frame count depend on the load
 * time (level 3 drifted from mission frame ~360). Its updates are ignored while it keeps updating without a break of 30 pad
 * reads; the anchor is the first update of any other object (or of the same address after such a break: memory reused). */
static int g_anchor2, g_anchor_ok;
static struct { uint64_t obj; LONG64 last; } g_old[4];
void hid_input_player(uint64_t obj, float x, float y, float z) {
    if (g_rec_mode <= 0 || !obj) return;
    AcquireSRWLockExclusive(&g_rec_lock);
    if (g_anchor2 && !g_rec_live) {
        int old = 0;
        for (int i = 0; i < 4; i++) if (g_old[i].obj == obj && g_p1_reads - g_old[i].last < 30) { g_old[i].last = g_p1_reads; old = 1; }
        if (old) { ReleaseSRWLockExclusive(&g_rec_lock); return; }
        g_anchor_ok = 1;
    }
    int k = 0; while (k < 4 && g_pl[k].obj && g_pl[k].obj != obj) k++;
    if (k == 4) { k = 0; for (int i = 1; i < 4; i++) if (g_pl[i].n < g_pl[k].n) k = i; g_pl[k].n = 0; }
    if (g_pl[k].obj != obj || !g_pl[k].n) { printf("input_player: segment %d: player object %llx updates first at pad read %lld since the mark (anchored %d)%c", g_cur_seg, (unsigned long long)obj, (long long)(g_p1_reads - g_mark_reads), g_rec_live, 10); fflush(stdout); }
    if (g_rec_live && obj == g_pl[0].obj) {      /* diagnosis: player 1's pad reads between two updates of the player */
        static LONG64 last, h[3], n; LONG64 d = g_p1_reads - last; last = g_p1_reads;
        h[d <= 0 ? 0 : d == 1 ? 1 : 2]++;
        if (++n % 600 == 0) { printf("input_sync: segment %d: pad reads between player updates over the last 600: none %lld, one %lld, two+ %lld%c", g_cur_seg, (long long)h[0], (long long)h[1], (long long)h[2], 10); fflush(stdout); h[0] = h[1] = h[2] = 0; }
    }
    g_pl[k].obj = obj; g_pl[k].n++; g_pl[k].p[0] = x; g_pl[k].p[1] = y; g_pl[k].p[2] = z;
    ReleaseSRWLockExclusive(&g_rec_lock);
}
static int g_snap_pending; static float g_snap_to[3]; static LONG64 g_snaps;
static const float *player_pos(void);
/* 2026-12-04 replay safety net (SPLAT_REPLAY_SNAP, default on in a replay; =0 off): the game is not deterministic (level 3
 * mission drifts from frame ~300 even with identical input, clock and synchronous GPU), so at a checkpoint that is off by
 * more than 0.25 units the player is put back on the recorded position, right before its next update (the game layer
 * asks here and writes it). The route stays the same at any frame rate; frame-rate runs need no more. */
int hid_input_snap(uint64_t obj, float out[3]) {
    if (!g_snap_pending || g_rec_mode != 2) return 0;
    AcquireSRWLockExclusive(&g_rec_lock);
    const float *pp = player_pos(); int k = -1;
    for (int i = 0; i < 4; i++) if (g_pl[i].obj && (k < 0 || g_pl[i].n > g_pl[k].n)) k = i;
    int r = g_snap_pending && pp && k >= 0 && g_pl[k].obj == obj;
    if (r) { memcpy(out, g_snap_to, 12); g_snap_pending = 0; g_snaps++; }
    ReleaseSRWLockExclusive(&g_rec_lock);
    return r;
}
static const float *player_pos(void) { int k = -1; for (int i = 0; i < 4; i++) if (g_pl[i].obj && (k < 0 || g_pl[i].n > g_pl[k].n)) k = i; return k < 0 ? NULL : g_pl[k].p; }
extern volatile int g_autopress_stop;
static void rec_init(void) {
    if (g_rec_mode >= 0) return;
    const char *r = getenv("SPLAT_INPUT_RECORD"), *p = getenv("SPLAT_INPUT_REPLAY");
    g_rec_mode = 0;
    if (r && *r && !(p && *p)) { g_rec_f = fopen(r, "w"); if (g_rec_f) { g_rec_mode = 1; g_anchor2 = 1; fprintf(g_rec_f, "# Splat2nRecomp input recording: buttons lx ly rx ry gyro_yaw gyro_pitch per game frame%c#anchor 2%c", 10, 10);
        fprintf(g_rec_f, "#start scene=%s save=%s%c", getenv("SPLAT_SCENE") ? getenv("SPLAT_SCENE") : "", getenv("SPLAT_SAVE") ? getenv("SPLAT_SAVE") : "", 10); fflush(g_rec_f);
            /* 2026-12-12 (octo_a06 replay loaded the wrong station: the user played on the save it was recorded from, so the
             * save had moved on): the start save is kept next to the recording, <name>.save.dat; tools/36 replays on it */
            {   char src[MAX_PATH], dst[MAX_PATH]; const char *sv = getenv("SPLAT_SAVE");
                snprintf(src, sizeof src, "saves\\%s\\save.dat", sv && *sv ? sv : "splat2");
                snprintf(dst, sizeof dst, "%s", r); char *dot = strrchr(dst, '.'); if (dot && !strchr(dot, '\\')) *dot = 0;
                strncat(dst, ".save.dat", sizeof dst - strlen(dst) - 1);
                if (!CopyFileA(src, dst, FALSE)) rt_warn("hid", "input record: could not keep the start save %s", src); } } }
    else if (p && *p) {
        FILE *f = fopen(p, "r"); char ln[256], start[256] = "#start scene= save=\n";
        if (!f) { rt_warn("hid", "input replay: cannot open %s", p); return; }
        while (fgets(ln, sizeof ln, f)) {
            if (!strncmp(ln, "#anchor 2", 9)) { g_anchor2 = 1; continue; }
            if (!strncmp(ln, "#start ", 7)) { snprintf(start, sizeof start, "%s", ln); continue; }
            if (!strncmp(ln, "#mark ", 6)) { g_seg = realloc(g_seg, sizeof *g_seg * (size_t)(g_nseg + 1)); RecSeg *sg = &g_seg[g_nseg++]; memset(sg, 0, sizeof *sg);
                sscanf(ln + 6, "%47s", sg->name); continue; }
            if (!strncmp(ln, "#pos ", 5) && g_nseg) { RecSeg *sg = &g_seg[g_nseg - 1]; RecPos q;
                if (sscanf(ln + 5, "%d %f %f %f", &q.at, &q.p[0], &q.p[1], &q.p[2]) == 4) {
                    if (sg->npos == sg->poscap) { sg->poscap = sg->poscap ? sg->poscap * 2 : 256; sg->pos = realloc(sg->pos, sizeof *sg->pos * (size_t)sg->poscap); }
                    sg->pos[sg->npos++] = q; }
                continue; }
            if (ln[0] == '#' || !g_nseg) continue;
            RecSeg *sg = &g_seg[g_nseg - 1]; RecFrame fr; unsigned long long b; float gy0, gy1;
            if (sscanf(ln, "%llx %d %d %d %d %f %f", &b, &fr.st[0], &fr.st[1], &fr.st[2], &fr.st[3], &gy0, &gy1) != 7) continue;
            fr.b = b; fr.gy[0] = gy0; fr.gy[1] = gy1;
            if (sg->n == sg->cap) { sg->cap = sg->cap ? sg->cap * 2 : 4096; sg->f = realloc(sg->f, sizeof *sg->f * (size_t)sg->cap); }
            sg->f[sg->n++] = fr;
        }
        fclose(f); g_rec_mode = 2;
        int tot = 0; for (int i = 0; i < g_nseg; i++) tot += g_seg[i].n;
        rt_log("hid", "input replay: %s, %d segments, %d frames", p, g_nseg, tot);
        printf("input_replay: %s: %d segments, %d frames%c", p, g_nseg, tot, 10); fflush(stdout);
        /* SPLAT_INPUT_RECORD as well (2026-12-04): the replay is written out again, with this run's position checkpoints */
        if (r && *r && (g_rec_f = fopen(r, "w"))) { fprintf(g_rec_f, "# Splat2nRecomp input recording (re-recorded from %s)%c%s%s", p, 10, g_anchor2 ? "#anchor 2\n" : "", start); fflush(g_rec_f); }
    }
}
/* the game layer: a scene change (a new segment) and the moment the player can act (frames count from here) */
void hid_input_mark(const char *name) {
    rec_init(); if (!g_rec_mode) return;
    AcquireSRWLockExclusive(&g_rec_lock);
    g_mark_reads = g_p1_reads;
    for (int i = 0; i < 4; i++) { g_old[i].obj = g_pl[i].obj; g_old[i].last = g_mark_reads; }
    g_rec_live = 0; g_rec_n = 0; g_rep_ck = 0; g_drift_lvl = 0; g_anchor_ok = 0; memset(g_pl, 0, sizeof g_pl);
    if (g_rec_f) { fprintf(g_rec_f, "#mark %s%c", name, 10); fflush(g_rec_f); }
    if (g_rec_mode == 2) {      /* replay: the next segment with this name */
        int k = g_cur_seg + 1; while (k < g_nseg && _stricmp(g_seg[k].name, name)) k++;
        if (k < g_nseg) { g_cur_seg = k; g_rep_pos = 0; printf("input_replay: segment %d (%s, %d frames) waits for the player%c", k, name, g_seg[k].n, 10); }
        else { g_cur_seg = g_nseg; printf("input_replay: scene %s is not next in the recording: replay over%c", name, 10); }
        fflush(stdout);
    }
    ReleaseSRWLockExclusive(&g_rec_lock);
}
void hid_input_anchor(void) {
    if (g_rec_live || g_rec_mode <= 0 || (g_anchor2 && !g_anchor_ok)) return;
    AcquireSRWLockExclusive(&g_rec_lock);
    if (!g_rec_live) { g_rec_live = 1; g_rec_gyro[0] = g_rec_gyro[1] = 0;
        /* 2026-12-14 (octo_a04b stuck on the Octo train): the train repeats its scene mark, as often as its talk takes
         * (58 in the recording, 38 in a replay); the player acting in an EMPTY segment means it is one of those: go on to
         * the next segment of the same scene that has frames */
        if (g_rec_mode == 2 && g_cur_seg >= 0 && g_cur_seg < g_nseg && g_seg[g_cur_seg].n == 0) {
            int k = g_cur_seg + 1; while (k < g_nseg && !_stricmp(g_seg[k].name, g_seg[g_cur_seg].name) && g_seg[k].n == 0) k++;
            if (k < g_nseg && !_stricmp(g_seg[k].name, g_seg[g_cur_seg].name)) { printf("input_replay: segment %d is empty: on to segment %d (%d frames)%c", g_cur_seg, k, g_seg[k].n, 10); g_cur_seg = k; g_rep_pos = 0; g_rep_ck = 0; }
        }
        if (g_rec_mode == 2) { g_autopress_stop = 1; printf("input_replay: player active: segment %d starts%c", g_cur_seg, 10); fflush(stdout); }
        else rt_log("hid", "input record: player active, frames count from here"); }
    ReleaseSRWLockExclusive(&g_rec_lock);
}
/* the game clock (hle_os.c game_tick): -1 = no recording or replay, 0 = the player is not active (loading), 1 = active;
 * frames = player 1's pad reads so far */
int hid_game_frames(int64_t *frames) { *frames = g_p1_reads; return g_rec_mode <= 0 ? -1 : g_rec_live; }
/* 1 = the recording is over (all segments played), 2 = the current segment is played out but more follow (the caller
 * waits a while for the next scene: a replay that went another way never gets there) */
int hid_input_replay_done(void) {
    if (g_rec_mode != 2 || g_cur_seg < 0) return 0;
    if (g_cur_seg >= g_nseg || (g_cur_seg == g_nseg - 1 && g_rep_pos >= g_seg[g_cur_seg].n)) return 1;
    return g_rec_live && g_rep_pos >= g_seg[g_cur_seg].n ? 2 : 0;
}
/* one pad read of the game = one frame: record it, or replace it with the recorded one. Returns 1 when replaced. */
static int rec_frame(uint64_t *btn, int32_t st[4]) {
    rec_init(); if (!g_rec_mode || !g_rec_live) return 0;      /* before the anchor: live input and test aids pass */
    AcquireSRWLockExclusive(&g_rec_lock);
    int r = 0;
    if (g_rec_mode == 1) {
        const float *pp = player_pos();
        if (g_rec_n % 60 == 0 && pp) fprintf(g_rec_f, "#pos %d %.2f %.2f %.2f%c", g_rec_n, pp[0], pp[1], pp[2], 10);
        g_rec_n++;
        fprintf(g_rec_f, "%llx %d %d %d %d %.6f %.6f%c", (unsigned long long)*btn, st[0], st[1], st[2], st[3], g_rec_gyro[0], g_rec_gyro[1], 10);
        g_rec_gyro[0] = g_rec_gyro[1] = 0;
        { static int nf; if (++nf % 300 == 0) fflush(g_rec_f); }      /* a crash loses at most 5 s */
    } else if (g_cur_seg >= 0 && g_cur_seg < g_nseg && g_rep_pos < g_seg[g_cur_seg].n) {
        RecSeg *sg = &g_seg[g_cur_seg];
        while (g_rep_ck < sg->npos && sg->pos[g_rep_ck].at < g_rep_pos) g_rep_ck++;
        const float *pp = player_pos();
        if (g_rep_ck < sg->npos && sg->pos[g_rep_ck].at == g_rep_pos && pp) {      /* drift check */
            const float *q = sg->pos[g_rep_ck].p;
            double d = sqrt((pp[0] - q[0]) * (pp[0] - q[0]) + (pp[1] - q[1]) * (pp[1] - q[1]) + (pp[2] - q[2]) * (pp[2] - q[2]));
            static int snap = -1; if (snap < 0) snap = !(getenv("SPLAT_REPLAY_SNAP") && !atoi(getenv("SPLAT_REPLAY_SNAP")));
            if (snap && d > 0.25) { memcpy(g_snap_to, q, 12); g_snap_pending = 1; }
            if (snap && g_rep_pos % 600 == 0) { printf("input_snap: segment %d frame %d: %.2f units off; player put back %lld times so far%c", g_cur_seg, g_rep_pos, d, (long long)g_snaps, 10); fflush(stdout); }
            if (snap) d = 0;      /* drift lines are for runs without the safety net */
            int lvl = d > 50 ? 3 : d > 10 ? 2 : d > 1 ? 1 : 0;
            if (lvl > g_drift_lvl || g_rep_pos % 600 == 0) {
                printf("input_drift: segment %d (%s) frame %d: %.1f units off (recorded %.1f %.1f %.1f, now %.1f %.1f %.1f)%s%c", g_cur_seg, sg->name, g_rep_pos, d,
                       q[0], q[1], q[2], pp[0], pp[1], pp[2], lvl > g_drift_lvl ? (lvl == 1 ? " FIRST > 1" : lvl == 2 ? " FIRST > 10" : " FIRST > 50") : "", 10);
                fflush(stdout); if (lvl > g_drift_lvl) g_drift_lvl = lvl;
            }
        }
        if (g_rec_f) {
            const RecFrame *w = &sg->f[g_rep_pos];
            if (g_rep_pos % 60 == 0 && pp) fprintf(g_rec_f, "#pos %d %.2f %.2f %.2f%c", g_rep_pos, pp[0], pp[1], pp[2], 10);
            fprintf(g_rec_f, "%llx %d %d %d %d %.6f %.6f%c", (unsigned long long)w->b, w->st[0], w->st[1], w->st[2], w->st[3], w->gy[0], w->gy[1], 10);
            if (g_rep_pos % 300 == 0) fflush(g_rec_f);
        }
        RecFrame *f = &g_seg[g_cur_seg].f[g_rep_pos++];
        *btn = f->b; memcpy(st, f->st, 16);
        g_rep_gyro[0] += f->gy[0]; g_rep_gyro[1] += f->gy[1]; r = 1;
        if (g_rep_pos % 600 == 0) { long long nvn_front_frame_next(void); printf("input_replay: frame %d of %d (presented %lld)%c", g_rep_pos, g_seg[g_cur_seg].n, nvn_front_frame_next(), 10); fflush(stdout); }
        if (g_rep_pos == g_seg[g_cur_seg].n) { printf("input_replay: segment %d done%c", g_cur_seg, 10); fflush(stdout); }
    } else { *btn = 0; memset(st, 0, 16); }
    ReleaseSRWLockExclusive(&g_rec_lock);
    return r;
}
static void nop(Ctx *c) { (void)c; }
static void style_set(Ctx *c) { RET(rd32(A0) == NPAD_NO1 ? STYLE_FULLKEY : 0); }      /* GetNpadStyleSet(const NpadIdType &) */
static void npad_states(Ctx *c, int fullkey) {   /* GetNpadStates(State *out, int count, const NpadIdType &id), newest first */
    int n = (int)A1;
    int on = fullkey && rd32(A2) == NPAD_NO1;
    if (on) { InterlockedIncrement64(&g_p1_reads); g_p1_tid = GetCurrentThreadId(); }
    if (on && g_hid_frame_hook) { uint64_t a0 = A0, a1 = A1, a2 = A2; g_hid_frame_hook(c); c->x[0] = a0; c->x[1] = a1; c->x[2] = a2; }
    int64_t s = InterlockedIncrement64(&g_sampling);
    for (int i = 0; i < n; i++) {
        uint64_t p = A0 + (uint64_t)i * 0x28;
        memset((void *)(uintptr_t)p, 0, 0x28);
        wr64(p, (uint64_t)(s - i > 0 ? s - i : 0));
        if (on) {
            uint64_t btn = g_buttons;
            static int autopress = -1;                    /* SPLAT_AUTOPRESS=1: test aid, A held 0.2 s every 2 s; =<ms>: that period */
            if (autopress < 0) { const char *e = getenv("SPLAT_AUTOPRESS"); autopress = e ? atoi(e) : 0; if (autopress == 1) autopress = 2000; if (autopress && autopress < 400) autopress = 400; }
            /* SPLAT_AUTOPRESS_SEQ=Right,A (2026-11-26): each period presses the next button of the list, round and round
             * (default A only). Right then A says "yes" to "Are you totally cool with this?" (A alone answers no = loop).
             * Names: A B X Y L R ZL ZR Plus Minus Left Up Right Down (nn::hid bits) */
            static uint64_t seq[16]; static int nseq = -1;
            if (nseq < 0) {
                static const char *nm[16] = {"A", "B", "X", "Y", "LS", "RS", "L", "R", "ZL", "ZR", "Plus", "Minus", "Left", "Up", "Right", "Down"};
                const char *e = getenv("SPLAT_AUTOPRESS_SEQ"); nseq = 0;
                while (e && *e && nseq < 16) {
                    char w[16]; int k = 0; while (*e && *e != ',' && k < 15) w[k++] = *e++; w[k] = 0; if (*e == ',') e++;
                    for (int b = 0; b < 16; b++) if (!_stricmp(w, nm[b])) { seq[nseq++] = 1ull << b; break; }
                }
                if (!nseq) seq[nseq++] = 1;
            }
            /* 2026-11-26: counted in the game's reads, not only in time: a press is held for at least 3 reads and 200 ms,
             * then released for at least 3 reads and the rest of the period (at ~1 fps during a shader rebuild, a 200 ms
             * time window was missed by most reads: the run stuck at skin colour) */
            if (autopress && g_autopress_stop) autopress = 0;
            static uint64_t ap_t0, ap_after = (uint64_t)-1;   /* SPLAT_AUTOPRESS_AFTER=<s>: no auto-press before that many seconds after the first read */
            if (ap_after == (uint64_t)-1) { const char *e = getenv("SPLAT_AUTOPRESS_AFTER"); ap_after = e ? (uint64_t)atoi(e) * 1000 : 0; ap_t0 = GetTickCount64(); }
            if (autopress && !(ap_after && GetTickCount64() - ap_t0 < ap_after)) {      /* the state advances once per GetNpadStates call (i == 0); every history entry gets it */
                static uint64_t next_t, press_t, cur; static int held, rel = 3, idx;
                if (i == 0) {
                    uint64_t t = GetTickCount64();
                    if (!held && rel >= 3 && t >= next_t) { held = 1; press_t = t; }
                    if (held) {
                        cur = seq[idx % nseq];
                        if (++held > 3 && t - press_t >= 200) { held = 0; rel = 0; idx++; next_t = press_t + (uint64_t)autopress; }
                    } else { cur = 0; rel++; }
                }
                btn |= cur;
            }
            { static uint64_t hb; if (i == 0) hb = g_hid_button_hook ? g_hid_button_hook() : 0; btn |= hb; }
            {   static uint64_t rb; static int32_t rs[4];      /* input recording / replay: once per read (i == 0), all history entries alike */
                if (i == 0) { rb = btn; for (int k = 0; k < 4; k++) rs[k] = g_stick[k]; rec_frame(&rb, rs);
                              if (g_force_stick) { rs[0] = g_force_lx; rs[1] = g_force_ly; rb |= g_force_btn; } }
                btn = rb;
                wr64(p + 8, btn);
                for (int k = 0; k < 4; k++) wr32(p + 0x10 + 4 * k, (uint32_t)rs[k]);
            }
            wr32(p + 0x20, ATTR_CONNECTED_WIRED);
        }
    }
}
volatile int g_autopress_stop;
static void st_fullkey(Ctx *c) { npad_states(c, 1); }
static void st_other(Ctx *c) { npad_states(c, 0); }
static void debugpad(Ctx *c) { memset((void *)(uintptr_t)A0, 0, 0x20); wr64(A0, (uint64_t)g_sampling); }   /* not connected */
static void mouse(Ctx *c) {                      /* GetMouseStates(MouseState *out, int count) -> int written */
    int n = (int)A1 > 0 ? 1 : 0;
    if (n) { memset((void *)(uintptr_t)A0, 0, 0x28); wr64(A0, (uint64_t)g_sampling); }
    RET(n);
}
static void keyboard(Ctx *c) { memset((void *)(uintptr_t)A0, 0, 0x30); wr64(A0, (uint64_t)g_sampling); }
static void controller_support(Ctx *c) {         /* the applet: player 1 is already there */
    wr8(A0, 1); wr32(A0 + 4, NPAD_NO1); wr32(A0 + 8, 0);
    RET(0);
}
/* Get{Vibration,SixAxisSensor}DeviceHandles(Handle *out, int count, const NpadIdType &id, NpadStyleSet style) -> int:
 * 4-byte handles {u8 typeValue (style), u8 playerNumber, u8 deviceIdx, u8 pad}; Pro Controller: 2 vibration (L/R), 1 six-axis */
static void dev_handles(Ctx *c, int have) {
    int n = (int)A1 < have ? (int)A1 : have;
    uint32_t id = rd32(A2);
    for (int i = 0; i < n; i++) { wr8(A0 + 4 * i, 3); wr8(A0 + 4 * i + 1, (uint8_t)id); wr8(A0 + 4 * i + 2, (uint8_t)i); wr8(A0 + 4 * i + 3, 0); }
    RET(n < 0 ? 0 : n);
}
/* GetSixAxisSensorStates(SixAxisSensorState *out, int count, const Handle &) -> int. State 0x60: +0 deltaTime, +8 sampling,
 * +0x10 acc[3], +0x1c angVel[3], +0x28 angle[3], +0x34 direction 3x3, +0x58 attributes. At rest, flat: gravity -1 g on z. */
/* Mouse as gyro (input_host.c adds revolutions, scaled and inverted by the input profile): yaw about the controller's z axis,
 * pitch about x; the state carries the angular velocity of the interval since the last call, the summed angle, the rotated
 * axes and gravity. */
static double g_gyro_acc[2];
static SRWLOCK g_gyro_lock = SRWLOCK_INIT;
void hid_add_gyro(double dyaw, double dpitch) { AcquireSRWLockExclusive(&g_gyro_lock); g_gyro_acc[0] += dyaw; g_gyro_acc[1] += dpitch; ReleaseSRWLockExclusive(&g_gyro_lock); }
static void wrf(uint64_t a, float f) { uint32_t u; memcpy(&u, &f, 4); wr32(a, u); }
/* The sensor runs at 200 Hz (5 ms) and keeps the last 16 samples; GetSixAxisSensorStates copies up to count of them, newest
 * first, consecutive sampling numbers (as the console's shared-memory LIFO; Ryujinx / yuzu fill it the same way). Splatoon 2
 * (sead, 0x71017076f8) asks for 16 and ignores the returned count, so the whole history must be valid. 2026-11-28: was one
 * state per call with the rest zero, and the game ignored the motion. Each new 5 ms sample carries an equal share of the
 * turn fed since the last call. */
#define SIX_HIST 16
typedef struct { float acc[3], gyro[3], angle[3], dir[9]; int64_t dt, num; } SixSample;
static SixSample g_six[SIX_HIST];
static int g_six_n;                                       /* samples made so far (capped at SIX_HIST for reading) */
static int64_t g_six_num;
static void six_push(double yaw, double pitch, double wyaw, double wpitch) {      /* angles in revolutions, rates in rev/s */
    double ty = yaw * 6.283185307179586, tp = pitch * 6.283185307179586;
    double cy = cos(ty), sy = sin(ty), cp = cos(tp), sp = sin(tp);
    double R[3][3] = {{cy, -sy * cp, sy * sp}, {sy, cy * cp, -cy * sp}, {0, sp, cp}};      /* Rz(yaw) * Rx(pitch) */
    memmove(&g_six[1], &g_six[0], sizeof(SixSample) * (SIX_HIST - 1));
    SixSample *o = &g_six[0];
    for (int k = 0; k < 3; k++) o->acc[k] = (float)-R[2][k];                            /* gravity (0,0,-1) in controller axes */
    o->gyro[0] = (float)wpitch; o->gyro[1] = 0.0f; o->gyro[2] = (float)wyaw;
    o->angle[0] = (float)pitch; o->angle[1] = 0.0f; o->angle[2] = (float)yaw;
    for (int r = 0; r < 3; r++) for (int k = 0; k < 3; k++) o->dir[3 * r + k] = (float)R[k][r];
    o->dt = 5000000; o->num = ++g_six_num;
    if (g_six_n < SIX_HIST) g_six_n++;
}
static void six_states(Ctx *c) {
    static double yaw, pitch;                             /* revolutions */
    static LARGE_INTEGER last, fq;
    static double carry;                                  /* time not yet turned into 5 ms samples, s */
    int want = (int)A1;
    AcquireSRWLockExclusive(&g_gyro_lock);
    if (!fq.QuadPart) { QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&last); six_push(0, 0, 0, 0); }
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    double dt = (double)(now.QuadPart - last.QuadPart) / (double)fq.QuadPart;
    last = now;
    if (dt > 0.5) dt = 0.5;
    {   /* 2026-12-04: while recording or replaying, the sensor's clock is the game's (1/60 s per pad read since the last
         * call), not the wall clock: the same turn becomes the same samples at any frame rate. SPLAT_REC_WALLDT=1 = old. */
        static int wall = -1; static int64_t seen;
        if (wall < 0) wall = getenv("SPLAT_REC_WALLDT") && atoi(getenv("SPLAT_REC_WALLDT"));
        int64_t s = g_p1_reads;
        if (g_rec_mode > 0 && !wall) dt = (double)(s - seen) / 60.0;
        if (g_rec_mode > 0) {      /* diagnosis: pad reads between two sensor reads, and whether both come from one thread */
            static LONG64 h[3], n, same;
            h[s - seen <= 0 ? 0 : s - seen == 1 ? 1 : 2]++; same += GetCurrentThreadId() == g_p1_tid;
            if (++n % 600 == 0) { printf("input_sync: sensor reads: pad reads since the last sensor read none %lld, one %lld, two+ %lld; on the pad's thread %lld of 600%c", (long long)h[0], (long long)h[1], (long long)h[2], (long long)same, 10); fflush(stdout); h[0] = h[1] = h[2] = same = 0; }
        }
        seen = s;
    }
    static double test = -1; static long long calls; static double moved;
    if (test < 0) { const char *e = getenv("SPLAT_GYRO_TEST"); test = e ? atof(e) : 0; }      /* TEST: constant yaw, revolutions/s */
    double dyaw = g_gyro_acc[0] + test * dt, dpitch = g_gyro_acc[1];
    g_gyro_acc[0] = g_gyro_acc[1] = 0;
    if (g_rec_mode == 1 && g_rec_live) { g_rec_gyro[0] += dyaw; g_rec_gyro[1] += dpitch; }      /* recorded with the next pad read */
    else if (g_rec_mode == 2) { dyaw = g_rep_gyro[0]; dpitch = g_rep_gyro[1]; g_rep_gyro[0] = g_rep_gyro[1] = 0; }      /* replay: only the recorded turn */
    {   /* TEST (M004 mouse feel): SPLAT_GYRO_STEP=<call>:<rev>:<calls>[;...]: from that read on, <rev> more yaw per read */
        static int ns = -1; static long long s_at[8], s_n[8]; static double s_rev[8];
        if (ns < 0) { ns = 0; const char *e = getenv("SPLAT_GYRO_STEP");
            while (e && *e && ns < 8) { if (sscanf(e, "%lld:%lf:%lld", &s_at[ns], &s_rev[ns], &s_n[ns]) == 3) ns++; e = strchr(e, ';'); if (e) e++; } }
        for (int k = 0; k < ns; k++) if (calls + 1 >= s_at[k] && calls + 1 < s_at[k] + s_n[k]) {
            dyaw += s_rev[k];
            if (calls + 1 == s_at[k]) printf("hid: gyro step %d at read %lld: %.4f rev x %lld reads\n", k, calls + 1, s_rev[k], s_n[k]);
        }
    }
    carry += dt;
    int n = (int)(carry / 0.005);
    if (n < 1) n = 1;                                     /* at least one new sample per call */
    carry -= n * 0.005; if (carry < 0) carry = 0;
    if (n > SIX_HIST) n = SIX_HIST;                       /* older ones would be overwritten anyway */
    double sy = dyaw / n, sp = dpitch / n;
    for (int i = 0; i < n; i++) {
        double p = pitch + sp;
        if (p > 0.24) p = 0.24; if (p < -0.24) p = -0.24;
        double wp = (p - pitch) / 0.005;
        pitch = p; yaw += sy;
        six_push(yaw, pitch, sy / 0.005, wp);
    }
    moved += fabs(dyaw) + fabs(dpitch);
    if (++calls == 1 || calls % 300 == 0) rt_log("hid", "GetSixAxisSensorStates call %lld: count %d, %d new samples, yaw %.3f pitch %.3f rev, total turn fed %.3f rev", calls, want, n, yaw, pitch, moved);
    int out = want < g_six_n ? want : g_six_n;
    if (out < 0) out = 0;
    for (int i = 0; i < out; i++) {
        uint64_t a = A0 + 0x60 * (uint64_t)i; SixSample *q = &g_six[i];
        memset((void *)(uintptr_t)a, 0, 0x60);
        wr64(a, (uint64_t)q->dt); wr64(a + 8, (uint64_t)q->num);
        for (int k = 0; k < 3; k++) { wrf(a + 0x10 + 4 * k, q->acc[k]); wrf(a + 0x1c + 4 * k, q->gyro[k]); wrf(a + 0x28 + 4 * k, q->angle[k]); }
        for (int k = 0; k < 9; k++) wrf(a + 0x34 + 4 * k, q->dir[k]);                  /* 3 x Float3, packed */
        wr32(a + 0x58, 1);                                /* attributes: connected */
    }
    ReleaseSRWLockExclusive(&g_gyro_lock);
    RET(out);
}
static void vib_handles(Ctx *c) { dev_handles(c, 2); }
static void six_handles(Ctx *c) { dev_handles(c, 1); }
static void joy_assignment(Ctx *c) { RET(1); }   /* GetNpadJoyAssignment: Dual */

#define H(s) "_ZN2nn3hid" s
static const ImportDef defs[] = {
    {H("15GetNpadStyleSetERKj"), style_set},
    {H("13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj"), st_fullkey},
    {H("13GetNpadStatesEPNS0_17NpadHandheldStateEiRKj"), st_other},
    {H("13GetNpadStatesEPNS0_16NpadJoyDualStateEiRKj"), st_other},
    {H("13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj"), st_other},
    {H("13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj"), st_other},
    {H("16GetDebugPadStateEPNS0_13DebugPadStateE"), debugpad},
    {H("14GetMouseStatesEPNS0_10MouseStateEi"), mouse},
    {H("16GetKeyboardStateEPNS0_13KeyboardStateE"), keyboard},
    {H("21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE"), controller_support},
    {H("20GetNpadJoyAssignmentERKj"), joy_assignment},
    {H("22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE"), six_states},
    {H("25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE"), nop}, {H("18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE"), nop},
    {H("17StopSixAxisSensorERKNS0_19SixAxisSensorHandleE"), nop},
    {H("25SetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleERKNS0_22GyroscopeZeroDriftModeE"), nop},
    {H("25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE"), vib_handles},
    {H("23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE"), six_handles},
    {H("14DisconnectNpadERKj"), nop}, {H("18SwapNpadAssignmentERKjS2_"), nop},
    {H("23MergeSingleJoyAsDualJoyERKjS2_"), nop}, {H("28SetNpadJoyAssignmentModeDualERKj"), nop},
    {H("30SetNpadJoyAssignmentModeSingleERKj"), nop}, {H("30SetNpadJoyAssignmentModeSingleERKjNS0_17NpadJoyDeviceTypeE"), nop},
    {H("26EnableUsbFullKeyControllerEb"), nop},
};
void input_host_start(void);
void hle_hid_register(void) { register_imports(defs, (int)(sizeof defs / sizeof defs[0])); input_host_start(); }
