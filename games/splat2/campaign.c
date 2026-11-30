/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2PC campaigns (2026-11-30, user design): tools/40_campaign_kettle.py adds a kettle to Octo Canyon's first area
 * (mods/_Splat2PC) whose destination map is "Fld_CampaignKettle_Msn". How the game moves through a kettle (tools/20
 * -KettleLog, user run 2026-11-30): at the scene change the stage record still holds the hub map; the destination is
 * copied in while the new scene is built. scene_jump.c asks splat2_campaign_kettle() at the new scene's first Env load
 * and at the map loader's name read, and splat2_campaign_return() at each scene change (the hub puts the player at the
 * kettle whose destination equals the level just left).
 * STEP 1 (now): proof of the hand-over: loads SPLAT_CAMPAIGN_TEST_MAP (default Mission 1, Fld_EasyHide00_Msn).
 * NEXT: open the campaign / level picker here and load the chosen campaign's hub or level. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KETTLE_MAP "Fld_CampaignKettle_Msn"     /* tools/40 MARK (game naming, so its card title is found) */

static char g_level[64];      /* the level the kettle started (empty: none) */

const char *splat2_campaign_kettle(const char *stage) {
    if (!stage || _stricmp(stage, KETTLE_MAP)) return NULL;
    const char *t = getenv("SPLAT_CAMPAIGN_TEST_MAP");
    const char *to = t && *t ? t : "Fld_EasyHide00_Msn";
    snprintf(g_level, sizeof g_level, "%s", to);
    printf("campaign: kettle entered -> %s (step 1 test)\n", to); fflush(stdout);
    return to;
}

/* at a scene change: leaving the kettle's level for the hub -> the kettle's name, so the player comes out of it */
const char *splat2_campaign_return(const char *stage, const char *to_scene) {
    if (!g_level[0] || !stage || _stricmp(stage, g_level)) return NULL;
    if (!to_scene || _stricmp(to_scene, "World")) return NULL;     /* a retry reloads the level: keep it */
    g_level[0] = 0;
    return KETTLE_MAP;
}

/* ---------------------------------------------------------------- the kettle's card (2026-11-30)
 * The card (Layout/Msn_StageInfo_00) is filled by 0x71012ab768 (card class, vtable 0x7102c52400): it looks the stage up
 * in MapInfo and, if found, sets the level badge N_NumStage_00 (number, clear icons) and the picture frame. Ours has no
 * MapInfo entry, so the layout's defaults stayed ("0" badge, empty icons). One card is shared by every kettle, so the
 * badge group is hidden while the card shows our kettle and put back for any other. The probe is the indirect call at
 * 0x71012ab804 (returns to 0x71012ab808), inside the fill; x19 = the card.
 * The live pane is found once by its name (nn::ui2d::Pane keeps char[24] name in the object): a heap search for
 * "N_NumStage_00" + zero padding, skipping the layout file copy (its pan1 section header sits 0xC before the name).
 * Hidden by scale 0 (the Scale pair 1.0,1.0 before the name) and the visible bit (bit 0 of the flag byte after Size).
 * SPLAT_CARDLOG=1: hex dump of what was found. */
#include <windows.h>
#include "hostrt.h"
void os_heap_range(uint64_t *base, uint64_t *size);      /* hle_os.c */
const char *splat2_stage_name(void);                       /* scene_jump.c */

#define CARD_FILL_LR 0x71012ab808ull
#define MAX_PANES 4
static uint64_t g_pane[MAX_PANES], g_scale_at[MAX_PANES];
static int g_npane = -1, g_hidden;
static const char PANE_NAME[] = "N_NumStage_00";

