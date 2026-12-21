/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp scene jump (2026-11-28, the "save state" of the Testing tab): SPLAT_SCENE=<name> starts the game in that scene
 * instead of the one the boot sequence picks (PlayerMake for a new save, Plaza later). Names: the game's scene table,
 * e.g. Tutorial, Plaza, World, ShootingRange, Shop, Customize, PlayerMake, Lobby/Local, Match/Versus, MissionOcta,
 * BaseCampOcta, StaffRoll, DbgSetting (64 in all, printed at the first scene change). Also set from the options menu's
 * Testing tab (runtime/testing.c: saved start scene, restart into a scene). SPLAT_SCENELOG=1 prints every scene change.
 *
 * Found by reading the game (5.5.2):
 *  - Scene ids are the scene manager's own list: 0x71019f3f24(id, 0) returns the name (asked once, at the first change).
 *    (0x71000e53e8 fills another, differently numbered name table at 0x7102d5c5b0: not used.)
 *  - 0x710197fe88 = the scene manager's "reserve scene change" (x0 mgr, w1 scene id, x2 arg, w3 flag); it moves the id to
 *    w21, makes an indirect call (return address 0x710197febc) and stores w21 as the next scene at mgr+836. The probe
 *    runs just before that call, so changing x21 there changes the scene that is loaded.
 *  - Boot's choice of next scene: 0x71000a9ce8 (PlayerMake on a save without a finished tutorial). The retail game
 *    ignores GameConfigSetting.xml's FirstScene. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <windows.h>
#include "hostrt.h"
#include "testing.h"

#define ID_TO_NAME  0x71019f3f24ULL      /* (w0 scene id, w1 0) -> x0 name, NULL past the last scene (the scene manager's list) */
#define RESERVE_LR  0x710197febcULL
#define MAX_SCENES  64

static void arealog_try(void);
static char g_map[64];      /* the map a jump loads (map_choose) */
static char g_map_full[64];
/* each jumpable scene's own map (the developer map TestField00 is asked for when the game did not set the stage itself) */
static const struct { const char *scene, *map; } g_def[] = {
    {"World", "Fld_World01_Wld"}, {"Mission", "Fld_EasyClimb00_Msn"}, {"CentralOcta", "Fld_CentralStation00_Octa_OctCnt"},
    {"DepartureOcta", "Fld_Departure00_Octa_OctDpt"}, {"BaseCampOcta", "Fld_BaseCamp00_Octa_OctBcp"}, {"MissionOcta", "Fld_OctBomb_OctMsn"} };
static const char *scene_default_map(const char *scene) {
    for (size_t i = 0; i < sizeof g_def / sizeof g_def[0]; i++) if (scene && !_stricmp(scene, g_def[i].scene)) return g_def[i].map;
    return NULL;
}
static int g_target = -1, g_log, g_done, g_n = -1;
static char g_names[MAX_SCENES][32];

/* M001/M002 (2026-11-29/30): the game's "current stage" record [[0x7102cfc000+3976]] holds the map name the scene loads (a
 * FixedSafeString<256>: vptr +0x48, char* +0x50 -> buffer +0x5c, capacity +0x58) and a flag at +0x40 (1 when a stage is
 * set: the Plaza has "Fld_Plaza00_Plz", 1). The map loader 0x7100a0cc34 uses TestField00 when it is empty. A jump leaves it
 * empty, and the scene change itself clears it (0x71000b2054 / 0x71000b2370, from the scene manager; found with
 * SPLAT_STAGEREC_WATCH=1), so it is written at the jump AND again at the new scene's first Env load (after the clear,
 * before the map load). */
static int g_rec_pending;
static int *g_tower_pending;
static void stage_record_set(const char *when) {
    uint64_t gp = *(uint64_t *)(uintptr_t)(0x7102cfc000ull + 3976), rec = gp ? *(uint64_t *)(uintptr_t)gp : 0;
    if (rec && *(uint32_t *)(uintptr_t)(rec + 0x58) == 0x100 && *(uint64_t *)(uintptr_t)(rec + 0x50) == rec + 0x5c) {
        snprintf((char *)(uintptr_t)(rec + 0x5c), 0x100, "%s", g_map);
        *(uint64_t *)(uintptr_t)(rec + 0x40) = 1;
        printf("scene_jump: stage record %llx: map name set to %s (%s)%c", (unsigned long long)rec, g_map, when, 10);
        if (getenv("SPLAT_STAGEREC_WATCH")) rt_watch_arm(rec + 0x40, 0x30, 24);     /* M001 research: who rewrites it */
    } else printf("scene_jump: stage record not in the expected layout (%llx): left alone%c", (unsigned long long)rec, 10);
    fflush(stdout);
}
static void env_first_probe(Ctx *c, uint64_t target);
static const char *stage_record_name(void) {       /* the map name now in the stage record ("" if none / unexpected) */
    uint64_t gp = *(uint64_t *)(uintptr_t)(0x7102cfc000ull + 3976), rec = gp ? *(uint64_t *)(uintptr_t)gp : 0;
    if (!rec || *(uint32_t *)(uintptr_t)(rec + 0x58) != 0x100 || *(uint64_t *)(uintptr_t)(rec + 0x50) != rec + 0x5c) return "";
    return (const char *)(uintptr_t)(rec + 0x5c);
}
/* 2026-11-30 (campaigns): the next scene loads <map> instead of what the stage record holds (written now and again at the
 * new scene's first Env load, as for a jump). games/splat2/campaign.c uses it when the campaign kettle is entered. */
