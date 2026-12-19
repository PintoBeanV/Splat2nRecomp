/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp: the Deca Tower's lobby offline (OFFLINE_BATTLES_PLAN.md Phase 5, user 2026-12-19: the REAL lobby menus
 * without connecting). Research stage: switches that make the game's network manager answer "connected" / "logged in",
 * and a log of the lobby's state machines, to see how far the real lobby gets with no server. Never online: the
 * runtime has no sockets (unimplemented imports do nothing), so nothing can leave the PC whatever the game tries.
 *
 * Found by reading the game (5.5.2):
 *  - The network manager [[0x7102cff338] + 0x458] is the current "network mode" object (+0x18 mode: 0 Internet,
 *    2 LAN, ...); its virtuals: +0x28 busy (0x71019f2850), +0x30 connected (0x71019f286c), +0x38 logged in to the
 *    game server (0x71019f2888).
 *  - The connect job (class built by 0x710036eb60, states 0x7102d02f20: Sleep, CheckNetworkMode, WaitTaskSleep,
 *    ResetNetwork, ChangeNetworkMode, ConnectNetworkReady, LogInReady, LocalInitReady, AcquireNexUniqueID,
 *    UpdateCurrentUser, NetworkReadySuccess (+0x68 = 1), SilentError, NetworkReadyFailed (+0x68 = 2)) shows
 *    "Msg_NetworkReady_Inet" = "To play this game mode, you need to connect to the Internet. Cool?".
 *  - State changes of every state machine go through 0x71019f8578(machine, state).
 * Switches (research): SPLAT_LOBBY_FAKE=1 connected + logged in say yes; SPLAT_LOBBY_LOG=1 logs state changes made
 * from the lobby / connect / schedule code. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <windows.h>
#include "../../runtime/hostrt.h"

#define NET_CONNECTED 0x71019f286cull
#define NET_LOGGEDIN  0x71019f2888ull
#define STATE_SET     0x71019f8578ull

static void (*g_state_set)(Ctx *c);
static volatile LONG g_nlog;
static const struct { uint64_t lo, hi; const char *who; } g_ranges[] = {
    {0x710036e000ull, 0x7100370000ull, "connect job"}, {0x7100328000ull, 0x710032b000ull, "schedule job"},
    {0x7101487000ull, 0x7101489000ull, "lobby seq"}, {0x710149c000ull, 0x710149e000ull, "offline machine"},
    {0x7101480000ull, 0x71014b0000ull, "lobby code"}, {0x7100320000ull, 0x7100340000ull, "schedule code"},
    {0x710142b000ull, 0x710142c000ull, "title seq"}, {0x710038e000ull, 0x710038f000ull, "nex id"},
    {0x7100004000ull, 0x7100007000ull, "bcat mgr"} };
