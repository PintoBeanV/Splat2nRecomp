/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp offline battles: a learned walk graph per stage, for the bots (offline_battle.c).
 *
 * There is no map knowledge in our code (the game's own Rival AI uses per-map rails/areas we have not decoded). So the
 * stage is learned from what players do: the floor is cut into cells (NAV_CELL units on x/z, NAV_LAYER units in height);
 * a cell becomes a node once any player (the human too) stands in it, and a move from one cell to a near one in the next
 * sample becomes an edge: a way that was really walked, swum or jumped. Bots plan with A* over those edges, explore where
 * the graph is thin, and mark an edge bad when they get stuck on it. The graph is kept per stage in
 * cache\offbat_nav\<stage>.nav and grows with every match.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <windows.h>
#include "offbat_nav.h"

#define NAV_CELL   16.0f
#define NAV_LAYER  20.0f
#define NAV_MAX    40000
#define NAV_EDGES  12
#define HASH_SIZE  (1 << 17)

typedef struct { int16_t cx, cz, cy; uint16_t ne; float p[3]; uint32_t seen; int32_t to[NAV_EDGES]; int16_t cnt[NAV_EDGES]; uint8_t kind[NAV_EDGES]; uint8_t noink; } Node;      /* kind 1 = climb (swim up an inked wall); noink = its floor takes no ink */
static Node *g_n; static int g_nn;
static int32_t *g_hash;
static char g_path[MAX_PATH], g_stage[64];
static int g_dirty;
static SRWLOCK g_lock = SRWLOCK_INIT;

static uint32_t hkey(int cx, int cz, int cy) { return ((uint32_t)cx * 73856093u ^ (uint32_t)cz * 19349663u ^ (uint32_t)cy * 83492791u) & (HASH_SIZE - 1); }
static int find(int cx, int cz, int cy) {
    for (uint32_t h = hkey(cx, cz, cy);; h = (h + 1) & (HASH_SIZE - 1)) {
        int i = g_hash[h];
        if (i < 0) return -1;
        if (g_n[i].cx == cx && g_n[i].cz == cz && g_n[i].cy == cy) return i;
    }
}
static int g_fixed;      /* the graph came from the stage collision: no new cells, no saving, mild penalties */
static int add(int cx, int cz, int cy, const float *p) {
    int i = find(cx, cz, cy);
    if (i >= 0 || g_nn >= NAV_MAX) return i;
    i = g_nn++; Node *n = &g_n[i]; memset(n, 0, sizeof *n);
    n->cx = (int16_t)cx; n->cz = (int16_t)cz; n->cy = (int16_t)cy; memcpy(n->p, p, sizeof n->p);
    uint32_t h = hkey(cx, cz, cy); while (g_hash[h] >= 0) h = (h + 1) & (HASH_SIZE - 1);
    g_hash[h] = i; g_dirty = 1;
    return i;
}
static void cell_of(const float *p, int *cx, int *cz, int *cy) {
    *cx = (int)floorf(p[0] / NAV_CELL); *cz = (int)floorf(p[2] / NAV_CELL); *cy = (int)floorf(p[1] / NAV_LAYER);
}
static void edge_add(int a, int b, int d) {
    Node *n = &g_n[a];
    for (int k = 0; k < n->ne; k++) if (n->to[k] == b) { int c = n->cnt[k] + d; n->cnt[k] = (int16_t)(c > 30000 ? 30000 : c < -30000 ? -30000 : c); g_dirty = 1; return; }
    if (d <= 0 || n->ne >= NAV_EDGES) return;
    n->to[n->ne] = b; n->cnt[n->ne] = (int16_t)d; n->kind[n->ne] = 0; n->ne++; g_dirty = 1;
}

void nav_save(void) {
    AcquireSRWLockExclusive(&g_lock);
    if (g_n && g_fixed)      /* collision-built graph: not saved; penalised ways heal a step each call (every ~30 s) */
        for (int i = 0; i < g_nn; i++) for (int k = 0; k < g_n[i].ne; k++) if (g_n[i].cnt[k] < 5) g_n[i].cnt[k]++;
    if (g_n && g_dirty && g_path[0] && !g_fixed) {
        char tmp[MAX_PATH + 4]; snprintf(tmp, sizeof tmp, "%s.tmp", g_path);
        FILE *f = fopen(tmp, "w");
        if (f) {
            fprintf(f, "offbat_nav 1 %s %d\n", g_stage, g_nn);
            for (int i = 0; i < g_nn; i++) { Node *n = &g_n[i]; fprintf(f, "N %d %d %d %.1f %.1f %.1f %u\n", n->cx, n->cz, n->cy, n->p[0], n->p[1], n->p[2], n->seen); }
            for (int i = 0; i < g_nn; i++) for (int k = 0; k < g_n[i].ne; k++) fprintf(f, "E %d %d %d\n", i, g_n[i].to[k], g_n[i].cnt[k]);
            fclose(f);
            MoveFileExA(tmp, g_path, MOVEFILE_REPLACE_EXISTING);
            g_dirty = 0;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

int nav_load(const char *stage) {
    AcquireSRWLockExclusive(&g_lock);
    if (!g_n) { g_n = malloc(sizeof *g_n * NAV_MAX); g_hash = malloc(sizeof *g_hash * HASH_SIZE); }
    g_nn = 0; memset(g_hash, 0xff, sizeof *g_hash * HASH_SIZE); g_dirty = 0;
    snprintf(g_stage, sizeof g_stage, "%s", stage && *stage ? stage : "unknown");
    CreateDirectoryA("cache", NULL); CreateDirectoryA("cache\\offbat_nav", NULL);
    snprintf(g_path, sizeof g_path, "cache\\offbat_nav\\%s.nav", g_stage);
    FILE *f = fopen(g_path, "r"); int ne = 0, nf = 0;
    g_fixed = 0;
    if (f) {
        static int32_t map[NAV_MAX];      /* file node index -> loaded node (two file nodes in one cell become one) */
        char line[160];
        while (fgets(line, sizeof line, f)) {
            int cx, cz, cy, a, b, c, k = 0, fi = 1; float p[3]; unsigned seen;
            if (!strncmp(line, "offbat_nav gen", 14)) g_fixed = 1;      /* built from the stage collision (tools/70) */
            else if (sscanf(line, "N %d %d %d %f %f %f %u %d", &cx, &cz, &cy, &p[0], &p[1], &p[2], &seen, &fi) >= 7) {
                int i = add(cx, cz, cy, p); if (i >= 0) { g_n[i].seen = seen; g_n[i].noink = fi ? 0 : 1; }
                if (nf < NAV_MAX) map[nf++] = i;
            } else if (sscanf(line, "E %d %d %d %d", &a, &b, &c, &k) >= 3 && a >= 0 && b >= 0 && a < nf && b < nf && map[a] >= 0 && map[b] >= 0 && map[a] != map[b]) {
                Node *n = &g_n[map[a]]; int k2 = 0; while (k2 < n->ne && n->to[k2] != map[b]) k2++;
                if (k2 == n->ne && n->ne < NAV_EDGES) { n->to[n->ne] = map[b]; n->cnt[n->ne] = (int16_t)c; n->kind[n->ne] = (uint8_t)k; n->ne++; ne++; } }
        }
        fclose(f);
    }
    g_dirty = 0;
    int nn = g_nn;
    ReleaseSRWLockExclusive(&g_lock);
    printf("offbat_nav: stage %s: %d cells, %d ways known (%s)%s%c", g_stage, nn, ne, g_path, g_fixed ? ", built from the stage collision (kept as is)" : "", 10); fflush(stdout);
    return nn;
}

/* One sample of a player (every few frames): a node for its cell, an edge from its previous cell. *last = its previous
 * node (-1 at first); a jump of more than 3 cells (respawn, super jump) starts over. */
void nav_observe(int *last, const float *p) {
    if (!g_n) return;
    if (fabsf(p[0]) > 2000 || fabsf(p[2]) > 2000 || p[1] < -300 || p[1] > 1000) { *last = -1; return; }      /* parked away (dead) */
    int cx, cz, cy; cell_of(p, &cx, &cz, &cy);
    AcquireSRWLockExclusive(&g_lock);
    int i = g_fixed ? find(cx, cz, cy) : add(cx, cz, cy, p);
    if (i < 0 && g_fixed) *last = -1;
    if (i >= 0) {
        Node *n = &g_n[i];
        if (n->seen < 1000000) { n->seen++; float w = 1.0f / (float)(n->seen < 50 ? n->seen : 50); for (int k = 0; k < 3; k++) n->p[k] += (p[k] - n->p[k]) * w; }
        int a = *last;
        if (a >= 0 && a != i) {
            Node *m = &g_n[a];
            if (!g_fixed && abs(m->cx - cx) <= 3 && abs(m->cz - cz) <= 3 && abs(m->cy - cy) <= 4) {
                edge_add(a, i, 1);
                if (fabsf(m->p[1] - p[1]) < 6.0f) edge_add(i, a, 1);      /* level ground: the way back is a way too */
            }
        }
        *last = i;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

int nav_node_at(const float *p) {      /* the node of this cell, else a known neighbour cell (same or near layer) */
    if (!g_n) return -1;
    int cx, cz, cy; cell_of(p, &cx, &cz, &cy);
    AcquireSRWLockShared(&g_lock);
    int i = find(cx, cz, cy);
    for (int r = 1; i < 0 && r <= 2; r++)
        for (int dy = 0; i < 0 && dy <= 1; dy++) for (int sy = -1; i < 0 && sy <= 1; sy += 2)
            for (int dx = -r; i < 0 && dx <= r; dx++) for (int dz = -r; i < 0 && dz <= r; dz++) i = find(cx + dx, cz + dz, cy + dy * sy);
    ReleaseSRWLockShared(&g_lock);
    return i;
}
int nav_floor_in(const float *p, float lo, float hi) {      /* a known floor in p's own column with lo < y < hi */
    if (!g_n) return 0;
    int cx, cz, cy; cell_of(p, &cx, &cz, &cy);
    int a = (int)floorf(lo / NAV_LAYER), b = (int)floorf(hi / NAV_LAYER), hit = 0;
    AcquireSRWLockShared(&g_lock);
    for (int y = a; y <= b && !hit; y++) { int i = find(cx, cz, y); if (i >= 0 && g_n[i].p[1] > lo && g_n[i].p[1] < hi) hit = 1; }
    ReleaseSRWLockShared(&g_lock);
    return hit;
}
int nav_ink(int i) { return g_n && i >= 0 && i < g_nn && !g_n[i].noink; }
int nav_climb(int a, int b) {
    if (!g_n || a < 0 || a >= g_nn) return 0;
    for (int k = 0; k < g_n[a].ne; k++) if (g_n[a].to[k] == b) return g_n[a].kind[k] == 1;
    return 0;
}
int nav_climb_dir(int a, float dx, float dz) {      /* a climb out of a roughly this way (dot > 0.5), its target; else -1 */
    if (!g_n || a < 0 || a >= g_nn) return -1;
    float l = sqrtf(dx * dx + dz * dz); if (l < 1e-3f) return -1;
    for (int k = 0; k < g_n[a].ne; k++) if (g_n[a].kind[k] == 1 && g_n[a].cnt[k] > 0) {
        Node *m = &g_n[g_n[a].to[k]]; float ex = m->p[0] - g_n[a].p[0], ez = m->p[2] - g_n[a].p[2], el = sqrtf(ex * ex + ez * ez);
        if (el > 1e-3f && (ex * dx + ez * dz) / (el * l) > 0.5f) return g_n[a].to[k];
    }
    return -1;
}
void nav_pos(int i, float *out) { if (g_n && i >= 0 && i < g_nn) memcpy(out, g_n[i].p, 3 * sizeof(float)); }
int nav_count(void) { return g_nn; }
int nav_degree(int i) { return g_n && i >= 0 && i < g_nn ? g_n[i].ne : 0; }

void nav_bad(int a, int b) {      /* a bot got stuck going a -> b */
    if (!g_n || a < 0 || b < 0) return;
    AcquireSRWLockExclusive(&g_lock);
    if (!g_fixed) edge_add(a, b, -3);
    else {      /* collision-built: blocked for a while (it heals a step every ~30 s, so it is back after ~1.5 min) */
        Node *n = &g_n[a]; for (int k = 0; k < n->ne; k++) if (n->to[k] == b) n->cnt[k] = -2;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

/* A* from a to b over edges with a positive count. Fills path[0..] = nodes after a (up to max); returns the length,
 * 0 = a == b, -1 = no way known. */
static float *g_gs; static int32_t *g_from; static uint8_t *g_st; static int32_t *g_heap; static int g_hn;
static float h_est(int i, int b) { float dx = g_n[i].p[0] - g_n[b].p[0], dz = g_n[i].p[2] - g_n[b].p[2], dy = g_n[i].p[1] - g_n[b].p[1]; return sqrtf(dx * dx + dz * dz + dy * dy); }
static float *g_fs; static volatile LONG g_nofind, g_found;
void nav_stats(int *found, int *nofind) { *found = g_found; *nofind = g_nofind; }
static void hpush(int i) { int k = g_hn++; g_heap[k] = i; while (k && g_fs[g_heap[(k - 1) / 2]] > g_fs[g_heap[k]]) { int p = (k - 1) / 2, t = g_heap[p]; g_heap[p] = g_heap[k]; g_heap[k] = t; k = p; } }
static int hpop(void) {
    int r = g_heap[0]; g_heap[0] = g_heap[--g_hn]; int k = 0;
    for (;;) { int l = 2 * k + 1, m = k; if (l < g_hn && g_fs[g_heap[l]] < g_fs[g_heap[m]]) m = l; if (l + 1 < g_hn && g_fs[g_heap[l + 1]] < g_fs[g_heap[m]]) m = l + 1;
               if (m == k) break; int t = g_heap[m]; g_heap[m] = g_heap[k]; g_heap[k] = t; k = m; }
    return r;
}
int nav_path(int a, int b, int *path, int max) {
    if (!g_n || a < 0 || b < 0 || a >= g_nn || b >= g_nn) return -1;
    if (a == b) return 0;
    AcquireSRWLockExclusive(&g_lock);      /* exclusive: the search buffers are shared by all bots (players update on several threads) */
    if (!g_gs) { g_gs = malloc(sizeof *g_gs * NAV_MAX); g_fs = malloc(sizeof *g_fs * NAV_MAX); g_from = malloc(sizeof *g_from * NAV_MAX); g_st = malloc(NAV_MAX); g_heap = malloc(sizeof *g_heap * NAV_MAX * NAV_EDGES); }
    memset(g_st, 0, (size_t)g_nn); g_hn = 0;
    g_gs[a] = 0; g_fs[a] = h_est(a, b); g_from[a] = -1; g_st[a] = 1; hpush(a);
    int found = 0, pops = 0;
    while (g_hn && pops++ < 20000) {
        int i = hpop();
        if (g_st[i] == 2) continue;
        g_st[i] = 2;
        if (i == b) { found = 1; break; }
        Node *n = &g_n[i];
        for (int k = 0; k < n->ne; k++) {
            int j = n->to[k]; if (n->cnt[k] <= 0 || g_st[j] == 2) continue;
            float c = g_gs[i] + h_est(i, j) * (n->cnt[k] < 3 ? 1.5f : 1.0f) * (n->kind[k] ? 3.0f : 1.0f);      /* ways walked only once or twice cost more; climbs (ink + swim up) too */
            if (!g_st[j] || c < g_gs[j]) { g_gs[j] = c; g_fs[j] = c + h_est(j, b); g_from[j] = i; g_st[j] = 1; if (g_hn < NAV_MAX * NAV_EDGES) hpush(j); }
        }
    }
    int len = -1;
    if (found) {
        int n = 0; for (int i = b; i != a; i = g_from[i]) n++;
        len = n < max ? n : max;
        int k = n; for (int i = b; i != a; i = g_from[i]) { k--; if (k < max) path[k] = i; }
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (len < 0) InterlockedIncrement(&g_nofind); else InterlockedIncrement(&g_found);
    return len;
}

/* A random known node whose position satisfies ok(); -1 if none in 64 tries */
int nav_random(uint32_t *rng, int (*ok)(const float *p, void *u), void *u) {
    if (!g_n || !g_nn) return -1;
    for (int t = 0; t < 64; t++) {
        *rng = *rng * 1664525u + 1013904223u;
        int i = (int)((*rng >> 8) % (uint32_t)g_nn);
        if (g_n[i].ne && (!ok || ok(g_n[i].p, u))) return i;
    }
    return -1;
}