static void stage_record_put(const char *name) {      /* only the name: the hub reads it to find the kettle to come out of */
    uint64_t gp = *(uint64_t *)(uintptr_t)(0x7102cfc000ull + 3976), rec = gp ? *(uint64_t *)(uintptr_t)gp : 0;
    if (!rec || *(uint32_t *)(uintptr_t)(rec + 0x58) != 0x100 || *(uint64_t *)(uintptr_t)(rec + 0x50) != rec + 0x5c) return;
    snprintf((char *)(uintptr_t)(rec + 0x5c), 0x100, "%s", name);
    printf("scene_jump: stage record name -> %s (back to the campaign kettle)\n", name); fflush(stdout);
}
const char *splat2_campaign_return(const char *stage, const char *to_scene);      /* campaign.c */
void splat2_stage_redirect(const char *map) {
    snprintf(g_map, sizeof g_map, "%s", map);
    stage_record_set("redirect"); g_rec_pending = 1;
}
const char *splat2_campaign_kettle(const char *stage);     /* campaign.c: the map to load instead, or NULL */
/* Our own scene changes (2026-11-30: the campaign's next level from the hub, after the game's clear has run there):
 * the game's reserve 0x710197fe88(mgr, scene id, arg, flag), called from the per-frame hook on the game thread with the
 * manager and the arg/flag of the last change the game made itself. */
#define RESERVE_FN 0x710197fe88ULL
static uint64_t g_mgr, g_res_arg; static uint32_t g_res_flag;
static int g_scene_now = -1; static ULONGLONG g_scene_ms;
static volatile LONG g_request = -1;      /* scene id to reserve at the next frame, -1 = none */
static int scene_id(const char *name);
int splat2_scene_request(const char *scene) {
    int id = scene_id(scene);
    if (id < 0 || !g_mgr) { printf("scene_jump: cannot request scene '%s' (%s)\n", scene, id < 0 ? "unknown" : "no scene manager seen yet"); fflush(stdout); return 0; }
    InterlockedExchange(&g_request, id);
    return 1;
}
const char *splat2_scene_current(unsigned *ms_in) { if (ms_in) *ms_in = g_scene_ms ? (unsigned)(GetTickCount64() - g_scene_ms) : 0; return g_scene_now >= 0 ? g_names[g_scene_now] : ""; }
void splat2_campaign_frame(Ctx *c);      /* campaign.c: the picker after a level */
static void frame_hook(Ctx *c) {
    splat2_campaign_frame(c);
    {   /* test aid SPLAT_MISSION_PRESS=<sec>:<bit>,<sec>:<bit>,...: in each Mission, press button <bit> (A 0, B 1, + 10,
         * Up 13, Down 15, ...) for a quarter second that many seconds after the scene change (e.g. quit from the pause menu) */
        static int n = -1; static float at[16]; static int bit[16];
        if (n < 0) { n = 0; const char *e = getenv("SPLAT_MISSION_PRESS");
            while (e && *e && n < 16) { float t; int b; if (sscanf(e, "%f:%d", &t, &b) != 2) break; at[n] = t; bit[n++] = b; e = strchr(e, ','); if (e) e++; } }
        if (n > 0) {
            void hid_force_pad(int on, int lx, int ly, uint64_t buttons);
            uint64_t btn = 0; float s = (float)(GetTickCount64() - g_scene_ms) / 1000.0f;
            if (g_scene_now >= 0 && !_stricmp(g_names[g_scene_now], "Mission"))
                for (int i = 0; i < n; i++) if (s >= at[i] && s < at[i] + 0.25f) btn |= 1ull << bit[i];
            hid_force_pad(btn != 0, 0, 0, btn);
        }
    }
    {   /* test aid SPLAT_AUTOWALK=<seconds>: in a Mission, that long after the scene change, walk forward firing and jumping
         * (tools/43's quick-clear levels: the goal is straight ahead of the spawn, so a boot run clears the level) */
        static int secs = -2; static int on;
        if (secs == -2) { const char *e = getenv("SPLAT_AUTOWALK"); secs = e && *e ? atoi(e) : -1; }
        if (secs >= 0) {
            void hid_force_pad(int on, int lx, int ly, uint64_t buttons);
            static unsigned fr;
            int want = g_scene_now >= 0 && !_stricmp(g_names[g_scene_now], "Mission") && GetTickCount64() - g_scene_ms > (ULONGLONG)secs * 1000;
            if (want != on) { on = want; printf("scene_jump: autowalk %s\n", on ? "on" : "off"); fflush(stdout); }
            fr++;
            /* walk forward firing (ZR, bit 9: the goal must be inked open) and jumping (B, bit 1) every half second */
            /* SPLAT_AUTOWALK_SIDE=<s>: first walk right that long (off the path: a fall, for the death count), then forward */
            static int side = -2; static unsigned on_fr;
            if (side == -2) { const char *e = getenv("SPLAT_AUTOWALK_SIDE"); side = e && *e ? atoi(e) : 0; }
            if (!on) on_fr = fr;
            int sideways = on && side > 0 && fr - on_fr < (unsigned)side * 60;
            /* SPLAT_AUTOWALK_NOJUMP=1: walk only (no B, no ZR): what a player who just walks into a trigger zone does */
            static int nojump = -1;
            if (nojump < 0) { const char *e = getenv("SPLAT_AUTOWALK_NOJUMP"); nojump = e && *e == '1'; }
            hid_force_pad(on, sideways ? 32767 : 0, sideways ? 0 : 32767, on && !nojump ? (1ull << 9) | (!sideways && (fr % 30) < 8 ? 2ull : 0) : 0);
        }
    }
    {   /* test aid SPLAT_SCENE_REQUEST_TEST=<seconds>:<scene>[:<map>]: once, that long into the first other scene */
        static int done; static char sc[32], mp[64]; static int secs = -1;
        if (secs == -1) { const char *e = getenv("SPLAT_SCENE_REQUEST_TEST"); secs = -2;
            if (e && sscanf(e, "%d:%31[^:]:%63s", &secs, sc, mp) < 2) secs = -2; }
        static int same = -1;      /* scene written as =<scene>: also from that scene itself (a reload, e.g. Mission -> Mission) */
        if (same < 0) { same = sc[0] == '='; if (same) memmove(sc, sc + 1, strlen(sc)); }
        if (!done && secs >= 0 && g_scene_now >= 0 && (same ? (int)(GetTickCount64() - g_scene_ms > 1000) : _stricmp(g_names[g_scene_now], sc) != 0) && _stricmp(g_names[g_scene_now], "Boot") &&
            GetTickCount64() - g_scene_ms > (ULONGLONG)secs * 1000) {
            done = 1;
            if (mp[0]) splat2_stage_redirect(mp);
            printf("scene_jump: test: request %s%s%s\n", sc, mp[0] ? " map " : "", mp); fflush(stdout);
            splat2_scene_request(sc);
        }
    }
    LONG id = InterlockedExchange(&g_request, -1);
    if (id < 0) return;
    Ctx keep = *c;
    c->x[0] = g_mgr; c->x[1] = (uint32_t)id; c->x[2] = g_res_arg; c->x[3] = g_res_flag; c->x[30] = 0;
    printf("scene_jump: reserving scene %s (mgr %llx arg %llx flag %u)\n", g_names[id], (unsigned long long)g_mgr, (unsigned long long)g_res_arg, g_res_flag); fflush(stdout);
    call_guest(c, RESERVE_FN);
    *c = keep;
}
static volatile int g_in_mission;      /* the scene being entered is Mission: only then can the kettle ask (back in the
                                         * hub the stage record names the kettle, which reopened the picker: user 2026-11-30) */