static void sched_dump(const char *why) {
    uint64_t sp = *(volatile uint64_t *)(uintptr_t)0x7102cfd5e8ull, sm = sp ? *(volatile uint64_t *)(uintptr_t)sp : 0;
    uint64_t o = sm ? *(volatile uint64_t *)(uintptr_t)(sm + 0x30) : 0;
    if (!o) { printf("lobby_sched (%s): no schedule object%c", why, 10); return; }
    uint64_t p0 = *(uint64_t *)(uintptr_t)(o + 0x32158), p1 = *(uint64_t *)(uintptr_t)(o + 0x32160);
    printf("lobby_sched (%s): file %d ver %d obj+10 %d ruleFirst %d mapFirst %d seeds %d phases %d/%d now %d loaded %d stale %d%c", why,
           *(int *)(uintptr_t)(o + 0x20), *(int *)(uintptr_t)(o + 0x24), *(int *)(uintptr_t)(o + 0x10), *(int *)(uintptr_t)(o + 0x3278),
           *(int *)(uintptr_t)(o + 0x38), *(int *)(uintptr_t)(o + 0x33d8), p0 ? *(int *)(uintptr_t)(p0 + 0x10) : -9, p1 ? *(int *)(uintptr_t)(p1 + 0x10) : -9,
           *(int *)(uintptr_t)(o + 0x33344), *(unsigned char *)(uintptr_t)(o + 0x33349), *(unsigned char *)(uintptr_t)(o + 0x33348), 10);
    uint64_t co = *(volatile uint64_t *)(uintptr_t)(sm + 0x40), fe = *(volatile uint64_t *)(uintptr_t)(sm + 0x38);
    if (co) printf("lobby_sched: coop loaded %d now-in %d shift %d; fest ok %d state %d%c", *(unsigned char *)(uintptr_t)(co + 0x2c), *(int *)(uintptr_t)(co + 0x24), *(int *)(uintptr_t)(co + 0x28),
                   fe ? *(unsigned char *)(uintptr_t)(fe + 0x2d64) : -9, fe ? *(int *)(uintptr_t)(fe + 0x2d60) : -9, 10);
}
static int g_log_on, g_boot_net = 1;     /* g_boot_net: "connected / logged in" answered yes until the boot schedule load is done */
static void state_set_hook(Ctx *c) {
    uint64_t lr = c->x[30];
    if (g_boot_net && lr >= 0x710142b5ac && lr < 0x710142b6c0 && c->x[1] == 0) {        /* title sequence leaves UpdateSchedule */
        g_boot_net = 0; printf("lobby: boot schedule load done; 'connected / logged in' answers off again%c", 10); fflush(stdout);
    }
    if (!g_log_on) { g_state_set(c); return; }
    if ((lr >= 0x710149c000ull && lr < 0x710149e000ull) || (lr >= 0x7100329800ull && lr < 0x71003298b8ull)) sched_dump(lr < 0x710149c000ull ? "schedule job end" : "offline machine");
    static volatile LONG n3;
    if (c->x[1] == 3 && InterlockedIncrement(&n3) <= 60) {
        uint64_t ob = c->x[0] - 0x348, vt = ob ? *(volatile uint64_t *)(uintptr_t)ob : 0;
        uint64_t v238 = (vt >= 0x7100000000ull && vt < 0x7104000000ull) ? *(volatile uint64_t *)(uintptr_t)(vt + 0x238) : 0;
        printf("lobby_state3: %llx -> 3 from %llx (owner vtable %llx, +0x238 %llx)%c", (unsigned long long)c->x[0], (unsigned long long)lr, (unsigned long long)vt, (unsigned long long)v238, 10); fflush(stdout);
    }
    for (unsigned i = 0; i < sizeof g_ranges / sizeof g_ranges[0]; i++)
        if (lr >= g_ranges[i].lo && lr < g_ranges[i].hi) {
            if (InterlockedIncrement(&g_nlog) <= 400) {
                printf("lobby_state: %s %llx -> state %d (from %llx)%c", g_ranges[i].who, (unsigned long long)c->x[0], (int)c->x[1], (unsigned long long)lr, 10);
                fflush(stdout);
            }
            break;
        }
    g_state_set(c);
}
static volatile LONG g_ncon, g_nlog_in;
/* the originals: virtual +0x30 / +0x38 of the network mode object [[0x7102cff338] + 0x458] */
static void net_virtual(Ctx *c, unsigned off) {
    uint64_t pp = *(volatile uint64_t *)(uintptr_t)0x7102cff338ull, m = pp ? *(volatile uint64_t *)(uintptr_t)pp : 0;
    uint64_t o = m ? *(volatile uint64_t *)(uintptr_t)(m + 0x458) : 0, vt = o ? *(volatile uint64_t *)(uintptr_t)o : 0;
    void (*fn)(Ctx *) = vt ? rt_guest_fn(*(volatile uint64_t *)(uintptr_t)(vt + off)) : NULL;
    if (!fn) { c->x[0] = 0; return; }
    Ctx c2 = *c; c2.x[0] = o; c2.x[30] = 0; fn(&c2); c->x[0] = c2.x[0];
}
static void fake_connected(Ctx *c) {
    if (!g_boot_net) { net_virtual(c, 0x30); return; }
    if (InterlockedIncrement(&g_ncon) == 1) { printf("lobby_fake: 'connected?' asked: yes (offline, boot only)%c", 10); fflush(stdout); }
    c->x[0] = 1;
}
static void fake_loggedin(Ctx *c) {
    if (!g_boot_net) { net_virtual(c, 0x38); return; }
    if (InterlockedIncrement(&g_nlog_in) == 1) { printf("lobby_fake: 'logged in?' asked: yes (offline, boot only)%c", 10); fflush(stdout); }
    c->x[0] = 1;
}

