/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp campaigns: the campaign files and the picker behind the Campaign Kettle (2026-11-30, user design in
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
 *     colour=      card colour as above (default: the campaign's; a game map: its own area colour)
 *     picture=     card picture: the game's level pictures 1-33 (default: a game map's own; none for new maps)
 *   mods\<Mod>\level_options.ini (written by the Level Editor's Level options, 2026-12-01): [<map>] with name=,
 *     colour= and picture= as above. A level's own campaign.ini keys win; what they leave out comes from here.
 * Trackers (read here for in_order; written once level clears are detected): <save slot>\trackers\<Mod>_Trackers.ini,
 *   section = campaign folder, keys <map>.cleared / .best_frames / .scroll / .sardinium (campaign.c sees the clear).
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
#include "nx_formats.h"

#define MAX_CAMP 32
#define MAX_LVL 64
typedef struct { char map[64], name[96]; uint32_t rgb; int area, picture; } Lvl;      /* area 1-5 / picture 1-N: 0 = the game's own */
typedef struct {
    char mod[64], id[64], dir[MAX_PATH], name[96], desc[160], author[64], hub[64];
    int in_order, area; uint32_t rgb;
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
/* what a level's campaign.ini lines left out (have: 1 name, 2 colour, 4 picture), from its mod's level_options.ini */
static void level_options(const char *camp_dir, Lvl *lv, int have) {
    char path[MAX_PATH]; snprintf(path, sizeof path, "%s\\..\\..\\level_options.ini", camp_dir);
    FILE *f = fopen(path, "rb"); if (!f) return;
    char line[512]; int in = 0;
    while (fgets(line, sizeof line, f)) {
        trim(line);
        if (line[0] == '[') { char *e = strchr(line, ']'); if (e) *e = 0; in = !_stricmp(line + 1, lv->map); continue; }
        char *eq = strchr(line, '='); if (!in || !eq) continue;
        *eq = 0; char *k = line, *v = eq + 1; trim(k); trim(v);
        if (!_stricmp(k, "name") && !(have & 1) && *v) snprintf(lv->name, sizeof lv->name, "%s", v);
        else if ((!_stricmp(k, "colour") || !_stricmp(k, "color")) && !(have & 2) && *v) { lv->rgb = parse_rgb(v, lv->rgb); lv->area = atoi(v) >= 1 && atoi(v) <= 5 ? atoi(v) : lv->area; }
        else if (!_stricmp(k, "picture") && !(have & 4) && *v) lv->picture = atoi(v);
    }
    fclose(f);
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
    char line[512]; Lvl *cur = NULL; int bad = 0; int have[MAX_LVL] = {0};
    while (fgets(line, sizeof line, f)) {
        trim(line);
        if (!line[0] || line[0] == ';' || line[0] == '#') continue;
        if (!_stricmp(line, "[level]")) {
            if (c->nlv == MAX_LVL) { cur = NULL; continue; }
            cur = &c->lv[c->nlv++]; memset(cur, 0, sizeof *cur); cur->rgb = c->rgb; cur->area = c->area;
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq) { bad++; continue; }
        *eq = 0; char *k = line, *v = eq + 1; trim(k); trim(v);
        if (cur) {
            int li = (int)(cur - c->lv);
            if (!_stricmp(k, "map")) snprintf(cur->map, sizeof cur->map, "%s", v);
            else if (!_stricmp(k, "name")) { snprintf(cur->name, sizeof cur->name, "%s", v); have[li] |= 1; }
            else if (!_stricmp(k, "colour") || !_stricmp(k, "color")) { cur->rgb = parse_rgb(v, c->rgb); cur->area = atoi(v) >= 1 && atoi(v) <= 5 ? atoi(v) : 0; have[li] |= 2; }
            else if (!_stricmp(k, "picture")) { cur->picture = atoi(v); have[li] |= 4; }
            else bad++;
        } else {
            if (!_stricmp(k, "name")) snprintf(c->name, sizeof c->name, "%s", v);
            else if (!_stricmp(k, "description")) snprintf(c->desc, sizeof c->desc, "%s", v);
            else if (!_stricmp(k, "author")) snprintf(c->author, sizeof c->author, "%s", v);
            else if (!_stricmp(k, "hub")) snprintf(c->hub, sizeof c->hub, "%s", v);
            else if (!_stricmp(k, "order")) c->in_order = !_stricmp(v, "in_order");
            else if (!_stricmp(k, "colour") || !_stricmp(k, "color")) { c->rgb = parse_rgb(v, c->rgb); c->area = atoi(v) >= 1 && atoi(v) <= 5 ? atoi(v) : 0; }
            else bad++;
        }
    }
    fclose(f);
    int w = 0;      /* levels without a map are dropped */
    for (int i = 0; i < c->nlv; i++) {
        if (!c->lv[i].map[0]) { bad++; continue; }
        level_options(dir, &c->lv[i], have[i]);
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

/* ------------------------------------------------------------------ trackers
 * [<campaign folder>] <map>.cleared=1, <map>.best_frames=<n> (60 per second), <map>.scroll=1, <map>.sardinium=1 */
static void tracker_path_mod(const char *mod, char *out, int n) {
    char rel[MAX_PATH];
    snprintf(rel, sizeof rel, "%s\\trackers\\%s_Trackers.ini", g_cfg.save_dir ? g_cfg.save_dir : "saves\\splat2", mod);
    if (!GetFullPathNameA(rel, (DWORD)n, out, NULL)) snprintf(out, n, "%s", rel);      /* the profile API needs a full path */
}
static void tracker_path(const Camp *c, char *out, int n) { tracker_path_mod(c->mod, out, n); }
static int level_key(const Camp *c, int i, const char *what) {
    char p[MAX_PATH], key[96];
    tracker_path(c, p, sizeof p);
    snprintf(key, sizeof key, "%s.%s", c->lv[i].map, what);
    return GetPrivateProfileIntA(c->id, key, 0, p);
}
static int level_cleared(const Camp *c, int i) { return level_key(c, i, "cleared") != 0; }
static struct { char mod[64], id[64], map[64]; } g_last;      /* the level the kettle started (for the clear) */
/* deaths: every death adds to <map>.deaths (all attempts); a clear keeps the fewest in one run in <map>.fewest_deaths */
void splat2_campaign_died(void) {
    if (!g_last.map[0]) return;
    char p[MAX_PATH], key[96], val[24];
    tracker_path_mod(g_last.mod, p, sizeof p);
    { char dir[MAX_PATH]; snprintf(dir, sizeof dir, "%s", p); char *s = strrchr(dir, '\\'); if (s) { *s = 0; CreateDirectoryA(dir, NULL); } }
    snprintf(key, sizeof key, "%s.deaths", g_last.map);
    snprintf(val, sizeof val, "%u", GetPrivateProfileIntA(g_last.id, key, 0, p) + 1); WritePrivateProfileStringA(g_last.id, key, val, p);
}
void splat2_campaign_cleared(unsigned frames, unsigned pickups, unsigned deaths) {
    if (!g_last.map[0]) return;
    char p[MAX_PATH], key[96], val[24];
    tracker_path_mod(g_last.mod, p, sizeof p);
    { char dir[MAX_PATH]; snprintf(dir, sizeof dir, "%s", p); char *s = strrchr(dir, '\\'); if (s) { *s = 0; CreateDirectoryA(dir, NULL); } }
    snprintf(key, sizeof key, "%s.cleared", g_last.map); WritePrivateProfileStringA(g_last.id, key, "1", p);
    snprintf(key, sizeof key, "%s.best_frames", g_last.map);
    unsigned old = GetPrivateProfileIntA(g_last.id, key, 0, p);
    if (frames && frames != 0xffffffffu && (!old || frames < old)) { snprintf(val, sizeof val, "%u", frames); WritePrivateProfileStringA(g_last.id, key, val, p); }
    snprintf(key, sizeof key, "%s.fewest_deaths", g_last.map);
    unsigned fewest = GetPrivateProfileIntA(g_last.id, key, -1, p);
    if (deaths < fewest) { snprintf(val, sizeof val, "%u", deaths); WritePrivateProfileStringA(g_last.id, key, val, p); }
    if (pickups & 1) { snprintf(key, sizeof key, "%s.scroll", g_last.map); WritePrivateProfileStringA(g_last.id, key, "1", p); }
    if (pickups & 2) { snprintf(key, sizeof key, "%s.sardinium", g_last.map); WritePrivateProfileStringA(g_last.id, key, "1", p); }
    printf("campaign: tracker %s [%s] %s cleared (time %u, best before %u, pickups %u, deaths %u)\n", p, g_last.id, g_last.map, frames, old, pickups, deaths); fflush(stdout);
}

/* ------------------------------------------------------------------ the game's level card (tools/42 -> cache\ui\levelcard)
 * card.ini: [card] w h, [layer.<name>] file x y, [text.title] / [text.number] cx cy w h rot size, [maps] map=stage,title */
#define CARD_DIR "cache\\ui\\levelcard"
typedef struct { char name[24], file[32]; int x, y, id; } CardLayer;
typedef struct { char map[40], title[96]; int stage; } CardMap;
static struct { int ok, w, h, nl, nmap; CardLayer l[96]; float text[2][6]; CardMap m[64]; } g_card;
static void card_load(void) {
    static int tried; if (tried) return; tried = 1;
    FILE *f = fopen(CARD_DIR "\\card.ini", "rb");
    if (!f) { printf("campaign: no level card art (%s\\card.ini): run tools/42_card_assets.py; the picker uses plain cards\n", CARD_DIR); fflush(stdout); return; }
    char line[512], sec[48] = ""; CardLayer *cl = NULL; float *tx = NULL;
    while (fgets(line, sizeof line, f)) {
        trim(line);
        if (!line[0] || line[0] == ';') continue;
        if (line[0] == '[') {
            snprintf(sec, sizeof sec, "%.*s", (int)strcspn(line + 1, "]"), line + 1); cl = NULL; tx = NULL;
            if (!strncmp(sec, "layer.", 6) && g_card.nl < 96) { cl = &g_card.l[g_card.nl++]; memset(cl, 0, sizeof *cl); snprintf(cl->name, sizeof cl->name, "%s", sec + 6); }
            else if (!strcmp(sec, "text.title")) tx = g_card.text[0];
            else if (!strcmp(sec, "text.number")) tx = g_card.text[1];
            continue;
        }
        char *eq = strchr(line, '='); if (!eq) continue;
        *eq = 0; const char *k = line, *v = eq + 1;
        if (!strcmp(sec, "card")) { if (!strcmp(k, "w")) g_card.w = atoi(v); else if (!strcmp(k, "h")) g_card.h = atoi(v); }
        else if (cl) { if (!strcmp(k, "file")) snprintf(cl->file, sizeof cl->file, "%s", v); else if (!strcmp(k, "x")) cl->x = atoi(v); else if (!strcmp(k, "y")) cl->y = atoi(v); }
        else if (tx) { static const char *const kk[6] = {"cx", "cy", "w", "h", "rot", "size"}; for (int i = 0; i < 6; i++) if (!strcmp(k, kk[i])) tx[i] = (float)atof(v); }
        else if (!strcmp(sec, "maps") && g_card.nmap < 64) {
            CardMap *m = &g_card.m[g_card.nmap++];
            snprintf(m->map, sizeof m->map, "%s", k); m->stage = atoi(v);
            const char *c = strchr(v, ','); char *o = m->title; int left = (int)sizeof m->title - 1;
            for (c = c ? c + 1 : ""; *c && left > 0; c++, left--) { if (c[0] == '\\' && c[1] == 'n') { *o++ = '\n'; c++; } else *o++ = *c; }
            *o = 0;
        }
    }
    fclose(f);
    g_card.ok = g_card.w > 0 && g_card.nl > 0;
    printf("campaign: level card art %dx%d, %d layers, %d game missions\n", g_card.w, g_card.h, g_card.nl, g_card.nmap); fflush(stdout);
}
static int card_layer(MenuCard *k, const char *name) {
    if (k->nlayer >= 10) return 0;
    for (int i = 0; i < g_card.nl; i++) {
        CardLayer *l = &g_card.l[i];
        if (strcmp(l->name, name)) continue;
        if (!l->id) { char p[MAX_PATH]; snprintf(p, sizeof p, "%s\\%s", CARD_DIR, l->file); l->id = menu_image_load(p, NULL, NULL); if (!l->id) l->id = -1; }
        if (l->id < 0) return 0;
        k->layer[k->nlayer].id = l->id; k->layer[k->nlayer].x = l->x; k->layer[k->nlayer].y = l->y; k->nlayer++;
        return 1;
    }
    return 0;
}
static int game_stage(const char *map, const char **title) {
    for (int i = 0; i < g_card.nmap; i++) if (!_stricmp(g_card.m[i].map, map)) { if (title) *title = g_card.m[i].title; return g_card.m[i].stage; }
    return 0;
}
static int stage_area(int st) { return st <= 3 ? 1 : st <= 9 ? 2 : st <= 15 ? 3 : st <= 21 ? 4 : 5; }      /* the game's rule (f_71000e60d8) */
static void card_art(MenuCard *k, const Lvl *lv, int index, int cleared, int scroll, int sardinium) {
    const char *gt = NULL; int st = game_stage(lv->map, &gt);
    if (!lv->name[0] && gt && *gt) snprintf(k->title, sizeof k->title, "%s", gt);
    if (!g_card.ok) return;
    int area = lv->area ? lv->area : st ? stage_area(st) : 1;
    int pic = lv->picture ? lv->picture : st;
    char nm[24];
    k->art_w = g_card.w; k->art_h = g_card.h;
    snprintf(nm, sizeof nm, "body%d", area); card_layer(k, nm);
    if (pic > 0) { snprintf(nm, sizeof nm, cleared ? "pic%02d" : "pic%02ds", pic - 1); card_layer(k, nm); }
    card_layer(k, "badge");
    if (cleared) card_layer(k, "badge_clear");
    card_layer(k, scroll ? "scroll_got" : "scroll");
    card_layer(k, sardinium ? "sardinium_got" : "sardinium");
    memcpy(&k->text[0].cx, g_card.text[0], sizeof g_card.text[0]);
    memcpy(&k->text[1].cx, g_card.text[1], sizeof g_card.text[1]);
    snprintf(k->number, sizeof k->number, "%02d", index + 1);
}
/* the game's font for the card text (BlitzBold, as on the hub cards), from the game files */
void splat2_campaign_font(void) {
    char p[MAX_PATH]; size_t n = 0, m = 0;
    snprintf(p, sizeof p, "%s\\Font\\ScalableFont.szs", g_cfg.romfs ? g_cfg.romfs : "dump\\romfs");
    uint8_t *f = nx_archive_file(p, "BlitzBold.bfotf", &n);
    uint8_t *otf = f ? nx_font_decode(f, n, &m) : NULL;
    if (otf) menu_font_add(otf, (int)m);
    printf("campaign: card font BlitzBold %s\n", otf ? "ready" : "not found (plain font)"); fflush(stdout);
    free(otf); free(f);
}

/* ------------------------------------------------------------------ the picker */
static int pick_level(const Camp *c, const char *back_hint) {
    MenuCard cards[MAX_LVL];
    int start = 0, first_open = -1;
    card_load();
    for (int i = 0; i < c->nlv; i++) {
        MenuCard *k = &cards[i]; memset(k, 0, sizeof *k);
        snprintf(k->title, sizeof k->title, "%s", c->lv[i].name);
        card_art(k, &c->lv[i], i, level_cleared(c, i), level_key(c, i, "scroll"), level_key(c, i, "sardinium"));
        if (!k->title[0]) pretty_map(c->lv[i].map, k->title, sizeof k->title);
        snprintf(k->sub, sizeof k->sub, "%s", c->lv[i].map);
        k->rgb = c->lv[i].rgb;
        int done = level_cleared(c, i);
        if (done) snprintf(k->badge, sizeof k->badge, "Cleared");
        k->locked = c->in_order && i > 0 && !level_cleared(c, i - 1);
        if (!k->locked && !done && first_open < 0) first_open = i;
    }
    if (first_open >= 0) start = first_open;      /* the next level to play */
    return menu_pick_wait(c->name, back_hint, cards, c->nlv, start, MENU_PICK_LEVELS);
}
/* After a level of the campaign the kettle started (user 2026-11-30): a campaign without a hub and with several levels
 * shows its level list again. 1 = a level was chosen (out), 0 = the player leaves the kettle, -1 = not such a campaign. */
static const Camp *last_camp(void) {
    if (!g_last.map[0]) return NULL;
    scan();
    for (int i = 0; i < g_nc; i++) if (!_stricmp(g_c[i].mod, g_last.mod) && !_stricmp(g_c[i].id, g_last.id)) return &g_c[i];
    return NULL;
}
int splat2_campaign_has_list(void) { const Camp *c = last_camp(); return c && !c->hub[0] && c->nlv >= 2; }
/* E044: what the level's in-game card and result screen show, as on its picker card: number (1-based in the campaign),
 * area colour 1-5, picture 1-33 (0 = none) and name. 0 = no campaign level running. */
int splat2_campaign_level_info(int *number, int *area, int *picture, char *name, int n) {
    const Camp *c = last_camp();
    const char *ed = getenv("SPLAT_LEVEL_CARD");      /* Level Editor test run: "<colour 1-5>|<picture>|<name>" */
    if (!c && ed && *ed) {
        char buf[160]; snprintf(buf, sizeof buf, "%s", ed);
        char *a = strchr(buf, '|'), *b = a ? strchr(a + 1, '|') : NULL; if (!a || !b) return 0;
        *a = 0; *b = 0;
        *number = 1; *area = atoi(buf); *picture = atoi(a + 1); snprintf(name, n, "%s", b + 1);
        for (char *p = name, *o = name; ; p++) { if (p[0] == '\\' && p[1] == 'n') { *o++ = '\n'; p++; } else if (!(*o++ = *p)) break; }      /* "\n" = second line */
        return 1;
    }
    if (!c) return 0;
    for (int li = 0; li < c->nlv; li++) {
        const Lvl *lv = &c->lv[li];
        if (_stricmp(lv->map, g_last.map)) continue;
        const char *gt = NULL; int st = game_stage(lv->map, &gt);
        *number = li + 1;
        *area = lv->area ? lv->area : st ? stage_area(st) : 1;
        *picture = lv->picture ? lv->picture : st;
        snprintf(name, n, "%s", lv->name[0] ? lv->name : gt && *gt ? gt : lv->map);
        for (char *p = name, *o = name; ; p++) { if (p[0] == '\\' && p[1] == 'n') { *o++ = '\n'; p++; } else if (!(*o++ = *p)) break; }      /* "\n" = second line */
        return 1;
    }
    return 0;
}
int splat2_campaign_next(char *out, int n) {
    const Camp *c = last_camp();
    if (!c || c->hub[0] || c->nlv < 2) return -1;
    int li = pick_level(c, "Leave the kettle");
    if (li < 0 || li >= c->nlv) { printf("campaign: after the level: leaving the kettle\n"); fflush(stdout); return 0; }
    snprintf(out, n, "%s", c->lv[li].map);
    snprintf(g_last.map, sizeof g_last.map, "%s", c->lv[li].map);
    printf("campaign: after the level: '%s' level %d (%s)\n", c->name, li + 1, out); fflush(stdout);
    return 1;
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
            ci = menu_pick_wait("Campaigns", "Leave the kettle", cards, g_nc, 0, MENU_PICK_GRID);
            if (ci < 0) { printf("campaign: picker: left the kettle"); puts(""); fflush(stdout); return 0; }      /* the hub instead (scene_jump reserve) */
        } else if (g_c[0].hub[0] || !g_c[0].nlv) { menu_popup("Campaign Kettle", "This campaign cannot be played yet (hub campaigns come later)."); return 0; }
        const Camp *c = &g_c[ci];
        int li = pick_level(c, g_nc > 1 ? "Campaigns" : "Leave the kettle");
        if (li == -2 && g_nc > 1) continue;
        if (li == -2) { printf("campaign: picker: left the kettle"); puts(""); fflush(stdout); return 0; }
        if (li < 0 || li >= c->nlv) continue;
        snprintf(out, n, "%s", c->lv[li].map);
        snprintf(g_last.mod, sizeof g_last.mod, "%s", c->mod); snprintf(g_last.id, sizeof g_last.id, "%s", c->id);
        snprintf(g_last.map, sizeof g_last.map, "%s", c->lv[li].map);
        printf("campaign: chose '%s' level %d '%s' (%s)\n", c->name, li + 1, c->lv[li].name, out); fflush(stdout);
        return 1;
    }
}