const char *splat2_stage_name(void) { return stage_record_name(); }      /* campaign.c (kettle card) */
static int printable(const char *s) {
    MEMORY_BASIC_INFORMATION mi;
    if (!s || (uintptr_t)s < 0x10000 || !VirtualQuery(s, &mi, sizeof mi) || mi.State != MEM_COMMIT) return 0;
    for (int k = 0; k < 31; k++) { if (!s[k]) return k > 1; if (s[k] < 0x20 || s[k] > 0x7e) return 0; }
    return 0;
}
static void build_names(Ctx *c) {     /* asks the game for every scene's name once (registers saved and put back) */
    Ctx keep = *c;
    g_n = 0;
    for (int id = 0; id < MAX_SCENES; id++) {
        c->x[0] = (uint32_t)id; c->x[1] = 0;
        c->x[30] = 0;      /* call_indirect matches probes by x30: still RESERVE_LR here, which would enter this probe again */
        call_guest(c, ID_TO_NAME);
        const char *nm = (const char *)(uintptr_t)c->x[0];
        if (!nm) break;
        if (!printable(nm)) { uint64_t q; memcpy(&q, nm, 8); nm = printable((const char *)(uintptr_t)q) ? (const char *)(uintptr_t)q : "?"; }
        snprintf(g_names[id], sizeof g_names[id], "%s", nm); g_n = id + 1;
    }
    *c = keep;
    printf("scene_jump: %d scenes:", g_n);
    for (int id = 0; id < g_n; id++) printf(" %d=%s", id, g_names[id]);
    printf("\n"); fflush(stdout);
    {   /* the options menu's Testing tab: the game's scenes up to MiniGame are normal ones, DbgSetting and after are
         * developer / test scenes */
        const char *list[MAX_SCENES]; int n_main = g_n;
        for (int id = 0; id < g_n; id++) { list[id] = g_names[id]; if (n_main == g_n && !strcmp(g_names[id], "DbgSetting")) n_main = id; }
        testing_set_scenes(list, g_n, n_main);
    }
}
static const char *scene_name(uint32_t id) { return g_n > 0 && id < (uint32_t)g_n ? g_names[id] : "?"; }      /* id -1 (0xffffffff): the Versus scene asks for it with no match set up (2026-12-17) */
static int scene_id(const char *name) { for (int id = 0; id < g_n; id++) if (!_stricmp(g_names[id], name)) return id; return -1; }
static void reserve_probe(Ctx *c, uint64_t target) {
    (void)target;
    uint32_t id = (uint32_t)c->x[21];
    if (g_n < 0) build_names(c);
    { void nvn_dip_area(const char *name); nvn_dip_area(scene_name(id)); }      /* the dip report names the scene each dip was in */
    { void playtime_scene(const char *scene); playtime_scene(scene_name(id)); }      /* 2026-12-20: time played per mode (playtime.c) */
    const char *want = testing_start_scene();      /* SPLAT_SCENE, else the start scene saved in the Testing tab */
    /* the first change the boot sequence asks for (away from Boot) goes to the wanted scene instead */
    if (want && *want && !g_done && _stricmp(scene_name(id), "Boot")) {
        g_done = 1;
        g_target = scene_id(want);
        if (g_target >= 0 && (uint32_t)g_target != id) {
            printf("scene_jump: %s -> %s (SPLAT_SCENE)\n", scene_name(id), want); fflush(stdout);
            c->x[21] = (uint32_t)g_target; id = (uint32_t)g_target;
            /* M001/M002 (2026-11-29): the game's "current stage" record [[0x7102cfc000+3976]] holds the map name the scene
             * loads (a FixedSafeString<256>: vptr +0x48, char* +0x50 -> buffer +0x5c, capacity +0x58) and a flag at +0x40
             * (1 when a stage is set: the Plaza has "Fld_Plaza00_Plz", 1). A jump leaves it empty (the scene then falls
             * back to the developer map TestField00). Write the real map there, as the normal entry does. */
            if (g_map[0] && !getenv("SPLAT_SCENE_NOSTAGEREC")) { stage_record_set("jump"); g_rec_pending = 1; }
        } else if (g_target < 0) { printf("scene_jump: no scene called '%s' in the game's table; left as %s\n", want, scene_name(id)); fflush(stdout); }
    }
    static int tower_pending;      /* the lobby's message state (0x710149cc78, "Msg_Not_Download_Schedule") asks again every
                                     * frame until the scene really changes: keep turning those into Versus until then */
    int in_lobby = g_scene_now >= 0 && !_stricmp(g_names[g_scene_now], "Lobby/Versus");
    static int tower_match;        /* the running Versus is a bot match started from the tower lobby */
    /* The after-match choice (Versus result state, 0x7101373e54 -> reserve at 0x7101373e3c) asks again every frame until
     * the scene really changes (g_scene_now changes at the first ask): tell those asks apart by their caller. */
    int after_match = 0;
    if (tower_match) { char bt[600]; rt_guest_backtrace(bt, sizeof bt); after_match = strstr(bt, "7101373e3c") != NULL; }
    if (after_match) {
        /* after the results the game goes to its matchmaking room (Match/Versus) for a rematch online; with nobody to
         * find it fell back to the Plaza. Offline: back to the tower lobby (its menus: pick the next battle). */
        int v = scene_id("Lobby/Versus");
        if (v >= 0 && (!_stricmp(scene_name(id), "Match/Versus") || !_stricmp(scene_name(id), "Lobby/Versus"))) {
            static ULONGLONG last; if (GetTickCount64() - last > 5000) { printf("scene_jump: after the tower match -> Lobby/Versus (offline: no online rematch)\n"); fflush(stdout); }
            last = GetTickCount64(); c->x[21] = (uint32_t)v; id = (uint32_t)v;
        }
    }
    if (!after_match && g_scene_now >= 0 && _stricmp(g_names[g_scene_now], "Versus") && !in_lobby) tower_match = 0;
    if (!in_lobby || after_match) tower_pending = 0;      /* the match has started: after it, Match/Versus ("Play again?") is the game's own */
    if (tower_pending && (!_stricmp(scene_name(id), "DayChange") || !_stricmp(scene_name(id), "Match/Versus"))) { int v = scene_id("Versus"); if (v >= 0) { c->x[21] = (uint32_t)v; id = (uint32_t)v; } }
    else if (in_lobby && !tower_pending && !after_match && (!_stricmp(scene_name(id), "Match/Versus") || !_stricmp(scene_name(id), "Versus"))) {
        /* 2026-12-19: the Deca Tower lobby offline (offline_lobby.c): its real menus run; when a battle is picked, the
         * lobby starts matchmaking (the Match/Versus scene, which would look for players online). Instead: our bot
         * match on the Versus scene. After a match, "Play again?" Yes comes back here and the lobby starts the next
         * Versus itself with no stage: that becomes the next bot match too. */
        int splat2_offline_lobby_on(void); const char *splat2_offbat_tower_match(void);
        const char *m = splat2_offline_lobby_on() ? splat2_offbat_tower_match() : NULL; int v = scene_id("Versus");
        if (m && v >= 0) {
            printf("scene_jump: lobby matchmaking -> Versus on %s (Deca Tower, offline bot match)\n", m); fflush(stdout);
            tower_match = 1;
            c->x[21] = (uint32_t)v; id = (uint32_t)v;
            splat2_stage_redirect(m); snprintf(g_map_full, sizeof g_map_full, "%s", m);
            tower_pending = 1; g_tower_pending = &tower_pending;
        }
    }
    else if (g_scene_now >= 0 && !_stricmp(g_names[g_scene_now], "Lobby/Versus") && (!_stricmp(scene_name(id), "DayChange") || !_stricmp(scene_name(id), "Versus"))) {
        /* the Deca Tower offline (offline_battle.c): the lobby's "Cool" (connect) leads to DayChange = the title screen;
         * with offline battles on it starts a bot match on the Versus scene instead. After a match, "Play again?" Yes
         * comes back here and the lobby starts the next Versus itself, with no stage: it gets a new one too. (No = the
         * Plaza.) */
        const char *splat2_offbat_tower_stage(void);
        const char *m = splat2_offbat_tower_stage(); int v = scene_id("Versus");
        if (m && v >= 0) {
            printf("scene_jump: Lobby/Versus -> Versus on %s (Deca Tower, offline battle)\n", m); fflush(stdout);
            c->x[21] = (uint32_t)v; id = (uint32_t)v;
            splat2_stage_redirect(m); snprintf(g_map_full, sizeof g_map_full, "%s", m);      /* also if it asks for TestField00 */
            tower_pending = 1; g_tower_pending = &tower_pending;
        }
    }
    if (!_stricmp(scene_name(id), "Plaza") && !stage_record_name()[0]) {
        /* 2026-12-19 (Deca Tower): after a match the game goes to the Plaza without a stage (online, the lobby set it); an
         * empty record makes the Plaza ask for the developer map TestField00 (not in the retail files: the run crawled) */
        snprintf(g_map, sizeof g_map, "Fld_Plaza00_Plz"); snprintf(g_map_full, sizeof g_map_full, "Fld_Plaza00_Plz");
        stage_record_set("Plaza without a stage"); g_rec_pending = 1;
    }
    if (!_stricmp(scene_name(id), "Mission")) {      /* the campaign kettle: its picker opens now; Back = the hub instead */
        int splat2_campaign_reserve(const char *stage);
        int w = scene_id("World");
        if (w >= 0 && !splat2_campaign_reserve(stage_record_name())) {
            printf("scene_jump: kettle left from its picker: Mission -> World\n"); fflush(stdout);
            c->x[21] = (uint32_t)w; id = (uint32_t)w;
            const char *dm = scene_default_map("World");      /* after a save-screen jump the hub must not get the jump's map (E045) */
            if (g_map[0] && dm) { snprintf(g_map, sizeof g_map, "%s", dm); snprintf(g_map_full, sizeof g_map_full, "%s", dm); }
        }
    }
    g_in_mission = !_stricmp(scene_name(id), "Mission");
    {   /* after a jump, a later scene the game did not set a stage for asks for TestField00 too: give it that scene's own
         * map, not the jump's (E045, user 2026-11-30: back from a level after a save-screen kettle start, the hub loaded
         * the kettle's Mission map and crashed). Mission keeps g_map: its map comes from the stage record / the kettle. */
        static int first = 1;
        const char *dm = scene_default_map(scene_name(id));
        if (!first && g_map[0] && dm && !g_in_mission && _stricmp(dm, g_map)) {
            snprintf(g_map, sizeof g_map, "%s", dm); snprintf(g_map_full, sizeof g_map_full, "%s", dm);
            printf("scene_jump: %s: developer map TestField00 -> %s from now on\n", scene_name(id), dm); fflush(stdout);
        }
        if (_stricmp(scene_name(id), "Boot")) first = 0;
    }
    g_mgr = c->x[19]; g_res_arg = c->x[22]; g_res_flag = (uint32_t)c->x[20];      /* for splat2_scene_request */
    if (g_log) { char bt[600]; rt_guest_backtrace(bt, sizeof bt); printf("scene_jump: reserve args: arg %llx flag %u, LR %llx, %s\n", (unsigned long long)g_res_arg, g_res_flag, (unsigned long long)c->x[30], bt); fflush(stdout); }
    g_scene_now = (int)id; g_scene_ms = GetTickCount64();
    if (g_log) { printf("scene_jump: scene change to %u %s (stage '%s')\n", id, scene_name(id), stage_record_name()); fflush(stdout); }
    {   /* SPLAT_STAGEREC_WATCH=1 (tools/20 -KettleLog): who writes the stage record during each scene change (watch.log),
         * to compare a normal kettle entry with ours / a jump */
        static int sw = -1; if (sw < 0) sw = getenv("SPLAT_STAGEREC_WATCH") != NULL;
        uint64_t gp = *(uint64_t *)(uintptr_t)(0x7102cfc000ull + 3976), rec = gp ? *(uint64_t *)(uintptr_t)gp : 0;
        if (sw && rec) { rt_log("watch", "scene change to %s, stage '%s', x2 %llx w3 %u", scene_name(id), stage_record_name(), (unsigned long long)c->x[2], (unsigned)c->x[3]);
                         rt_watch_arm(rec + 0x40, 0x30, 64); }
    }
    {   /* leaving a level the campaign kettle started: the hub places the player at the kettle whose destination is the
         * stage record's name (the level just left), so the kettle's own name goes back in first (user test 2026-11-30:
         * without it the player came out of Mission 1's kettle) */
        const char *back = splat2_campaign_return(stage_record_name(), scene_name(id));
        if (back) stage_record_put(back);
    }
    { void hid_input_mark(const char *); hid_input_mark(scene_name(id)); }      /* input recording/replay: a new segment */
    {   /* E033 (SPLAT_AREALOG=1, Play.bat -Trace): the scene's argument and the area record that names the entry camera:
         * area = [[0x7102cfd000+2320]+920]+1192 (read by 0x7100a064ac); a write watch on it (logs: watch lines) */
        static int al = -1; if (al < 0) al = getenv("SPLAT_AREALOG") && atoi(getenv("SPLAT_AREALOG"));
        if (al) {
            uint64_t s0 = *(uint64_t *)(uintptr_t)(0x7102cfd000ull + 2320), o = 0, area = 0;
            if (s0 && *(uint64_t *)(uintptr_t)s0) o = *(uint64_t *)(uintptr_t)(*(uint64_t *)(uintptr_t)s0 + 920);
            if (o) area = *(uint64_t *)(uintptr_t)(o + 1192);
            char hx[400] = ""; int w = 0; uint64_t ar = c->x[2];
            MEMORY_BASIC_INFORMATION mi;
            if (ar && VirtualQuery((void *)(uintptr_t)ar, &mi, sizeof mi) && mi.State == MEM_COMMIT)
                for (int k = 0; k < 64; k += 8) w += snprintf(hx + w, sizeof hx - w, "%016llx ", (unsigned long long)*(uint64_t *)(uintptr_t)(ar + k));
            printf("scene_jump: arealog: to %s arg x2 %llx w3 %u [%s] info %llx area %llx%c", scene_name(id), (unsigned long long)ar, (unsigned)c->x[3], hx, (unsigned long long)o, (unsigned long long)area, 10);
            arealog_try();
            fflush(stdout);
        }
    }
}
/* 2026-11-28 (E033): a jumped-to scene gets no map from the scene that would have sent the player there, so it loads its
 * default, the developer map TestField00 (not in the retail files) and crashes on the missing resource. The jump
 * swaps TestField00 for a real map: SPLAT_SCENE_MAP=<name> (a file of dump/romfs/Map or dump/dlc_romfs/Map, without
 * the extension), else a default for the scene. Maps with "Oct" in the name come from the DLC (Aoc:). */
