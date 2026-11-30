/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2PC campaigns (2026-11-30, user design): tools/40_campaign_kettle.py adds a kettle to Octo Canyon's first area
 * (mods/_Splat2PC) whose destination map is "Fld_CampaignKettle_Msn". How the game moves through a kettle (tools/20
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
void splat2_campaign_cleared(unsigned frames, unsigned pickups);      /* campaign_list.c: writes the tracker */
unsigned char *splat2_save_live(void);

/* ---------------------------------------------------------------- level clears (2026-11-30)
 * The game plays the chosen map as the kettle's own stage, so a clear lands in the kettle's Hero Mode record (save data
 * 0x3ad48 + r * 0x3c, +0 stage no. = 28, +4 state 3 = cleared / 2 = open, +8 pickups bit 0 scroll / bit 1 sardinium,
 * +0x18.. best time in frames per hero weapon, 0xffffffff = none). A replay that is not a best time changes nothing,
 * so the record is put back to "open" when a level starts; the next save with state 3 = the level was cleared.
 * Without the live record (not found): the game saves at a clear and (as far as seen) not when
 * a level is left, so the first save during the level or up to 60 s after leaving it counts as the clear; time and
 * pickups then only when they differ from the record at the start (the record is shared by every campaign level). */
#define REC_BASE 0x3ad48
#define REC_SIZE 0x3c
#define REC_END  0x3cb9c
#define KETTLE_STAGE 28
static volatile int g_watch;      /* a level started from the kettle and not credited yet */
static unsigned char *kettle_record(unsigned char *blk) {
    if (!blk) return NULL;
    for (size_t o = REC_BASE; o + REC_SIZE <= REC_END; o += REC_SIZE) if (*(int32_t *)(blk + o) == KETTLE_STAGE) return blk + o;
    return NULL;
}
/* The live record, found the way the game finds it (2026-11-30: it lies in the buffer the last load decrypted into; the
 * save at boot re-writes the loaded data as is, so a mark there showed only in later saves).
 * The game's own lookup (the hub card fill 0x7101347958 calls it) is f_710030d018(hero, stage): hero =
 * [[[0x7102cfd000 + 1160]] + 48], records = [hero + 16], 128 records of 0x3c bytes, +0 = stage no. (none: hero + 24). */
#define HERO_ROOT 0x7102cfd488ull      /* 0x7102cfd000 + 1160 */
static uint64_t rd64s(uint64_t a) { return readable(a, 8) ? *(const uint64_t *)(uintptr_t)a : 0; }
static unsigned char *live_records(void) {
    uint64_t hero = rd64s(rd64s(rd64s(HERO_ROOT)) + 48), tbl = hero ? rd64s(hero + 16) : 0;
    if (!tbl || !readable(tbl, 128 * REC_SIZE)) return NULL;
    for (int i = 0; i < 128; i++) if (*(const int32_t *)(uintptr_t)(tbl + (uint64_t)i * REC_SIZE) == KETTLE_STAGE) return (unsigned char *)(uintptr_t)(tbl + (uint64_t)i * REC_SIZE);
    return NULL;
}
static uint32_t g_rec0[REC_SIZE / 4];     /* the kettle record in the latest snapshot when the level started */
static int g_reset;                       /* the live record was put back to open at the start */
static volatile ULONGLONG g_left_ms;      /* when the player left the level (0: still in it) */
static void kettle_record_open(const char *why) {
    unsigned char *r = live_records();
    if (!r) { printf("campaign: kettle save record not found (%s): the first save after the level counts as its clear\n", why); fflush(stdout); g_reset = 0; return; }
    uint32_t *w = (uint32_t *)r;
    printf("campaign: kettle record at %p (%s): state %u pickups %u time %u -> open\n", (void *)r, why, w[1], w[2], w[6]); fflush(stdout);
    w[1] = 2; w[2] = 0; w[3] = 0; w[4] = 0; w[5] = 0;
    for (int i = 6; i < REC_SIZE / 4; i++) w[i] = 0xffffffffu;
    g_reset = 1;
}
static unsigned rec_best(const uint32_t *w) { unsigned b = 0xffffffffu; for (int i = 6; i < REC_SIZE / 4; i++) if (w[i] < b) b = w[i]; return b; }
/* The game's clear handler f_7100ef5e90 copies the level's record (memcpy 0x3c, returns to 0x7100ef5f70), sets its
 * state to 3 and writes it back: the probe marks that a clear happened during the level (a second signal, and the log
 * shows when it runs). */
#define CLEAR_HANDLER_LR 0x7100ef5f70ull
static volatile int g_clear_seen;
static volatile ULONGLONG g_cleared_ms;      /* when the clear's save came (0: none since the level started) */
static volatile int g_after;                 /* back in the hub from a hub-less campaign's level: its list comes next */
static void clear_probe(Ctx *c, uint64_t target) {
    (void)c; (void)target;
    if (!g_watch) return;
    g_clear_seen = 1;
    printf("campaign: the game's clear handler ran (level %s)\n", g_level[0] ? g_level : "?"); fflush(stdout);
}
static void start_level(const char *map) {
    snprintf(g_level, sizeof g_level, "%s", map);
    const unsigned char *sr = kettle_record(splat2_save_live());
    if (sr) memcpy(g_rec0, sr, sizeof g_rec0); else memset(g_rec0, 0, sizeof g_rec0);
    kettle_record_open("level start"); g_left_ms = 0; g_clear_seen = 0; g_cleared_ms = 0; g_after = 0; g_watch = 1;
}
void splat2_campaign_saved(const unsigned char *d, size_t n) {
    if (!g_watch || n < REC_END) return;
    const uint32_t *w = (const uint32_t *)kettle_record((unsigned char *)d);
    if (!w) return;
    unsigned best, pick;
    if (g_reset) {
        if (w[1] != 3) return;
        best = rec_best(w); pick = w[2];
    } else {
        if (g_left_ms && GetTickCount64() - g_left_ms > 60000) { g_watch = 0; return; }      /* left without a clear */
        unsigned b0 = rec_best(g_rec0); best = rec_best(w);
        if (w[1] == 3 && g_rec0[1] == 3 && best == b0) best = 0;      /* not a best time: this run's time is not in the save */
        pick = w[2] & ~g_rec0[2];      /* new pickups only (bits already set may be another level's) */
    }
    g_watch = 0;
    printf("campaign: level cleared (%s): time %u frames, pickups %u\n", g_reset ? "kettle record" : "first save after the level", best, pick); fflush(stdout);
    splat2_campaign_cleared(best, pick);
    if (g_reset) kettle_record_open("after the clear");      /* the kettle stays open: the next clear shows again */
    g_cleared_ms = GetTickCount64();
}

const char *splat2_campaign_kettle(const char *stage) {
    if (!stage || _stricmp(stage, KETTLE_MAP)) return NULL;
    if (g_level[0]) return g_level;      /* asked again during the same entry (first Env load, then the map loader) */
    const char *t = getenv("SPLAT_CAMPAIGN_TEST_MAP");
    char map[64];
    if (t && *t) snprintf(map, sizeof map, "%s", t);
    else {
        printf("campaign: kettle entered (thread %lu): picker\n", GetCurrentThreadId()); fflush(stdout);
        if (!splat2_campaign_choose(map, sizeof map)) snprintf(map, sizeof map, "Fld_EasyHide00_Msn");
    }
    printf("campaign: kettle entered -> %s\n", map); fflush(stdout);
    start_level(map);
    return g_level;
}

/* at a scene change: leaving the kettle's level for the hub -> the kettle's name, so the player comes out of it.
 * The game finishes a clear in the hub (the result screen plays over the World load, the clear handler runs there and
 * the game saves: user test 2026-11-30, opening the picker at the scene change lost the clear and later crashed), so the
 * scene change is left alone; a hub-less campaign with several levels then shows its list from the frame hook once the
 * clear is saved (or, without a clear, once the hub is up), and a chosen level is reserved from there. */
int splat2_campaign_has_list(void);      /* campaign_list.c */
int splat2_scene_request(const char *scene);      /* scene_jump.c */
const char *splat2_scene_current(unsigned *ms_in);
void splat2_stage_redirect(const char *map);
const char *splat2_campaign_return(const char *stage, const char *to_scene) {
    if (!g_level[0] || !to_scene || !_stricmp(to_scene, "Mission")) return NULL;     /* a retry reloads the level: keep it */
    int back = stage && !_stricmp(stage, g_level) && !_stricmp(to_scene, "World");
    g_level[0] = 0; g_left_ms = GetTickCount64();      /* any other way out (Plaza, title) ends the entry too */
    g_after = back && splat2_campaign_has_list();
    if (g_after) { printf("campaign: back to the hub; the level list follows once the game has finished (clear handler %s)\n", g_clear_seen ? "ran" : "not yet"); fflush(stdout); }
    return back ? KETTLE_MAP : NULL;
}
/* every game frame (scene_jump.c frame hook, game thread) */
void splat2_campaign_frame(Ctx *c) {
    (void)c;
    if (!g_after) return;
    unsigned ms = 0; const char *sc = splat2_scene_current(&ms);
    if (_stricmp(sc, "World")) { if (_stricmp(sc, "Mission")) g_after = 0; return; }
    ULONGLONG now = GetTickCount64();
    int ready = (g_cleared_ms && now - g_cleared_ms > 1500)      /* the clear is saved */
             || (!g_clear_seen && !g_cleared_ms && ms > 20000)    /* left without a clear: the hub is up */
             || (ms > 60000);                                     /* a clear with no save seen: do not wait for ever */
    if (!ready) return;
    g_after = 0;
    char next[64];
    int r = splat2_campaign_next(next, sizeof next);      /* holds the game thread while the player chooses */
    if (r != 1) return;                                   /* Back: stay in the hub, out of the kettle */
    start_level(next);
    splat2_stage_redirect(KETTLE_MAP);      /* the Mission loads through the kettle's name: its stage, its record */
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
            if (!g_ours_hidden) { g_saved_scale[i][0] = sc[0]; g_saved_scale[i][1] = sc[1]; g_saved_flag[i] = *flag; }
            sc[0] = sc[1] = 0.0f; *flag &= (uint8_t)~1;                       /* bit 0: visible */
        } else if (g_ours_hidden) {
            sc[0] = g_saved_scale[i][0]; sc[1] = g_saved_scale[i][1]; *flag = (uint8_t)((*flag & ~1) | (g_saved_flag[i] & 1));
        }
    }
    g_ours_hidden = !show;
}
static void lookup_probe(Ctx *c, uint64_t target) {
    (void)target;
    uint64_t lr = *(const uint64_t *)(uintptr_t)(c->x[31] + 0x178);
    if (lr != CARD_FILL_LR && lr != CARD_UPDATE_LR) return;           /* every other MapInfo lookup: nothing to do */
    if (lr == CARD_FILL_LR) {                                          /* a card is being filled: x19 of the caller = the card */
        uint64_t ss = c->x[24], s = ss ? *(const uint64_t *)(uintptr_t)(ss + 8) : 0;
        uint64_t card = *(const uint64_t *)(uintptr_t)(c->x[31] + 360);
        int ours = s && !_stricmp((const char *)(uintptr_t)s, KETTLE_MAP);
        if (g_cardlog) { printf("campaign: card %llx filled with %s\n", (unsigned long long)card, s ? (const char *)(uintptr_t)s : "?"); fflush(stdout); }
        if (ours) {
            find_panes(card);
            g_card = card; g_ours_hidden = 0; pick_group(card);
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
    if (g_cardlog) { printf("campaign: our card %llx: picture frame 32, shown in colour\n", (unsigned long long)g_card); fflush(stdout); }
}
void splat2_campaign_init(void) {
    { void splat2_campaign_font(void); splat2_campaign_font(); }      /* campaign_list.c: the game's font for the picker's cards */
    g_cardlog = getenv("SPLAT_CARDLOG") != NULL;
    rt_set_call_probe(CLEAR_HANDLER_LR, clear_probe);      /* level clears (campaign trackers) */
    if (getenv("SPLAT_CARD_OFF")) return;
    rt_set_call_probe(LOOKUP_PROBE_LR, lookup_probe);
    rt_set_call_probe(PICTURE_FRAME_LR, picture_frame_probe);
}
