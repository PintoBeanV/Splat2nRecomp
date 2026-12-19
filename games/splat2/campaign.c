/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp campaigns (2026-11-30, user design): tools/40_campaign_kettle.py adds a kettle to Octo Canyon's first area
 * (mods/_Splat2nRecomp) whose destination map is "Fld_CampaignKettle_Msn". How the game moves through a kettle (tools/20
 * -KettleLog, user run 2026-11-30): at the scene change the stage record still holds the hub map; the destination is
 * copied in while the new scene is built. scene_jump.c asks splat2_campaign_kettle() at the new scene's first Env load
 * and at the map loader's name read, and splat2_campaign_return() at each scene change (the hub puts the player at the
 * kettle whose destination equals the level just left).
 * STEP 2 (2026-11-30): the kettle opens the campaign / level picker (campaign_list.c) and loads the chosen level.
 * SPLAT_CAMPAIGN_TEST_MAP=<map> skips the picker (tests). With no campaign installed: Mission 1 and a message. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <windows.h>
#include "hostrt.h"
static int readable(uint64_t a, size_t n);

#define KETTLE_MAP "Fld_CampaignKettle_Msn"     /* tools/40 MARK (game naming, so its card title is found) */

static char g_level[64];      /* the level the kettle started (empty: none) */

int splat2_campaign_choose(char *out, int n);     /* campaign_list.c: waits for the player's choice */
int splat2_campaign_next(char *out, int n);       /* campaign_list.c: the level list again after a level (hub-less) */
void splat2_campaign_cleared(unsigned frames, unsigned pickups, unsigned deaths);      /* campaign_list.c: writes the tracker */
void splat2_campaign_died(void);
unsigned char *splat2_save_live(void);

/* ---------------------------------------------------------------- level clears (2026-11-30, E046)
 * A clear is seen in the level itself: the Mission's goal sequence is the state whose update is f_7100ef3318 (its frame
 * counter [obj+988] runs 0..341 from the goal touch, then it reserves the hub through f_7100ef7bcc). "Back to Octo
 * Canyon" from the pause menu leaves through another path (reserve flag 1, 0x71000aac68), so it is not a clear.
 * The game's own clear recording (f_7100ef5e90, LR 0x7100ef5f70) only runs for a level entered by walking into the hub
 * kettle, not for the save-screen start or a level chosen from the list after a level, so it is not used; the kettle's
 * Hero record is left alone (resetting it replayed the card's reveal). Time: game frames from the level start.
 * Pickups (scroll / sardinium): the goal object's flags, as the game's clear handler reads them (goal_probe). */
#define GOAL_STATE_LR 0x7100ef36f8ull      /* an indirect call in f_7100ef3318 (x19 = the mission sequence object) */
static volatile int g_watch;               /* a level started from the kettle and not credited yet */
static volatile int g_cleared;             /* that level was cleared (the goal sequence started) */
static volatile int g_after;               /* back to the hub from a hub-less campaign's level: its list comes next */
static volatile unsigned g_frames;         /* game frames since the level started */
/* deaths (2026-11-30): the mission sequence object's own states (registered in f_7100ef2xxx, names "State::cPlayerDie",
 * "State::cPlayerFall"; function pointers at 0x7102d2a228.. by relocation): splatted = cPlayerDie (slot 5, update 0x7100ef39a0),
 * fell off = cPlayerFall (slot 6, update 0x7100ef39b4; slot 4 0x7100ef37c0 is cProgress, normal play). Both are called through the state table (indirect), so they are hooked by
 * address; one death = one run of frames in which either state runs. */