/* Splatfest data (fesdata/Festival.byaml) would need a whole fest (3 teams, names, colours, times): instead the loader
 * 0x7100324abc answers "no Splatfest": it resets the fest holder (0x7100324618, the loader's own first step) and
 * reports success; the schedule job then sees fest id 9999 = none. */
#define FEST_RESET 0x7100324618ull
static void fake_fest_load(Ctx *c) {
    static volatile LONG n;
    Ctx c2 = *c; c2.x[30] = 0; rt_guest_fn(FEST_RESET)(&c2);
    /* "fest data complete" (+0x2d64) only in the lobby and battle scenes: see lobby_data_fix */
    { void lobby_data_fix_fest(uint64_t fe); lobby_data_fix_fest(c->x[0]); }
    if (InterlockedIncrement(&n) == 1) { printf("lobby_fake: Splatfest data: none (offline)%c", 10); fflush(stdout); }
    c->x[0] = 1;
}
/* ---- our own schedules (no Nintendo server file is used or shipped; same content as tools/72_vssetting.py). The
 * layouts were read from the game's readers (OFFLINE_BATTLES_PLAN.md Phase 5):
 *  vsdata/VSSetting_0.byaml (0x710032ccd8): Version <= 26, StartDateTime, RuleFirstAppear [{DateTime, Rule}],
 *    MapFirstAppear [{DateTime, MapID}], PhasesSeeds [{DateTime, ...}], LoopSeeds [{LoopMonth, ...}]; a seed holds
 *    MaxNonAppearanceRate, UnappearRuleWeight, Gachi/LeagueRuleWeight {rule: weight}, HeavyRotationStages [id],
 *    RegularStage {Like, Dislike, Forbidden: [id]}, Gachi/LeagueRuleStage {rule: {Like, Dislike, Forbidden}}. With no
 *    "Phases" list the game builds the 2-hour rotations itself from the seeds.
 *  coopdata/CoopSetting.byaml (0x7100323a58): Version, Phases [{StartDateTime, EndDateTime, StageID, WeaponSets [4],
 *    RareWeaponID}] = Salmon Run shifts; made around today's date (UTC, from the PC clock) at every start.
 * Rule names: cPnt Turf War, cVgl Rainmaker, cVar Splat Zones, cVlf Tower Control, cVcl Clam Blitz. Stage ids: MapInfo
 * 0..22 (Versus), 5000..5004 (Salmon Run). */