static int readable(uint64_t a, size_t n) {
    MEMORY_BASIC_INFORMATION mi;
    if (!a || !VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & PAGE_GUARD)) return 0;
    return a + n <= (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize;
}
static int name_at(uint64_t q) {           /* "N_NumStage_00" then zeros to 24 bytes */
    if (memcmp((const void *)(uintptr_t)q, PANE_NAME, sizeof PANE_NAME)) return 0;
    for (size_t k = sizeof PANE_NAME; k < 24; k++) if (((const uint8_t *)(uintptr_t)q)[k]) return 0;
    return 1;
}
static void find_panes(void) {
    uint64_t base, size; os_heap_range(&base, &size);
    ULONGLONG t0 = GetTickCount64(); int n = 0;
    static int dump = -1; if (dump < 0) dump = getenv("SPLAT_CARDLOG") != NULL;
    for (uint64_t p = base; p < base + size && n < MAX_PANES; ) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)(uintptr_t)p, &mi, sizeof mi)) break;
        uint64_t end = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize; if (end > base + size) end = base + size;
        if (mi.State == MEM_COMMIT && (mi.Protect & (PAGE_READWRITE | PAGE_READONLY)) && !(mi.Protect & PAGE_GUARD))
            for (uint64_t q = (p + 7) & ~7ull; q + 24 <= end && n < MAX_PANES; q += 8) {
                if (*(const uint64_t *)(uintptr_t)q != 0x6174536d754e5f4eull || !name_at(q)) continue;     /* "N_NumSta" */
                if (q >= p + 0xc && !memcmp((const void *)(uintptr_t)(q - 0xc), "pan1", 4)) continue;    /* the file copy */
                /* the Scale pair (1.0f, 1.0f) closest before the name, within 0x100 bytes */
                uint64_t sc = 0;
                for (uint64_t r = q - 8; r + 0x100 > q && r >= p; r -= 4)
                    if (*(const uint32_t *)(uintptr_t)r == 0x3f800000u && *(const uint32_t *)(uintptr_t)(r + 4) == 0x3f800000u) { sc = r; break; }
                if (dump) {
                    printf("campaign: card pane %s at %llx (scale at %s%llx)\n", PANE_NAME, (unsigned long long)q, sc ? "-" : "none ", sc ? (unsigned long long)(q - sc) : 0ull);
                    for (uint64_t r = q - 0xc0; r < q + 0x20; r += 0x20) {
                        printf("  -%03llx:", (unsigned long long)(q - r));
                        for (int k = 0; k < 0x20; k += 4) printf(" %08x", *(const uint32_t *)(uintptr_t)(r + k));
                        printf("\n");
                    }
                }
                if (sc) { g_pane[n] = q; g_scale_at[n] = sc; n++; }
            }
        p = end;
    }
    g_npane = n;
    printf("campaign: kettle card: %d live badge pane%s found in %llu ms\n", n, n == 1 ? "" : "s", GetTickCount64() - t0); fflush(stdout);
}
static void badge_show(int show) {
    for (int i = 0; i < g_npane; i++) {
        if (!readable(g_pane[i], 24) || !name_at(g_pane[i])) { g_npane = -1; return; }      /* reused memory: search again */
        float *s = (float *)(uintptr_t)g_scale_at[i];
        s[0] = s[1] = show ? 1.0f : 0.0f;
        uint8_t *flag = (uint8_t *)(uintptr_t)(g_scale_at[i] + 16);          /* after Scale (8) and Size (8) */
        if (show) *flag |= 1; else *flag &= (uint8_t)~1;
    }
}
static void card_fill_probe(Ctx *c, uint64_t target) {
    (void)c; (void)target;
    const char *st = splat2_stage_name();
    int ours = st && !_stricmp(st, KETTLE_MAP);
    if (ours) {
        if (g_npane < 0) find_panes();
        badge_show(0); g_hidden = 1;
        if (g_npane < 0) { find_panes(); badge_show(0); }
    } else if (g_hidden) { badge_show(1); g_hidden = 0; }
}
void splat2_campaign_init(void) {
    if (getenv("SPLAT_CARD_OFF")) return;
    rt_set_call_probe(CARD_FILL_LR, card_fill_probe);
}