#define DIE_UPDATE  0x7100ef39a0ull
#define FALL_UPDATE 0x7100ef39b4ull
static volatile unsigned g_deaths, g_dead_last; static volatile int g_dead_seen;
static void (*g_die_prev)(Ctx *c), (*g_fall_prev)(Ctx *c);
static void dead_mark(const char *how) {
    if (!g_watch) return;
    unsigned f = g_frames;
    int again = g_dead_seen && f <= g_dead_last + 2;
    g_dead_seen = 1; g_dead_last = f;
    if (again) return;
    g_deaths++;
    printf("campaign: death %u in %s (%s, frame %u)\n", g_deaths, g_level, how, f); fflush(stdout);
    splat2_campaign_died();
}
static void die_hook(Ctx *c) { dead_mark("splatted"); g_die_prev(c); }
static void fall_hook(Ctx *c) { dead_mark("fell"); g_fall_prev(c); }
static void goal_probe(Ctx *c, uint64_t target) {
    (void)target;
    if (!g_watch || !g_level[0]) return;
    uint64_t o = c->x[19];
    if (!readable(o + 988, 4) || *(const int32_t *)(uintptr_t)(o + 988) != 0) return;      /* once, at the goal touch */
    g_watch = 0; g_cleared = 1;
    /* pickups: the game's clear handler f_7100ef5e90 sets record +8 bit 0 (scroll) from [obj+1200] || [obj+1305] and
     * bit 1 (sardinium) from [obj+1201] || [obj+1306] (this object; 1200.. = got in this run, 1305.. = got earlier) */
    const uint8_t *q = (const uint8_t *)(uintptr_t)o;
    unsigned pick = ((q[1200] || q[1305]) ? 1u : 0u) | ((q[1201] || q[1306]) ? 2u : 0u);
    printf("campaign: goal reached in %s: cleared, %u frames, scroll %u sardinium %u, deaths %u\n", g_level, g_frames, pick & 1, pick >> 1, g_deaths); fflush(stdout);
    splat2_campaign_cleared(g_frames, pick, g_deaths);
}
/* research aid (SPLAT_CLEARDIAG=1): the goal sequence's frame counter at its start and end */
static void leave_diag(Ctx *c, uint64_t target) {
    goal_probe(c, target);
    uint64_t o = c->x[19]; int f = *(int32_t *)(uintptr_t)(o + 988); if (f != 0 && f != 341) return;
    printf("campaign: leavediag: obj %llx [+988] %d [+1260] %d [+1184] %d\n", (unsigned long long)o, f,
           *(int32_t *)(uintptr_t)(o + 1260), *(int32_t *)(uintptr_t)(o + 1184)); fflush(stdout);
}
static void show_level(void), show_end(void);      /* E044, below */
static void start_level(const char *map) {
    snprintf(g_level, sizeof g_level, "%s", map);
    show_level();
    g_frames = 0; g_cleared = 0; g_after = 0; g_deaths = 0; g_dead_seen = 0; g_watch = 1;
}
void splat2_campaign_saved(const unsigned char *d, size_t n) { (void)d; (void)n; }      /* save_snap.c hook: unused now */

const char *splat2_campaign_kettle(const char *stage) {
    if (!stage || _stricmp(stage, KETTLE_MAP)) return NULL;
    if (g_level[0]) return g_level;      /* asked again during the same entry (first Env load, then the map loader) */
    const char *t = getenv("SPLAT_CAMPAIGN_TEST_MAP");
    char map[64];
    if (t && *t) snprintf(map, sizeof map, "%s", t);
    else {
        { void splat2_campaign_name_scan(void); splat2_campaign_name_scan(); }      /* E044 */
        printf("campaign: kettle entered (thread %lu): picker\n", GetCurrentThreadId()); fflush(stdout);
        if (!splat2_campaign_choose(map, sizeof map)) snprintf(map, sizeof map, "Fld_EasyHide00_Msn");
    }
    printf("campaign: kettle entered -> %s\n", map); fflush(stdout);
    start_level(map);
    return g_level;
}
/* at the scene reserve (scene_jump.c): the kettle's Mission is about to load. The picker opens here, before the load,
 * so Back on its first list can still leave (user 2026-11-30): 0 = leave (the reserve becomes the hub, and the player
 * comes out of the kettle), 1 = go on (a level was chosen, or this is not a fresh kettle entry). */
int splat2_campaign_reserve(const char *stage) {
    if (!stage || _stricmp(stage, KETTLE_MAP) || g_level[0]) return 1;
    const char *t = getenv("SPLAT_CAMPAIGN_TEST_MAP");
    char map[64];
    if (t && *t) snprintf(map, sizeof map, "%s", t);
    else {
        { void splat2_campaign_name_scan(void); splat2_campaign_name_scan(); }      /* E044 */
        printf("campaign: kettle entered at the reserve (thread %lu): picker\n", GetCurrentThreadId()); fflush(stdout);
        if (!splat2_campaign_choose(map, sizeof map)) return 0;
    }
    printf("campaign: kettle entered -> %s\n", map); fflush(stdout);
    start_level(map);
    return 1;
}

/* at a scene change: leaving the kettle's level for the hub -> the kettle's name, so the player comes out of it.
 * After a CLEAR in a hub-less campaign with several levels, the level list opens at the hub's first frame (still the
 * load's black screen: user 2026-11-30, "multi-levels without hubs send you back to the picker"); Back on it = the
 * player comes out of the kettle in Octo Canyon, a level = reserved from there. Quitting from the pause menu = hub. */