typedef struct BNode { int type; int32_t v; const char *s; int n; const char **keys; struct BNode **kid; } BNode;
enum { BY_STR = 0xa0, BY_ARR = 0xc0, BY_HASH = 0xc1, BY_INT = 0xd1, BY_UINT = 0xd3 };
static BNode g_bpool[6000]; static int g_bpn; static const char *g_bref[16000]; static int g_brn;
static char g_bstr[8192]; static int g_bsn;
static BNode *bnew(int type) { if (g_bpn >= 6000 || g_brn > 15000) return NULL; BNode *x = &g_bpool[g_bpn++]; memset(x, 0, sizeof *x); x->type = type; return x; }
static BNode *bint(int v) { BNode *x = bnew(BY_INT); if (x) x->v = v; return x; }
static BNode *buint(int v) { BNode *x = bnew(BY_UINT); if (x) x->v = v; return x; }
static BNode *bstr(const char *t) { BNode *x = bnew(BY_STR); if (x && g_bsn + (int)strlen(t) + 1 < (int)sizeof g_bstr) { x->s = g_bstr + g_bsn; strcpy(g_bstr + g_bsn, t); g_bsn += (int)strlen(t) + 1; } return x; }
static BNode *barr(int cap) { BNode *x = bnew(BY_ARR); if (x) { x->kid = (BNode **)(g_bref + g_brn); g_brn += cap; } return x; }
static BNode *bhash(int cap) { BNode *x = bnew(BY_HASH); if (x) { x->keys = g_bref + g_brn; g_brn += cap; x->kid = (BNode **)(g_bref + g_brn); g_brn += cap; } return x; }
static void badd(BNode *a, BNode *v) { if (a && v) a->kid[a->n++] = v; }
static void bset(BNode *h, const char *k, BNode *v) { if (h && v) { h->keys[h->n] = k; h->kid[h->n++] = v; } }
/* sorted unique string sets */
static const char *g_kt[256], *g_st[256]; static int g_ktn, g_stn;
static int cmpstr(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }
static void addset(const char **set, int *n, const char *t) { for (int i = 0; i < *n; i++) if (!strcmp(set[i], t)) return; if (*n < 256) set[(*n)++] = t; }
static int findset(const char **set, int n, const char *t) { for (int i = 0; i < n; i++) if (!strcmp(set[i], t)) return i; return 0; }
static void collect(BNode *x) {
    if (x->type == BY_STR) addset(g_st, &g_stn, x->s);
    for (int i = 0; i < x->n; i++) { if (x->type == BY_HASH) addset(g_kt, &g_ktn, x->keys[i]); collect(x->kid[i]); }
}
static unsigned char *g_bo; static int g_bon, g_bocap;
static void o8(int v) { if (g_bon < g_bocap) g_bo[g_bon] = (unsigned char)v; g_bon++; }
static void o24(uint32_t v) { o8(v & 255); o8((v >> 8) & 255); o8((v >> 16) & 255); }
static void o32(uint32_t v) { o8(v & 255); o8((v >> 8) & 255); o8((v >> 16) & 255); o8((v >> 24) & 255); }
static void opatch(int at, uint32_t v) { if (at + 4 <= g_bocap) memcpy(g_bo + at, &v, 4); }
static void oalign(void) { while (g_bon & 3) o8(0); }
static void otable(const char **set, int n) {
    int off = 4 + 4 * (n + 1);
    o8(0xc2); o24((uint32_t)n);
    for (int i = 0; i < n; i++) { o32((uint32_t)off); off += (int)strlen(set[i]) + 1; }
    o32((uint32_t)off);
    for (int i = 0; i < n; i++) for (const char *q = set[i]; ; q++) { o8(*q); if (!*q) break; }
    oalign();
}
static uint32_t ovalue(BNode *x) { return x->type == BY_STR ? (uint32_t)findset(g_st, g_stn, x->s) : (uint32_t)x->v; }
static int iscont(BNode *x) { return x->type == BY_ARR || x->type == BY_HASH; }
static void onode(BNode *x) {                      /* a container at the current offset; its child containers follow */
    int slot[300], ord[300], n = x->n > 300 ? 300 : x->n;
    for (int i = 0; i < n; i++) ord[i] = i;
    if (x->type == BY_HASH) {                      /* entries sorted by key index (= key order) */
        for (int i = 1; i < n; i++) for (int j = i; j > 0 && strcmp(x->keys[ord[j - 1]], x->keys[ord[j]]) > 0; j--) { int t = ord[j]; ord[j] = ord[j - 1]; ord[j - 1] = t; }
        o8(BY_HASH); o24((uint32_t)n);
        for (int i = 0; i < n; i++) { BNode *k = x->kid[ord[i]]; o24((uint32_t)findset(g_kt, g_ktn, x->keys[ord[i]])); o8(k->type); slot[i] = g_bon; o32(iscont(k) ? 0 : ovalue(k)); }
    } else {
        o8(BY_ARR); o24((uint32_t)n);
        for (int i = 0; i < n; i++) o8(x->kid[i]->type);
        oalign();
        for (int i = 0; i < n; i++) { slot[i] = g_bon; o32(iscont(x->kid[i]) ? 0 : ovalue(x->kid[i])); }
    }
    for (int i = 0; i < n; i++) { BNode *k = x->kid[x->type == BY_HASH ? ord[i] : i]; if (iscont(k)) { oalign(); opatch(slot[i], (uint32_t)g_bon); onode(k); } }
}
static int bwrite(BNode *root, const char *path) {
    static unsigned char buf[1 << 18];
    g_ktn = g_stn = 0; collect(root);
    qsort(g_kt, (size_t)g_ktn, sizeof g_kt[0], cmpstr); qsort(g_st, (size_t)g_stn, sizeof g_st[0], cmpstr);
    g_bo = buf; g_bon = 0; g_bocap = (int)sizeof buf;
    o8('Y'); o8('B'); o8(2); o8(0);                  /* "YB": little endian, version 2 */
    o32(0); o32(0); o32(0);
    opatch(4, (uint32_t)g_bon); otable(g_kt, g_ktn);
    if (g_stn) { opatch(8, (uint32_t)g_bon); otable(g_st, g_stn); }
    opatch(12, (uint32_t)g_bon); onode(root);
    if (g_bon > g_bocap || g_bpn >= 6000) return 0;
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fwrite(buf, 1, (size_t)g_bon, f); fclose(f);
    return 1;
}
static const char *g_rules[5] = {"cPnt", "cVgl", "cVar", "cVlf", "cVcl"};
#define T0 "2017-07-21T00:00:00"
static BNode *stage_set(void) {
    BNode *h = bhash(3), *like = barr(23);
    for (int i = 0; i < 23; i++) badd(like, bint(i));
    bset(h, "Like", like); bset(h, "Dislike", barr(0)); bset(h, "Forbidden", barr(0));
    return h;
}
static BNode *vs_seed(const char *dkey, BNode *dval) {
    BNode *h = bhash(9), *gw = bhash(4), *lw = bhash(4), *gs = bhash(4), *ls = bhash(4);
    for (int r = 1; r < 5; r++) { bset(gw, g_rules[r], bint(1)); bset(lw, g_rules[r], bint(1)); bset(gs, g_rules[r], stage_set()); bset(ls, g_rules[r], stage_set()); }
    bset(h, dkey, dval);
    bset(h, "MaxNonAppearanceRate", bint(50)); bset(h, "UnappearRuleWeight", bint(1));
    bset(h, "GachiRuleWeight", gw); bset(h, "LeagueRuleWeight", lw); bset(h, "HeavyRotationStages", barr(0));
    bset(h, "RegularStage", stage_set()); bset(h, "GachiRuleStage", gs); bset(h, "LeagueRuleStage", ls);
    return h;
}
/* Small checks like "fest data loaded?" (0x710032420c) and "anything new to announce?" (0x710032c87c) are inlined into
 * their callers by the build, so replacing them does not reach every caller: the data they read is set instead.
 *  - Fest holder [[0x7102cfd5e8] + 0x38]: "loaded, no fest" (+0x2d64 = 1, +0x2d60 = 0) only in the lobby and the
 *    battle scenes (the lobby's "schedule ready" 0x710032a500 needs it); everywhere else back to "not loaded"
 *    (+0x2d64 = 0, +0x2d60 = -1): with it set the Plaza drew the missing fest pictures and crashed (render job
 *    0x7101a8ed24).
 *  - Schedule [[0x7102cfd5e8] + 0x30]: every "first appear" entry (stages +0x38/+0x40, weapons +0xa58/+0xa60, rules
 *    +0x3278/+0x3280; entry +0x18 = announced) marked announced: else after every match the game went to DayChange
 *    (the title) to show "new stage" news (after-match choice 0x7101373e54: +0x3a0 = 2). */