void fs_set_path_hook(const char *(*fn)(const char *));       /* hle_fs.c */
static const char *safe_str(uint64_t a) { static __declspec(thread) char b[80]; MEMORY_BASIC_INFORMATION mi;
    if (!a || !VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi) || mi.State != MEM_COMMIT) return "(bad)";
    snprintf(b, sizeof b, "%.70s", (const char *)(uintptr_t)a); return b; }

static int g_arealog = -1;
static void arealog_try(void) {       /* arm the write watch on the area record as soon as its owner exists */
    static uint64_t armed;
    if (g_arealog < 0) g_arealog = getenv("SPLAT_AREALOG") && atoi(getenv("SPLAT_AREALOG"));
    if (!g_arealog) return;
    uint64_t s0 = *(uint64_t *)(uintptr_t)(0x7102cfd000ull + 2320), s1 = s0 ? *(uint64_t *)(uintptr_t)s0 : 0;
    uint64_t o = s1 ? *(uint64_t *)(uintptr_t)(s1 + 920) : 0;
    if (o && armed != o) {
        uint64_t rec = *(uint64_t *)(uintptr_t)(o + 1192);
        if (rec) for (int k = 0; k < 0x200; k += 8) {      /* what the area record holds: strings it points to (or holds inline) */
            uint64_t w = *(uint64_t *)(uintptr_t)(rec + k);
            const char *sp = safe_str(w);
            if (w > 0x10000 && sp[0] >= 0x20 && sp[0] < 0x7f && sp[1] >= 0x20 && sp[1] < 0x7f && sp[2] >= 0x20 && sp[2] < 0x7f) printf("scene_jump: arealog:   rec+0x%x -> '%s'%c", k, sp, 10);
            else { const char *in = safe_str(rec + k); if (in[0] >= 0x41 && in[1] >= 0x41 && in[2] >= 0x41 && in[3] >= 0x41 && in[0] < 0x7f && in[1] < 0x7f && in[2] < 0x7f) printf("scene_jump: arealog:   rec+0x%x inline '%s'%c", k, in, 10); }
        }
    }
    if (o && armed != o) { armed = o; rt_watch_arm(o + 1192, 8, 16);
        printf("scene_jump: arealog: watching %llx (area now %llx)%c", (unsigned long long)(o + 1192), (unsigned long long)*(uint64_t *)(uintptr_t)(o + 1192), 10); fflush(stdout); }
}
static const char *map_hook(const char *p) {
    static __declspec(thread) char out[300];
    arealog_try();
    { static int fl = -1; if (fl < 0) fl = getenv("SPLAT_FSLOG") != NULL;      /* research: every file the game opens, with the scene */
      if (fl) { printf("fslog: %s %u ms: %s\n", g_scene_now >= 0 ? g_names[g_scene_now] : "-", (unsigned)(GetTickCount64() - g_scene_ms), p); fflush(stdout); } }
    if (strstr(p, "(null)")) { Ctx *cx = current_ctx(); uint64_t fp = cx ? cx->x[29] : 0;
        for (int k = 0; k < 16 && fp; k++) {      /* E033: the frame of 0x710141ab50 (returns to 0x7100034f08): its locals */
            if (*(uint64_t *)(uintptr_t)(fp + 8) == 0x7100034f08ull) {
                uint64_t sp = fp - 48 - 960, nm = *(uint64_t *)(uintptr_t)(sp + 144), x8 = *(uint64_t *)(uintptr_t)(sp + 136);
                printf("scene_jump: e033 name ptr %llx '%s' (pair %llx), consts '%s'", (unsigned long long)nm, safe_str(nm), (unsigned long long)x8, safe_str(0x7102484356ull));
                printf(" '%s'%c", safe_str(0x7102484368ull), 10); break; }
            fp = *(uint64_t *)(uintptr_t)fp; }
    }
    if (strstr(p, "(null)")) { static int nb; if (nb++ < 4) { char bt[600]; rt_guest_backtrace(bt, sizeof bt); printf("scene_jump: %s asked by %s%c", p, bt, 10); fflush(stdout); } }
    {   const char *tf = g_map[0] ? strstr(p, "/Model/TestField_") : NULL;     /* the map's main model: Fld_<area> */
        if (tf) { snprintf(out, sizeof out, "%.*s/Model/Fld_%s", (int)(tf - p), p, tf + 17); return out; } }
    {   /* the area's sky and lighting: Env/<map without its _Xxx suffix> (Fld_World01_Wld -> Fld_World01), else without its
         * trailing digits too (Fld_EasyClimb00_Msn -> Fld_EasyClimb), as the normal entry loads; Default otherwise */
        const char *ed = g_map[0] && getenv("SPLAT_SCENE_ENVSWAP") ? strstr(p, "/Env/Default.szs") : NULL;      /* off: the game reads "Default" entries inside, crash (test only) */
        if (ed) {
            static char env[64]; static int tried;
            if (!tried) { tried = 1;
                char b[64], f[MAX_PATH]; snprintf(b, sizeof b, "%s", g_map);
                char *u = strrchr(b, '_'); if (u && u > b + 4) *u = 0;      /* drop the _Wld / _Msn / _Octa... suffix */
                const char *dirs[2] = {"dump/romfs/Env/", "dump/dlc_romfs/Env/"};
                for (int pass = 0; pass < 2 && !env[0]; pass++) {
                    for (int d = 0; d < 2 && !env[0]; d++) { snprintf(f, sizeof f, "%s%s.szs", dirs[d], b); if (GetFileAttributesA(f) != INVALID_FILE_ATTRIBUTES) snprintf(env, sizeof env, "%s", b); }
                    size_t L = strlen(b); while (L && b[L - 1] >= '0' && b[L - 1] <= '9') b[--L] = 0;
                }
                printf("scene_jump: sky/lighting %s%c", env[0] ? env : "(none found: Default)", 10); fflush(stdout);
            }
            if (env[0]) { snprintf(out, sizeof out, "%.*s/Env/%s.szs", (int)(ed - p), p, env); return out; }
        }
    }
    const char *t = g_map[0] ? strstr(p, "TestField00") : NULL;
    const char *slash = t ? strstr(p, "/Map/") : NULL;
    if (!t || !slash || slash > t) return NULL;
    snprintf(out, sizeof out, "%s%.*s%s%s", strstr(g_map, "Oct") ? "Aoc:" : "content:", (int)(t - slash), slash, g_map, t + 11);
    return out;
}
/* E033: 0x7100164198 (loads Map/%s.szs) gets the map name as a string object in x1; its c_str() virtual call returns to
 * 0x7100164388 (an indirect call, so a probe sees it): x0 = the object, [x0+8] = the chars. A jumped-to scene asks for
 * TestField00; the probe points the object at the real map name, so the map's main model ("Field", e.g. Fld_World00)
 * is found too (the file swap alone left the area-entry camera without a name: Model/(null)). */