int splat2_campaign_has_list(void);      /* campaign_list.c */
int splat2_scene_request(const char *scene);      /* scene_jump.c */
const char *splat2_scene_current(unsigned *ms_in);
void splat2_stage_redirect(const char *map);
const char *splat2_campaign_return(const char *stage, const char *to_scene) {
    if (!g_level[0] || !to_scene || !_stricmp(to_scene, "Mission")) return NULL;     /* a retry reloads the level: keep it */
    int back = stage && !_stricmp(stage, g_level) && !_stricmp(to_scene, "World");
    if (g_watch) { printf("campaign: left %s without a clear\n", g_level); fflush(stdout); }
    g_level[0] = 0; g_watch = 0;      /* any other way out (Plaza, title) ends the entry too */
    show_end();
    g_after = back && g_cleared && splat2_campaign_has_list();
    if (g_after) { printf("campaign: cleared: the level list opens at the hub's first frame\n"); fflush(stdout); }
    return back ? KETTLE_MAP : NULL;
}
static void card_forget(unsigned ms_in);
/* every game frame (scene_jump.c frame hook, game thread) */
void splat2_campaign_frame(Ctx *c) {
    (void)c;
    if (g_watch) g_frames++;
    {   /* E054 (2026-12-10): a new scene = new card objects; the kettle card's pane addresses of the last hub are stale (the
         * next hub's cards can sit at the same addresses with the same pane names, so their level numbers got hidden) */
        static char last[32]; static unsigned last_ms;
        unsigned ms = 0; const char *sc = splat2_scene_current(&ms);
        if (sc && (strcmp(sc, last) || ms < last_ms)) { if (last[0]) card_forget(ms); snprintf(last, sizeof last, "%s", sc); }
        last_ms = ms;
    }
    /* Level Editor test run (SPLAT_LEVEL_CARD, 2026-12-01): its level card shows the level's own name, colour and
     * picture, like a campaign level's: the message scan starts at once, the card data when the Mission starts */
    static int ed_card = -1;
    if (ed_card < 0) { const char *e = getenv("SPLAT_LEVEL_CARD"); ed_card = e && *e ? 1 : 0; if (ed_card) { void splat2_campaign_name_scan(void); splat2_campaign_name_scan(); } }
    if (ed_card == 1 && !g_level[0]) { unsigned ms = 0; if (!_stricmp(splat2_scene_current(&ms), "Mission")) { ed_card = 2; show_level(); } }
    if (!g_after) return;
    unsigned ms = 0; const char *sc = splat2_scene_current(&ms);
    if (_stricmp(sc, "World")) { if (_stricmp(sc, "Mission")) g_after = 0; return; }
    g_after = 0;
    char next[64];
    int r = splat2_campaign_next(next, sizeof next);      /* holds the game thread while the player chooses */
    if (r != 1) return;                                   /* Back: the hub goes on; the player comes out of the kettle */
    start_level(next);
    splat2_stage_redirect(KETTLE_MAP);      /* the Mission loads through the kettle's name */
    splat2_scene_request("Mission");
}

/* ---------------------------------------------------------------- the kettle's card (2026-11-30)
 * The hub's kettle card is Layout/Wdm_MissionInfo_00 (class: layout name getter 0x7101349fd4). Its update 0x7101349018
 * looks the shown kettle's map up in MapInfo each time (first call returns to 0x7101349108) and, for a new kettle, its
 * fill 0x7101347834 looks it up again (returns to 0x7101347938) and sets the badge N_NumStage_00 (stage number + clear
 * icon), the scroll N_OldDoc_00 and the sardinium N_Recipe_00. Every lookup goes through 0x710007e418, whose first
 * indirect call returns to 0x710007e498 with x24 = the name (SafeString, char* at +8) and the caller's LR at sp+0x178.
 * MapInfo is built from Map/Blitz.mutre (the map list) + Mush/MapInfo; tools/40 adds the kettle to both.
 * One card serves every kettle: the three groups are hidden while it shows ours and put back for any other.
 * The live panes are found once by name (nn::ui2d::Pane keeps char[24] in the object): a heap search for the name +
 * zero padding, skipping the layout file copy (its section header sits 0xC before the name). Hidden by scale 0 (the
 * Scale pair 1.0,1.0 closest before the name) and the visible bit (bit 0 of the flag byte after Size).
 * SPLAT_CARDLOG=1: what was found (hex dump). SPLAT_CARD_OFF=1: leave the card alone. */

