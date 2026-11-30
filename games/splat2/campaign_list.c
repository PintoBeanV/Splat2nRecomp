/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2PC campaigns: the campaign files and the picker behind the Campaign Kettle (2026-11-30, user design in
 * MODDED_FEATURES.md "Campaigns, picker, trackers").
 *
 * Files (one mod can hold several campaigns):
 *   mods\<Mod>\campaigns\<Name>\campaign.ini
 *     name=        shown on the campaign card (default: the folder name)
 *     description= second line of the card
 *     author=
 *     order=any | in_order     in_order: a level opens when the one before it is cleared
 *     hub=<map>    the campaign starts in this hub map (NOT YET: hub campaigns are listed but locked)
 *     colour=1..5 or #RRGGBB   campaign card colour (default 1)
 *     [level]      one block per level, in play order
 *     map=Fld_EasyHide00_Msn   the map file (Map\<map>.szs, the game's or the mod's own romfs)
 *     name=        card title (default: the map name without Fld_ / _Msn)
 *     colour=      card colour as above (default: the campaign's)
 * Trackers (read here for in_order; written once level clears are detected): <save slot>\trackers\<Mod>_Trackers.ini,
 *   section = campaign folder, key <map>.cleared=1.
 * The picker: runtime card chooser (menu_pick_wait) on the thread that asked for the kettle's map, so the game waits
 * while the player chooses. One campaign: its level list at once; several: campaigns first, B goes back to them. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <windows.h>
#include "hostrt.h"
#include "mods.h"
#include "menu.h"

#define MAX_CAMP 32
#define MAX_LVL 64
typedef struct { char map[64], name[96]; uint32_t rgb; } Lvl;
typedef struct {
    char mod[64], id[64], dir[MAX_PATH], name[96], desc[160], author[64], hub[64];
    int in_order; uint32_t rgb;
    Lvl lv[MAX_LVL]; int nlv;
} Camp;
static Camp *g_c;
static int g_nc;

static const uint32_t AREA_RGB[5] = {0xF2A81D, 0x5DBB3F, 0x2C9FD6, 0x9A55CF, 0xE0433B};     /* colour=1..5 */
static uint32_t parse_rgb(const char *v, uint32_t def) {
    if (!v || !*v) return def;
    if (*v == '#' && strlen(v) >= 7) return (uint32_t)strtoul(v + 1, NULL, 16) & 0xFFFFFF;
    int k = atoi(v);
    return k >= 1 && k <= 5 ? AREA_RGB[k - 1] : def;
}
static void trim(char *s) {
    size_t L = strlen(s); while (L && (unsigned char)s[L - 1] <= ' ') s[--L] = 0;
    size_t k = 0; while (s[k] && (unsigned char)s[k] <= ' ') k++;
    if (k) memmove(s, s + k, L - k + 1);
}
static void pretty_map(const char *map, char *out, int n) {      /* Fld_EasyHide00_Msn -> EasyHide00 */
    const char *a = !_strnicmp(map, "Fld_", 4) ? map + 4 : map;
    const char *z = strrchr(a, '_');
    int L = z && z > a ? (int)(z - a) : (int)strlen(a);
    snprintf(out, n, "%.*s", L, a);
}
static void load_one(const char *mod, const char *dir, const char *id) {
    char path[MAX_PATH]; snprintf(path, sizeof path, "%s\\campaign.ini", dir);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    if (g_nc == MAX_CAMP) { fclose(f); return; }
    Camp *c = &g_c[g_nc];
    memset(c, 0, sizeof *c);
    snprintf(c->mod, sizeof c->mod, "%s", mod); snprintf(c->id, sizeof c->id, "%s", id); snprintf(c->dir, sizeof c->dir, "%s", dir);
    snprintf(c->name, sizeof c->name, "%s", id);
    c->rgb = AREA_RGB[0];
    char line[512]; Lvl *cur = NULL; int bad = 0;
    while (fgets(line, sizeof line, f)) {
        trim(line);
        if (!line[0] || line[0] == ';' || line[0] == '#') continue;
        if (!_stricmp(line, "[level]")) {
            if (c->nlv == MAX_LVL) { cur = NULL; continue; }
            cur = &c->lv[c->nlv++]; memset(cur, 0, sizeof *cur); cur->rgb = c->rgb;
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq) { bad++; continue; }
        *eq = 0; char *k = line, *v = eq + 1; trim(k); trim(v);
        if (cur) {
            if (!_stricmp(k, "map")) snprintf(cur->map, sizeof cur->map, "%s", v);
            else if (!_stricmp(k, "name")) snprintf(cur->name, sizeof cur->name, "%s", v);
            else if (!_stricmp(k, "colour") || !_stricmp(k, "color")) cur->rgb = parse_rgb(v, c->rgb);
            else bad++;
        } else {
            if (!_stricmp(k, "name")) snprintf(c->name, sizeof c->name, "%s", v);
            else if (!_stricmp(k, "description")) snprintf(c->desc, sizeof c->desc, "%s", v);
            else if (!_stricmp(k, "author")) snprintf(c->author, sizeof c->author, "%s", v);
            else if (!_stricmp(k, "hub")) snprintf(c->hub, sizeof c->hub, "%s", v);
            else if (!_stricmp(k, "order")) c->in_order = !_stricmp(v, "in_order");
            else if (!_stricmp(k, "colour") || !_stricmp(k, "color")) c->rgb = parse_rgb(v, c->rgb);
            else bad++;
        }
    }
    fclose(f);
    int w = 0;      /* levels without a map are dropped */
    for (int i = 0; i < c->nlv; i++) {
        if (!c->lv[i].map[0]) { bad++; continue; }
        if (!c->lv[i].name[0]) pretty_map(c->lv[i].map, c->lv[i].name, sizeof c->lv[i].name);
        c->lv[w++] = c->lv[i];
    }
    c->nlv = w;
    printf("campaign: found '%s' (%s\\%s): %d level(s), order %s%s%s%s\n", c->name, mod, id, c->nlv, c->in_order ? "in_order" : "any",
           c->hub[0] ? ", hub " : "", c->hub, bad ? " (some lines not understood)" : "");
    g_nc++;
}
static void scan_mod(const char *host_dir, void *ctx) {      /* host_dir = mods\<Mod>\campaigns */
    (void)ctx;
    char mod[64] = "", tmp[MAX_PATH]; snprintf(tmp, sizeof tmp, "%s", host_dir);
    char *s = strrchr(tmp, '\\'); if (s) { *s = 0; s = strrchr(tmp, '\\'); snprintf(mod, sizeof mod, "%s", s ? s + 1 : tmp); }
    char pat[MAX_PATH]; WIN32_FIND_DATAA fd;
    snprintf(pat, sizeof pat, "%s\\*", host_dir);
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.') continue;
        char d[MAX_PATH]; snprintf(d, sizeof d, "%s\\%s", host_dir, fd.cFileName);
        load_one(mod, d, fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}
static void scan(void) {      /* again at each kettle entry: a campaign file edited while the game runs is picked up */
    if (!g_c) g_c = (Camp *)calloc(MAX_CAMP, sizeof(Camp));
    g_nc = 0;
    mods_each_dir("campaigns", "", scan_mod, NULL);
}

/* ------------------------------------------------------------------ trackers (read side) */
static void tracker_path(const Camp *c, char *out, int n) {
    char rel[MAX_PATH];
    snprintf(rel, sizeof rel, "%s\\trackers\\%s_Trackers.ini", g_cfg.save_dir ? g_cfg.save_dir : "saves\\splat2", c->mod);
    if (!GetFullPathNameA(rel, (DWORD)n, out, NULL)) snprintf(out, n, "%s", rel);      /* the profile API needs a full path */
}
static int level_cleared(const Camp *c, int i) {
    char p[MAX_PATH], key[96];
    tracker_path(c, p, sizeof p);
    snprintf(key, sizeof key, "%s.cleared", c->lv[i].map);
    return GetPrivateProfileIntA(c->id, key, 0, p) != 0;
}

/* ------------------------------------------------------------------ the picker */
static int pick_level(const Camp *c, int can_back) {
    MenuCard cards[MAX_LVL];
    int start = 0, first_open = -1;
    for (int i = 0; i < c->nlv; i++) {
        MenuCard *k = &cards[i]; memset(k, 0, sizeof *k);
        snprintf(k->title, sizeof k->title, "%s", c->lv[i].name);
        snprintf(k->sub, sizeof k->sub, "%s", c->lv[i].map);
        k->rgb = c->lv[i].rgb;
        int done = level_cleared(c, i);
        if (done) snprintf(k->badge, sizeof k->badge, "Cleared");
        k->locked = c->in_order && i > 0 && !level_cleared(c, i - 1);
        if (!k->locked && !done && first_open < 0) first_open = i;
    }
    if (first_open >= 0) start = first_open;      /* the next level to play */
    return menu_pick_wait(c->name, can_back ? "Campaigns" : "Back (choose a level to go on)", cards, c->nlv, start, MENU_PICK_LEVELS);
}
/* 1 = a map was chosen (out). Waits for the player. */
int splat2_campaign_choose(char *out, int n) {
    scan();
    int playable = 0;
    for (int i = 0; i < g_nc; i++) playable += g_c[i].nlv > 0 && !g_c[i].hub[0];
    if (!playable) {
        printf("campaign: no playable campaign installed (mods\\<Mod>\\campaigns\\<Name>\\campaign.ini)\n"); fflush(stdout);
        menu_popup("Campaign Kettle", "No campaigns are installed yet.\nA campaign is a folder mods\\<Mod>\\campaigns\\<Name> with a campaign.ini.");
        return 0;
    }
    for (;;) {
        int ci = 0;
        if (g_nc > 1) {
            MenuCard cards[MAX_CAMP];
            for (int i = 0; i < g_nc; i++) {
                const Camp *c = &g_c[i]; MenuCard *k = &cards[i]; memset(k, 0, sizeof *k);
                snprintf(k->title, sizeof k->title, "%s", c->name);
                int cleared = 0; for (int l = 0; l < c->nlv; l++) cleared += level_cleared(c, l);
                snprintf(k->sub, sizeof k->sub, "%s%s%s%s", c->desc, c->desc[0] ? "\n" : "", c->author[0] ? "by " : "", c->author);
                if (c->hub[0]) { snprintf(k->badge, sizeof k->badge, "Hub: coming later"); k->locked = 1; }
                else { snprintf(k->badge, sizeof k->badge, "%d/%d cleared", cleared, c->nlv); k->locked = c->nlv == 0; }
                k->rgb = c->rgb;
            }
            ci = menu_pick_wait("Campaigns", "Back (choose a campaign to go on)", cards, g_nc, 0, MENU_PICK_GRID);
            if (ci < 0) continue;      /* the kettle cannot be left from here yet: the game is already loading a level */
        } else if (g_c[0].hub[0] || !g_c[0].nlv) { menu_popup("Campaign Kettle", "This campaign cannot be played yet (hub campaigns come later)."); return 0; }
        const Camp *c = &g_c[ci];
        int li = pick_level(c, g_nc > 1);
        if (li == -2) continue;
        if (li < 0 || li >= c->nlv) continue;
        snprintf(out, n, "%s", c->lv[li].map);
        printf("campaign: chose '%s' level %d '%s' (%s)\n", c->name, li + 1, c->lv[li].name, out); fflush(stdout);
        return 1;
    }
}