static void mapname_probe(Ctx *c, uint64_t target) {
    (void)target;
    uint64_t o = c->x[0], p = o ? *(uint64_t *)(uintptr_t)(o + 8) : 0;
    if (g_log && p) { printf("scene_jump: map loader asks for '%s'\n", safe_str(p)); fflush(stdout); }
    const char *to = p && g_in_mission ? splat2_campaign_kettle(safe_str(p)) : NULL;      /* the campaign kettle's name reached the map loader */
    if (to) {
        snprintf(g_map_full, sizeof g_map_full, "%s", to);
        splat2_stage_redirect(to);
        *(uint64_t *)(uintptr_t)(o + 8) = (uint64_t)(uintptr_t)g_map_full;
        return;
    }
    if (p && g_map_full[0] && !strcmp(safe_str(p), "TestField00")) {
        *(uint64_t *)(uintptr_t)(o + 8) = (uint64_t)(uintptr_t)g_map_full;
        static int n; if (n++ < 3) { printf("scene_jump: map name TestField00 -> %s%c", g_map_full, 10); fflush(stdout); }
    }
}
/* M001 research (SPLAT_ENVLOG=1): the Env/%s.szs loaders 0x71019eea70 / 0x71019ee714 read the name with a c_str()
 * virtual call (returns to 0x71019eeaf0 / 0x71019ee7a4): log the name and the call chain */