#define LOOKUP_PROBE_LR 0x710007e498ull
static int g_show_on;                                   /* E044 (below): a campaign level's card data is in use */
static uint64_t g_fake_name[3];                         /* E044: a string object (vtable, char*) naming the kettle's map */
static int is_display_lookup(uint64_t lr);
#define CARD_UPDATE_LR  0x7101349108ull
#define CARD_FILL_LR    0x7101347938ull
#define MAX_PANES 96
static const char *const PANE_NAMES[] = {"N_NumStage_00", "N_OldDoc_00", "N_Recipe_00",      /* large form: badge, scroll, sardinium */
    "P_ClearLargeBase_01", "T_NumStage_01", "P_ClearIconMini_01", "N_ClearMini_01",                  /* small form: N_Mini_01's badge parts */
    "N_Request_00"};    /* in part L_Request_00 (WdmRequest_00): the "Sheldon Request!" banner; its T_Stage_00 = the name stays */
#define NPN (int)(sizeof PANE_NAMES / sizeof PANE_NAMES[0])
static uint64_t g_pane[MAX_PANES], g_scale_at[MAX_PANES];
static float g_saved_scale[MAX_PANES][2];
static uint8_t g_saved_flag[MAX_PANES];
#define PANE_SCALE_BACK 0x70
#define PANE_FLAG_BACK  0x60
static int g_pane_kind[MAX_PANES];
static int g_npane = -1, g_cardlog = -1;

static int readable(uint64_t a, size_t n) {
    MEMORY_BASIC_INFORMATION mi;
    if (!a || !VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & PAGE_GUARD)) return 0;
    return a + n <= (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize;
}
static int name_at(uint64_t q, const char *nm) {      /* nm then zeros to 24 bytes */
    size_t l = strlen(nm);
    if (memcmp((const void *)(uintptr_t)q, nm, l + 1)) return 0;
    for (size_t k = l + 1; k < 24; k++) if (((const uint8_t *)(uintptr_t)q)[k]) return 0;
    return 1;
}
/* search only near the card: its layout's panes follow the card object (seen +0x5578 .. +0x25000); a whole-heap search
 * took ~2 s and froze the game at every hub load (user report 2026-11-30) */