static void mark_announced(uint64_t o, unsigned cnt_off, unsigned arr_off) {
    int n = *(volatile int *)(uintptr_t)(o + cnt_off); uint64_t a = *(volatile uint64_t *)(uintptr_t)(o + arr_off);
    if (n <= 0 || n > 512 || !a) return;
    for (int i = 0; i < n; i++) { uint64_t e = *(volatile uint64_t *)(uintptr_t)(a + 8ull * i); if (e) *(volatile unsigned char *)(uintptr_t)(e + 0x18) = 1; }
}
static void lobby_data_fix(int in_battle_scenes) {
    uint64_t sp = *(volatile uint64_t *)(uintptr_t)0x7102cfd5e8ull, sm = sp ? *(volatile uint64_t *)(uintptr_t)sp : 0;
    if (!sm) return;
    uint64_t o = *(volatile uint64_t *)(uintptr_t)(sm + 0x30), fe = *(volatile uint64_t *)(uintptr_t)(sm + 0x38);
    if (o) { mark_announced(o, 0x38, 0x40); mark_announced(o, 0xa58, 0xa60); mark_announced(o, 0x3278, 0x3280); }
    if (fe) {
        *(volatile unsigned char *)(uintptr_t)(fe + 0x2d64) = in_battle_scenes ? 1 : 0;
        *(volatile int *)(uintptr_t)(fe + 0x2d60) = in_battle_scenes ? 0 : -1;
    }
}
static int g_lobby_on, g_in_battle;
void lobby_data_fix_fest(uint64_t fe) {                    /* after the "no fest" load: as the current scene wants */
    if (!fe) return;
    *(volatile unsigned char *)(uintptr_t)(fe + 0x2d64) = g_in_battle ? 1 : 0;
    *(volatile int *)(uintptr_t)(fe + 0x2d60) = g_in_battle ? 0 : -1;
}
void splat2_offline_lobby_scene(const char *scene) {     /* scene_jump.c: each scene's Env loads */
    if (!g_lobby_on || !scene) return;
    g_in_battle = !strncmp(scene, "Lobby/", 6) || !strncmp(scene, "Match/", 6) || !strcmp(scene, "Versus");
    lobby_data_fix(g_in_battle);
}
static int write_vssetting(const char *path) {
    g_bpn = g_brn = g_bsn = 0;
    BNode *root = bhash(6), *rf = barr(5), *mf = barr(23), *ps = barr(1), *loop = barr(12);
    for (int r = 0; r < 5; r++) { BNode *e = bhash(2); bset(e, "DateTime", bstr(T0)); bset(e, "Rule", bstr(g_rules[r])); badd(rf, e); }
    for (int m = 0; m < 23; m++) { BNode *e = bhash(2); bset(e, "DateTime", bstr(T0)); bset(e, "MapID", bint(m)); badd(mf, e); }
    badd(ps, vs_seed("DateTime", bstr(T0)));
    for (int m = 1; m <= 12; m++) badd(loop, vs_seed("LoopMonth", buint(m)));
    bset(root, "Version", bint(26)); bset(root, "StartDateTime", bstr(T0));
    bset(root, "RuleFirstAppear", rf); bset(root, "MapFirstAppear", mf); bset(root, "PhasesSeeds", ps); bset(root, "LoopSeeds", loop);
    return bwrite(root, path);
}
static void utc_text(ULONGLONG ft, char *out, size_t n) {           /* FILETIME (100 ns since 1601) -> ISO text */
    FILETIME f; SYSTEMTIME t; f.dwLowDateTime = (DWORD)ft; f.dwHighDateTime = (DWORD)(ft >> 32); FileTimeToSystemTime(&f, &t);
    snprintf(out, n, "%04u-%02u-%02uT%02u:%02u:%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
}
static int write_coopsetting(const char *path) {
    static const int sets[4][4] = {{40, 1010, 2010, 3000}, {-1, -1, -1, -1}, {210, 4010, 1100, 5010}, {10, 50, 2030, 6000}};
    g_bpn = g_brn = g_bsn = 0;
    SYSTEMTIME now; FILETIME fn; GetSystemTime(&now); now.wHour = now.wMinute = now.wSecond = now.wMilliseconds = 0;
    SystemTimeToFileTime(&now, &fn);
    const ULONGLONG H = 36000000000ull;                                 /* one hour in 100 ns */
    ULONGLONG t0 = (((ULONGLONG)fn.dwHighDateTime << 32) | fn.dwLowDateTime) - 96 * H;   /* 4 days ago, 00:00 UTC */
    BNode *root = bhash(2), *ph = barr(20);
    for (int i = 0; i < 20; i++) {
        char a[32], b[32]; BNode *e = bhash(5), *w = barr(4);
        utc_text(t0 + (ULONGLONG)(48 * i) * H, a, sizeof a); utc_text(t0 + (ULONGLONG)(48 * (i + 1)) * H, b, sizeof b);
        for (int k = 0; k < 4; k++) badd(w, bint(sets[i % 4][k]));
        bset(e, "StartDateTime", bstr(a)); bset(e, "EndDateTime", bstr(b)); bset(e, "StageID", bint(5000 + i % 5));
        bset(e, "WeaponSets", w); bset(e, "RareWeaponID", bint(20000 + 10 * (i % 4)));
        badd(ph, e);
    }
    bset(root, "Version", bint(26)); bset(root, "Phases", ph);
    return bwrite(root, path);
}
/* "sync the network clock" (0x71000a60b4 on the clock object [0x7102cfd5f8]; the console asks a time server): done at
 * once, the network clock reads the PC's clock. Object +0x30 = 2 is "synced" (0x71000a5f38 reads it). Only once the
 * network manager has its mode object ([[0x7102cff338]] + 0x458) and the schedule manager exists ([[0x7102cfd5e8]] +
 * 0x30): code that sees "synced" reads both at once (boot crash otherwise). Before that: "not started" (0). */
static volatile LONG g_nsync;
static void fake_time_sync(Ctx *c) {
    uint64_t pp = *(volatile uint64_t *)(uintptr_t)0x7102cff338ull, m = pp ? *(volatile uint64_t *)(uintptr_t)pp : 0;
    uint64_t sp = *(volatile uint64_t *)(uintptr_t)0x7102cfd5e8ull, sm = sp ? *(volatile uint64_t *)(uintptr_t)sp : 0;
    if (c->x[0] && m && *(volatile uint64_t *)(uintptr_t)(m + 0x458) && sm && *(volatile uint64_t *)(uintptr_t)(sm + 0x30)) {
        *(volatile int *)(uintptr_t)(c->x[0] + 0x30) = 2;
        if (InterlockedIncrement(&g_nsync) == 1) { printf("lobby_fake: network clock 'synced' (PC clock, offline)%c", 10); fflush(stdout); }
        c->x[0] = 1; return;
    }
    c->x[0] = 0;
}

/* the connect job's CheckNetworkMode state (0x710036efd4; job class built by 0x710036eb60): offline there is nothing
 * to connect to, so it goes straight to NetworkReadySuccess (state 10, 0x710036f5e0: result +0x68 = 1). Nothing is
 * sent anywhere (no sockets in the runtime). */
static void fake_check_network_mode(Ctx *c) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 3) { printf("lobby_fake: 'Connecting to the Internet...' -> ready (offline)%c", 10); fflush(stdout); }
    Ctx c2 = *c; c2.x[1] = 10; c2.x[30] = 0; rt_guest_fn(STATE_SET)(&c2);
}