static void envname_probe(Ctx *c, uint64_t target) {
    env_first_probe(c, target);
    static int n; if (n++ >= 24) return;
    uint64_t o = c->x[0], p = o ? *(uint64_t *)(uintptr_t)(o + 8) : 0;
    char bt[400]; rt_guest_backtrace(bt, sizeof bt);
    if (n == 1) {      /* the "current stage" record [[0x7102cfc000+3976]]: its string objects (ptr at +8 of each) */
        uint64_t g = *(uint64_t *)(uintptr_t)(0x7102cfc000ull + 3976), rec = g ? *(uint64_t *)(uintptr_t)g : 0;
        printf("scene_jump: envlog: stage record %llx%c", (unsigned long long)rec, 10);
        if (rec) { printf("scene_jump: envlog: words +0x40..+0x68:"); for (int k = 0x40; k <= 0x68; k += 8) printf(" %016llx", (unsigned long long)*(uint64_t *)(uintptr_t)(rec + k)); printf("%c", 10); }
        for (int k = 0; rec && k < 0x400; k += 8) {
            uint64_t w = *(uint64_t *)(uintptr_t)(rec + k), sp = 0;
            MEMORY_BASIC_INFORMATION mi;
            if (w > 0x10000 && VirtualQuery((void *)(uintptr_t)w, &mi, sizeof mi) && mi.State == MEM_COMMIT) sp = *(uint64_t *)(uintptr_t)(w + 8);
            const char *t1 = safe_str(w); char a1[72]; snprintf(a1, sizeof a1, "%s", t1);
            const char *t2 = sp ? safe_str(sp) : "";
            int ok1 = a1[0] >= 0x30 && a1[0] < 0x7b && a1[1] >= 0x30 && a1[1] < 0x7b && a1[2] >= 0x30 && a1[2] < 0x7b;
            int ok2 = t2[0] >= 0x30 && t2[0] < 0x7b && t2[1] >= 0x30 && t2[1] < 0x7b && t2[2] >= 0x30 && t2[2] < 0x7b;
            if (ok1 || ok2) printf("scene_jump: envlog:   +0x%x: %s%s%s%c", k, ok1 ? a1 : "", ok2 ? " | obj-> " : "", ok2 ? t2 : "", 10);
        }
    }
    printf("scene_jump: envlog: '%s' at %llx, %s%c", safe_str(p), (unsigned long long)c->x[30], bt, 10); fflush(stdout);
}
static void env_first_probe(Ctx *c, uint64_t target) {      /* the jumped-to scene's first Env load: stage record again */
    (void)c; (void)target;
    if (g_tower_pending && GetTickCount64() - g_scene_ms > 1500) *g_tower_pending = 0;      /* the tower's match is loading */
    if (g_log) { printf("scene_jump: first Env load of the scene: stage '%s'\n", stage_record_name()); fflush(stdout); }
    { void splat2_offline_lobby_scene(const char *scene); splat2_offline_lobby_scene(g_scene_now >= 0 ? g_names[g_scene_now] : ""); }
    if (g_rec_pending) { g_rec_pending = 0; stage_record_set("scene start"); }
    else {      /* the kettle writes its destination after the scene change starts: catch it at the new scene's first Env load */
        const char *to = g_in_mission ? splat2_campaign_kettle(stage_record_name()) : NULL;
        if (to) splat2_stage_redirect(to);
    }
}
static void map_choose(const char *scene) {
    const char *e = getenv("SPLAT_SCENE_MAP"), *dm = scene_default_map(scene);
    if (e && *e) snprintf(g_map, sizeof g_map, "%s", e);
    else if (dm) snprintf(g_map, sizeof g_map, "%s", dm);
    if (g_map[0]) { snprintf(g_map_full, sizeof g_map_full, "%s", g_map); rt_set_call_probe(0x7100164388ull, mapname_probe);
                    fs_set_path_hook(map_hook); printf("scene_jump: map %s in place of the developer map TestField00%c", g_map, 10); fflush(stdout); }
}
/* 2026-11-28 (E033 part 2): what 0x710141ab50 loads (the Model/(null) request comes from it): x0 of its call to
 * 0x7100016ddc is a format/name buffer; the name it got from 0x7100a064ac is at [sp+144]; constant strings at
 * 0x7102484356 and 0x7102484368. SPLAT_E033PROBE=1. */