#define CARD_WINDOW 0x60000
static void find_panes(uint64_t card) {
    uint64_t base = card, size = CARD_WINDOW;
    ULONGLONG t0 = GetTickCount64(); int n = 0;
    uint64_t first8[NPN];
    for (int k = 0; k < NPN; k++) { char b[8] = {0}; memcpy(b, PANE_NAMES[k], 8); memcpy(&first8[k], b, 8); }
    for (uint64_t p = base; p < base + size && n < MAX_PANES; ) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)(uintptr_t)p, &mi, sizeof mi)) break;
        uint64_t end = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize; if (end > base + size) end = base + size;
        if (mi.State == MEM_COMMIT && (mi.Protect & (PAGE_READWRITE | PAGE_READONLY)) && !(mi.Protect & PAGE_GUARD))
            for (uint64_t q = (p + 7) & ~7ull; q + 24 <= end && n < MAX_PANES; q += 8) {
                uint64_t v = *(const uint64_t *)(uintptr_t)q; int k;
                for (k = 0; k < NPN && v != first8[k]; k++) {}
                if (k == NPN || !name_at(q, PANE_NAMES[k])) continue;
                if (q >= p + 0xc && !memcmp((const void *)(uintptr_t)(q - 0xc), "pan1", 4)) continue;    /* the file copy */
                uint64_t sc = q - PANE_SCALE_BACK;         /* nn::ui2d::Pane: vtable -0xb8, Translate -0x88, Rotate -0x7c, Scale -0x70, Size -0x68, flags -0x60 */
                if (sc < p || *(const uint64_t *)(uintptr_t)(q - 0xb8) >> 32 != 0x71) sc = 0;      /* a guest vtable pointer before it */
                if (g_cardlog) {
                    printf("campaign: card pane %s at %llx (scale at %s%llx)\n", PANE_NAMES[k], (unsigned long long)q, sc ? "-" : "none ", sc ? (unsigned long long)(q - sc) : 0ull);
                    for (uint64_t r = q - 0xc0; r < q + 0x20; r += 0x20) {
                        printf("  -%03llx:", (unsigned long long)(q - r));
                        for (int j = 0; j < 0x20; j += 4) printf(" %08x", *(const uint32_t *)(uintptr_t)(r + j));
                        printf("\n");
                    }
                }
                if (sc) { g_pane[n] = q; g_scale_at[n] = sc; g_pane_kind[n] = k; n++; }
            }
        p = end;
    }
    g_npane = n;
    printf("campaign: kettle card: %d live pane%s found in %llu ms\n", n, n == 1 ? "" : "s", GetTickCount64() - t0); fflush(stdout);
}
/* our card's group: the N_NumStage_00 pane the card object points near, plus the other names within GROUP_SPAN after it */
static uint64_t g_card, g_group_lo, g_group_hi;   /* our card object; its panes: from its N_NumStage_00 up to the next card's */
static int g_ours_hidden;
static void pick_group(uint64_t card) {
    int best = -1, best_hits = 0;
    for (int i = 0; i < g_npane; i++) {
        if (g_pane_kind[i] != 0) continue;
        int hits = 0;
        for (uint64_t o = 0; o < 0x400; o += 8) {
            uint64_t v = *(const uint64_t *)(uintptr_t)(card + o);
            if (v + 0x10000 >= g_pane[i] && v < g_pane[i] + 0x10000) hits++;
        }
        if (hits > best_hits) { best_hits = hits; best = i; }
    }
    g_group_lo = best >= 0 ? g_pane[best] : 0;
    g_group_hi = g_group_lo + 0x20000;
    for (int i = 0; i < g_npane; i++) if (g_pane_kind[i] == 0 && g_pane[i] > g_group_lo && g_pane[i] < g_group_hi) g_group_hi = g_pane[i];
    if (g_cardlog) {
        int m = 0; for (int k = 0; k < g_npane; k++) m += g_pane[k] >= g_group_lo && g_pane[k] < g_group_hi;
        printf("campaign: our card %llx -> panes %llx..%llx (%d of them; %d pointers near)\n", (unsigned long long)card,
               (unsigned long long)g_group_lo, (unsigned long long)g_group_hi, m, best_hits); fflush(stdout);
    }
}
static void ours_show(int show) {
    if (!g_group_lo) return;
    for (int i = 0; i < g_npane; i++) {
        if (g_pane[i] < g_group_lo || g_pane[i] >= g_group_hi) continue;
        if (!name_at(g_pane[i], PANE_NAMES[g_pane_kind[i]])) { g_npane = -1; g_group_lo = 0; return; }   /* memory reused */
        float *sc = (float *)(uintptr_t)(g_pane[i] - PANE_SCALE_BACK);
        uint8_t *flag = (uint8_t *)(uintptr_t)(g_pane[i] - PANE_FLAG_BACK);
        if (!show) {
            if (!g_ours_hidden && (sc[0] != 0.0f || sc[1] != 0.0f)) { g_saved_scale[i][0] = sc[0]; g_saved_scale[i][1] = sc[1]; g_saved_flag[i] = *flag; }      /* never save our own hidden state as the original */
            else if (!g_ours_hidden && g_saved_scale[i][0] == 0.0f && g_saved_scale[i][1] == 0.0f) { g_saved_scale[i][0] = g_saved_scale[i][1] = 1.0f; g_saved_flag[i] = (uint8_t)(*flag | 1); }      /* nothing saved yet: the badge parts are shown at 1.0 */
            sc[0] = sc[1] = 0.0f; *flag &= (uint8_t)~1;                       /* bit 0: visible */
        } else if (g_ours_hidden) {
            sc[0] = g_saved_scale[i][0]; sc[1] = g_saved_scale[i][1]; *flag = (uint8_t)((*flag & ~1) | (g_saved_flag[i] & 1));
        }
    }
    g_ours_hidden = !show;
}
static ULONGLONG g_card_at;                              /* when our card was last filled */
static void card_forget(unsigned ms_in) {                /* the scene changed: nothing of the old card is touched again */
    if (g_card && g_card_at + ms_in + 50 >= GetTickCount64()) return;      /* filled in the new scene already: keep it */
    if (g_cardlog && g_group_lo) { printf("campaign: scene change: kettle card %llx: panes given back (%s)\n", (unsigned long long)g_card, g_ours_hidden ? "were hidden" : "were not hidden"); fflush(stdout); }
    ours_show(1);      /* the hub reuses its card objects across a World -> World change (seen: the kettle's card shows
                        * Fld_Magnum00 in world 2): give the panes back first (ours_show checks they are still those panes) */
    if (g_card && g_cardlog) { printf("campaign: scene change: kettle card %llx forgotten\n", (unsigned long long)g_card); fflush(stdout); }
    g_card = 0; g_group_lo = g_group_hi = 0; g_ours_hidden = 0; g_npane = -1;
}
static void lookup_probe(Ctx *c, uint64_t target) {
    uint64_t lr = *(const uint64_t *)(uintptr_t)(c->x[31] + 0x178);
    (void)target;
    if (g_show_on && is_display_lookup(lr) && c->x[24]) {      /* E044: this lookup gets the kettle's entry (x24 is callee-saved) */
        static char kn[64];      /* writable: a buffer string's c_str() writes its terminator */
        snprintf(kn, sizeof kn, "%s", KETTLE_MAP);
        memcpy(g_fake_name, (const void *)(uintptr_t)c->x[24], sizeof g_fake_name);      /* vtable, char*, buffer size */
        g_fake_name[1] = (uint64_t)(uintptr_t)kn;
        if ((uint32_t)g_fake_name[2]) g_fake_name[2] = (g_fake_name[2] & ~0xffffffffull) | (uint32_t)sizeof kn;
        c->x[24] = c->x[0] = (uint64_t)(uintptr_t)g_fake_name;
        static int once; if (!once++) { printf("campaign: level card lookups use the kettle's entry\n"); fflush(stdout); }
    }
    {   static int ml = -1; if (ml < 0) ml = getenv("SPLAT_MAPINFOLOG") != NULL;      /* research: every MapInfo lookup */
        if (ml) { uint64_t ss = c->x[24], s = ss ? *(const uint64_t *)(uintptr_t)(ss + 8) : 0; char bt[300]; rt_guest_backtrace(bt, sizeof bt);
                  printf("campaign: mapinfo lookup '%s' LR %llx, %s\n", s ? (const char *)(uintptr_t)s : "?", (unsigned long long)lr, bt); fflush(stdout); } }
    if (lr != CARD_FILL_LR && lr != CARD_UPDATE_LR) return;           /* every other MapInfo lookup: nothing to do */
    if (lr == CARD_FILL_LR) {                                          /* a card is being filled: x19 of the caller = the card */
        uint64_t ss = c->x[24], s = ss ? *(const uint64_t *)(uintptr_t)(ss + 8) : 0;
        uint64_t card = *(const uint64_t *)(uintptr_t)(c->x[31] + 360);
        int ours = s && !_stricmp((const char *)(uintptr_t)s, KETTLE_MAP);
        if (g_cardlog) { printf("campaign: card %llx filled with %s\n", (unsigned long long)card, s ? (const char *)(uintptr_t)s : "?"); fflush(stdout); }
        if (ours) {
            /* E054 (2026-12-10, user picture: level 8 without its badge): the game fills a card again as the player moves.
             * A refill of our card while its panes are hidden must keep the saved originals: resetting g_ours_hidden made
             * the next hide save scale 0 as the "original", and the card's next kettle got that back */
            if (!(card == g_card && g_group_lo && g_ours_hidden)) { find_panes(card); g_ours_hidden = 0; pick_group(card); }
            g_card = card; g_card_at = GetTickCount64();
        } else if (card == g_card && g_group_lo) { ours_show(1); g_card = 0; g_group_lo = 0; }   /* our card now shows another kettle */
    }
    if (g_group_lo) {                                                  /* keep ours hidden (animations may set them again) */
        ours_show(0);
        if (!g_group_lo && g_card) { find_panes(g_card); pick_group(g_card); g_ours_hidden = 0; ours_show(0); }
    }
}
/* the card's picture: the fill sets the stage-icon pattern frame (stage-1, capped at 31) with f_7101998058(card+664,
 * frame), which tail-calls the frame setter 0x71019aef48 (two inner calls after it share the return address
 * 0x71013479f0; x19 = the card throughout). Our card gets frame 32 = the texture tools/40 added (MsnStageIcon_32).
 * Full colour: right after, the fill tests the stage state (x23 = record+4): 3 (cleared) plays the reveal animations
 * (players at card+1104/+1440, anims card+480/+488), anything else stops them and the picture stays a silhouette. The
 * kettle is a launcher, so its picture is always shown: x23 = 3 for our card (a register copy; the save is untouched;
 * the clear marks this would add are among the panes hidden above). Tried and dropped: frame 40 on card+672 (that is
 * the card's own Wdm_MissionInfo_00_Clear stamp, not the picture). */