int offbat_cfg_get(const char *key, int def);              /* offline_battle.c: config\game.ini [offline_battles] */
int splat2_offline_lobby_on(void) { return g_lobby_on; }   /* scene_jump.c: the lobby's matchmaking -> our bot match */

void splat2_offline_lobby_init(void) {
    const char *e;
    int on = offbat_cfg_get("tower", 0);                     /* the Deca Tower offline: tower=1 in config\game.ini; OFF by default until offline works (user 2026-12-19: off for the first public release) */
    if ((e = getenv("SPLAT_LOBBY_FAKE"))) on = atoi(e);
    g_log_on = (e = getenv("SPLAT_LOBBY_LOG")) && atoi(e);
    if (on || g_log_on) {
        g_state_set = rt_hook_direct(STATE_SET, state_set_hook);
        printf("lobby: state hook %s%s%c", g_state_set ? "on" : "NOT available", g_log_on ? " (log)" : "", 10);
    }
    if (!g_state_set) on = 0;                                /* needed to switch the boot answers off again */
    g_lobby_on = on;
    if (on) {
        void rt_account_set_local_nsa(int on); rt_account_set_local_nsa(1);      /* runtime: a local network service account */
        int a = rt_replace_direct(NET_CONNECTED, fake_connected), b = rt_replace_direct(NET_LOGGEDIN, fake_loggedin);
        int t = rt_replace_direct(0x71000a60b4ull, fake_time_sync);
        CreateDirectoryA("cache", NULL); CreateDirectoryA("cache\\bcat", NULL); CreateDirectoryA("cache\\bcat\\vsdata", NULL);
        CreateDirectoryA("cache\\bcat\\coopdata", NULL);
        const char *keep = getenv("SPLAT_LOBBY_KEEP");             /* research: keep a VSSetting written by tools/72 */
        int w = (keep && atoi(keep)) || (write_vssetting("cache\\bcat\\vsdata\\VSSetting_0.byaml") && write_coopsetting("cache\\bcat\\coopdata\\CoopSetting.byaml"));
        int fz = rt_replace_direct(0x7100324abcull, fake_fest_load);
        int cn = rt_replace_direct(0x710036efd4ull, fake_check_network_mode);

        printf("lobby: connect-ready answer %s%c", cn ? "on" : "NOT available", 10);
        printf("lobby: no-Splatfest answer %s%c", fz ? "on" : "NOT available", 10);
        char full[MAX_PATH]; if (!_fullpath(full, "cache\\bcat", MAX_PATH)) snprintf(full, sizeof full, "cache\\bcat");
        void rt_bcat_set_root(const char *dir); rt_bcat_set_root(full);
        printf("lobby: local schedule %s, clock synced %s%c", w ? "written" : "NOT written", t ? "on" : "NOT available", 10);
        printf("lobby: fake online answers %s / %s%c", a ? "on" : "NOT available", b ? "on" : "NOT available", 10);
    }
    fflush(stdout);
}