static void e033_probe(Ctx *c, uint64_t target) {
    (void)target; static int n; if (n++ >= 6) return;
    uint64_t sp = c->x[31], nm = *(uint64_t *)(uintptr_t)(sp + 144), obj = *(uint64_t *)(uintptr_t)(0x7102cfd000ull + 2320);
    printf("scene_jump: e033 710141ab50 this %llx: name %llx '%s', const1 '%s'", (unsigned long long)c->x[19], (unsigned long long)nm, safe_str(nm), safe_str(0x7102484356ull));
    printf(" const2 '%s' singleton %llx%c", safe_str(0x7102484368ull), (unsigned long long)obj, 10); fflush(stdout);
}
void splat2_scene_jump_init(void) {      /* always on: the probe also learns the scene list for the Testing tab */
    const char *w = testing_start_scene(), *l = getenv("SPLAT_SCENELOG");
    g_log = (l && atoi(l)) || w;
    rt_set_call_probe(RESERVE_LR, reserve_probe);
    { void hid_set_frame_hook(void (*fn)(Ctx *c)); hid_set_frame_hook(frame_hook); }
    if (w) { printf("scene_jump: start scene %s\n", w); fflush(stdout); }
    if (w) map_choose(w);
    if (getenv("SPLAT_ENVLOG")) { rt_set_call_probe(0x71019eeaf0ull, envname_probe); rt_set_call_probe(0x71019ee7a4ull, envname_probe); }
    else rt_set_call_probe(0x71019ee7a4ull, env_first_probe);      /* jumps and campaign redirects (cheap when idle) */
    rt_set_call_probe(0x7100164388ull, mapname_probe);                 /* campaign kettle (and a jump's TestField00) */
    if (getenv("SPLAT_AREALOG") && atoi(getenv("SPLAT_AREALOG"))) fs_set_path_hook(map_hook);      /* E033: also arms the area watch */
    if (getenv("SPLAT_E033PROBE")) rt_set_call_probe(0x710141abb4ull, e033_probe);
}