#define PICTURE_FRAME_LR 0x71013479f0ull
#define ANIM_SET_FRAME   0x71019aef48ull
#define PICTURE_FRAME    32.0f
static void picture_frame_probe(Ctx *c, uint64_t target) {
    if (!g_card || c->x[19] != g_card || target != ANIM_SET_FRAME) return;
    vzero(&c->v[0]); c->v[0].f[0] = PICTURE_FRAME;
    c->x[23] = 3;
    /* E046 (user 2026-11-30: the silhouette filled in again each time): the reveal players (card+1104 / +1440) start only
     * when their "playing" words (+1152 / +1488) are 0: mark them as already started, so the picture just shows */
    *(uint32_t *)(uintptr_t)(g_card + 1152) = 1; *(uint32_t *)(uintptr_t)(g_card + 1488) = 1;
    if (g_cardlog) { printf("campaign: our card %llx: picture frame 32, shown in colour\n", (unsigned long long)g_card); fflush(stdout); }
}
/* ---------------------------------------------------------------- E044: the level's own card in the level (2026-11-30)
 * The in-level card (its fill f_71012ab7xx, lookups returning to 0x71012a9d88 / 0x71012aa240 / 0x71012ab84c) and the
 * result screen (f_71012a77d4, lookup returning to 0x71012a781c) look the stage record's map up in MapInfo; a campaign
 * map has no entry, so both kept their layout defaults ("Stage Name", number 1). For those lookups only, the name the
 * lookup reads (SafeString c_str(), the indirect call at 0x710007e498) becomes the kettle's map, whose entry exists;
 * then what it would show is replaced by the campaign level's own (campaign_list.c splat2_campaign_level_info):
 *   number : f_7100426f84 (badge digits) reads it from [x3+8]; probe at its first indirect call (LR 0x7100426fcc,
 *            x20 = x3), only when called for the in-level card (0x71012ab8e4) or the result screen (0x71012a7da0);
 *   colour : the in-level card sets the area frame with f_7101998058 (tail call to the frame setter) at LR 0x71012ab900;
 *            the result screen keeps stage / area at obj+1272 / +1276 (set before its indirect call at 0x71012a78b4);
 *   picture: frame calls at LR 0x71012ab91c (card) and 0x71012a7dcc (result): picture-1, or 32 (the kettle's) if none;
 *   name   : the kettle's MissionName message ("Campaign Kettle" + tools/40's 80 spare UTF-16 zeros) is found in memory
 *            and holds the level's name while the level runs (put back when it ends). */
#define LOOKUP_CSTR_LR   0x710007e498ull
#define NUMBER_PROBE_LR  0x7100426fccull
#define CARD_NUMBER_RET  0x71012ab8e4ull
#define RESULT_NUMBER_RET 0x71012a7da0ull
#define CARD_AREA_LR     0x71012ab900ull
#define CARD_PIC_LR      0x71012ab91cull
#define RESULT_PIC_LR    0x71012a7dccull
#define RESULT_SET_LR    0x71012a78b4ull
#define NAME_ROOM        80
static int g_show_num, g_show_area, g_show_pic;
static char g_show_name[96];
static uint64_t g_msg_at[4]; static int g_nmsg = -1;
static int is_display_lookup(uint64_t lr) { return lr == 0x71012a9d88ull || lr == 0x71012aa240ull || lr == 0x71012ab84cull || lr == 0x71012a781cull; }
static void msg_find(void) {         /* the kettle's name message in the loaded MissionName.msbt */
    static const char nm[] = "Campaign Kettle";
    uint16_t pat[sizeof nm + 8]; size_t L = strlen(nm);
    for (size_t i = 0; i < L; i++) pat[i] = (uint16_t)nm[i];
    for (size_t i = L; i < L + 9; i++) pat[i] = 0;
    void os_heap_range(uint64_t *base, uint64_t *size);
    uint64_t base, size; os_heap_range(&base, &size);
    ULONGLONG t0 = GetTickCount64(); g_nmsg = 0;
    for (uint64_t p = base; p < base + size && g_nmsg < 4; ) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)(uintptr_t)p, &mi, sizeof mi)) break;
        uint64_t end = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize; if (end > base + size) end = base + size;
        if (mi.State == MEM_COMMIT && (mi.Protect & PAGE_READWRITE) && !(mi.Protect & PAGE_GUARD))
            for (uint64_t q = (p + 1) & ~1ull; q + (L + NAME_ROOM) * 2 <= end && g_nmsg < 4; q += 2)
                if (*(const uint16_t *)(uintptr_t)q == 'C' && !memcmp((const void *)(uintptr_t)q, pat, sizeof pat)) g_msg_at[g_nmsg++] = q;
        p = end;
    }
    printf("campaign: kettle name message: %d found in %llu ms\n", g_nmsg, (unsigned long long)(GetTickCount64() - t0)); fflush(stdout);
}
static HANDLE g_scan;
static DWORD WINAPI scan_thread(LPVOID p) { (void)p; msg_find(); return 0; }
void splat2_campaign_name_scan(void) {      /* at the kettle entry: the scan (a few s) runs while the picker is open */
    if (g_nmsg < 0 && !g_scan) g_scan = CreateThread(NULL, 0, scan_thread, NULL, 0, NULL);
}
static void msg_write(const char *utf8) {      /* NAME_ROOM + the kettle name's own length, zero-filled */
    if (g_scan) { WaitForSingleObject(g_scan, INFINITE); CloseHandle(g_scan); g_scan = NULL; }
    if (g_nmsg < 0) msg_find();
    wchar_t w[NAME_ROOM + 16]; int cap = NAME_ROOM + 15;
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w, cap); if (n <= 0) { w[0] = 0; n = 1; }
    w[cap - 1] = 0;
    for (int i = 0; i < g_nmsg; i++) {
        uint16_t *d = (uint16_t *)(uintptr_t)g_msg_at[i];
        memset(d, 0, (size_t)cap * 2);
        for (int k = 0; k < cap && w[k]; k++) d[k] = (uint16_t)w[k];
    }
}
static void show_level(void) {      /* start_level: what the level's card shows */
    int splat2_campaign_level_info(int *number, int *area, int *picture, char *name, int n);
    g_show_on = splat2_campaign_level_info(&g_show_num, &g_show_area, &g_show_pic, g_show_name, sizeof g_show_name);
    if (!g_show_on) return;
    if (g_show_area < 1 || g_show_area > 5) g_show_area = 1;
    msg_write(g_show_name);
    printf("campaign: level card: %d '%s', colour %d, picture %d\n", g_show_num, g_show_name, g_show_area, g_show_pic); fflush(stdout);
}
static void show_end(void) { if (g_show_on) { g_show_on = 0; msg_write("Campaign Kettle"); } }
static float show_pic_frame(void) { return g_show_pic > 0 ? (float)(g_show_pic - 1) : 32.0f; }
static void number_probe(Ctx *c, uint64_t target) {
    (void)target;
    if (!g_show_on) return;
    if (!rt_guest_called_from(CARD_NUMBER_RET, 4) && !rt_guest_called_from(RESULT_NUMBER_RET, 4)) return;
    *(uint32_t *)(uintptr_t)(c->x[20] + 8) = (uint32_t)g_show_num;
}
static void frame_probe(Ctx *c, uint64_t target) {      /* f_7101998058's tail call to the frame setter */
    if (!g_show_on || target != 0x71019aef48ull) return;
    uint64_t lr = c->x[30];
    float f = lr == CARD_AREA_LR ? (float)(g_show_area - 1) : show_pic_frame();
    vzero(&c->v[0]); c->v[0].f[0] = f;
    static int once; if (!once++) { printf("campaign: level card frames set (LR %llx)\n", (unsigned long long)lr); fflush(stdout); }
}
static void result_probe(Ctx *c, uint64_t target) {
    (void)target;
    if (!g_show_on) return;
    *(uint32_t *)(uintptr_t)(c->x[19] + 1272) = (uint32_t)g_show_num;
    *(uint32_t *)(uintptr_t)(c->x[19] + 1276) = (uint32_t)g_show_area;
}
static void display_init(void) {
    rt_set_call_probe(NUMBER_PROBE_LR, number_probe);
    rt_set_call_probe(CARD_AREA_LR, frame_probe);
    rt_set_call_probe(CARD_PIC_LR, frame_probe);
    rt_set_call_probe(RESULT_PIC_LR, frame_probe);
    rt_set_call_probe(RESULT_SET_LR, result_probe);
}

void splat2_campaign_init(void) {
    { void splat2_campaign_font(void); splat2_campaign_font(); }      /* campaign_list.c: the game's font for the picker's cards */
    g_cardlog = getenv("SPLAT_CARDLOG") != NULL;
    display_init();      /* E044 */
    g_die_prev = rt_hook_indirect(DIE_UPDATE, die_hook);      /* deaths */
    g_fall_prev = rt_hook_indirect(FALL_UPDATE, fall_hook);
    if (!g_die_prev || !g_fall_prev) { printf("campaign: death states not found (deaths not counted)\n"); fflush(stdout); }
    rt_set_call_probe(GOAL_STATE_LR, getenv("SPLAT_CLEARDIAG") ? leave_diag : goal_probe);      /* level clears (campaign trackers) */
    if (getenv("SPLAT_CARD_OFF")) return;
    rt_set_call_probe(LOOKUP_PROBE_LR, lookup_probe);
    rt_set_call_probe(PICTURE_FRAME_LR, picture_frame_probe);
}
