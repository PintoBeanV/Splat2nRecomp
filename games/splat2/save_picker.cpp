// SPDX-License-Identifier: GPL-3.0-or-later
// Splat2nRecomp save-slot screen (MODDED_FEATURES.md M005): opens before the game boots when Play.bat starts it (SPLAT_PICKER=1).
// Drawn with Direct2D / DirectWrite in the game's style from the player's own dump, read at run time (nothing is shipped):
// art from Layout/*.szs (BNTX textures: zigzag band, squid pattern, ink splashes, the save-book cover), text in the game's
// own fonts (Font/ScalableFont.szs: BlitzBold / BlitzMain), button hints from the Kenney Input Prompts (M003).
// Slots are the folders of saves\ (saves\<name>\save.dat), drawn as wide ink cards (the user's mockup, Mockups/): name,
// level, hero weapons (locked = blacked out), and the trackers of the mode played last; the selected card opens to show
// Octo Canyon and Octo Expansion both. Icons: GambitPic.bffnt cells (power egg, zapfish, scroll, sardinium, CQ), MsnWpnIcon_00,
// DLC OctCollectIcon_00 (mem cake, thang), the Octo Expansion logo. Progress comes from saves\<name>\summary.txt (STAT_KEY);
// writing it from the save is the next step of M005.
// Test aid: SPLAT_PICKER_SHOT=<file.png> renders the screen offscreen (SPLAT_PICKER_SEL=<index>, SPLAT_PICKER_TIME=<s>)
// and returns without a choice.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <d2d1.h>
#include <dwrite_3.h>
#include <wincodec.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <time.h>                                        // Details > TIME PLAYED: local dates (2026-12-20)
#include <shobjidl.h>                                    // first-run wizard: the file / folder picker (IFileOpenDialog)
extern "C" {
#include "nx_formats.h"
#include "input_glyph.h"
extern "C" {
#include "gfx_options.h"                                  // Options: graphics.ini
#include "audio_out.h"                                    // Options: config\audio.ini
#include "mods.h"                                         // Mods panel: the same list as the in-game F1 Mods tab
}
#include "shader_builder.h"                              // the background shader builder's shared block (2026-12-08)
}

namespace {

const float W = 1280.0f, H = 720.0f;                 // logical canvas; scaled to the window
template <class T> void rel(T *&p) { if (p) { p->Release(); p = NULL; } }

// ------------------------------------------------------------------ colours (Splatoon 2 ink set)
struct Col { float r, g, b; };
const Col YELLOW = {0.91f, 1.00f, 0.17f}, PINK = {0.94f, 0.18f, 0.49f}, BG = {0.035f, 0.025f, 0.05f};
const Col INKS[] = {{0.94f, 0.18f, 0.49f}, {0.17f, 0.85f, 0.83f}, {0.99f, 0.54f, 0.05f}, {0.36f, 0.33f, 0.98f}, {0.40f, 0.89f, 0.22f},
                    {0.69f, 0.25f, 0.92f}, {0.98f, 0.86f, 0.10f}, {0.20f, 0.55f, 1.00f}};
D2D1_COLOR_F c4(Col c, float a = 1.0f) { return D2D1::ColorF(c.r, c.g, c.b, a); }

// ------------------------------------------------------------------ CPU-side art (decoded once)
struct Pix { uint8_t *p = NULL; int w = 0, h = 0; bool mask = false; };      // mask: alpha from R; else straight RGBA
enum { GL_EGG, GL_ZAPFISH, GL_SCROLL, GL_SARDINIUM, GL_CQ, GL_AGENT, GL_N };
const int GL_CELL[GL_N] = {24, 25, 26, 29, 41, 20};       // GambitPic.bffnt cells (row * 10 + col, upright sheet)
/* the 9 hero weapons (Layout/MsnWpnIcon_00), in the Octo Canyon weapon-select order */
const char *const WEAPON_TEX[9] = {"Wst_Shooter_MissionNormalLv0^w", "Wst_Roller_MissionNormalLv0^w", "Wst_Charger_MissionNormalLv0^w",
    "Wst_Twins_MissionNormalLv0^w", "Wst_Umbrella_MissionNormalLv0^w", "Wst_Shooter_BlasterMissionMiddleLv0^w",
    "Wst_Slosher_MissionStrongLv0^w", "Wst_Spinner_MissionStandardLv0^w", "Wst_Roller_MissionBrushNormalLv0^w"};
Pix crop(const Pix &s, int x0, int y0, int w, int h);
Pix trim(const Pix &s) {                                   /* crop to the visible pixels (alpha > 16), 2 px margin */
    int x0 = s.w, y0 = s.h, x1 = -1, y1 = -1;
    for (int y = 0; y < s.h; y++) for (int x = 0; x < s.w; x++)
        if (s.p[((size_t)y * s.w + x) * 4 + 3] > 16) { if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
    if (x1 < 0) return crop(s, 0, 0, s.w, s.h);
    x0 = x0 > 2 ? x0 - 2 : 0; y0 = y0 > 2 ? y0 - 2 : 0; x1 = x1 + 2 < s.w ? x1 + 2 : s.w - 1; y1 = y1 + 2 < s.h ? y1 + 2 : s.h - 1;
    return crop(s, x0, y0, x1 - x0 + 1, y1 - y0 + 1);
}
Pix crop(const Pix &s, int x0, int y0, int w, int h) {
    Pix p; if (!s.p) return p;
    p.p = (uint8_t *)calloc((size_t)w * h, 4); p.w = w; p.h = h; p.mask = s.mask;
    for (int y = 0; y < h; y++) if (y0 + y < s.h) memcpy(p.p + (size_t)y * w * 4, s.p + ((size_t)(y0 + y) * s.w + x0) * 4, (size_t)w * 4);
    return p;
}
struct Art {
    Pix band, squid, cover, splash[16]; int nsplash = 0;
    Pix glyph[GL_N];                                       // GambitPic icon-font cells (power egg, zapfish, ...)
    Pix weapon[9], cake, thang, tram, oct_logo;
    uint8_t *font_bold = NULL, *font_main = NULL; size_t font_bold_n = 0, font_main_n = 0;
};
Art g_art;

Pix load_tex(const uint8_t *bntx, size_t n, const char *name, bool mask) {
    Pix p; p.p = nx_bntx_rgba(bntx, n, name, &p.w, &p.h); p.mask = mask;
    if (!p.p) printf("save picker: texture %s missing\n", name);
    return p;
}
bool g_art_done;                                         // the first-run wizard loads the art again once the game is extracted
void load_art() {
    if (g_art_done) return; g_art_done = true;
    size_t n;
    uint8_t *b = nx_archive_file("dump\\romfs\\Layout\\Cmn_BG_00.Nin_NX_NVN.szs", "Cmn_BG_00.arc/timg/__Combined.bntx", &n);
    if (b) { g_art.band = load_tex(b, n, "BG_00^r", true); g_art.squid = load_tex(b, n, "SquidAnim_00^s", true); free(b); }
    static const char *const inks[][2] = {              // ink splats from the game's menus (layout, texture); [0] = the New save card
        {"Cmn_StandbyScene_00", "InkAnimL_02^s"}, {"Cmn_StandbyScene_00", "InkAnimL_01^s"}, {"Cmn_StandbyScene_00", "InkAnimL_03^s"},
        {"Lby_PasswordEntry_00", "InkA_00^s"}, {"Bonus_01", "InkB_00^s"}, {"ItemIconButton_00", "Ink128_00^s"}, {"PauseBtn_00", "InkBtn_02^s"}};
    for (size_t i = 0; i < sizeof inks / sizeof inks[0]; i++) {
        char path[MAX_PATH], inner[128];
        snprintf(path, sizeof path, "dump\\romfs\\Layout\\%s.Nin_NX_NVN.szs", inks[i][0]);
        snprintf(inner, sizeof inner, "%s.arc/timg/__Combined.bntx", inks[i][0]);
        b = nx_archive_file(path, inner, &n);
        Pix p = b ? load_tex(b, n, inks[i][1], true) : Pix();
        free(b);
        if (p.p) g_art.splash[g_art.nsplash++] = p;
    }
    b = nx_archive_file("dump\\romfs\\Layout\\FileBtn_00.Nin_NX_NVN.szs", "FileBtn_00.arc/timg/__Combined.bntx", &n);
    if (b) { g_art.cover = load_tex(b, n, "OldPic_Cover_00^q", false); free(b); }
    b = nx_archive_file("dump\\romfs\\Layout\\MsnWpnIcon_00.Nin_NX_NVN.szs", "MsnWpnIcon_00.arc/timg/__Combined.bntx", &n);
    if (b) { for (int i = 0; i < 9; i++) g_art.weapon[i] = load_tex(b, n, WEAPON_TEX[i], false); free(b); }
    /* Octo Expansion art (DLC romfs): a mem cake, a thang (silhouette), the metro icon, the logo's "octo Expansion" part */
    b = nx_archive_file("dump\\dlc_romfs\\Layout\\OctCollectIcon_00.Nin_NX_NVN.szs", "OctCollectIcon_00.arc/timg/__Combined.bntx", &n);
    if (b) { g_art.cake = load_tex(b, n, "OctCollectIcon_05^w", false); free(b); }
    /* the thangs in colour (the collection screen shows silhouettes): the blender's 4 parts, 90 base .. 93 lid; the jug */
    b = nx_archive_file("dump\\dlc_romfs\\Layout\\Oct_Loading_00.Nin_NX_NVN.szs", "Oct_Loading_00.arc/timg/__Combined.bntx", &n);
    if (b) { g_art.thang = load_tex(b, n, "OctCollectIcon_92_1^w", false); free(b); }
    b = nx_archive_file("dump\\dlc_romfs\\Layout\\OctChangeMenuBtn_00.Nin_NX_NVN.szs", "OctChangeMenuBtn_00.arc/timg/__Combined.bntx", &n);
    if (b) { g_art.tram = load_tex(b, n, "MenuIcon_31^w", false); free(b); }
    b = nx_archive_file("dump\\romfs\\Layout\\Oct_StartWindow_00.Nin_NX_NVN.szs", "Oct_StartWindow_00.arc/timg/__Combined.bntx", &n);
    if (b) {                                             /* the logo's "Octo Expansion" part */
        Pix l = load_tex(b, n, "OctLogo_00^w", false);
        if (l.p && l.w == 576 && l.h == 378) {
            const int X0 = 88, Y0 = 224, CW = 380, CH = 116;
            g_art.oct_logo = crop(l, X0, Y0, CW, CH);
            for (int y = 0; y < CH; y++) for (int x = 0; x < CW; x++) {       /* erase what overlaps from above: */
                int sx = X0 + x, sy = Y0 + y;
                uint8_t *q = g_art.oct_logo.p + (y * CW + x) * 4;
                if ((sx >= 322 && sy < 253) || (sx < 160 && sy < 237)) q[3] = 0;                  /* the "2", Splatoon's "n" */
                else if (sy < 242 && q[1] > q[0] + 20 && q[1] > q[2]) q[3] = 0;                  /* their green glow */
                else if (sx < 170 && sy < 252) {                 /* the "n"'s outline and glow run down beside the "O": keep only its blue/white */
                    int r = q[0], g = q[1], b2 = q[2], mx = r > g ? (r > b2 ? r : b2) : (g > b2 ? g : b2);
                    if (g > r + 20 || mx < 0x70 || (r > b2 + 0x20 && g < 0x60)) q[3] = 0;
                }
            }
        }
        free(l.p); free(b);
    }
    /* icon-font cells: GambitPic.bffnt in Font/BmpFont_US.szs, a 1024x1024 RGBA8 sheet, block-linear (block height 16),
     * stored bottom-up, cells 100x100 at a 102 px pitch (same layout prompt_font.c checks) */
    uint8_t *fnt = nx_archive_file("dump\\romfs\\Font\\BmpFont_US.szs", "GambitPic.bffnt", &n);
    if (fnt && n > 0x2000 + 1024 * 1024 * 4 && !memcmp(fnt, "FFNT", 4)) {
        auto r16 = [&](size_t o) { return (uint32_t)fnt[o] | (uint32_t)fnt[o + 1] << 8; };
        auto r32 = [&](size_t o) { return r16(o) | r16(o + 2) << 16; };
        size_t p = r16(6), tg = 0;
        while (p + 8 <= n) { uint32_t sz = r32(p + 4); if (!memcmp(fnt + p, "TGLP", 4)) { tg = p; break; } if (!sz) break; p += sz; }
        size_t data = 0;
        size_t cand[2] = {tg ? (size_t)r32(tg + 0x1c) + 0x1000 : 0, tg ? (size_t)r32(tg + 0x1c) : 0};
        for (int k = 0; tg && k < 2; k++) {                  /* the A icon fills cell 0 */
            size_t c = cand[k];
            if (data || c + 1024 * 1024 * 4 > n) continue;
            int a = 0;
            for (int y = 30; y < 70; y++) for (int x = 30; x < 70; x++) a += fnt[c + nx_blocklinear_offset(x, 1023 - y, 4096, 4, 16) + 3] > 128;
            if (a > 400) data = c;
        }
        for (int g = 0; data && g < GL_N; g++) {
            Pix q; q.w = q.h = 100; q.p = (uint8_t *)malloc(100 * 100 * 4);
            int cx = (GL_CELL[g] % 10) * 102, cy = (GL_CELL[g] / 10) * 102;
            for (int y = 0; y < 100; y++) for (int x = 0; x < 100; x++)
                memcpy(q.p + (y * 100 + x) * 4, fnt + data + nx_blocklinear_offset(cx + x, 1023 - (cy + y), 4096, 4, 16), 4);
            g_art.glyph[g] = trim(q); free(q.p);
        }
        if (!data) printf("save picker: GambitPic.bffnt not laid out as expected (no icons)\n");
    }
    free(fnt);
    const char *fonts[2] = {"BlitzBold.bfotf", "BlitzMain.bfotf"};
    for (int i = 0; i < 2; i++) {
        uint8_t *f = nx_archive_file("dump\\romfs\\Font\\ScalableFont.szs", fonts[i], &n);
        size_t on = 0; uint8_t *o = f ? nx_font_decode(f, n, &on) : NULL; free(f);
        if (!o) printf("save picker: font %s missing (system font instead)\n", fonts[i]);
        if (i == 0) { g_art.font_bold = o; g_art.font_bold_n = on; } else { g_art.font_main = o; g_art.font_main_n = on; }
    }
}

// ------------------------------------------------------------------ slots
enum { ST_N = 13 };
struct Slot {
    char name[48] = "", title[64] = "", when[64] = "";
    bool has_save = false, is_new = false;
    bool canyon = false;                               // the campaign kettle's record exists (made when Octo Canyon loads with the kettle mod)
    FILETIME mtime = {0, 0};
    char stat[ST_N][24] = {};                          // see STAT_KEY ("" = unknown)
    int splash = 0; Col ink = {1, 1, 1}; float tilt = 0;
    /* the visualizer (launcher, 2026-12-10), from progress.bin: Hero levels 1..27 = [0..26], bosses 101..105 = [27..31] */
    bool prog = false; int lv_state[32] = {}, lv_pick[32] = {}, lv_best[32][9] = {}, wlv[9] = {}, sard_now = -1;
    int hub_scroll[5] = {}, hub_sard[5] = {};            // per sector hub (Octo Canyon areas 1..5)
    int oc_cake[85] = {}, oc_clear[85] = {}, oc_state[85] = {};      // Deepsea Metro station records (UIID = record = map part)
};
int lv_index(int id) { return id >= 1 && id <= 27 ? id - 1 : id >= 101 && id <= 105 ? 27 + id - 101 : -1; }
int lv_id(int k) { return k < 27 ? k + 1 : 101 + k - 27; }
/* saves\<slot>\summary.txt keys. weapons = 9 digits, 1 = unlocked (WEAPON_TEX order); last = canyon | metro (the mode
 * played last: its trackers are on the small card, both modes on the selected one) */
enum { ST_LEVEL, ST_WEAPONS, ST_LAST, ST_KETTLES, ST_ZAPFISH, ST_SCROLLS, ST_SARDINIUM, ST_EGGS, ST_STATIONS, ST_CAKES, ST_THANGS, ST_CQ, ST_OPEN };
const char *const STAT_KEY[ST_N] = {"level", "weapons", "last", "canyon_levels", "zapfish", "scrolls", "sardinium", "eggs",
                                    "metro_stations", "cakes", "thangs", "cq", "metro_open"};
Slot g_slot[64]; int g_nslot;

unsigned name_hash(const char *s) { unsigned h = 2166136261u; for (; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u; return h; }
void slot_style(Slot &s) {
    unsigned h = name_hash(s.name);
    s.splash = g_art.nsplash > 1 ? 1 + (int)(h % (unsigned)(g_art.nsplash - 1)) : 0;
    s.ink = INKS[(h >> 8) % (sizeof INKS / sizeof INKS[0])];
    s.tilt = (float)((int)((h >> 16) % 13) - 6);
}
void read_summary(Slot &s) {
    char p[MAX_PATH]; snprintf(p, sizeof p, "saves\\%s\\summary.txt", s.name);
    FILE *f = fopen(p, "r"); if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '='); if (!eq || line[0] == '#') continue;
        *eq = 0; char *k = line, *v = eq + 1;
        while (*k == ' ') k++; for (char *e = k + strlen(k); e > k && e[-1] == ' '; ) *--e = 0;
        while (*v == ' ') v++; for (char *e = v + strlen(v); e > v && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' '); ) *--e = 0;
        for (int i = 0; i < ST_N; i++) if (!_stricmp(k, STAT_KEY[i])) snprintf(s.stat[i], sizeof s.stat[i], "%s", v);
    }
    fclose(f);
}
/* saves\<slot>\progress.bin: the game's own save data in order (save_snap.c), fixed offsets (mapped 2026-11-29 on Map1):
 * Hero Mode level records from 0x3ad48, 0x3c bytes each: +0 level id (-1 = empty), +4 state (3 = cleared, 2 = open),
 * +8 pickups (bit 0 = sunken scroll, bit 1 = sardinium), +0x18 best time. u32 0x3cbb4 = power eggs, u32 0x3cbb8 =
 * sardinium count. Hub pickups (one per area, 5 areas): bytes 0x3cb9c.. = scrolls, 0x3cba1.. = sardinium (area 1 seen;
 * the 5-byte arrays are inferred, and match the 0x3cbb8 count). Only stats summary.txt left empty are filled. */
void read_progress(Slot &s) {
    char p[MAX_PATH]; snprintf(p, sizeof p, "saves\\%s\\progress.bin", s.name);
    FILE *f = fopen(p, "rb"); if (!f) return;
    static unsigned char d[0x88d50]; size_t n = fread(d, 1, sizeof d, f); fclose(f);
    if (n != sizeof d) return;
    auto u32 = [&](size_t o) { int v; memcpy(&v, d + o, 4); return v; };
    /* for the visualizer: every level record (state, pickups, best time per weapon at +0x18 + 4w, -1 none), the weapon
     * levels (i32 per weapon from 0x3cb4c, -1 locked; analysis/save_fields.md) */
    s.prog = true;
    for (int k = 0; k < 32; k++) { s.lv_state[k] = 0; s.lv_pick[k] = 0; for (int w = 0; w < 9; w++) s.lv_best[k][w] = -1; }
    for (int r = 0; r < 128; r++) {
        size_t o = 0x3ad48 + (size_t)r * 0x3c; int k = lv_index(u32(o));
        if (k < 0) continue;
        s.lv_state[k] = u32(o + 4); s.lv_pick[k] = u32(o + 8);
        for (int w = 0; w < 9; w++) s.lv_best[k][w] = u32(o + 0x18 + 4 * (size_t)w);
    }
    for (int w = 0; w < 9; w++) s.wlv[w] = u32(0x3cb4c + 4 * (size_t)w);
    s.sard_now = u32(0x3cbb8);
    for (int a = 0; a < 5; a++) { s.hub_scroll[a] = d[0x3cb9c + a] != 0; s.hub_sard[a] = d[0x3cba1 + a] != 0; }
    for (int r = 0; r < 85; r++) { size_t o = 0x86808 + (size_t)r * 20; s.oc_cake[r] = u32(o); s.oc_clear[r] = u32(o + 4); s.oc_state[r] = u32(o + 8); }
    int zap = 0, scr = 0, sar = 0;
    for (int r = 0; r < 128; r++) if (u32(0x3ad48 + (size_t)r * 0x3c) == 28) s.canyon = true;      // campaign kettle (stage 28)
    /* levels 1..27 AND the bosses 101..105 (user 2026-12-27: the playthrough save showed 27/32 zapfish with every boss beaten; the boss
     * records also carry the 5 boss-bonus sardinium in bit 1: 36 hidden + 5 = 41) */
    for (int r = 0; r < 128; r++) {
        size_t o = 0x3ad48 + (size_t)r * 0x3c;
        if (lv_index(u32(o)) < 0) continue;
        if (u32(o + 4) == 3) zap++;
        scr += u32(o + 8) & 1; sar += (u32(o + 8) >> 1) & 1;
    }
    for (int a = 0; a < 5; a++) { scr += d[0x3cb9c + a] != 0; sar += d[0x3cba1 + a] != 0; }
    if (!s.stat[ST_ZAPFISH][0]) snprintf(s.stat[ST_ZAPFISH], sizeof s.stat[ST_ZAPFISH], "%d", zap);
    if (!s.stat[ST_SCROLLS][0]) snprintf(s.stat[ST_SCROLLS], sizeof s.stat[ST_SCROLLS], "%d", scr);
    if (!s.stat[ST_SARDINIUM][0]) snprintf(s.stat[ST_SARDINIUM], sizeof s.stat[ST_SARDINIUM], "%d", sar);
    if (!s.stat[ST_EGGS][0]) snprintf(s.stat[ST_EGGS], sizeof s.stat[ST_EGGS], "%d", u32(0x3cbb4));
    /* Octo Expansion (mapped 2026-12-09 from a clear, save 0183 -> 0184, station record 44; CONFIRMED by a second clear,
     * A04 = record 43, save 0203 -> 0206, mem cake taken, one station unlocked): station records from 0x86808, 85 x 20
     * bytes: +0 mem cake (-1 none; 1 after the first clear with a cake, 2 after the second: the cake's number), +4 cleared
     * (0/1), +8 state (0 locked, 2 unlocked, 3 the stations around the line's current one), +12 -1 once state 3 (?).
     * u32 0x87c14 = CQ points (+520, +580 per clear), u32 0x87d48 = the station cleared last, u32 0x87bfc = the station
     * being played (-1 none). */
    int st_clear = 0, st_open = 0, cakes = 0;
    for (int r = 0; r < 85; r++) {
        size_t o = 0x86808 + (size_t)r * 20;
        if (u32(o + 4) > 0) st_clear++;
        if (u32(o + 8) > 0) st_open++;
        if (u32(o) > 0) cakes++;
    }
    if (!s.stat[ST_STATIONS][0]) snprintf(s.stat[ST_STATIONS], sizeof s.stat[ST_STATIONS], "%d", st_clear);
    if (!s.stat[ST_CAKES][0]) snprintf(s.stat[ST_CAKES], sizeof s.stat[ST_CAKES], "%d", cakes);
    if (!s.stat[ST_CQ][0] && st_open) snprintf(s.stat[ST_CQ], sizeof s.stat[ST_CQ], "%d", u32(0x87c14));
    if (!s.stat[ST_OPEN][0] && st_open) snprintf(s.stat[ST_OPEN], sizeof s.stat[ST_OPEN], "%d", st_open);      // stations unlocked (cleared ones included)
}
void scan_slots() {
    g_nslot = 0;
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA("saves\\*", &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.') continue;
            if (!_stricmp(fd.cFileName, "splat2_keep") || !_stricmp(fd.cFileName, "replay")) continue;      // test folders
            if (g_nslot >= 63 || strlen(fd.cFileName) >= sizeof g_slot[0].name) continue;
            Slot &s = g_slot[g_nslot++]; s = Slot();
            snprintf(s.name, sizeof s.name, "%s", fd.cFileName);
            snprintf(s.title, sizeof s.title, "%s", !_stricmp(s.name, "splat2") ? "Default" : s.name);
            char p[MAX_PATH]; snprintf(p, sizeof p, "saves\\%s\\save.dat", s.name);
            WIN32_FILE_ATTRIBUTE_DATA a;
            if (GetFileAttributesExA(p, GetFileExInfoStandard, &a)) {
                s.has_save = true; s.mtime = a.ftLastWriteTime;
                SYSTEMTIME u, l; FileTimeToSystemTime(&a.ftLastWriteTime, &u); SystemTimeToTzSpecificLocalTime(NULL, &u, &l);
                static const char *const mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
                snprintf(s.when, sizeof s.when, "Last played %d %s %d, %02d:%02d", l.wDay, mon[(l.wMonth + 11) % 12], l.wYear, l.wHour, l.wMinute);
            } else snprintf(s.when, sizeof s.when, "Not started yet");
            read_summary(s); read_progress(s);
            slot_style(s);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    for (int i = 1; i < g_nslot; i++)                    // most recently played first
        for (int j = i; j > 0 && CompareFileTime(&g_slot[j].mtime, &g_slot[j - 1].mtime) > 0; j--) { Slot t = g_slot[j]; g_slot[j] = g_slot[j - 1]; g_slot[j - 1] = t; }
    Slot &n = g_slot[g_nslot++]; n = Slot(); n.is_new = true; snprintf(n.title, sizeof n.title, "New save");
    n.splash = 0; n.ink = YELLOW; n.tilt = 2;
}

// ------------------------------------------------------------------ the screen
struct Screen {
    ID2D1Factory *fac = NULL; ID2D1RenderTarget *rt = NULL; ID2D1HwndRenderTarget *hrt = NULL;
    IDWriteFactory5 *dw = NULL; IDWriteInMemoryFontFileLoader *loader = NULL;
    IDWriteFontCollection1 *col_bold = NULL, *col_main = NULL; WCHAR fam_bold[64] = L"Segoe UI Black", fam_main[64] = L"Segoe UI Semibold";
    ID2D1SolidColorBrush *br = NULL;
    ID2D1Bitmap *band_y = NULL, *band_p = NULL, *squid = NULL, *cover = NULL, *splash[64] = {}, *icons[8] = {};
    int icon_w[8] = {};
    ID2D1Bitmap *glyph[GL_N] = {}, *weapon[9] = {}, *weapon_off[9] = {}, *cake = NULL, *thang = NULL, *tram = NULL, *oct_logo = NULL;
    ID2D1Bitmap *logo_ink[3] = {}, *btn_ink = NULL, *weapon_dim[9] = {};      // weapon_dim: locked, on the dark visualizer      // main menu: splats behind the logo, behind the chosen button
    HWND hwnd = NULL;
    int sel = 0; float scroll = 0, sel_anim[64] = {};
    int kettle = 0;                                      // start in the campaign kettle (start menu)
    int start = 0;                                       // start menu choice: 0 = as saved, 1 Octo Canyon, 2 Deepsea Metro, 3 kettle
    int menu = 0, menu_sel = 0;                          // right-click / K: the start menu is open
    int naming = 0, skip_char = 0; char newname[40] = ""; char msg[96] = ""; double msg_until = 0;
    double t = 0, chosen_at = -1; int chosen = -1;
    bool pad = false; float scale = 1, ox = 0, oy = 0;
    /* launcher (user 2026-12-10): screen 0 = the main menu (logo + buttons), 1 = the save cards; panel 1 Options, 2 Mods */
    int screen = 0, main_sel = 0, panel = 0; float mm_anim[8] = {};
    float wipe_x = 0, wipe_y = 0;                        // where the ink wipe of a start begins
    int vtab = 0, hsec = 0;                              // visualizer: 0 Hero Mode tab, 1 Octo Expansion tab; the Hero sector shown
    /* screen 2 = the first-run wizard (2026-12-26): shown while the game is not built on this PC */
};
Screen S;

Col dark(Col c, float k) { return {c.r * k, c.g * k, c.b * k}; }
Col card_col(const Slot &s) { return dark(s.ink, 0.62f); }          // the card is the slot's ink, deep enough for white text
/* silhouette: the picture's shape in one colour (locked weapons) */
ID2D1Bitmap *make_bitmap(const Pix &p, Col tint, float alpha, bool silhouette = false) {
    if (!p.p) return NULL;
    uint8_t *px = (uint8_t *)malloc((size_t)p.w * p.h * 4);
    if (!px) return NULL;
    for (int i = 0; i < p.w * p.h; i++) {
        const uint8_t *s = p.p + 4 * i; uint8_t *d = px + 4 * i;
        if (silhouette) {
            float a = s[3] / 255.0f * alpha;
            d[0] = (uint8_t)(tint.b * a * 255 + 0.5f); d[1] = (uint8_t)(tint.g * a * 255 + 0.5f); d[2] = (uint8_t)(tint.r * a * 255 + 0.5f); d[3] = (uint8_t)(a * 255 + 0.5f);
        } else if (p.mask) {
            float a = s[0] / 255.0f * alpha;
            d[0] = (uint8_t)(tint.b * a * 255 + 0.5f); d[1] = (uint8_t)(tint.g * a * 255 + 0.5f); d[2] = (uint8_t)(tint.r * a * 255 + 0.5f); d[3] = (uint8_t)(a * 255 + 0.5f);
        } else {
            float a = s[3] / 255.0f;
            d[0] = (uint8_t)(s[2] * a + 0.5f); d[1] = (uint8_t)(s[1] * a + 0.5f); d[2] = (uint8_t)(s[0] * a + 0.5f); d[3] = s[3];
        }
    }
    ID2D1Bitmap *b = NULL;
    S.rt->CreateBitmap(D2D1::SizeU(p.w, p.h), px, p.w * 4, D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), &b);
    free(px);
    return b;
}
ID2D1Bitmap *make_icon(int set, const char *name, int *w) {
    int iw, ih; uint32_t *p = input_glyph_image(set, name, &iw, &ih);
    if (!p) return NULL;
    for (int i = 0; i < iw * ih; i++) {                  // 0xAARRGGBB = B,G,R,A bytes: premultiply
        uint8_t *q = (uint8_t *)&p[i]; unsigned a = q[3];
        q[0] = (uint8_t)(q[0] * a / 255); q[1] = (uint8_t)(q[1] * a / 255); q[2] = (uint8_t)(q[2] * a / 255);
    }
    ID2D1Bitmap *b = NULL;
    S.rt->CreateBitmap(D2D1::SizeU(iw, ih), p, iw * 4, D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), &b);
    free(p);
    if (w) *w = iw;
    return b;
}
const char *const ICON_KBM[4] = {"keyboard_arrows_vertical", "keyboard_enter", "keyboard_n", "keyboard_escape"};
const char *const ICON_PAD[4] = {"xbox_dpad_vertical", "xbox_button_color_a", "xbox_button_color_y", "xbox_button_color_b"};
void make_resources() {
    S.rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &S.br);
    S.band_y = make_bitmap(g_art.band, YELLOW, 1); S.band_p = make_bitmap(g_art.band, PINK, 1);
    S.squid = make_bitmap(g_art.squid, {1, 1, 1}, 0.045f);
    S.cover = make_bitmap(g_art.cover, {1, 1, 1}, 1);
    for (int i = 0; i < g_nslot && i < 64; i++) S.splash[i] = g_art.nsplash ? make_bitmap(g_art.splash[g_slot[i].splash], g_slot[i].is_new ? YELLOW : card_col(g_slot[i]), 1) : NULL;
    for (int i = 0; i < GL_N; i++) S.glyph[i] = make_bitmap(g_art.glyph[i], {1, 1, 1}, 1);
    for (int i = 0; i < 9; i++) { S.weapon[i] = make_bitmap(g_art.weapon[i], {1, 1, 1}, 1); S.weapon_off[i] = make_bitmap(g_art.weapon[i], {0.02f, 0.01f, 0.03f}, 0.85f, true); S.weapon_dim[i] = make_bitmap(g_art.weapon[i], {0.42f, 0.40f, 0.48f}, 0.55f, true); }
    S.cake = make_bitmap(g_art.cake, {1, 1, 1}, 1); S.thang = make_bitmap(g_art.thang, {1, 1, 1}, 1);
    S.tram = make_bitmap(g_art.tram, {1, 1, 1}, 1); S.oct_logo = make_bitmap(g_art.oct_logo, {1, 1, 1}, 1);
    if (g_art.nsplash) {
        const Col lc[3] = {PINK, INKS[1], YELLOW};
        for (int i = 0; i < 3; i++) S.logo_ink[i] = make_bitmap(g_art.splash[(1 + i) % g_art.nsplash], lc[i], 1);
        S.btn_ink = make_bitmap(g_art.splash[g_art.nsplash > 4 ? 4 : 0], YELLOW, 1);
    }
    if (input_glyph_ready()) for (int i = 0; i < 4; i++) { S.icons[i] = make_icon(GLYPH_KBM, ICON_KBM[i], &S.icon_w[i]); S.icons[4 + i] = make_icon(GLYPH_XBOX, ICON_PAD[i], &S.icon_w[4 + i]); }
}
struct PIcon { int set; char name[40]; ID2D1Bitmap *b; };
PIcon g_picon[32]; int g_npicon;
void ui_free_bitmaps();                                  // the editable layout's own pictures (below)
void free_resources() {
    ui_free_bitmaps();
    rel(S.br); rel(S.band_y); rel(S.band_p); rel(S.squid); rel(S.cover);
    for (auto &b : S.splash) rel(b);
    for (auto &b : S.icons) rel(b);
    for (int i = 0; i < g_npicon; i++) rel(g_picon[i].b); g_npicon = 0;
    for (auto &b : S.glyph) rel(b);
    for (int i = 0; i < 9; i++) { rel(S.weapon[i]); rel(S.weapon_off[i]); rel(S.weapon_dim[i]); }
    rel(S.cake); rel(S.thang); rel(S.tram); rel(S.oct_logo);
    for (auto &b : S.logo_ink) rel(b);
    rel(S.btn_ink);
}

IDWriteFontCollection1 *font_from_memory(const uint8_t *d, size_t n, WCHAR *family, int nfam) {
    if (!d || !S.dw || !S.loader) return NULL;
    IDWriteFontFile *ff = NULL; IDWriteFontSetBuilder1 *b = NULL; IDWriteFontSet *set = NULL; IDWriteFontCollection1 *col = NULL;
    if (SUCCEEDED(S.loader->CreateInMemoryFontFileReference(S.dw, d, (UINT32)n, NULL, &ff)) && SUCCEEDED(S.dw->CreateFontSetBuilder(&b))
        && SUCCEEDED(b->AddFontFile(ff)) && SUCCEEDED(b->CreateFontSet(&set)) && SUCCEEDED(S.dw->CreateFontCollectionFromFontSet(set, &col))) {
        IDWriteFontFamily1 *fam = NULL; IDWriteLocalizedStrings *names = NULL;
        if (col->GetFontFamilyCount() && SUCCEEDED(col->GetFontFamily(0, &fam)) && SUCCEEDED(fam->GetFamilyNames(&names))) names->GetString(0, family, nfam);
        rel(names); rel(fam);
    }
    rel(set); rel(b); rel(ff);
    return col;
}
void make_fonts() {
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory5), (IUnknown **)&S.dw))) { S.dw = NULL; return; }
    if (SUCCEEDED(S.dw->CreateInMemoryFontFileLoader(&S.loader))) S.dw->RegisterFontFileLoader(S.loader);
    S.col_bold = font_from_memory(g_art.font_bold, g_art.font_bold_n, S.fam_bold, 64);
    S.col_main = font_from_memory(g_art.font_main, g_art.font_main_n, S.fam_main, 64);
}

// text: a format per (font, size) made on demand
struct Fmt { bool bold; int size; IDWriteTextFormat *f; };
Fmt g_fmt[32]; int g_nfmt;
IDWriteTextFormat *fmt(bool bold, float size) {
    int sz = (int)(size + 0.5f);
    for (int i = 0; i < g_nfmt; i++) if (g_fmt[i].bold == bold && g_fmt[i].size == sz) return g_fmt[i].f;
    IDWriteTextFormat *f = NULL;
    if (S.dw && g_nfmt < 32) {
        S.dw->CreateTextFormat(bold ? S.fam_bold : S.fam_main, bold ? S.col_bold : S.col_main, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                               DWRITE_FONT_STRETCH_NORMAL, (float)sz, L"en-us", &f);
        if (f) { f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); g_fmt[g_nfmt++] = {bold, sz, f}; }
    }
    return f;
}
enum { AL_L, AL_C, AL_R };
float text_w(const WCHAR *s, bool bold, float size) {
    IDWriteTextLayout *l = NULL; IDWriteTextFormat *f = fmt(bold, size); float w = 0;
    if (f && SUCCEEDED(S.dw->CreateTextLayout(s, (UINT32)wcslen(s), f, 4000, 400, &l))) { DWRITE_TEXT_METRICS m; l->GetMetrics(&m); w = m.widthIncludingTrailingWhitespace; }
    rel(l);
    return w;
}
void text(const char *u8, float x, float y, float w, int align, bool bold, float size, D2D1_COLOR_F col, bool shadow = false) {
    WCHAR s[160]; MultiByteToWideChar(CP_UTF8, 0, u8, -1, s, 160);
    IDWriteTextFormat *f = fmt(bold, size); if (!f) return;
    f->SetTextAlignment(align == AL_C ? DWRITE_TEXT_ALIGNMENT_CENTER : align == AL_R ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
    if (shadow) { S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.55f * col.a)); S.rt->DrawText(s, (UINT32)wcslen(s), f, D2D1::RectF(x + 2, y + 3, x + w + 2, y + size * 2 + 3), S.br); }
    S.br->SetColor(col); S.rt->DrawText(s, (UINT32)wcslen(s), f, D2D1::RectF(x, y, x + w, y + size * 2), S.br);
}
void bitmap(ID2D1Bitmap *b, float cx, float cy, float w, float h, float rot = 0, float op = 1) {
    if (!b) return;
    D2D1_MATRIX_3X2_F old; S.rt->GetTransform(&old);
    S.rt->SetTransform(D2D1::Matrix3x2F::Rotation(rot, D2D1::Point2F(cx, cy)) * old);
    S.rt->DrawBitmap(b, D2D1::RectF(cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2), op, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    S.rt->SetTransform(old);
}

// ------------------------------------------------------------------ editable layout (UI rework, user 2026-12-27)
/* Each named element of the main menu and the save screen can be moved, scaled, faded, hidden, given other text or colour,
 * or another picture, by layout.ini (games\splat2\ui in the source tree, <exe>\assets\ui in a release; SPLAT_UI_LAYOUT=
 * overrides). The editor (tools/90_ui_editor.py) writes it; the launcher reloads it while it runs. One section per element:
 *   [main.logo]  dx= dy= (layout pixels of 1280x720)  scale=  opacity=  hide=1  text=  color=#rrggbb  image=img\x.png  note=
 * ui_begin / ui_end wrap an element's drawing in that transform. An element drawn more than once (the save cards) shares
 * one section. SPLAT_UI_DUMP=<folder> (with SPLAT_PICKER_SHOT): the shot also writes each element alone as a transparent
 * PNG with its box (layers.txt) and everything else as bg.png: the editor's layers. */
struct UiEl {
    char id[48], parent[48], text[160], img[MAX_PATH], note[8];
    float dx, dy, sc, op, ax, ay; int hide, has_col, kinds, frame, bmp_tried; Col col; ID2D1Bitmap *bmp;
    char def_text[96];
};
enum { UK_TEXT = 1, UK_COL = 2, UK_IMG = 4 };
UiEl g_ui[96]; int g_nui, g_ui_frame;
char g_ui_path[MAX_PATH], g_ui_dir[MAX_PATH]; FILETIME g_ui_mtime; double g_ui_next_check;
const char *g_ui_target;                                 // a dump pass: "" = all but the elements, else that element only
const float UI_OFF = 100000;                             // a hidden element is drawn this far off the screen
float g_vx0 = 0, g_vy0 = 0, g_vx1 = W, g_vy1 = H;         // the window's edges in layout units (wider / taller than 1280x720 when not 16:9)
struct UiFr { D2D1_MATRIX_3X2_F saved; bool hid, layer; const char *id; };
UiFr g_uis[16]; int g_nuis; bool g_ui_hid; ID2D1Layer *g_ui_layer[16];

UiEl *ui_find(const char *id, bool make) {
    for (int i = 0; i < g_nui; i++) if (!strcmp(g_ui[i].id, id)) return &g_ui[i];
    if (!make || g_nui >= 96) return NULL;
    UiEl *e = &g_ui[g_nui++]; memset(e, 0, sizeof *e); snprintf(e->id, sizeof e->id, "%s", id); e->sc = 1; e->op = 1;
    return e;
}
bool ui_find_path() {
    char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH); char *s = strrchr(exe, '\\'); if (s) *s = 0;
    char c[3][MAX_PATH]; const char *env = getenv("SPLAT_UI_LAYOUT");
    snprintf(c[0], MAX_PATH, "%s", env ? env : ""); snprintf(c[1], MAX_PATH, "%s\\assets\\ui\\layout.ini", exe);
    snprintf(c[2], MAX_PATH, "%s\\..\\..\\..\\games\\splat2\\ui\\layout.ini", exe);
    for (int i = 0; i < 3; i++) if (c[i][0] && GetFileAttributesA(c[i]) != INVALID_FILE_ATTRIBUTES) {
        snprintf(g_ui_path, sizeof g_ui_path, "%s", c[i]); snprintf(g_ui_dir, sizeof g_ui_dir, "%s", c[i]);
        char *d = strrchr(g_ui_dir, '\\'); if (d) *d = 0; return true;
    }
    g_ui_path[0] = 0; return false;
}
void ui_free_bitmaps() {
    for (int i = 0; i < g_nui; i++) { rel(g_ui[i].bmp); g_ui[i].bmp_tried = 0; }
    for (auto &l : g_ui_layer) rel(l);
}
void ui_load() {
    for (int i = 0; i < g_nui; i++) { UiEl &e = g_ui[i]; e.dx = e.dy = 0; e.sc = e.op = 1; e.hide = e.has_col = 0; e.text[0] = e.img[0] = 0; rel(e.bmp); e.bmp_tried = 0; }
    g_ui_mtime = {};
    if (!g_ui_path[0] && !ui_find_path()) return;
    WIN32_FILE_ATTRIBUTE_DATA fa; if (GetFileAttributesExA(g_ui_path, GetFileExInfoStandard, &fa)) g_ui_mtime = fa.ftLastWriteTime;
    FILE *f = fopen(g_ui_path, "rb"); if (!f) return;
    char ln[640]; UiEl *e = NULL; int n = 0;
    while (fgets(ln, sizeof ln, f)) {
        char *p = ln; while (*p == ' ' || *p == '\t') p++;
        for (char *q = p + strlen(p); q > p && (q[-1] == '\n' || q[-1] == '\r' || q[-1] == ' '); ) *--q = 0;
        if (!*p || *p == ';' || *p == '#') continue;
        if (*p == '[') { char *q = strchr(p, ']'); if (q) { *q = 0; e = ui_find(p + 1, true); n++; } continue; }
        char *eq = strchr(p, '='); if (!e || !eq) continue;
        *eq = 0; const char *k = p, *v = eq + 1;
        if (!strcmp(k, "dx")) e->dx = (float)atof(v); else if (!strcmp(k, "dy")) e->dy = (float)atof(v);
        else if (!strcmp(k, "scale")) { e->sc = (float)atof(v); if (e->sc < 0.05f) e->sc = 0.05f; if (e->sc > 8) e->sc = 8; }
        else if (!strcmp(k, "opacity")) { e->op = (float)atof(v); if (e->op < 0) e->op = 0; if (e->op > 1) e->op = 1; }
        else if (!strcmp(k, "hide")) e->hide = atoi(v) != 0;
        else if (!strcmp(k, "text")) snprintf(e->text, sizeof e->text, "%s", v);
        else if (!strcmp(k, "image")) snprintf(e->img, sizeof e->img, "%s", v);
        else if (!strcmp(k, "color") && v[0] == '#' && strlen(v) >= 7) { unsigned c = (unsigned)strtoul(v + 1, NULL, 16); e->col = {((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f}; e->has_col = 1; }
    }
    fclose(f);
    printf("save picker: UI layout %s (%d elements)\n", g_ui_path, n);
}
void ui_poll(double t) {                                 // the editor saved: take the new layout
    if (t < g_ui_next_check) return; g_ui_next_check = t + 0.5;
    if (!g_ui_path[0]) { if (ui_find_path()) ui_load(); return; }
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExA(g_ui_path, GetFileExInfoStandard, &fa) && CompareFileTime(&fa.ftLastWriteTime, &g_ui_mtime)) ui_load();
}
/* an element's own picture (image=), loaded on first use; NULL = keep the built-in one */
ID2D1Bitmap *ui_user_bmp(UiEl *e) {
    if (!e || !e->img[0]) return NULL;
    if (e->bmp_tried) return e->bmp;
    e->bmp_tried = 1;
    char p[MAX_PATH]; if (e->img[1] == ':') snprintf(p, sizeof p, "%s", e->img); else snprintf(p, sizeof p, "%s\\%s", g_ui_dir, e->img);
    WCHAR wp[MAX_PATH]; MultiByteToWideChar(CP_UTF8, 0, p, -1, wp, MAX_PATH);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    IWICImagingFactory *wic = NULL; IWICBitmapDecoder *dec = NULL; IWICBitmapFrameDecode *fr = NULL; IWICFormatConverter *cv = NULL;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))
        && SUCCEEDED(wic->CreateDecoderFromFilename(wp, NULL, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &dec)) && SUCCEEDED(dec->GetFrame(0, &fr))
        && SUCCEEDED(wic->CreateFormatConverter(&cv)) && SUCCEEDED(cv->Initialize(fr, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, NULL, 0, WICBitmapPaletteTypeCustom)))
        S.rt->CreateBitmapFromWicBitmap(cv, NULL, &e->bmp);
    rel(cv); rel(fr); rel(dec); rel(wic);
    printf("save picker: UI picture %s for %s: %s\n", p, e->id, e->bmp ? "loaded" : "NOT loaded");
    return e->bmp;
}
ID2D1Bitmap *ui_bmp(UiEl *e, ID2D1Bitmap *def) { ID2D1Bitmap *b = ui_user_bmp(e); return b ? b : def; }
/* keep a user picture's own shape: the height follows the width */
void ui_aspect(UiEl *e, ID2D1Bitmap *used, float w, float *h) { if (used && e && used == e->bmp) { D2D1_SIZE_F z = used->GetSize(); if (z.width > 0) *h = w * z.height / z.width; } }
const char *ui_text(UiEl *e, const char *def) {
    if (!e) return def;
    if (!e->def_text[0]) snprintf(e->def_text, sizeof e->def_text, "%s", def);
    e->kinds |= UK_TEXT; return e->text[0] ? e->text : def;
}
Col ui_col(UiEl *e, Col def) { if (!e) return def; e->kinds |= UK_COL; return e->has_col ? e->col : def; }
D2D1_COLOR_F ui_c4(UiEl *e, D2D1_COLOR_F def) { if (!e) return def; e->kinds |= UK_COL; return e->has_col ? D2D1::ColorF(e->col.r, e->col.g, e->col.b, def.a) : def; }
/* (ax, ay): the point the element scales around, in the coordinates it is drawn in */
UiEl *ui_begin(const char *id, float ax, float ay, int kinds = 0) {
    UiEl *e = ui_find(id, true); if (!e || g_nuis >= 16) return e;
    e->kinds |= kinds;
    if (e->frame != g_ui_frame) { e->frame = g_ui_frame; e->ax = ax; e->ay = ay; snprintf(e->parent, sizeof e->parent, "%s", g_nuis ? g_uis[g_nuis - 1].id : ""); }
    UiFr &f = g_uis[g_nuis]; S.rt->GetTransform(&f.saved); f.hid = g_ui_hid; f.layer = false; f.id = e->id;
    D2D1::Matrix3x2F clean = *D2D1::Matrix3x2F::ReinterpretBaseType(&f.saved);
    if (g_ui_hid) clean = clean * D2D1::Matrix3x2F::Translation(-UI_OFF, 0);
    bool hid = g_ui_target ? strcmp(g_ui_target, id) != 0 : (g_ui_hid || e->hide);
    D2D1::Matrix3x2F t = D2D1::Matrix3x2F::Scale(e->sc, e->sc, D2D1::Point2F(ax, ay)) * D2D1::Matrix3x2F::Translation(e->dx, e->dy) * clean;
    if (hid) t = t * D2D1::Matrix3x2F::Translation(UI_OFF, 0);
    S.rt->SetTransform(t); g_ui_hid = hid;
    if (!hid && !g_ui_target && e->op < 0.999f) {
        if (!g_ui_layer[g_nuis]) S.rt->CreateLayer(&g_ui_layer[g_nuis]);
        if (g_ui_layer[g_nuis]) { S.rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), NULL, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), e->op), g_ui_layer[g_nuis]); f.layer = true; }
    }
    g_nuis++;
    return e;
}
void ui_end() {
    if (!g_nuis) return;
    UiFr &f = g_uis[--g_nuis]; if (f.layer) S.rt->PopLayer();
    S.rt->SetTransform(&f.saved); g_ui_hid = f.hid;
}
/* a click on a moved / scaled element: the point in the element's own (unmoved) coordinates */
void ui_unmap(const char *id, float ax, float ay, float *x, float *y) {
    UiEl *e = ui_find(id, false); if (!e) return;
    *x = (*x - e->dx - ax) / e->sc + ax; *y = (*y - e->dy - ay) / e->sc + ay;
}
void ui_map(const char *id, float ax, float ay, float *x, float *y) {
    UiEl *e = ui_find(id, false); if (!e) return;
    *x = (*x - ax) * e->sc + ax + e->dx; *y = (*y - ay) * e->sc + ay + e->dy;
}
void ui_clear(D2D1_COLOR_F c) { S.rt->Clear(g_ui_target && g_ui_target[0] ? D2D1::ColorF(0, 0, 0, 0) : c); }
/* the release hides Mods; SPLAT_UI_RELEASE=1 shows a dev build's main menu as the release draws it (the editor) */
bool ui_release_look() {
#ifdef RECOMP_RELEASE
    return true;
#else
    static int v = -1; if (v < 0) { const char *e = getenv("SPLAT_UI_RELEASE"); v = e && atoi(e) != 0; } return v != 0;
#endif
}

// ------------------------------------------------------------------ layout: a vertical list of wide cards
/* a card is a slot's ink with a splattered right edge, the save book overlapping its left edge. The small card shows the
 * trackers of the mode played last; the selected card opens up to show both modes. */
const float LIST_X = 300, CARD_W = 830, H_BASE = 138, H_OPEN = 228, H_NEW = 84, GAP = 18, LIST_TOP = 116, LIST_BOT = 612;
float card_h(int i) {
    if (g_slot[i].is_new) return H_NEW + (S.naming && S.sel == i ? 44.0f : 0.0f);
    return H_BASE + (H_OPEN - H_BASE) * S.sel_anim[i];
}
/* the list starts below the title, wherever the layout moved it (user 2026-12-27: the title sat on the first card) */
float list_top() { UiEl *e = ui_find("saves.title", false); return LIST_TOP + (e && !e->hide && e->dy > 0 ? e->dy : 0); }
float card_y0(int i) { float y = list_top(); for (int k = 0; k < i; k++) y += card_h(k) + GAP; return y; }     // unscrolled
float card_y(int i) { return card_y0(i) - S.scroll; }
void ui_unmap(const char *id, float ax, float ay, float *x, float *y);
/* where a splat picture's ink is centred, from the picture's middle, drawn w x h and turned deg degrees (cached per picture) */
void ink_centre(const Pix &p, float w, float h, float deg, float *ox, float *oy) {
    static const uint8_t *seen[16]; static float fx[16], fy[16]; int k = 0;
    while (k < 16 && seen[k] && seen[k] != p.p) k++;
    if (k == 16) { *ox = *oy = 0; return; }
    if (!seen[k]) {
        double sx = 0, sy = 0, sa = 0;
        for (int yy = 0; yy < p.h; yy++) for (int xx = 0; xx < p.w; xx++) { const uint8_t *q = p.p + 4 * ((size_t)yy * p.w + xx); double a = p.mask ? q[0] : q[3]; sx += a * xx; sy += a * yy; sa += a; }
        fx[k] = sa > 0 ? (float)(sx / sa / p.w - 0.5) : 0; fy[k] = sa > 0 ? (float)(sy / sa / p.h - 0.5) : 0; seen[k] = p.p;
    }
    float dx = fx[k] * w, dy = fy[k] * h, r = deg * 3.14159265f / 180, cs = cosf(r), sn = sinf(r);
    *ox = dx * cs - dy * sn; *oy = dx * sn + dy * cs;
}
int card_at(float x, float y) {
    for (int i = 0; i < g_nslot; i++) {
        float cy = card_y(i), ux = x, uy = y;            // the card as the layout moved it (layout.ini saves.card / saves.new)
        ui_unmap(g_slot[i].is_new ? "saves.new" : "saves.card", LIST_X + CARD_W / 2, cy + card_h(i) / 2, &ux, &uy);
        if (ux >= LIST_X - 110 && ux < LIST_X + CARD_W && uy >= cy && uy < cy + card_h(i) && y > list_top() - 20 && y < LIST_BOT + 10) return i;
    }
    return -1;
}

void draw_band(ID2D1Bitmap *b, float y, float h, float speed, float op) {
    if (!b) return;
    /* the texture's first and last columns blur into transparent under filtering: draw from 2 texels in, overlapping by 1 px */
    D2D1_SIZE_F z = b->GetSize();
    float tw = h * (z.width - 4) / z.height, off = fmodf((float)S.t * speed, tw - 1);
    D2D1_RECT_F src = D2D1::RectF(2, 0, z.width - 2, z.height);
    float x0 = -off - tw; while (x0 > g_vx0) x0 -= tw - 1;      // from the window's left edge (wider than 16:9: past 0)
    for (float x = x0; x < g_vx1 + tw; x += tw - 1) S.rt->DrawBitmap(b, D2D1::RectF(x, y, x + tw, y + h), op, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &src);
}
void draw_background() {
    UiEl *ce = ui_find("bg.color", true); ce->kinds |= UK_COL;
    ui_clear(c4(ui_col(ce, BG)));                         // [bg.color] color= : the background colour
    UiEl *e = ui_begin("bg.pattern", W / 2, H / 2, UK_IMG);
    ID2D1Bitmap *sq = ui_bmp(e, S.squid);
    if (sq) {                                            // the squid pattern, tilted, drifting
        D2D1_MATRIX_3X2_F old; S.rt->GetTransform(&old);
        S.rt->SetTransform(D2D1::Matrix3x2F::Rotation(-14, D2D1::Point2F(W / 2, H / 2)) * old);
        /* the rows are staggered by half a step, so the pattern only repeats after (-4, +2) steps along the drift (x -1, y +0.5):
         * wrapping every step (as before) jumped the grid half a step down: the visible cut back to the start (user 2026-12-27) */
        float step = 150, off = fmodf((float)fmod(S.t * 14.0, 4.0 * step), 4 * step), th = 96; ui_aspect(e, sq, 96, &th);
        for (int r = -8; r < 10; r++) for (int c = -4; c < 18; c++) {
            float x = c * step + (r & 1) * step / 2 - off, y = r * step + off * 0.5f;
            S.rt->DrawBitmap(sq, D2D1::RectF(x, y, x + 96, y + th), sq == S.squid ? 1 : 0.06f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
        S.rt->SetTransform(old);
    }
    ui_end();
}
void draw_footer_band(const char *id) {                  // the pink zigzag band at the bottom
    UiEl *e = ui_begin(id, W / 2, H - 20, UK_IMG);
    ID2D1Bitmap *b = ui_bmp(e, S.band_p);
    draw_band(b, H - 100, 160, -30, 1);
    /* the band picture ends in a zigzag 60 px below the screen: in a window taller than 16:9 (or with the band moved up)
     * that edge showed as a black bottom. Fill solid ink from inside the band's solid middle down past the window */
    if (b == S.band_p && b) { S.br->SetColor(c4(PINK)); S.rt->FillRectangle(D2D1::RectF(g_vx0 - 10, H - 30, g_vx1 + 10, g_vy1 + 400), S.br); }      // from H - 30: the picture's dark lower outline starts near H - 17
    ui_end();
}
void draw_bands() {                                      // over the list, so cards scroll under them
    UiEl *be = ui_begin("saves.header_band", W / 2, 14, UK_IMG);
    ID2D1Bitmap *hb = ui_bmp(be, S.band_y);
    draw_band(hb, -96, 220, 40, 1);                      // header: yellow zigzag band
    if (hb == S.band_y && hb) { S.br->SetColor(c4(YELLOW)); S.rt->FillRectangle(D2D1::RectF(g_vx0 - 10, g_vy0 - 400, g_vx1 + 10, 6), S.br); }      // and above it, up past the window
    ui_end();
    UiEl *te = ui_begin("saves.title", W / 2, 34, UK_TEXT | UK_COL);
    const char *title = ui_text(te, "CHOOSE A SAVE FILE");
    D2D1_MATRIX_3X2_F old; S.rt->GetTransform(&old);
    S.rt->SetTransform(D2D1::Matrix3x2F::Rotation(-2.0f, D2D1::Point2F(W / 2, 50)) * old);
    for (int k = 0; k < 8; k++)                         /* dark outline, then white */
        text(title, 3.0f * cosf(k * 0.785f), -18 + 3.0f * sinf(k * 0.785f) + 2, W, AL_C, true, 44, D2D1::ColorF(0.10f, 0.05f, 0.15f, 1));
    text(title, 0, -18, W, AL_C, true, 44, ui_c4(te, D2D1::ColorF(1, 1, 1, 1)));
    S.rt->SetTransform(old);
    ui_end();
    draw_footer_band("saves.footer_band");
}

/* text with a dark outline (stays readable on any ink) */
void otext(const char *s, float x, float y, float w, int al, bool bold, float size, D2D1_COLOR_F col) {
    float o = size > 26 ? 2.5f : 1.8f;
    for (int k = 0; k < 8; k++) text(s, x + o * cosf(k * 0.785f), y + o * sinf(k * 0.785f) + 1, w, al, bold, size, D2D1::ColorF(0.05f, 0.02f, 0.08f, 0.85f * col.a));
    text(s, x, y, w, al, bold, size, col);
}
/* text centred on (cx, cy) by its ink (DirectWrite overhangs), not its line box: the game fonts sit low in theirs */
void ctext(const char *u8, float cx, float cy, bool bold, float size, D2D1_COLOR_F col, bool outline = false, bool left = false) {      // left: cx = the ink's left edge
    WCHAR s[160]; MultiByteToWideChar(CP_UTF8, 0, u8, -1, s, 160);
    IDWriteTextFormat *f = fmt(bold, size); IDWriteTextLayout *l = NULL;
    if (!f) return;
    f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    const float LW = 2000, LH = size * 2;
    if (FAILED(S.dw->CreateTextLayout(s, (UINT32)wcslen(s), f, LW, LH, &l))) return;
    DWRITE_OVERHANG_METRICS ov = {}; l->GetOverhangMetrics(&ov);
    float x0 = -ov.left, x1 = LW + ov.right, y0 = -ov.top, y1 = LH + ov.bottom;
    float ox = left ? cx - x0 : cx - (x0 + x1) / 2, oy = cy - (y0 + y1) / 2;
    if (outline) {
        float o = size > 26 ? 2.5f : 1.8f; S.br->SetColor(D2D1::ColorF(0.05f, 0.02f, 0.08f, 0.85f * col.a));
        for (int k = 0; k < 8; k++) S.rt->DrawTextLayout(D2D1::Point2F(ox + o * cosf(k * 0.785f), oy + o * sinf(k * 0.785f) + 1), l, S.br);
    }
    S.br->SetColor(col); S.rt->DrawTextLayout(D2D1::Point2F(ox, oy), l, S.br);
    rel(l);
}
float tw(const char *s, bool bold, float size) { WCHAR w[96]; MultiByteToWideChar(CP_UTF8, 0, s, -1, w, 96); return text_w(w, bold, size); }
/* one tracker: icon + value; returns the x after it */
/* Kenney input prompts (M003) by name, made on first use (g_picon above) */
ID2D1Bitmap *make_icon(int set, const char *name, int *w);
ID2D1Bitmap *picon(int set, const char *name) {
    for (int i = 0; i < g_npicon; i++) if (g_picon[i].set == set && !strcmp(g_picon[i].name, name)) return g_picon[i].b;
    if (g_npicon >= 32 || !input_glyph_ready()) return NULL;
    PIcon &p = g_picon[g_npicon++]; p.set = set; snprintf(p.name, sizeof p.name, "%s", name); p.b = make_icon(set, name, NULL);
    return p.b;
}
/* one hint: the icons for the input in use (comma-separated Kenney names), then the label; returns the x after it */
float prompt(const char *kbm, const char *pad, const char *label, float x, float cy, float h, float size, D2D1_COLOR_F col) {
    char names[96]; snprintf(names, sizeof names, "%s", S.pad ? pad : kbm);
    for (char *t = strtok(names, ","); t; t = strtok(NULL, ",")) {
        ID2D1Bitmap *b = picon(S.pad ? GLYPH_XBOX : GLYPH_KBM, t); if (!b) continue;
        D2D1_SIZE_F z = b->GetSize(); float w = h * z.width / z.height;
        S.rt->DrawBitmap(b, D2D1::RectF(x, cy - h / 2, x + w, cy + h / 2), col.a, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR); x += w + 2;
    }
    if (label && label[0]) { ctext(label, x + 4, cy, true, size, col, true, true); x += 4 + tw(label, true, size); }
    return x + 22;
}
float tracker(ID2D1Bitmap *ic, const char *v, const char *total, float x, float cy, float a) {
    const float isz = 38;
    if (ic) { D2D1_SIZE_F z = ic->GetSize(); float w = isz * z.width / z.height; S.rt->DrawBitmap(ic, D2D1::RectF(x, cy - isz / 2, x + w, cy + isz / 2), a, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR); x += w + 6; }
    char s[48]; snprintf(s, sizeof s, "%s%s%s", v[0] ? v : "?", total ? "/" : "", total ? total : "");
    otext(s, x, cy - 17, 200, AL_L, true, 24, D2D1::ColorF(1, 1, 1, (v[0] ? 1.0f : 0.55f) * a));
    return x + tw(s, true, 24) + 22;
}
/* a mode's row: its badge, then its trackers */
void mode_row(const Slot &s, bool metro, float x, float cy, float a) {
    const float bw = 170;                                // badge column
    if (metro) {
        if (S.oct_logo) { D2D1_SIZE_F z = S.oct_logo->GetSize(); float h = 50, w = z.width * h / z.height; if (w > bw) { h *= bw / w; w = bw; }
                          S.rt->DrawBitmap(S.oct_logo, D2D1::RectF(x, cy - h / 2, x + w, cy + h / 2), a, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR); }
        else otext("Octo Expansion", x, cy - 13, bw, AL_L, true, 20, D2D1::ColorF(1, 1, 1, a));
        float tx = x + bw + 14;
        tx = tracker(S.tram, s.stat[ST_STATIONS], "80", tx, cy, a);
        if (s.stat[ST_OPEN][0]) { char op[32]; snprintf(op, sizeof op, "%s open", s.stat[ST_OPEN]); otext(op, tx - 16, cy - 12, 120, AL_L, false, 17, D2D1::ColorF(1, 1, 1, 0.8f * a)); tx += tw(op, false, 17) + 8; }      // stations unlocked
        tx = tracker(S.cake, s.stat[ST_CAKES], "80", tx, cy, a);
        tracker(S.thang, s.stat[ST_THANGS], "4", tx, cy, a);
        /* CQ points (the currency) left out, like power eggs */
    } else {
        if (S.glyph[GL_AGENT]) S.rt->DrawBitmap(S.glyph[GL_AGENT], D2D1::RectF(x + 2, cy - 15, x + 40, cy + 23), a, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        otext("OCTO", x + 44, cy - 20, bw, AL_L, true, 17, D2D1::ColorF(1, 0.62f, 0.22f, a));
        otext("CANYON", x + 44, cy - 3, bw, AL_L, true, 17, D2D1::ColorF(1, 0.62f, 0.22f, a));
        float tx = x + bw + 14;
        /* totals from the game's maps (Map/*_Msn.szs, MapInfo): a sunken scroll (Obj_AncientDocument) in each of the 27 levels;
         * a zapfish and a sardinium (Obj_WeaponBuffDocument) in all 32 stages, bosses included */
        float ty = cy + 4;                              /* level with the badge, which sits low */
        tx = tracker(S.glyph[GL_ZAPFISH], s.stat[ST_ZAPFISH], "32", tx, ty, a);
        tx = tracker(S.glyph[GL_SCROLL], s.stat[ST_SCROLLS], "32", tx, ty, a);
        tracker(S.glyph[GL_SARDINIUM], s.stat[ST_SARDINIUM], "41", tx, ty, a);     /* 27 levels + 5 hubs; 36 hidden + 5 boss bonuses. Power eggs left out: no room */
    }
}

/* ------------------------------------------------------------------ completion (user 2026-12-10)
 * Ribbons on the save card: orange = Hero Mode beaten, purple = Octo Expansion beaten; a star in the middle = that mode at
 * 100 % (every weapon used, every collectible). The visualizer lists the parts. Hero Mode beaten = the last boss (105)
 * cleared. 100 %: all 32 levels + bosses cleared with each of the 9 weapons (best time per weapon set), 32 scrolls,
 * 41 sardinium (totals from the maps; ?). Octo Expansion: the escape's clear is NOT mapped yet (beaten unknown: no
 * ribbon until a clear shows the field); thangs only from summary.txt (no save field yet). */
const Col ORANGE = {1.00f, 0.55f, 0.08f}, PURPLE = {0.62f, 0.22f, 0.95f};
struct Comp { const char *lab[4]; int done[4], tot[4]; bool known[4]; int n; bool beaten, beaten_known; };
int g_fake_ribbons;                                      // test aid SPLAT_PICKER_RIBBONS=1 (shots): both modes beaten, 2 = and at 100 %
void comp_fake(Comp &c) { if (!g_fake_ribbons) return; c.beaten = c.beaten_known = true; if (g_fake_ribbons == 2) for (int i = 0; i < c.n; i++) { c.known[i] = true; c.done[i] = c.tot[i]; } }
Comp comp_hero(const Slot &s) {
    Comp c = {}; c.n = 4;
    int lv = 0, wc = 0; for (int k = 0; k < 32; k++) { if (s.lv_state[k] == 3) lv++; for (int w = 0; w < 9; w++) if (s.lv_best[k][w] >= 0) wc++; }
    c.lab[0] = "Levels + bosses"; c.done[0] = lv; c.tot[0] = 32; c.known[0] = s.prog;
    c.lab[1] = "Weapon clears"; c.done[1] = wc; c.tot[1] = 32 * 9; c.known[1] = s.prog;
    c.lab[2] = "Sunken scrolls"; c.done[2] = atoi(s.stat[ST_SCROLLS]); c.tot[2] = 32; c.known[2] = s.stat[ST_SCROLLS][0] != 0;
    c.lab[3] = "Sardinium"; c.done[3] = atoi(s.stat[ST_SARDINIUM]); c.tot[3] = 41; c.known[3] = s.stat[ST_SARDINIUM][0] != 0;
    c.beaten_known = s.prog; c.beaten = s.prog && s.lv_state[31] == 3;
    comp_fake(c); return c;
}
Comp comp_octo(const Slot &s) {
    Comp c = {}; c.n = 3;
    c.lab[0] = "Stations cleared"; c.done[0] = atoi(s.stat[ST_STATIONS]); c.tot[0] = 80; c.known[0] = s.stat[ST_STATIONS][0] != 0;
    c.lab[1] = "Mem cakes"; c.done[1] = atoi(s.stat[ST_CAKES]); c.tot[1] = 80; c.known[1] = s.stat[ST_CAKES][0] != 0;
    c.lab[2] = "Thangs"; c.done[2] = atoi(s.stat[ST_THANGS]); c.tot[2] = 4; c.known[2] = s.stat[ST_THANGS][0] != 0;
    c.beaten_known = false; c.beaten = false;           // the escape's clear: not mapped yet
    comp_fake(c); return c;
}
float comp_frac(const Comp &c) { int d = 0, t = 0; for (int i = 0; i < c.n; i++) { t += c.tot[i]; d += c.known[i] ? (c.done[i] < c.tot[i] ? c.done[i] : c.tot[i]) : 0; } return t ? (float)d / t : 0; }
bool comp_full(const Comp &c) { for (int i = 0; i < c.n; i++) if (!c.known[i] || c.done[i] < c.tot[i]) return false; return true; }
/* a rosette: two tails, a scalloped disc, an inner disc; a star in the middle at 100 %; dim = not earned yet */
void ribbon(float cx, float cy, float r, Col col, bool star, bool dim) {
    float a = dim ? 0.22f : 1.0f;
    ID2D1PathGeometry *g = NULL; ID2D1GeometrySink *k = NULL;
    for (int side = -1; side <= 1; side += 2) {          // the tails
        if (FAILED(S.fac->CreatePathGeometry(&g)) || FAILED(g->Open(&k))) { rel(g); return; }
        float x0 = cx + side * r * 0.15f, x1 = cx + side * r * 0.85f;
        k->BeginFigure(D2D1::Point2F(x0 - side * r * 0.25f, cy), D2D1_FIGURE_BEGIN_FILLED);
        k->AddLine(D2D1::Point2F(x0 + side * r * 0.35f, cy));
        k->AddLine(D2D1::Point2F(x1, cy + r * 1.75f)); k->AddLine(D2D1::Point2F((x0 + x1) / 2, cy + r * 1.45f)); k->AddLine(D2D1::Point2F(x0 - side * r * 0.1f, cy + r * 1.75f));
        k->EndFigure(D2D1_FIGURE_END_CLOSED); k->Close();
        S.br->SetColor(c4(dark(col, 0.72f), a)); S.rt->FillGeometry(g, S.br);
        rel(k); rel(g);
    }
    S.br->SetColor(D2D1::ColorF(0.05f, 0.02f, 0.08f, 0.8f * a)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 1.5f, cy + 2.5f), r * 1.02f, r * 1.02f), S.br);
    S.br->SetColor(c4(col, a));
    for (int i = 0; i < 12; i++) { float t = i * 0.5236f; S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + r * 0.82f * cosf(t), cy + r * 0.82f * sinf(t)), r * 0.24f, r * 0.24f), S.br); }
    S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.86f, r * 0.86f), S.br);
    S.br->SetColor(c4({col.r * 0.6f + 0.4f, col.g * 0.6f + 0.4f, col.b * 0.6f + 0.4f}, a)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.6f, r * 0.6f), S.br);
    S.br->SetColor(c4(col, a)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.5f, r * 0.5f), S.br);
    if (star && !dim && SUCCEEDED(S.fac->CreatePathGeometry(&g)) && SUCCEEDED(g->Open(&k))) {      // a 5-point star
        for (int i = 0; i < 10; i++) { float t = -1.5708f + i * 0.6283f, rr = (i & 1) ? r * 0.2f : r * 0.47f; D2D1_POINT_2F p = D2D1::Point2F(cx + rr * cosf(t), cy + rr * sinf(t)); if (!i) k->BeginFigure(p, D2D1_FIGURE_BEGIN_FILLED); else k->AddLine(p); }
        k->EndFigure(D2D1_FIGURE_END_CLOSED); k->Close();
        S.br->SetColor(c4(YELLOW)); S.rt->FillGeometry(g, S.br);
        S.br->SetColor(D2D1::ColorF(0.10f, 0.05f, 0.15f, 1)); S.rt->DrawGeometry(g, S.br, 1.5f);
    }
    rel(k); rel(g);
}

/* the selected card's "Details" button (opens the visualizer), on the divider between its two mode rows; screen coords */
bool details_rect(int i, float *x0, float *y0, float *x1, float *y1) {
    if (i != S.sel || g_slot[i].is_new || S.sel_anim[i] < 0.5f || S.naming) return false;
    float x = LIST_X, y = card_y(i), h = card_h(i), sc = 1 + 0.03f * S.sel_anim[i], cx = x + CARD_W / 2, cy = y + h / 2;
    float body_r = x + CARD_W - 70, a = body_r - 170, b = y + 133, c = body_r - 18, d = y + 161;
    ui_map("saves.card.details", body_r - 94, y + 147, &a, &b); ui_map("saves.card.details", body_r - 94, y + 147, &c, &d);
    *x0 = cx + (a - cx) * sc; *y0 = cy + (b - cy) * sc; *x1 = cx + (c - cx) * sc; *y1 = cy + (d - cy) * sc;
    ui_map("saves.card", cx, cy, x0, y0); ui_map("saves.card", cx, cy, x1, y1);
    return true;
}
const bool SHOW_PLAYER_LEVEL = false;                   // the save cards' and the Continue card's "Lv.": back with the offline battles
void draw_card(int i) {
    Slot &s = g_slot[i];
    float x = LIST_X, y = card_y(i), h = card_h(i), sel = S.sel_anim[i];
    if (y + h < list_top() - 60 || y > LIST_BOT + 60) return;
    float sc = 1 + 0.03f * sel, cx = x + CARD_W / 2, cy = y + h / 2;
    /* layout elements (shared by every card): saves.card / saves.new = the card itself, its parts below it */
    UiEl *ce = ui_begin(s.is_new ? "saves.new" : "saves.card", cx, cy, s.is_new ? UK_COL : 0);
    D2D1_MATRIX_3X2_F old; S.rt->GetTransform(&old);
    S.rt->SetTransform(D2D1::Matrix3x2F::Scale(sc, sc, D2D1::Point2F(cx, cy)) * old);
    Col ink = s.is_new ? ui_col(ce, Col{0.17f, 0.13f, 0.23f}) : card_col(s);
    float body_r = x + CARD_W - 70;                      // the right end melts into a splat
    D2D1_ROUNDED_RECT rr = {D2D1::RectF(x, y, body_r, y + h), 18, 18};
    S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.45f));
    D2D1_ROUNDED_RECT sh = rr; sh.rect.left += 7; sh.rect.top += 9; sh.rect.right += 7; sh.rect.bottom += 9; S.rt->FillRoundedRectangle(sh, S.br);
    if (!s.is_new) { UiEl *e = ui_begin("saves.card.splat", body_r + 4, cy); bitmap(i < 64 ? S.splash[i] : NULL, body_r + 4, cy, h * 0.95f + 40, h * 0.85f + 30, s.tilt * 6); ui_end(); }
    S.br->SetColor(c4(ink)); S.rt->FillRoundedRectangle(rr, S.br);
    if (sel > 0.01f) { S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.55f * sel)); S.rt->DrawRoundedRectangle(rr, S.br, 3); }
    float bob = sel * 3 * sinf((float)S.t * 3.0f);
    if (s.is_new) {
        {   UiEl *e = ui_begin("saves.new.plus", x - 4, y + H_NEW / 2, UK_IMG);
            ID2D1Bitmap *ub = ui_user_bmp(e);
            if (ub) { float pw = 110, ph = 110; ui_aspect(e, ub, pw, &ph); bitmap(ub, x - 4, y + H_NEW / 2 + bob, pw, ph); }
            else {
                /* the plus sits on the splat's ink, not its picture's middle (user 2026-12-27: it was off); both bob together */
                float ox = 0, oy = 0; if (g_art.nsplash) ink_centre(g_art.splash[s.splash], 130, 130, s.tilt * 8, &ox, &oy);
                bitmap(i < 64 ? S.splash[i] : NULL, x - 4 - ox, y + H_NEW / 2 - oy + bob, 130, 130, s.tilt * 8);
                float px = x - 4, py = y + H_NEW / 2 + bob;              /* a plus, drawn (the font's "+" sits oddly) */
                S.br->SetColor(D2D1::ColorF(0.10f, 0.05f, 0.15f, 1));
                S.rt->FillRoundedRectangle({D2D1::RectF(px - 26, py - 8, px + 26, py + 8), 4, 4}, S.br);
                S.rt->FillRoundedRectangle({D2D1::RectF(px - 8, py - 26, px + 8, py + 26), 4, 4}, S.br);
            }
            ui_end(); }
        {   UiEl *e = ui_begin("saves.new.title", x + 70, y + 18, UK_TEXT | UK_COL);
            otext(ui_text(e, "NEW SAVE"), x + 70, y - 2, 400, AL_L, true, 34, ui_c4(e, D2D1::ColorF(1, 1, 1, 1))); ui_end(); }
        if (S.naming && S.sel == i) {
            UiEl *e = ui_begin("saves.new.name_box", x + 70, y + 83, UK_TEXT);
            D2D1_ROUNDED_RECT box = {D2D1::RectF(x + 70, y + 62, x + 470, y + 104), 10, 10};
            S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.5f)); S.rt->FillRoundedRectangle(box, S.br);
            S.br->SetColor(D2D1::ColorF(1, 1, 1, 1)); S.rt->DrawRoundedRectangle(box, S.br, 2);
            char shown[64]; snprintf(shown, sizeof shown, "%s%s", S.newname, fmodf((float)S.t, 1.0f) < 0.55f ? "_" : " ");
            text(shown, x + 84, y + 52, 380, AL_L, true, 24, D2D1::ColorF(1, 1, 1, 1));      // centred in the box (was 7 px low)
            otext(ui_text(e, "Letters, digits, - and _"), x + 486, y + 70, 260, AL_L, false, 16, D2D1::ColorF(1, 1, 1, 0.9f));
            ui_end();
        } else { UiEl *e = ui_begin("saves.new.hint", x + 70, y + 58, UK_TEXT | UK_COL);
            otext(ui_text(e, "Start a new game in a new slot"), x + 70, y + 46, 500, AL_L, false, 20, ui_c4(e, D2D1::ColorF(1, 1, 1, 0.9f))); ui_end(); }
    } else {
        /* the save book, over the left edge */
        {   float bs = H_BASE * 0.95f, bh = bs;
            UiEl *e = ui_begin("saves.card.book", x - 8, y + H_BASE / 2, UK_IMG);
            ID2D1Bitmap *b = ui_bmp(e, S.cover); ui_aspect(e, b, bs, &bh);
            bitmap(b, x - 8, y + H_BASE / 2 + bob, bs, bh, -6 + s.tilt * 0.5f);
            ui_end(); }
        float tx = x + 84;
        {   UiEl *e = ui_begin("saves.card.name", tx, y + 18, UK_COL);
            otext(s.title, tx, y - 8, 420, AL_L, true, 38, ui_c4(e, D2D1::ColorF(1, 1, 1, 1))); ui_end(); }
        /* the hero weapons, top right: locked ones blacked out */
        const float ws = 48, wx0 = body_r - 12 - 9 * (ws + 2);
        ui_begin("saves.card.weapons", wx0 + 9 * (ws + 2) / 2, y + 12 + ws / 2);
        for (int k = 0; k < 9; k++) {
            const char *wf = s.stat[ST_WEAPONS];
            bool on = s.prog ? s.wlv[k] >= 0 : wf[0] ? (k < (int)strlen(wf) && wf[k] == '1') : (k == 0 && s.has_save);      // unlocked = has a weapon level
            ID2D1Bitmap *b = on ? S.weapon[k] : S.weapon_off[k];
            if (b) S.rt->DrawBitmap(b, D2D1::RectF(wx0 + k * (ws + 2), y + 12, wx0 + k * (ws + 2) + ws, y + 12 + ws), 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
        ui_end();
        {   /* the completion ribbons: only those earned (orange Hero Mode, purple Octo Expansion; star = 100 %) */
            /* closed card: pinned to the save book like medals; opened: in the free space under the book (user 2026-12-27),
             * a little bigger, side by side under the book's middle */
            Comp ch = comp_hero(s), co = comp_octo(s);
            int nr = (ch.beaten ? 1 : 0) + (co.beaten ? 1 : 0);
            float k = sel, r = 17 + 4 * k, gap = 38 + 10 * k, bx = x - 8;
            float rx = (x + 14) + ((bx - (nr > 1 ? gap / 2 : 0)) - (x + 14)) * k, ry = (y + 98) + 70 * k + bob;
            ui_begin("saves.card.ribbons", x + 33, y + 98);
            if (ch.beaten) { ribbon(rx, ry, r, ORANGE, comp_full(ch), false); rx += gap; }
            if (co.beaten) ribbon(rx, ry + 3 * (1 - k), r, PURPLE, comp_full(co), false);
            ui_end();
        }
        /* the player level stays hidden until the offline battles come (user 2026-12-27: it is a battle level, not mapped yet) */
        float dx0 = tx;
        if (SHOW_PLAYER_LEVEL) {
            char lv[48]; snprintf(lv, sizeof lv, "Lv. %s", s.stat[ST_LEVEL][0] ? s.stat[ST_LEVEL] : "?");
            UiEl *e = ui_begin("saves.card.level", tx, y + 60, UK_COL);
            otext(lv, tx, y + 44, 200, AL_L, true, 24, ui_c4(e, D2D1::ColorF(1, 1, 1, 1))); ui_end();
            dx0 = tx + tw(lv, true, 24) + 22;
        }
        {   UiEl *e = ui_begin("saves.card.date", dx0, y + 60, UK_COL);
            otext(s.when, dx0, y + 49, 400, AL_L, false, 17, ui_c4(e, D2D1::ColorF(1, 1, 1, 0.75f))); ui_end(); }
        bool metro_last = !_stricmp(s.stat[ST_LAST], "metro");
        ui_begin("saves.card.mode_row", tx, y + 102);
        mode_row(s, metro_last, tx, y + 102, 1);
        ui_end();
        if (sel > 0.02f) {                               // opened: the other mode too
            float a = sel * sel;
            ui_begin("saves.card.divider", (tx + body_r - 182) / 2, y + 147);
            S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.22f * a));
            S.rt->DrawLine(D2D1::Point2F(tx, y + 147), D2D1::Point2F(body_r - 182, y + 147), S.br, 2);
            ui_end();
            {   /* Details: the visualizer (records, metro map, 100 %, start in...) */
                UiEl *e = ui_begin("saves.card.details", body_r - 94, y + 147, UK_TEXT);
                D2D1_ROUNDED_RECT dr = D2D1::RoundedRect(D2D1::RectF(body_r - 170, y + 133, body_r - 18, y + 161), 14, 14);
                S.br->SetColor(D2D1::ColorF(0.05f, 0.03f, 0.08f, 0.55f * a)); S.rt->FillRoundedRectangle(dr, S.br);
                S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.6f * a)); S.rt->DrawRoundedRectangle(dr, S.br, 2);
                prompt("mouse_right", "xbox_button_color_x", ui_text(e, "Details"), body_r - 158, y + 147, 24, 18, D2D1::ColorF(1, 1, 1, a));
                ui_end();
            }
            ui_begin("saves.card.mode_row2", tx, y + 184);
            S.rt->PushAxisAlignedClip(D2D1::RectF(x, y, body_r + 40, y + h), D2D1_ANTIALIAS_MODE_ALIASED);
            mode_row(s, !metro_last, tx, y + 184, a);
            S.rt->PopAxisAlignedClip();
            ui_end();
        }
    }
    S.rt->SetTransform(old);
    ui_end();
}

void shd_footer_text(char *o, size_t n); bool shd_running();      // the shader panel (below)
void draw_footer() {
    if (S.panel) return;                                 // Options / Mods have their own prompts
    const char *lab[4] = {"Choose", "Play", "New save", "Back"};
    if (S.naming) { lab[1] = "Create"; lab[3] = "Cancel"; }
    if (S.screen == 0) { lab[1] = "Select"; lab[3] = "Quit"; }
    float x = 70, y = H - 72;
    if (S.screen == 1) {                                 // the name, bottom right (its own element)
        UiEl *e = ui_begin("saves.footer_name", W - 160, y + 10, UK_TEXT | UK_COL);
        text(ui_text(e, "Splat2nRecomp"), W - 260, y - 2, 200, AL_R, false, 18, ui_c4(e, D2D1::ColorF(1, 1, 1, 0.75f)));
        ui_end();
    }
    ui_begin(S.screen == 0 ? "main.footer" : "saves.footer", 70, y + 16);
    for (int i = 0; i < 4; i++) {
        if ((S.naming || S.screen == 0) && i == 2) continue;
        ID2D1Bitmap *ic = S.icons[(S.pad ? 4 : 0) + i];
        if (ic) { D2D1_SIZE_F z = ic->GetSize(); float h = 40, w = z.width * h / z.height; S.rt->DrawBitmap(ic, D2D1::RectF(x, y - 4, x + w, y - 4 + h), 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR); x += w + 8; }
        WCHAR wl[32]; MultiByteToWideChar(CP_UTF8, 0, lab[i], -1, wl, 32);
        text(lab[i], x, y - 10, 300, AL_L, true, 24, D2D1::ColorF(1, 1, 1, 1), true);
        x += text_w(wl, true, 24) + 44;
    }
    if (!S.naming && S.screen == 1) prompt("mouse_right,keyboard_k", "xbox_button_color_x", "Details", x - 20, y + 16, 40, 24, D2D1::ColorF(1, 1, 1, 1));      // icons drawn like the others: y - 4 .. y + 36
    ui_end();
    if (S.msg[0] && S.t < S.msg_until) text(S.msg, 0, LIST_BOT - 6, W, AL_C, true, 20, c4(YELLOW), true);
}

void say(const char *m);
// ------------------------------------------------------------------ the shader panel (2026-12-08)
/* H / pad View: compile shaders in the background while this screen is open (user 2026-12-07: "compile shaders in the
 * launcher / save menu as a background process, choosing shader groups, stop / resume"). The builder is this exe again
 * (host_main.c, SPLAT_SHADER_BUILDER=<mask>): hidden window, the Vulkan device, no game; it reports through a shared
 * block (runtime/shader_builder.h). Starting a save stops it (it saves the cache first); next time it goes on from there.
 * Settings and the at-rest numbers live in the cache folder (shader_panel.txt, shader_groups.txt from the builder). */
struct Shd {
    HANDLE map = NULL, proc = NULL; SbShared *sb = NULL; char shm[64] = "";
    int groups = 3, autorun = 0, first = 1;              // groups: bit 0 drawn before, 1 game start, 2 Hero Mode, 3 Octo Expansion, 4 multiplayer & other modes
    int fdone[SB_NGROUP] = {}, ftot[SB_NGROUP] = {};     // at rest (shader_groups.txt)
    long long wleft[SB_NGROUP] = {-1, -1, -1, -1, -1}, wtot[SB_NGROUP] = {};      // weight left at the last save / whole (shader_totals.txt)
    bool stopping = false, quit_after = false; double stop_at = -1; int last_exit = -1;
    double restart_at = -1; int crashes = 0;             // automatic restarts (memory limit, crash)
    int open = 0, sel = 0;
};
Shd G;
const char *const SH_NAME[SB_NGROUP] = {"Drawn before", "Game start", "Hero Mode", "Octo Expansion", "Multiplayer & Other Gamemodes"};
const char *const SH_DESC[SB_NGROUP] = {"what this PC has already shown: always made first", "menus, Inkopolis Plaza, the tutorial",
                                        "Octo Canyon and its levels", "the Deepsea Metro and its tests",
                                        "battle maps, lobbies, Salmon Run, everything else"};
enum { SH_ROW_AUTO = SB_NGROUP, SH_ROW_FIRST, SH_ROW_GO, SH_ROW_STOP, SH_NROW };
const char *cache_dir() { const char *e = getenv("SSBU_VK_CACHE"); return e && e[0] ? e : "cache/vk"; }
void shd_read_groups() {
    char p[300], ln[96]; snprintf(p, sizeof p, "%s/shader_groups.txt", cache_dir());
    FILE *f = fopen(p, "rb");
    while (f && fgets(ln, sizeof ln, f)) {
        int g, d, t; long long w = -1;
        int n = sscanf(ln, "%d %d %d %lld", &g, &d, &t, &w);
        if (n >= 3 && g >= 0 && g < SB_NGROUP) { G.fdone[g] = d; G.ftot[g] = t; G.wleft[g] = n == 4 ? w : -1; }
    }
    if (f) fclose(f);
    snprintf(p, sizeof p, "%s/shader_totals.txt", cache_dir());      // a group's whole weight (the builder keeps it)
    f = fopen(p, "rb");
    while (f && fgets(ln, sizeof ln, f)) { int g; long long t; if (sscanf(ln, "%d %lld", &g, &t) == 2 && g >= 0 && g < SB_NGROUP) G.wtot[g] = t; }
    if (f) fclose(f);
}
void shd_save_settings() {
    char p[300]; snprintf(p, sizeof p, "%s/shader_panel.txt", cache_dir());
    FILE *f = fopen(p, "wb");
    if (f) { fprintf(f, "groups %d\nauto %d\nfirst %d\n", G.groups, G.autorun, G.first); fclose(f); }
}
bool shd_running() { return G.proc != NULL; }
bool shd_group_done(int g) { return (G.ftot[g] > 0 && G.fdone[g] >= G.ftot[g]) || (G.wtot[g] > 0 && G.wleft[g] == 0); }
bool dlc_added();
bool shd_all_built() { if (shd_running()) return false; for (int g = 0; g < SB_NGROUP; g++) if (!shd_group_done(g) && !(g == 3 && !dlc_added())) return false; return true; }      // no Octo Expansion: nothing to build there
void shd_start() {
    if (shd_running()) return;
    if (!(G.groups & 31)) { say("Tick at least one shader group first"); return; }
    if (!G.map) {
        snprintf(G.shm, sizeof G.shm, "Local\\Splat2nRecomp_Shaders_%lu", GetCurrentProcessId());
        G.map = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(SbShared), G.shm);
        G.sb = G.map ? (SbShared *)MapViewOfFile(G.map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SbShared)) : NULL;
        if (!G.sb) { say("Could not start the shader builder (shared memory)"); return; }
    }
    memset((void *)G.sb, 0, sizeof *G.sb); G.sb->cmd = SB_RUN; G.sb->eta_s = -1;
    CreateDirectoryA("logs", NULL); CreateDirectoryA("logs\\shaders", NULL);
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    MoveFileExA("logs\\shaders\\stdout.txt", "logs\\shaders\\stdout_prev.txt", MOVEFILE_REPLACE_EXISTING);      // the run before stays readable
    HANDLE out = CreateFileA("logs\\shaders\\stdout.txt", GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH);
    char *cmd = _strdup(GetCommandLineA());              // the same arguments (--dll, --elf, ...) as this run
    char m[16]; snprintf(m, sizeof m, "%d", G.groups & 31);
    SetEnvironmentVariableA("SPLAT_SHADER_BUILDER", m); SetEnvironmentVariableA("SPLAT_BLD_SHM", G.shm);
    STARTUPINFOA si = {}; si.cb = sizeof si;
    if (out != INVALID_HANDLE_VALUE) { si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = si.hStdError = out; si.hStdInput = GetStdHandle(STD_INPUT_HANDLE); }
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessA(exe, cmd, NULL, NULL, out != INVALID_HANDLE_VALUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, NULL, NULL, &si, &pi);
    SetEnvironmentVariableA("SPLAT_SHADER_BUILDER", NULL); SetEnvironmentVariableA("SPLAT_BLD_SHM", NULL);
    free(cmd);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (!ok) { say("Could not start the shader builder"); return; }
    CloseHandle(pi.hThread); G.proc = pi.hProcess; G.stopping = false; G.last_exit = -1;
    printf("save picker: shader builder started (pid %lu, groups %d; log logs\\shaders\\stdout.txt)\n", pi.dwProcessId, G.groups & 31);
}
void shd_stop() { if (shd_running() && G.sb && !G.stopping) { G.sb->cmd = SB_STOP; G.stopping = true; G.stop_at = S.t; } }
void shd_toggle_pause() { if (shd_running() && G.sb && !G.stopping) G.sb->cmd = G.sb->cmd == SB_PAUSE ? SB_RUN : SB_PAUSE; }
void shd_poll() {
    if (!G.proc && G.restart_at > 0 && S.t >= G.restart_at) { G.restart_at = -1; if (S.chosen_at < 0 && !G.quit_after) shd_start(); }      // overnight: back to work
    if (!G.proc) return;
    if (G.stopping && S.t - G.stop_at > 180) TerminateProcess(G.proc, 9);      // a save that hangs: 3 minutes, then it goes (the lists are written only after a save)
    if (WaitForSingleObject(G.proc, 0) != WAIT_OBJECT_0) return;
    DWORD code = 0; GetExitCodeProcess(G.proc, &code); CloseHandle(G.proc); G.proc = NULL;
    G.last_exit = (int)code;
    shd_read_groups();
    /* 2026-12-08, unattended overnight runs: code 4 = it reached its memory limit and saved (restart at once); any other
     * end that was not asked for = a crash (what it saved before is kept): restarted too, at most 5 crashes in a row */
    if (!G.stopping && code == 4) { G.restart_at = S.t + 2; say("Shader builder: restarting (memory)"); }
    else if (!G.stopping && code != 0 && code != 3 && ++G.crashes <= 5) { G.restart_at = S.t + 5; say("The shader builder stopped: starting it again"); printf("save picker: shader builder ended with code %lu: restart %d of 5\n", code, G.crashes); }
    else if (!G.stopping) say(code == 0 ? "Shaders ready" : code == 3 ? "No shader store yet: start the game once" : "The shader builder keeps stopping (see logs\\shaders\\stdout.txt)");
    if (code == 0) G.crashes = 0;
    G.stopping = false;
}
void shd_init(bool may_run) {
    char p[300], ln[96]; snprintf(p, sizeof p, "%s/shader_panel.txt", cache_dir());
    FILE *f = fopen(p, "rb");
    while (f && fgets(ln, sizeof ln, f)) { int v; if (sscanf(ln, "groups %d", &v) == 1) G.groups = v & 31; else if (sscanf(ln, "auto %d", &v) == 1) G.autorun = v; else if (sscanf(ln, "first %d", &v) == 1) G.first = v; }
    if (f) fclose(f);
    shd_read_groups();
    bool left = false;
    for (int g = 0; g < SB_NGROUP; g++) if ((G.groups >> g & 1) && !shd_group_done(g)) left = true;
    if (G.autorun && left && may_run) shd_start();
}
float shd_frac(int g, bool *known) {                     // progress of a group: weight done of its whole (earlier runs too), else containers
    *known = true;
    if (G.sb && shd_running() && G.sb->wt_total[g] > 0) { double d = (double)G.sb->wt_done[g] / (double)G.sb->wt_total[g]; return d > 1 ? 1.0f : (float)d; }
    if (!shd_running() && G.wtot[g] > 0 && G.wleft[g] >= 0) { double d = 1.0 - (double)G.wleft[g] / (double)G.wtot[g]; return d < 0 ? 0.0f : d > 1 ? 1.0f : (float)d; }
    int t = G.sb && shd_running() ? G.sb->files_total[g] : G.ftot[g], d = G.sb && shd_running() ? G.sb->files_done[g] : G.fdone[g];
    if (t <= 0) { *known = false; return 0; }
    return (float)d / (float)t;
}
void fmt_time(int s, char *o, size_t n) { if (s < 0) snprintf(o, n, "estimating..."); else if (s < 90) snprintf(o, n, "under 2 min left"); else if (s < 5400) snprintf(o, n, "about %d min left", (s + 30) / 60); else snprintf(o, n, "about %.1f h left", s / 3600.0); }
const char *shd_state_word() {
    if (!shd_running()) return G.last_exit == 0 ? "ready" : "idle";
    if (G.stopping) return "saving";
    switch (G.sb ? G.sb->state : 0) { case SB_READING: case SB_PLANNING: case SB_STARTING: return "starting"; case SB_PAUSED: return "paused"; case SB_SAVING: return "saving"; default: return "working"; }
}
/* the footer's short status: "H: Shaders 34% (about 12 min left)" */
void shd_footer_text(char *o, size_t n) {
    if (!shd_running()) { snprintf(o, n, "%s: Shaders", S.pad ? "View" : "H"); return; }
    LONG64 d = 0, t = 0; for (int g = 0; g < SB_NGROUP; g++) { d += G.sb->wt_done[g]; t += G.sb->wt_total[g]; }
    char tl[40]; fmt_time(G.sb->eta_s, tl, sizeof tl);
    if (t > 0) snprintf(o, n, "%s: Shaders %d%% %s(%s)", S.pad ? "View" : "H", (int)(100.0 * d / t), G.sb->state == SB_PAUSED ? "paused " : "", tl);
    else snprintf(o, n, "%s: Shaders (%s)", S.pad ? "View" : "H", shd_state_word());
}
const float SP_X = 230, SP_Y = 36, SP_W = 820, SP_H = 640, SP_ROW0 = 118, SP_GROW = 54, SP_OROW = 40;      // text draws ~0.9 x its size below its y (the game fonts' leading)
float shd_row_y(int r) { return r < SB_NGROUP ? SP_Y + SP_ROW0 + r * SP_GROW : r < SH_ROW_GO ? SP_Y + SP_ROW0 + SB_NGROUP * SP_GROW + 6 + (r - SB_NGROUP) * SP_OROW : SP_Y + SP_ROW0 + SB_NGROUP * SP_GROW + 6 + 2 * SP_OROW + 10; }
float shd_row_h(int r) { return r < SB_NGROUP ? SP_GROW - 6 : r < SH_ROW_GO ? SP_OROW - 6 : 50; }
void shd_row_x(int r, float *x0, float *x1) {
    if (r == SH_ROW_GO) { *x0 = SP_X + 30; *x1 = SP_X + 280; }
    else if (r == SH_ROW_STOP) { *x0 = SP_X + 300; *x1 = SP_X + 500; }
    else { *x0 = SP_X + 20; *x1 = SP_X + SP_W - 20; }
}
bool shd_row_live(int r) { return r != SH_ROW_STOP || shd_running(); }
int shd_row_at(float x, float y) {
    ui_unmap("shaders.rows", SP_X + SP_W / 2, SP_Y + SP_H / 2, &x, &y);
    for (int r = 0; r < SH_NROW; r++) { float x0, x1; shd_row_x(r, &x0, &x1); if (shd_row_live(r) && x >= x0 && x <= x1 && y >= shd_row_y(r) && y <= shd_row_y(r) + shd_row_h(r)) return r; }
    return -1;
}
void shd_activate(int r) {
    if (r < SB_NGROUP) {
        if (shd_running()) { say("Stop the builder to change the groups"); return; }
        G.groups ^= 1 << r; shd_save_settings(); return;
    }
    if (r == SH_ROW_AUTO) { G.autorun ^= 1; shd_save_settings(); if (G.autorun && !shd_running()) shd_start(); return; }      // ticked: starts now too (user 2026-12-08)
    if (r == SH_ROW_FIRST) { G.first ^= 1; shd_save_settings(); return; }
    if (r == SH_ROW_GO) { if (!shd_running()) shd_start(); else shd_toggle_pause(); return; }
    if (r == SH_ROW_STOP) shd_stop();
}
void shd_move(int d) { do G.sel = (G.sel + d + SH_NROW) % SH_NROW; while (!shd_row_live(G.sel)); }
void draw_shaders() {
    S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.6f)); S.rt->FillRectangle(D2D1::RectF(0, 0, W, H), S.br);
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(SP_X, SP_Y, SP_X + SP_W, SP_Y + SP_H), 18, 18);
    {   UiEl *e = ui_begin("shaders.panel", SP_X + SP_W / 2, SP_Y + SP_H / 2, UK_COL);
        S.br->SetColor(ui_c4(e, c4(BG, 0.97f))); S.rt->FillRoundedRectangle(rr, S.br);
        S.br->SetColor(c4(YELLOW)); S.rt->DrawRoundedRectangle(rr, S.br, 3); ui_end(); }
    {   UiEl *e = ui_begin("shaders.title", SP_X + 30, SP_Y + 14, UK_TEXT | UK_COL);
        otext(ui_text(e, "SHADERS"), SP_X + 30, SP_Y - 8, 400, AL_L, true, 36, ui_c4(e, c4(YELLOW))); ui_end(); }
    char st[64]; snprintf(st, sizeof st, "Builder: %s", shd_state_word());
    ui_begin("shaders.state", SP_X + SP_W - 30, SP_Y + 20);
    text(st, SP_X + SP_W - 330, SP_Y + 4, 300, AL_R, true, 20, D2D1::ColorF(1, 1, 1, 0.85f));
    ui_end();
    ui_begin("shaders.warning", SP_X + SP_W / 2, SP_Y + 84);
    {   /* the warning (user 2026-12-10): the best experience needs EVERY group built before play; louder while building */
        bool all = shd_all_built();
        bool ticked_all = (G.groups & 31) == 31, run = shd_running();
        float pulse = run ? 0.75f + 0.25f * sinf((float)S.t * 4.0f) : 1.0f;
        D2D1_ROUNDED_RECT wb = D2D1::RoundedRect(D2D1::RectF(SP_X + 24, SP_Y + 52, SP_X + SP_W - 24, SP_Y + 116), 12, 12);
        S.br->SetColor(all ? D2D1::ColorF(0.17f, 0.85f, 0.83f, 0.14f) : c4(YELLOW, 0.13f * pulse)); S.rt->FillRoundedRectangle(wb, S.br);
        S.br->SetColor(all ? D2D1::ColorF(0.17f, 0.85f, 0.83f, 0.8f) : c4(YELLOW, pulse)); S.rt->DrawRoundedRectangle(wb, S.br, 2.5f);
        float ix = SP_X + 54, iy = SP_Y + 84;               // a warning sign, drawn
        if (!all) {
            ID2D1PathGeometry *tri = NULL; ID2D1GeometrySink *gs = NULL;
            if (SUCCEEDED(S.fac->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&gs))) {
                gs->BeginFigure(D2D1::Point2F(ix, iy - 20), D2D1_FIGURE_BEGIN_FILLED);
                gs->AddLine(D2D1::Point2F(ix + 22, iy + 18)); gs->AddLine(D2D1::Point2F(ix - 22, iy + 18));
                gs->EndFigure(D2D1_FIGURE_END_CLOSED); gs->Close();
                S.br->SetColor(c4(YELLOW, pulse)); S.rt->FillGeometry(tri, S.br);
            }
            rel(gs); rel(tri);
            ctext("!", ix, iy + 4, true, 26, D2D1::ColorF(0.10f, 0.05f, 0.15f, 1));
        } else ctext("OK", ix, iy, true, 22, D2D1::ColorF(0.17f, 0.85f, 0.83f, 1));
        const char *l1 = all ? "Every shader group is built: the best experience. Enjoy!"
                       : run ? "Building... for the best experience, let it finish ALL groups first."
                             : "For the best experience, build ALL shader groups before you play.";
        const char *l2 = all ? "New shaders made during play are added to the cache by themselves."
                       : !ticked_all ? "Tick every group below. Shaders that are not built yet compile during play: stutter and short freezes."
                                     : "Shaders that are not built yet compile during play: stutter and short freezes. Starting a save pauses it.";
        ctext(l1, SP_X + 88, iy - 11, true, 19, all ? D2D1::ColorF(1, 1, 1, 1) : c4(YELLOW), true, true);      // the pair centred in the box (user 2026-12-27)
        ctext(l2, SP_X + 88, iy + 13, false, 15, D2D1::ColorF(1, 1, 1, 0.85f), false, true);
    }
    ui_end();
    ui_begin("shaders.rows", SP_X + SP_W / 2, SP_Y + SP_H / 2);
    for (int r = 0; r < SH_NROW; r++) {
        if (!shd_row_live(r)) continue;
        float x0, x1, y = shd_row_y(r), h = shd_row_h(r); shd_row_x(r, &x0, &x1);
        bool on = r == G.sel;
        if (r >= SH_ROW_GO) {                            // the buttons
            S.br->SetColor(on ? c4(PINK) : D2D1::ColorF(1, 1, 1, 0.12f));
            S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x0, y, x1, y + h), 12, 12), S.br);
            const char *lab = r == SH_ROW_STOP ? (G.stopping ? "SAVING..." : "STOP") : !shd_running() ? "START" : G.sb && G.sb->cmd == SB_PAUSE ? "RESUME" : "PAUSE";
            ctext(lab, (x0 + x1) / 2, y + h / 2, true, 26, D2D1::ColorF(1, 1, 1, 1), true);
            continue;
        }
        if (on) { S.br->SetColor(c4(PINK, 0.55f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x0, y, x1, y + h), 10, 10), S.br); }
        bool ticked = r < SB_NGROUP ? (G.groups >> r & 1) != 0 : r == SH_ROW_AUTO ? G.autorun != 0 : G.first != 0;
        float bs = 24, bx = x0 + 16, by = y + (h - bs) / 2;      // the check box
        S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.9f)); S.rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, by, bx + bs, by + bs), 5, 5), S.br, 2.5f);
        if (ticked) { S.br->SetColor(c4(YELLOW)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx + 5, by + 5, bx + bs - 5, by + bs - 5), 3, 3), S.br); }
        if (r < SB_NGROUP) {
            float dim = ticked ? 1.0f : 0.55f;
            float ns = 22; while (ns > 15 && tw(SH_NAME[r], true, ns) > SP_X + 470 - 14 - (bx + 40)) ns -= 1;      // a long name shrinks to clear its bar
            ctext(SH_NAME[r], bx + 40, y + h / 2 - 9, true, ns, D2D1::ColorF(1, 1, 1, dim), true, true);      // name + description centred as a pair
            ctext(SH_DESC[r], bx + 40, y + h / 2 + 13, false, 15, D2D1::ColorF(1, 1, 1, 0.7f * dim), false, true);
            bool known; float k = shd_frac(r, &known);
            float px0 = SP_X + 470, px1 = SP_X + SP_W - 140, py = y + h / 2 - 8;      // the bar
            S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.15f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px0, py, px1, py + 16), 8, 8), S.br);
            if (known && k > 0) { S.br->SetColor(c4(k >= 1 ? YELLOW : INKS[1], dim)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px0, py, px0 + (px1 - px0) * k, py + 16), 8, 8), S.br); }
            char pc[32];
            bool done = shd_running() ? (G.sb->wt_total[r] > 0 && G.sb->wt_done[r] >= G.sb->wt_total[r]) || (G.sb->files_total[r] > 0 && G.sb->files_done[r] >= G.sb->files_total[r]) : shd_group_done(r);
            if (r == 3 && !dlc_added()) snprintf(pc, sizeof pc, "not installed");      // 2026-12-30: no Octo Expansion data: nothing to make
            else if (done) snprintf(pc, sizeof pc, "done");
            else if (!known) snprintf(pc, sizeof pc, "not yet");
            else snprintf(pc, sizeof pc, "%d%%", (int)(k * 100));
            ctext(pc, px1 + 12, y + h / 2, true, 20, D2D1::ColorF(1, 1, 1, dim), false, true);
        } else {
            const char *lab = r == SH_ROW_AUTO ? "Start automatically when this screen opens" : "Wait screen at the first game start (off: at its loading screens)";
            ctext(lab, bx + 40, y + h / 2, true, 19, D2D1::ColorF(1, 1, 1, 0.95f), false, true);
        }
    }
    ui_end();
    float ly = shd_row_y(SH_ROW_GO) + 54;                // the builder's own lines
    ui_begin("shaders.status", SP_X + SP_W / 2, ly + 20);
    if (shd_running() && G.sb) {
        char a[200], tl[40]; fmt_time(G.sb->eta_s, tl, sizeof tl);
        snprintf(a, sizeof a, "%s  |  %s  |  %lld parts made  |  %.1f GB", G.sb->line[0] ? G.sb->line : "Starting", tl, (long long)G.sb->stages, G.sb->mem_mb / 1024.0);
        text(a, SP_X + 30, ly, SP_W - 60, AL_L, false, 16, D2D1::ColorF(1, 1, 1, 0.85f));
        for (int i = 0; i < G.sb->nbig && i < 3; i++) {
            snprintf(a, sizeof a, "LARGE %d KB  %d %%  %d:%02d", G.sb->big_kb[i], G.sb->big_pct[i], G.sb->big_s[i] / 60, G.sb->big_s[i] % 60);      // the seconds keep moving when the estimate runs out
            text(a, SP_X + 30 + i * 250, ly + 22, 240, AL_L, true, 15, c4(YELLOW, 0.9f));
        }
    } else text(G.last_exit == 0 ? "All chosen groups are ready." : "Not running. START compiles the ticked groups; you can pause, or start a save at any time.", SP_X + 30, ly, SP_W - 60, AL_L, false, 16, D2D1::ColorF(1, 1, 1, 0.75f));
    ui_end();
    ui_begin("shaders.footer", SP_X + SP_W / 2, SP_Y + SP_H - 30);
    text(S.pad ? "A: tick / press    B or View: close" : "Enter: tick / press    Esc or H: close", SP_X, SP_Y + SP_H - 40, SP_W, AL_C, false, 16, D2D1::ColorF(1, 1, 1, 0.6f));
    ui_end();
}
/* starting a save or closing the screen while the builder runs: it saves the cache and stops first */
void draw_shd_saving() {
    S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.75f)); S.rt->FillRectangle(D2D1::RectF(0, 0, W, H), S.br);
    otext("SAVING SHADERS...", 0, H / 2 - 40, W, AL_C, true, 40, c4(YELLOW));
    char a[96]; snprintf(a, sizeof a, "keeping what was made so far (%d s)", (int)(S.t - G.stop_at));
    text(a, 0, H / 2 + 14, W, AL_C, false, 20, D2D1::ColorF(1, 1, 1, 0.85f));
}

// ------------------------------------------------------------------ the main menu (launcher, user 2026-12-10)
/* A main menu with the Splat2nRecomp logo and, below it, in this order: Continue (the save played last), Save Files (the cards),
 * Shaders (the panel above), Options, Mods, Exit. */
enum { MM_CONT, MM_SAVES, MM_SHD, MM_OPT, MM_MODS, MM_EXIT, MM_N };
const char *const MM_LAB[MM_N] = {"Continue", "Save Files", "Shaders", "Options", "Mods", "Exit"};
const float MM_W = 470, MM_X = (W - 470) / 2, MM_Y0 = 262, MM_ROW = 56, MM_H = 46;
bool g_nosaves_test = false;                                 // SPLAT_PICKER_NOSAVES=1: the menu as if there were no saves (test shots, editor)
int new_slot() { for (int i = 0; i < g_nslot; i++) if (g_slot[i].is_new) return i; return -1; }
int latest_slot() { if (g_nosaves_test) return -1; for (int i = 0; i < g_nslot; i++) if (g_slot[i].has_save && !g_slot[i].is_new) return i; return -1; }      // slots are sorted newest first
#ifdef RECOMP_RELEASE      /* release build (RELEASE_PLAN.md): the first release is the main game: no Mods row, no Campaign Kettle */
enum { V_NBTN = 0 };      /* the visualizer's start buttons: removed (user 2026-12-27); the start code stays for later */
#else
enum { V_NBTN = 0 };
#endif
#define MM_HIDE_MODS ui_release_look()                  /* the release; or SPLAT_UI_RELEASE=1: the editor's look of it */
bool mm_hidden(int i) { return i == MM_MODS && MM_HIDE_MODS; }
bool mm_live(int i) { return !mm_hidden(i); }             // Continue is "Start a New Save" when there is no save
float mm_y(int i) { return MM_Y0 + (i - (MM_HIDE_MODS && i > MM_MODS ? 1 : 0)) * MM_ROW + (MM_HIDE_MODS ? MM_ROW / 2 : 0); }
const char *const MM_ID[MM_N] = {"main.btn.continue", "main.btn.saves", "main.btn.shaders", "main.btn.options", "main.btn.mods", "main.btn.exit"};
/* the main menu's layout (v2): Continue = a wide card, the other buttons a row under it */
int mm_row(int *row) { int n = 0; for (int i = 0; i < MM_N; i++) if (i != MM_CONT && !mm_hidden(i)) row[n++] = i; return n; }
void mm_rect(int i, float *x0, float *y0, float *x1, float *y1) {
    if (i == MM_CONT) { *x0 = 214; *x1 = 1066; *y0 = 262; *y1 = 396; return; }
    int row[MM_N], n = mm_row(row), k = 0; while (k < n && row[k] != i) k++;
    const float bw = 200, gap = 24, by = 432, bh = 60, bx = (W - (n * bw + (n - 1) * gap)) / 2;
    *x0 = bx + k * (bw + gap); *x1 = *x0 + bw; *y0 = by; *y1 = by + bh;
}
int mm_at(float x, float y) {
    for (int i = 0; i < MM_N; i++) {
        if (!mm_live(i)) continue;
        float x0, y0, x1, y1; mm_rect(i, &x0, &y0, &x1, &y1);
        float ux = x, uy = y; ui_unmap(i == MM_CONT ? "main.continue_card" : MM_ID[i], (x0 + x1) / 2, (y0 + y1) / 2, &ux, &uy);      // as the layout moved it
        if (ux >= x0 - 8 && ux <= x1 + 8 && uy >= y0 - 6 && uy <= y1 + 6) return i;
    }
    return -1;
}
void mm_move(int d) { do S.main_sel = (S.main_sel + d + MM_N) % MM_N; while (!mm_live(S.main_sel)); }
/* arrows / d-pad / stick: up and down between the card and the row, left and right along the row */
int g_mm_row_last = MM_SAVES;
void mm_nav(int dx, int dy) {
    int row[MM_N], n = mm_row(row), k = 0; while (k < n && row[k] != S.main_sel) k++;
    if (S.main_sel == MM_CONT) { if (dy > 0 || dx) S.main_sel = mm_live(g_mm_row_last) ? g_mm_row_last : row[0]; return; }
    if (dy < 0) { if (mm_live(MM_CONT)) { g_mm_row_last = S.main_sel; S.main_sel = MM_CONT; } return; }
    if (dx && n) { k += dx; if (k < 0) k = 0; if (k >= n) k = n - 1; S.main_sel = row[k]; g_mm_row_last = S.main_sel; }
}
void draw_logo() {
    float cx = W / 2, cy = 128;
    for (int i = 0; i < 3; i++) {                        // ink behind the logo
        static const float dx[3] = {-250, 230, 10}, dy[3] = {10, -8, 30}, sz[3] = {250, 230, 300}, rot[3] = {-20, 35, 160};
        static const char *const id[3] = {"main.logo_ink_left", "main.logo_ink_right", "main.logo_ink_back"};
        UiEl *e = ui_begin(id[i], cx + dx[i], cy + dy[i], UK_IMG);
        ID2D1Bitmap *b = ui_bmp(e, S.logo_ink[i]); float bw = sz[i] * 1.5f, bh = sz[i]; ui_aspect(e, b, bw, &bh);
        bitmap(b, cx + dx[i], cy + dy[i], bw, bh, rot[i] + 4 * sinf((float)S.t * 0.8f + i), i == 2 ? 0.35f : 0.9f);
        ui_end();
    }
    UiEl *le = ui_begin("main.logo", cx, cy, UK_IMG);
    if (ID2D1Bitmap *ub = ui_user_bmp(le)) {             // the player's own logo picture in place of the drawn one
        float lw = 560, lh = 160; ui_aspect(le, ub, lw, &lh);
        bitmap(ub, cx, cy - 20, lw, lh);
        ui_end();
        UiEl *se = ui_begin("main.subtitle", W / 2, cy + 104, UK_TEXT | UK_COL);
        otext(ui_text(se, "Splatoon 2 on PC  -  single player"), 0, cy + 92, W, AL_C, false, 20, ui_c4(se, D2D1::ColorF(1, 1, 1, 0.8f)));
        ui_end();
        return;
    }
    D2D1_MATRIX_3X2_F old; S.rt->GetTransform(&old);
    S.rt->SetTransform(D2D1::Matrix3x2F::Rotation(-4.0f, D2D1::Point2F(cx, cy)) * old);
    const float fs = 104;
    const char *part[3] = {"SPLAT", "2", "PC"};
    D2D1_COLOR_F pc[3] = {D2D1::ColorF(1, 1, 1, 1), c4(YELLOW), c4(INKS[1])};
    float w[3], tot = 0; for (int i = 0; i < 3; i++) { w[i] = tw(part[i], true, fs); tot += w[i]; }
    float x = cx - tot / 2, y = cy - fs * 1.05f;
    for (int i = 0; i < 3; i++) {
        float bob = i == 1 ? 5 * sinf((float)S.t * 2.2f) : 0;
        for (int k = 0; k < 12; k++) text(part[i], x + 5.0f * cosf(k * 0.5236f), y + bob + 5.0f * sinf(k * 0.5236f) + 3, w[i] + 20, AL_L, true, fs, D2D1::ColorF(0.10f, 0.05f, 0.15f, 1));
        text(part[i], x, y + bob, w[i] + 20, AL_L, true, fs, pc[i]);
        x += w[i];
    }
    S.rt->SetTransform(old);
    ui_end();
    UiEl *se = ui_begin("main.subtitle", W / 2, cy + 104, UK_TEXT | UK_COL);
    otext(ui_text(se, "Splatoon 2 on PC  -  single player"), 0, cy + 92, W, AL_C, false, 20, ui_c4(se, D2D1::ColorF(1, 1, 1, 0.8f)));
    ui_end();
}
/* The main menu (UI rework v2, user 2026-12-27: "I love it!"): Continue as
 * a big card of the latest save (its ink, its book, name, level, last played), the other buttons as a row of ink buttons. */
/* 2026-12-30 (user): a BIG note on the main menu while the shaders are not all built: without them the game stutters
 * and stops for a moment the first time it shows something. Click (or A on the Shaders button) opens the Shaders screen. */
const float SB_X0 = 214, SB_X1 = 1066, SB_Y0 = 212, SB_Y1 = 280;      // between the logo and the Continue card, as wide as the card
bool shader_banner_live() { return !shd_all_built() || getenv("SPLAT_PICKER_BANNER"); }      // (the env: a test shot on a PC with every shader built)
bool shader_banner_at(float x, float y) {
    if (!shader_banner_live()) return false;
    float ux = x, uy = y; ui_unmap("main.shader_banner", (SB_X0 + SB_X1) / 2, (SB_Y0 + SB_Y1) / 2, &ux, &uy);
    return ux >= SB_X0 && ux <= SB_X1 && uy >= SB_Y0 && uy <= SB_Y1;
}
void draw_shader_banner() {
    if (!shader_banner_live()) return;
    float cx = (SB_X0 + SB_X1) / 2, cy = (SB_Y0 + SB_Y1) / 2;
    UiEl *e = ui_begin("main.shader_banner", cx, cy, UK_TEXT | UK_COL);
    bool run = shd_running();
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(SB_X0, SB_Y0, SB_X1, SB_Y1), 18, 18);
    D2D1_ROUNDED_RECT sh = rr; sh.rect.left += 5; sh.rect.top += 6; sh.rect.right += 5; sh.rect.bottom += 6;
    S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.45f)); S.rt->FillRoundedRectangle(sh, S.br);
    Col bg = ui_col(e, run ? Col{0.17f, 0.13f, 0.23f} : YELLOW);
    S.br->SetColor(c4(bg)); S.rt->FillRoundedRectangle(rr, S.br);
    D2D1_COLOR_F fg = run ? D2D1::ColorF(1, 1, 1, 1) : D2D1::ColorF(0.10f, 0.05f, 0.15f, 1);
    if (run) {
        char f[160]; shd_footer_text(f, sizeof f);
        const char *p = strchr(f, ':'); p = p ? p + 2 : f;
        ctext(ui_text(e, "Building the shaders"), cx, cy - 13, true, 24, fg, false);
        char l2[200]; snprintf(l2, sizeof l2, "%s. You can play now, but expect stutters until it is done.", p);
        float ts = 17; while (ts > 12 && tw(l2, false, ts) > SB_X1 - SB_X0 - 40) ts -= 0.5f;
        ctext(l2, cx, cy + 15, false, ts, D2D1::ColorF(1, 1, 1, 0.8f), false);
    } else {
        ctext(ui_text(e, "Build the shaders before you play!"), cx, cy - 13, true, 26, fg, false);
        const char *l2 = "Without them the game stutters and freezes the first time it shows something new. Open Shaders and press START.";
        float ts = 17; while (ts > 12 && tw(l2, false, ts) > SB_X1 - SB_X0 - 40) ts -= 0.5f;
        ctext(l2, cx, cy + 16, false, ts, D2D1::ColorF(0.10f, 0.05f, 0.15f, 0.85f), false);
    }
    ui_end();
}
void draw_main() {
    {   D2D1_MATRIX_3X2_F old; S.rt->GetTransform(&old);      // the logo a little smaller and higher: the card is the star
        S.rt->SetTransform(D2D1::Matrix3x2F::Scale(0.86f, 0.86f, D2D1::Point2F(W / 2, 128)) * D2D1::Matrix3x2F::Translation(0, -14) * old);
        draw_logo(); S.rt->SetTransform(old); }
    int ls = latest_slot();
    {   /* the Continue card */
        float a = S.mm_anim[MM_CONT], x0, y0, x1, y1; mm_rect(MM_CONT, &x0, &y0, &x1, &y1); float cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
        UiEl *e = ui_begin("main.continue_card", cx, cy, UK_TEXT);
        D2D1_MATRIX_3X2_F old; S.rt->GetTransform(&old);
        float sc = 1 + 0.03f * a, bob = a * 3 * sinf((float)S.t * 3.0f);
        S.rt->SetTransform(D2D1::Matrix3x2F::Rotation(-1.2f, D2D1::Point2F(cx, cy)) * D2D1::Matrix3x2F::Scale(sc, sc, D2D1::Point2F(cx, cy)) * old);
        Col ink = ls >= 0 ? card_col(g_slot[ls]) : Col{0.17f, 0.13f, 0.23f};
        int ns = new_slot();
        D2D1_ROUNDED_RECT rr = {D2D1::RectF(x0, y0, x1, y1), 24, 24};
        D2D1_ROUNDED_RECT sh = rr; sh.rect.left += 7; sh.rect.top += 9; sh.rect.right += 7; sh.rect.bottom += 9;
        S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.45f)); S.rt->FillRoundedRectangle(sh, S.br);
        if (ls >= 0 && ls < 64) bitmap(S.splash[ls], x1 + 6, cy, 200, 170, g_slot[ls].tilt * 6);      // the save's own splat at the right end
        S.br->SetColor(c4(ink)); S.rt->FillRoundedRectangle(rr, S.br);
        if (a > 0.02f) { S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.7f * a)); S.rt->DrawRoundedRectangle(rr, S.br, 3); }
        if (ls >= 0) {
            const Slot &s = g_slot[ls];
            bitmap(S.cover, x0 + 8, cy + bob, 150, 150, -7 + s.tilt * 0.5f);
            const float tx = x0 + 120;
            ctext(ui_text(e, "Continue"), tx, y0 + 42, true, 46, D2D1::ColorF(1, 1, 1, 1), true, true);
            ctext(s.title, tx + 2, y0 + 86, true, 26, D2D1::ColorF(1, 1, 1, 0.95f), true, true);
            float ix = tx + 2;
            if (SHOW_PLAYER_LEVEL && s.stat[ST_LEVEL][0]) { char lv[32]; snprintf(lv, sizeof lv, "Lv. %s", s.stat[ST_LEVEL]); ctext(lv, ix, y0 + 114, true, 19, D2D1::ColorF(1, 1, 1, 0.9f), true, true); ix += tw(lv, true, 19) + 18; }
            ctext(s.when, ix, y0 + 114, false, 17, D2D1::ColorF(1, 1, 1, 0.75f), true, true);
            {   /* progress per campaign (user 2026-12-27): its ribbon (faded until earned, star at 100 %) and what is left */
                Comp ch = comp_hero(s), co = comp_octo(s);
                struct { const Comp *c; Col col; const char *name; char left[48]; } row[2] = {{&ch, ORANGE, "Octo Canyon", ""}, {&co, PURPLE, "Octo Expansion", ""}};
                if (!ch.known[0]) snprintf(row[0].left, sizeof row[0].left, "Not started yet");
                else if (ch.done[0] >= ch.tot[0]) snprintf(row[0].left, sizeof row[0].left, comp_full(ch) ? "100 %% done" : "All cleared");
                else snprintf(row[0].left, sizeof row[0].left, "%d level%s left", ch.tot[0] - ch.done[0], ch.tot[0] - ch.done[0] == 1 ? "" : "s");
                if (!co.known[0] || co.done[0] == 0) snprintf(row[1].left, sizeof row[1].left, "Not started yet");
                else if (co.done[0] >= co.tot[0]) snprintf(row[1].left, sizeof row[1].left, comp_full(co) ? "100 %% done" : "All cleared");
                else snprintf(row[1].left, sizeof row[1].left, "%d station%s left", co.tot[0] - co.done[0], co.tot[0] - co.done[0] == 1 ? "" : "s");
                UiEl *pe = ui_begin("main.continue_progress", x1 - 190, cy);
                const float px = x1 - 330;
                S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.18f)); S.rt->DrawLine(D2D1::Point2F(px - 34, y0 + 22), D2D1::Point2F(px - 34, y1 - 22), S.br, 2);
                for (int k = 0; k < 2; k++) {
                    float ry = cy - 28 + k * 54;
                    const Comp &c = *row[k].c;
                    ribbon(px, ry - 6, 15, row[k].col, comp_full(c), !c.beaten);
                    ctext(row[k].name, px + 30, ry - 10, true, 20, D2D1::ColorF(1, 1, 1, 0.95f), true, true);
                    ctext(row[k].left, px + 30, ry + 13, false, 17, D2D1::ColorF(1, 1, 1, 0.75f), true, true);
                }
                ui_end();
            }
        } else {                                         /* no save yet: the card starts a new one (user 2026-12-27) */
            float px = x0 + 70, py = cy + bob, ox = 0, oy = 0;
            if (ns >= 0 && ns < 64) {
                if (g_art.nsplash) ink_centre(g_art.splash[g_slot[ns].splash], 150, 150, g_slot[ns].tilt * 8, &ox, &oy);
                bitmap(S.splash[ns], px - ox, py - oy, 150, 150, g_slot[ns].tilt * 8);
            }
            S.br->SetColor(D2D1::ColorF(0.10f, 0.05f, 0.15f, 1));
            S.rt->FillRoundedRectangle({D2D1::RectF(px - 30, py - 9, px + 30, py + 9), 4, 4}, S.br);
            S.rt->FillRoundedRectangle({D2D1::RectF(px - 9, py - 30, px + 9, py + 30), 4, 4}, S.br);
            UiEl *te = ui_begin("main.new_save_text", x0 + 170, cy, UK_TEXT | UK_COL);
            ctext(ui_text(te, "Start a New Save"), x0 + 170, cy - 16, true, 46, ui_c4(te, D2D1::ColorF(1, 1, 1, 1)), true, true);
            ctext("Pick a name, then jump into Inkopolis", x0 + 172, cy + 30, false, 20, D2D1::ColorF(1, 1, 1, 0.8f), true, true);
            ui_end();
        }
        S.rt->SetTransform(old);
        ui_end();
    }
    /* the other buttons in a row */
    int row[5], n = mm_row(row);
    for (int k = 0; k < n; k++) {
        int i = row[k]; float a = S.mm_anim[i], x0, by, x1, y1; mm_rect(i, &x0, &by, &x1, &y1); float bw = x1 - x0, bh = y1 - by, cx = x0 + bw / 2, cy = by + bh / 2, tilt = (k & 1) ? 2.2f : -1.8f;
        UiEl *e = ui_begin(MM_ID[i], cx, cy, UK_TEXT | UK_COL);
        D2D1_MATRIX_3X2_F old; S.rt->GetTransform(&old);
        float sc = 1 + 0.08f * a;
        S.rt->SetTransform(D2D1::Matrix3x2F::Rotation(tilt * (1 - 0.6f * a), D2D1::Point2F(cx, cy)) * D2D1::Matrix3x2F::Scale(sc, sc, D2D1::Point2F(cx, cy)) * old);
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(x0, by, x0 + bw, by + bh), 26, 26);
        D2D1_ROUNDED_RECT sh = rr; sh.rect.left += 5; sh.rect.top += 7; sh.rect.right += 5; sh.rect.bottom += 7;
        S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.45f)); S.rt->FillRoundedRectangle(sh, S.br);
        Col base = ui_col(e, {0.17f, 0.13f, 0.23f});
        Col c = {base.r + (PINK.r - base.r) * a, base.g + (PINK.g - base.g) * a, base.b + (PINK.b - base.b) * a};
        S.br->SetColor(c4(c, 0.96f)); S.rt->FillRoundedRectangle(rr, S.br);
        if (a > 0.02f) { S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.7f * a)); S.rt->DrawRoundedRectangle(rr, S.br, 3); }
        ctext(ui_text(e, MM_LAB[i]), cx, cy, true, 28, D2D1::ColorF(1, 1, 1, 1), true);
        S.rt->SetTransform(old);
        if (i == MM_SHD) {                               // built or not: a small note under the button
            bool all = shd_all_built();
            otext(shd_running() ? "building..." : all ? "all built" : "not all built!", x0, by + bh + 4, bw, AL_C, true, 17, all && !shd_running() ? D2D1::ColorF(1, 1, 1, 0.7f) : c4(YELLOW));
        }
        ui_end();
    }
    draw_shader_banner();
}
void say(const char *m);
void activate();
void mm_choose(int i) {
    if (!mm_live(i)) return;
    if (i == MM_CONT && latest_slot() < 0) {             // no save: Save Files with the new save's name box open
        int ns = new_slot(); S.screen = 1; if (ns >= 0) { S.sel = ns; S.naming = 1; S.newname[0] = 0; } return;
    }
    switch (i) {
    case MM_CONT: S.sel = latest_slot(); activate(); S.wipe_x = W / 2; S.wipe_y = mm_y(MM_CONT) + MM_H / 2; break;
    case MM_SAVES: S.screen = 1; break;
    case MM_SHD: G.open = 1; if (!shd_row_live(G.sel)) G.sel = 0; break;
    case MM_OPT: S.panel = 1; break;
    case MM_MODS: S.panel = 2; break;
    case MM_EXIT: PostMessageA(S.hwnd, WM_CLOSE, 0, 0); break;
    }
}

/* ------------------------------------------------------------------ the FIRST-RUN WIZARD (user 2026-12-26)
 * Screen 2, shown while the game is not built on this PC (or SPLAT_WIZARD=1). Pages:
 *   WELCOME  what happens, in four steps
 *   FILES    the player's own files: the game (NSP / XCI, or an extracted folder), the 5.5.2 update, Octo Expansion
 *            (optional), prod.keys + title.keys (only for NSP / XCI). Kept in config\setup.ini.
 *   BUILD    runs prepare\splat2nrecomp_prepare.py (extract, check, lift, compile, link, shader data) as a child process
 *            with its "progress" / "step" / "error" lines; resumable: closing stops it, the next start goes on from there
 *   SHADERS  every shader group, through the shader panel's builder (G); "Play now" leaves it building
 *   DONE     -> the main menu (screen 0)
 * Before extraction there is no game art and no game font: plain Windows fonts; once the game data is there the art is
 * loaded again (wz_art_reload) so the later pages and the main menu look like the game. */
enum { WZ_WELCOME, WZ_FILES, WZ_BUILD, WZ_SHADERS, WZ_DONE, WZ_NPAGE };
enum { WF_GAME, WF_UPDATE, WF_DLC, WF_PROD, WF_TITLE, WF_N };
const char *const WF_KEY[WF_N] = {"game", "update", "dlc", "prod_keys", "title_keys"};
const char *const WF_LAB[WF_N] = {"Splatoon 2", "Update 5.5.2", "Octo Expansion", "prod.keys", "title.keys"};
const char *const WP_NAME[8] = {"extract", "check", "elf", "lift", "compile", "link", "shaders", "packs"};
const char *const WP_LAB[8] = {"Unpack your game files", "Check the game version (5.5.2)", "Read the game code", "Translate the game code to C",
                               "Compile the game (the long part)", "Link the game", "Find the game's shaders", "Sort the shaders by game mode"};
struct Wz {
    int page = WZ_WELCOME, sel = 0;
    char file[WF_N][MAX_PATH] = {};
    int game_folder = 0;                                 // the game is an extracted folder (exefs + romfs)
    /* the build (child process) */
    HANDLE proc = NULL, job = NULL, rd = NULL, thr = NULL; CRITICAL_SECTION cs; bool cs_made = false;
    volatile float frac = 0; char line[200] = "", err[400] = "";
    int st[8] = {};                                       // 0 todo, 1 running, 2 done, 3 failed
    int status_only = 0, finished = 0, failed = 0, ready = 0;
    double t_start = -1e9, t_end = -1e9;                // S.t of the build's start / end (-1e9 = none)
    int fake = 0;                                        // screenshots: made-up states
    int dlc_only = 0;                                    // Options > Add Octo Expansion: prepare gets only the DLC (+ keys)
};
Wz Z;
bool g_wz_fake;                                          // screenshots: the made-up paths count as there
bool file_ok(const char *p) { if (g_wz_fake) return true; DWORD a = GetFileAttributesA(p); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
bool dir_ok(const char *p) { DWORD a = GetFileAttributesA(p); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
bool dir_has_files(const char *p) { char q[MAX_PATH + 4]; snprintf(q, sizeof q, "%s\\*", p); WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(q, &fd); bool any = false; if (h != INVALID_HANDLE_VALUE) { do { if (fd.cFileName[0] != '.') any = true; } while (!any && FindNextFileA(h, &fd)); FindClose(h); } return any; }
/* the game is built and its data is there: the same checks as the prepare script's steps */
bool wz_game_ready() {
    return file_ok("build\\splat2\\bin\\splat2_game.dll") && file_ok("dump\\elf\\main.elf") && dir_has_files("dump\\romfs") && file_ok("cache\\vk_containers2\\common.txt");
}
const char *ext_of(const char *p) { const char *d = strrchr(p, '.'), *s = strrchr(p, '\\'); return d && (!s || d > s) ? d : ""; }
const char *base_of(const char *p) { const char *s = strrchr(p, '\\'), *t = strrchr(p, '/'); if (t > s) s = t; return s ? s + 1 : p; }
/* a row's state: 0 missing (needed), 1 fine, 2 not needed / optional and empty, 3 wrong */
bool wz_nup() { return !Z.game_folder && !_stricmp(ext_of(Z.file[WF_GAME]), ".nup"); }      // a .nup: unencrypted, no keys, the update (+ DLC) inside
int wf_state(int i, const char **why) {
    const char *p = Z.file[i]; *why = "";
    bool nup = wz_nup(), nsp = !Z.game_folder && !nup;
    if (nup && (i == WF_PROD || i == WF_TITLE)) { *why = "not needed for a .nup"; return 2; }
    switch (i) {
    case WF_GAME:
        if (!p[0]) { *why = "needed: your NSP / XCI / NUP dump, or a folder with exefs + romfs"; return 0; }
        if (Z.game_folder) { char q[MAX_PATH + 16]; snprintf(q, sizeof q, "%s\\exefs\\main", p); if (!file_ok(q)) { *why = "this folder has no exefs\\main"; return 3; } *why = "extracted folder (with the 5.5.2 update applied)"; return 1; }
        if (!file_ok(p)) { *why = "the file is not there any more"; return 3; }
        if (_stricmp(ext_of(p), ".nsp") && _stricmp(ext_of(p), ".xci") && _stricmp(ext_of(p), ".nup")) { *why = "not an .nsp, .xci or .nup file"; return 3; }
        *why = nup ? ".nup dump (no keys needed)" : "game dump"; return 1;
    case WF_UPDATE:
        if (nup) { *why = "inside your .nup (it must hold the 5.5.2 update)"; return 2; }
        if (!nsp) { *why = "not needed for an extracted folder"; return 2; }
        if (!p[0]) { *why = "needed: the 5.5.2 update (.nsp)"; return 0; }
        if (!file_ok(p) || _stricmp(ext_of(p), ".nsp")) { *why = "not an .nsp file"; return 3; }
        *why = "update"; return 1;
    case WF_DLC:
        if (!p[0]) { *why = nup ? "optional: taken from your .nup when it has it" : "optional, recommended: without it there is no Octo Expansion"; return 2; }
        if (nup) { if (!file_ok(p) || _stricmp(ext_of(p), ".nup")) { *why = "with a .nup game: a .nup (no keys)"; return 3; } *why = "Octo Expansion DLC"; return 1; }
        if (Z.game_folder ? !dir_ok(p) && !file_ok(p) : !file_ok(p) || (_stricmp(ext_of(p), ".nsp") && _stricmp(ext_of(p), ".nup"))) { *why = "not an .nsp or .nup file"; return 3; }
        *why = "Octo Expansion DLC"; return 1;
    case WF_PROD:
        if (!nsp) { *why = "not needed for an extracted folder"; return 2; }
        if (!p[0]) { *why = "needed: your Switch's keys (Lockpick_RCM)"; return 0; }
        if (!file_ok(p)) { *why = "the file is not there any more"; return 3; }
        *why = "keys"; return 1;
    case WF_TITLE:
        if (!nsp || !p[0]) { *why = nsp ? "optional: only if your dump's tickets lack the keys" : "not needed for an extracted folder"; return 2; }
        if (!file_ok(p)) { *why = "the file is not there any more"; return 3; }
        *why = "title keys"; return 1;
    }
    return 2;
}
bool wf_all_ok() { const char *w; for (int i = 0; i < WF_N; i++) { int s = wf_state(i, &w); if (s == 0 || s == 3) return false; } return true; }
void wz_save() {
    CreateDirectoryA("config", NULL);
    FILE *f = fopen("config\\setup.ini", "wb"); if (!f) return;
    fprintf(f, "# Splat2nRecomp first-run setup: your own files (they never leave this PC)\n");
    for (int i = 0; i < WF_N; i++) fprintf(f, "%s=%s\n", WF_KEY[i], Z.file[i]);
    fprintf(f, "game_folder=%d\n", Z.game_folder);
    fclose(f);
}
void wz_load() {
    FILE *f = fopen("config\\setup.ini", "rb");
    char ln[MAX_PATH + 40];
    while (f && fgets(ln, sizeof ln, f)) {
        size_t L = strlen(ln); while (L && (ln[L - 1] == '\n' || ln[L - 1] == '\r')) ln[--L] = 0;
        char *eq = strchr(ln, '='); if (!eq || ln[0] == '#') continue; *eq = 0;
        for (int i = 0; i < WF_N; i++) if (!strcmp(ln, WF_KEY[i])) snprintf(Z.file[i], MAX_PATH, "%s", eq + 1);
        if (!strcmp(ln, "game_folder")) Z.game_folder = atoi(eq + 1);
    }
    if (f) fclose(f);
    const char *up = getenv("USERPROFILE");              // where Lockpick_RCM's keys usually end up
    if (up) {
        char p[MAX_PATH];
        snprintf(p, sizeof p, "%s\\.switch\\prod.keys", up); if (!Z.file[WF_PROD][0] && file_ok(p)) snprintf(Z.file[WF_PROD], MAX_PATH, "%s", p);
        snprintf(p, sizeof p, "%s\\.switch\\title.keys", up); if (!Z.file[WF_TITLE][0] && file_ok(p)) snprintf(Z.file[WF_TITLE], MAX_PATH, "%s", p);
    }
}
/* the Windows file / folder picker */
bool pick_path(bool folder, const wchar_t *title, const wchar_t *filter_name, const wchar_t *filter, char *out) {
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog *d = NULL; bool ok = false;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) {
        DWORD o = 0; d->GetOptions(&o); d->SetOptions(o | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | (folder ? FOS_PICKFOLDERS : 0));
        d->SetTitle(title);
        if (!folder && filter) { COMDLG_FILTERSPEC fs[2] = {{filter_name, filter}, {L"All files", L"*.*"}}; d->SetFileTypes(2, fs); }
        if (SUCCEEDED(d->Show(S.hwnd))) {
            IShellItem *it = NULL; PWSTR w = NULL;
            if (SUCCEEDED(d->GetResult(&it)) && SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &w))) { WideCharToMultiByte(CP_UTF8, 0, w, -1, out, MAX_PATH, NULL, NULL); ok = true; CoTaskMemFree(w); }
            rel(it);
        }
        rel(d);
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return ok;
}
/* the files page's buttons, in order: per row 1-2 buttons, then Back / Build */
enum { WB_GAME_FILE, WB_GAME_DIR, WB_UPDATE, WB_DLC, WB_DLC_CLEAR, WB_PROD, WB_TITLE, WB_BACK, WB_NEXT, WB_N };
const float WZ_X = 110, WZ_Y = 120, WZ_W = 1060, WR_Y0 = 196, WR_H = 70, WB_H = 44;
void wb_rect(int b, float *x0, float *y0, float *x1, float *y1) {
    static const int row[WB_N] = {WF_GAME, WF_GAME, WF_UPDATE, WF_DLC, WF_DLC, WF_PROD, WF_TITLE, -1, -1};
    if (b == WB_BACK || b == WB_NEXT) { *y0 = 604; *y1 = *y0 + 48; *x0 = b == WB_BACK ? WZ_X + 20 : WZ_X + WZ_W - 300; *x1 = *x0 + 280; return; }
    /* the right column: [Choose file...] at x1r-370..x1r-180, the second button (Folder... / Clear) at x1r-160..x1r;
     * rows with one button put it on the right */
    float y = WR_Y0 + row[b] * WR_H + (WR_H - WB_H) / 2, x1r = WZ_X + WZ_W - 30;
    bool second = b == WB_GAME_DIR || b == WB_DLC_CLEAR, has2 = b == WB_GAME_FILE || b == WB_DLC;
    if (second) { *x0 = x1r - 160; *x1 = x1r; }
    else if (has2) { *x0 = x1r - 370; *x1 = x1r - 180; }
    else { *x0 = x1r - 190; *x1 = x1r; }
    *y0 = y; *y1 = y + WB_H;
}
bool wb_live(int b) { return b != WB_DLC_CLEAR || Z.file[WF_DLC][0] != 0; }
/* the other pages: their buttons (centred row near the bottom) */
int wz_nbtn() { switch (Z.page) { case WZ_WELCOME: return 2; case WZ_FILES: return WB_N; case WZ_BUILD: return Z.failed ? 2 : 1; case WZ_SHADERS: return shd_all_built() ? 1 : 2; default: return 1; } }
const char *wz_btn_label(int b) {
    switch (Z.page) {
    case WZ_WELCOME: return b == 0 ? "Start setup" : "Exit";
    case WZ_BUILD: return Z.failed ? (b == 0 ? "Try again" : "Back to your files") : Z.finished ? "Next" : "Stop";
    case WZ_SHADERS: if (b == 1 || shd_all_built()) return shd_all_built() ? "Continue" : "Play now, build later";
        return !shd_running() ? (shd_all_built() ? "Rebuild check" : "Build all shaders") : G.sb && G.sb->cmd == SB_PAUSE ? "Resume" : "Pause";
    default: return "Open the main menu";
    }
}
void wz_btn_rect(int b, float *x0, float *y0, float *x1, float *y1) {
    if (Z.page == WZ_FILES) { wb_rect(b, x0, y0, x1, y1); return; }
    int n = wz_nbtn(); float bw = 330, gap = 30, tot = n * bw + (n - 1) * gap;
    *x0 = (W - tot) / 2 + b * (bw + gap); *x1 = *x0 + bw; *y0 = 602; *y1 = *y0 + 52;
}
/* the wizard page's button layer (layout.ini wizard.<page>.buttons) and the point it scales around */
const char *wz_btn_layer(float *ax, float *ay) {
    static const char *const id[WZ_NPAGE] = {"wizard.welcome.buttons", "wizard.files.buttons", "wizard.build.buttons", "wizard.shaders.buttons", "wizard.done.buttons"};
    *ax = W / 2; *ay = Z.page == WZ_FILES ? H / 2 : 628; return id[Z.page % WZ_NPAGE];
}
int wz_btn_at(float x, float y) { { float ax, ay; const char *ly = wz_btn_layer(&ax, &ay); ui_unmap(ly, ax, ay, &x, &y); } for (int b = 0; b < wz_nbtn(); b++) { float a, c, d, e; if (Z.page == WZ_FILES && !wb_live(b)) continue; wz_btn_rect(b, &a, &c, &d, &e); if (x >= a && x < d && y >= c && y < e) return b; } return -1; }
void wz_move(int d) { int n = wz_nbtn(); for (int k = 0; k < n; k++) { Z.sel = (Z.sel + d + n) % n; if (Z.page != WZ_FILES || wb_live(Z.sel)) break; } }
/* the build: a child process; a thread reads its lines */
const char *find_up(const char *rel, char *out) {      // rel next to the exe or 1..4 folders above it
    char d[MAX_PATH]; GetModuleFileNameA(NULL, d, MAX_PATH);
    for (int up = 0; up <= 4; up++) {
        char *s = strrchr(d, '\\'); if (!s) break; *s = 0;
        snprintf(out, MAX_PATH, "%s\\%s", d, rel);
        if (file_ok(out)) return out;
    }
    return NULL;
}
void wz_line(char *l) {
    EnterCriticalSection(&Z.cs);
    float f; char txt[200];
    if (sscanf(l, "progress %f %199[^\n]", &f, txt) >= 1) { Z.frac = f; if (strchr(l, ' ') && strchr(strchr(l, ' ') + 1, ' ')) snprintf(Z.line, sizeof Z.line, "%s", strchr(strchr(l, ' ') + 1, ' ') + 1); }
    else if (!strncmp(l, "step ", 5)) {
        char nm[32], stv[32];
        if (sscanf(l, "step %31s %31s", nm, stv) == 2) for (int i = 0; i < 8; i++) if (!strcmp(nm, WP_NAME[i]))
            Z.st[i] = !strcmp(stv, "running") ? 1 : !strcmp(stv, "done") || !strcmp(stv, "skipped") ? 2 : !strcmp(stv, "failed") ? 3 : 0;
    } else if (!strncmp(l, "error ", 6)) snprintf(Z.err, sizeof Z.err, "%s", l + 6);
    else if (!strncmp(l, "ready ", 6)) Z.ready = atoi(l + 6);
    LeaveCriticalSection(&Z.cs);
}
DWORD WINAPI wz_reader(void *) {
    char buf[4096], acc[1024]; int n = 0; DWORD got;
    while (ReadFile(Z.rd, buf, sizeof buf, &got, NULL) && got) {
        for (DWORD i = 0; i < got; i++) {
            char c = buf[i];
            if (c == '\n' || n >= (int)sizeof acc - 1) { acc[n] = 0; if (n && acc[n - 1] == '\r') acc[n - 1] = 0; wz_line(acc); n = 0; }
            else acc[n++] = c;
        }
    }
    return 0;
}
bool wz_running() { return Z.proc != NULL; }
void wz_start(bool status_only) {
    if (wz_running()) return;
    if (!Z.cs_made) { InitializeCriticalSection(&Z.cs); Z.cs_made = true; }
    char py[MAX_PATH], script[MAX_PATH], cwd[MAX_PATH];
    if (!find_up("prepare\\splat2nrecomp_prepare.py", script)) { snprintf(Z.err, sizeof Z.err, "prepare\\splat2nrecomp_prepare.py is missing from this install"); Z.failed = 1; return; }
    if (!find_up("python\\python.exe", py)) snprintf(py, sizeof py, "python");      // a release ships the official embeddable Python; a developer PC has its own
    GetCurrentDirectoryA(MAX_PATH, cwd);
    char cmd[8192];
    int k = snprintf(cmd, sizeof cmd, "\"%s\" -u \"%s\" \"--out=%s\"", py, script, cwd);
    if (status_only) k += snprintf(cmd + k, sizeof cmd - k, " --status");
    else {
        static const char *const opt[WF_N] = {"--game", "--update", "--dlc", "--prod-keys", "--title-keys"};
        for (int i = 0; i < WF_N; i++) {
            const char *w; bool pass = Z.dlc_only ? (i == WF_DLC || i == WF_PROD || i == WF_TITLE) && file_ok(Z.file[i]) : wf_state(i, &w) == 1;
            if (Z.file[i][0] && pass) k += snprintf(cmd + k, sizeof cmd - k, " \"%s=%s\"", opt[i], Z.file[i]);
        }
    }
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE wr = NULL;
    if (!CreatePipe(&Z.rd, &wr, &sa, 0)) { snprintf(Z.err, sizeof Z.err, "could not start the build (pipe)"); Z.failed = 1; return; }
    SetHandleInformation(Z.rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si = {}; si.cb = sizeof si; si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = si.hStdError = wr; si.hStdInput = NULL;
    PROCESS_INFORMATION pi = {};
    if (!Z.job) {      /* closing the launcher ends the whole build (python + its clang processes); it goes on from there next time */
        Z.job = CreateJobObjectA(NULL, NULL);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {}; li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (Z.job) SetInformationJobObject(Z.job, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
    BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED | (status_only ? 0 : BELOW_NORMAL_PRIORITY_CLASS), NULL, NULL, &si, &pi);
    CloseHandle(wr);
    if (!ok) { CloseHandle(Z.rd); Z.rd = NULL; snprintf(Z.err, sizeof Z.err, "could not start Python (%s): the install is incomplete", py); Z.failed = 1; return; }
    if (Z.job) AssignProcessToJobObject(Z.job, pi.hProcess);
    ResumeThread(pi.hThread); CloseHandle(pi.hThread);
    Z.proc = pi.hProcess; Z.status_only = status_only; Z.err[0] = 0; Z.failed = 0; Z.finished = 0;
    if (!status_only) { Z.t_start = S.t; Z.t_end = -1e9; Z.frac = 0; snprintf(Z.line, sizeof Z.line, "Starting"); }
    Z.thr = CreateThread(NULL, 0, wz_reader, NULL, 0, NULL);
    printf("save picker: setup %s started: %s\n", status_only ? "status check" : "build", cmd);
}
void wz_stop() { if (wz_running()) TerminateJobObject(Z.job, 1); }
void wz_art_reload();
void wz_poll() {
    if (!Z.proc || WaitForSingleObject(Z.proc, 0) != WAIT_OBJECT_0) return;
    DWORD code = 1; GetExitCodeProcess(Z.proc, &code); CloseHandle(Z.proc); Z.proc = NULL;
    if (Z.thr) { WaitForSingleObject(Z.thr, 2000); CloseHandle(Z.thr); Z.thr = NULL; }
    if (Z.rd) { CloseHandle(Z.rd); Z.rd = NULL; }
    if (Z.status_only) { Z.status_only = 0; return; }
    Z.t_end = S.t;
    if (code == 0 && wz_game_ready()) {
        Z.finished = 1; Z.frac = 1; snprintf(Z.line, sizeof Z.line, "Splat2nRecomp is built");
        wz_art_reload();                                 // the game data is there now: the game's own look
        Z.sel = 0;
    } else {
        Z.failed = 1;
        if (!Z.err[0]) snprintf(Z.err, sizeof Z.err, code == 1 ? "the build stopped (see logs\\prepare\\prepare.log)" : "the build was stopped");
    }
    printf("save picker: setup build ended (exit %lu)%s\n", code, Z.finished ? ": ready" : "");
}
/* everything the art and fonts came from, read again (the extraction just made them) */
void wz_art_reload() {
    auto fp = [](Pix &p) { free(p.p); p = Pix(); };
    fp(g_art.band); fp(g_art.squid); fp(g_art.cover); for (int i = 0; i < g_art.nsplash; i++) fp(g_art.splash[i]);
    for (auto &p : g_art.glyph) fp(p); for (auto &p : g_art.weapon) fp(p); fp(g_art.cake); fp(g_art.thang); fp(g_art.tram); fp(g_art.oct_logo);
    free(g_art.font_bold); free(g_art.font_main);
    g_art = Art(); g_art_done = false;
    load_art();
    for (int i = 0; i < g_nfmt; i++) rel(g_fmt[i].f);
    g_nfmt = 0;
    rel(S.col_bold); rel(S.col_main);
    wcscpy(S.fam_bold, L"Segoe UI Black"); wcscpy(S.fam_main, L"Segoe UI Semibold");
    S.col_bold = font_from_memory(g_art.font_bold, g_art.font_bold_n, S.fam_bold, 64);
    S.col_main = font_from_memory(g_art.font_main, g_art.font_main_n, S.fam_main, 64);
    if (S.rt) { free_resources(); make_resources(); }
}
void wz_go(int page) {
    Z.page = page; Z.sel = 0;
    if (page == WZ_FILES) Z.sel = wf_all_ok() ? WB_NEXT : 0;
    if (page == WZ_SHADERS) { shd_read_groups(); }
    if (page == WZ_DONE && G.open) G.open = 0;
}
void wz_finish() { Z.dlc_only = 0; Z.page = WZ_DONE; S.screen = 0; S.main_sel = 0; if (!mm_live(S.main_sel)) mm_move(1); }
void wz_choose_file(int b) {
    char p[MAX_PATH] = "";
    switch (b) {
    case WB_GAME_FILE: if (pick_path(false, L"Your Splatoon 2 dump", L"Switch game (*.nsp; *.xci; *.nup)", L"*.nsp;*.xci;*.nup", p)) { snprintf(Z.file[WF_GAME], MAX_PATH, "%s", p); Z.game_folder = 0; } break;
    case WB_GAME_DIR: if (pick_path(true, L"A folder with your extracted game (exefs + romfs)", NULL, NULL, p)) { snprintf(Z.file[WF_GAME], MAX_PATH, "%s", p); Z.game_folder = 1; } break;
    case WB_UPDATE: if (pick_path(false, L"The Splatoon 2 5.5.2 update", L"Switch update (*.nsp)", L"*.nsp", p)) snprintf(Z.file[WF_UPDATE], MAX_PATH, "%s", p); break;
    case WB_DLC: if (pick_path(false, L"The Octo Expansion DLC", L"Switch DLC (*.nsp; *.nup)", L"*.nsp;*.nup", p)) snprintf(Z.file[WF_DLC], MAX_PATH, "%s", p); break;
    case WB_DLC_CLEAR: Z.file[WF_DLC][0] = 0; break;
    case WB_PROD: if (pick_path(false, L"Your prod.keys (from Lockpick_RCM)", L"Keys (*.keys)", L"*.keys", p)) snprintf(Z.file[WF_PROD], MAX_PATH, "%s", p); break;
    case WB_TITLE: if (pick_path(false, L"Your title.keys", L"Keys (*.keys)", L"*.keys", p)) snprintf(Z.file[WF_TITLE], MAX_PATH, "%s", p); break;
    }
    wz_save();
}
void wz_activate(int b) {
    if (b < 0 || b >= wz_nbtn()) return;
    switch (Z.page) {
    case WZ_WELCOME: if (b == 0) wz_go(WZ_FILES); else PostMessageA(S.hwnd, WM_CLOSE, 0, 0); break;
    case WZ_FILES:
        if (b == WB_BACK) { wz_go(WZ_WELCOME); break; }
        if (b == WB_NEXT) { if (!wf_all_ok()) { say("Some files are still missing (marked in yellow)"); break; } wz_save(); wz_go(WZ_BUILD); for (int i = 0; i < 8; i++) Z.st[i] = 0; wz_start(false); break; }
        wz_choose_file(b); break;
    case WZ_BUILD:
        if (Z.failed) { if (b == 0) { for (int i = 0; i < 8; i++) if (Z.st[i] == 3) Z.st[i] = 0; wz_start(false); } else wz_go(WZ_FILES); break; }
        if (Z.finished) { wz_go(WZ_SHADERS); break; }
        if (MessageBoxA(S.hwnd, "Stop building now?\n\nWhat is done so far is kept: the next start goes on from there.", "Splat2nRecomp", MB_YESNO | MB_ICONQUESTION) == IDYES) wz_stop();
        break;
    case WZ_SHADERS:
        if (b == 0 && !shd_all_built()) { if (!shd_running()) { G.groups = 31; G.autorun = 1; shd_save_settings(); shd_start(); } else shd_toggle_pause(); }
        else wz_finish();
        break;
    default: wz_finish(); break;
    }
}
void wz_back() {
    printf("save picker: wizard back (page %d)\n", Z.page);
    if (Z.page == WZ_FILES) wz_go(WZ_WELCOME);
    else if (Z.page == WZ_BUILD && !wz_running()) wz_go(WZ_FILES);
    else if (Z.page == WZ_WELCOME) PostMessageA(S.hwnd, WM_CLOSE, 0, 0);
}
/* word-wrapped text */
void wtext(const char *u8, float x, float y, float w, float size, D2D1_COLOR_F col, bool bold = false) {
    WCHAR s[600]; MultiByteToWideChar(CP_UTF8, 0, u8, -1, s, 600);
    IDWriteTextFormat *f = fmt(bold, size); IDWriteTextLayout *l = NULL;
    if (!f || FAILED(S.dw->CreateTextLayout(s, (UINT32)wcslen(s), f, w, 400, &l))) return;
    l->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP); l->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    S.br->SetColor(col); S.rt->DrawTextLayout(D2D1::Point2F(x, y), l, S.br);
    rel(l);
}
/* wrapped text whose ink is centred on cy (one line or several) */
void wtext_c(const char *u8, float x, float cy, float w, float size, D2D1_COLOR_F col, bool bold = false) {
    WCHAR s[600]; MultiByteToWideChar(CP_UTF8, 0, u8, -1, s, 600);
    IDWriteTextFormat *f = fmt(bold, size); IDWriteTextLayout *l = NULL;
    if (!f || FAILED(S.dw->CreateTextLayout(s, (UINT32)wcslen(s), f, w, 400, &l))) return;
    l->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP); l->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    DWRITE_OVERHANG_METRICS ov = {}; l->GetOverhangMetrics(&ov);
    float y0 = -ov.top, y1 = 400 + ov.bottom;
    S.br->SetColor(col); S.rt->DrawTextLayout(D2D1::Point2F(x, cy - (y0 + y1) / 2), l, S.br);
    rel(l);
}
void check_mark(float cx, float cy, float r, D2D1_COLOR_F col);      // (below, the trackers')
void wz_button(int b, const char *lab, bool primary, bool live = true) {
    float x0, y0, x1, y1; wz_btn_rect(b, &x0, &y0, &x1, &y1);
    bool on = b == Z.sel && live;
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(x0, y0, x1, y1), (y1 - y0) / 2, (y1 - y0) / 2);
    S.br->SetColor(on ? c4(PINK) : primary ? c4(dark(PINK, 0.55f)) : D2D1::ColorF(1, 1, 1, 0.12f)); S.rt->FillRoundedRectangle(rr, S.br);
    if (on) { S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.8f)); S.rt->DrawRoundedRectangle(rr, S.br, 2.5f); }
    ctext(lab, (x0 + x1) / 2, (y0 + y1) / 2, true, y1 - y0 > 50 ? 24 : 19, D2D1::ColorF(1, 1, 1, live ? 1.0f : 0.4f), true);
}
void wz_steps_bar() {                                    // the four steps across the top
    static const char *const nm[4] = {"1  Your files", "2  Build the game", "3  Shaders", "4  Play"};
    int cur = Z.page <= WZ_FILES ? 0 : Z.page == WZ_BUILD ? 1 : Z.page == WZ_SHADERS ? 2 : 3;
    if (Z.page == WZ_WELCOME) cur = -1;
    float w = 250, gap = 14, x = (W - (4 * w + 3 * gap)) / 2, y = 64;
    for (int i = 0; i < 4; i++) {
        bool done = i < cur, now = i == cur;
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + 38), 19, 19);
        S.br->SetColor(now ? c4(YELLOW) : done ? c4(INKS[1], 0.85f) : D2D1::ColorF(1, 1, 1, 0.10f)); S.rt->FillRoundedRectangle(rr, S.br);
        ctext(nm[i], x + w / 2, y + 19, true, 19, now ? D2D1::ColorF(0.08f, 0.04f, 0.12f, 1) : D2D1::ColorF(1, 1, 1, done ? 1.0f : 0.6f));
        x += w + gap;
    }
}
void wz_panel(Col ac, const char *id) {
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(WZ_X, WZ_Y, WZ_X + WZ_W, 590), 18, 18);
    UiEl *e = ui_begin(id, WZ_X + WZ_W / 2, (WZ_Y + 590) / 2, UK_COL);
    S.br->SetColor(ui_c4(e, c4(BG, 0.93f))); S.rt->FillRoundedRectangle(rr, S.br);
    S.br->SetColor(c4(ac)); S.rt->DrawRoundedRectangle(rr, S.br, 3);
    ui_end();
}
/* a page's buttons, in its layer */
void wz_buttons_begin() { float ax, ay; const char *ly = wz_btn_layer(&ax, &ay); ui_begin(ly, ax, ay); }
void bar(float x0, float y, float x1, float h, float k, Col c) {
    S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.14f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x0, y, x1, y + h), h / 2, h / 2), S.br);
    if (k > 0) { S.br->SetColor(c4(c)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x0, y, x0 + (x1 - x0) * (k > 1 ? 1 : k), y + h), h / 2, h / 2), S.br); }
}
void draw_wizard() {
    draw_band(S.band_y, -110, 200, 40, 1);
    if (Z.page != WZ_WELCOME) {
        {   UiEl *e = ui_begin("wizard.title", W / 2, 24, UK_TEXT | UK_COL);
            otext(ui_text(e, "FIRST-TIME SETUP"), 0, 4, W, AL_C, true, 34, ui_c4(e, D2D1::ColorF(1, 1, 1, 1))); ui_end(); }
        ui_begin("wizard.steps", W / 2, 83); wz_steps_bar(); ui_end();
    }
    D2D1_COLOR_F w1 = D2D1::ColorF(1, 1, 1, 1), w8 = D2D1::ColorF(1, 1, 1, 0.82f), w6 = D2D1::ColorF(1, 1, 1, 0.6f);
    switch (Z.page) {
    case WZ_WELCOME: {
        D2D1_MATRIX_3X2_F old; S.rt->GetTransform(&old);
        ui_begin("wizard.welcome.logo", W / 2, 140);
        S.rt->GetTransform(&old); S.rt->SetTransform(D2D1::Matrix3x2F::Translation(0, 14) * old); draw_logo(); S.rt->SetTransform(old);
        ui_end();
        float x = 250, y = 296;
        {   UiEl *e = ui_begin("wizard.welcome.headline", W / 2, y - 22, UK_TEXT | UK_COL);
            otext(ui_text(e, "Welcome! Splat2nRecomp turns YOUR copy of Splatoon 2 into a PC game."), 0, y - 40, W, AL_C, true, 24, ui_c4(e, c4(YELLOW))); ui_end(); }
        ui_begin("wizard.welcome.steps", W / 2, y + 4 + 2 * 72);
        static const char *const st[4][2] = {
            {"1  Your files", "Point it to your own dump of the game, its 5.5.2 update and (if you have it) Octo Expansion, plus your Switch's keys."},
            {"2  Build the game", "Your PC turns the game code into a Windows program. About 30-60 minutes, only once. Nothing is downloaded or uploaded."},
            {"3  Shaders", "Builds every shader ahead of time for smooth play. Recommended: it can run while you do something else."},
            {"4  Play", "Then the main menu: your save files, Options, and Continue."}};
        for (int i = 0; i < 4; i++) {
            float yy = y + 4 + i * 72;
            S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.07f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x - 30, yy, W - x + 30, yy + 66), 12, 12), S.br);
            ctext(st[i][0], x - 10, yy + 33, true, 22, c4(i == 0 ? PINK : i == 1 ? INKS[1] : i == 2 ? YELLOW : INKS[4]), true, true);      // centred in the box (user 2026-12-27)
            wtext_c(st[i][1], x + 240, yy + 33, W - 2 * x - 230, 15, w8);
        }
        ui_end();
        wz_buttons_begin(); for (int b = 0; b < 2; b++) wz_button(b, wz_btn_label(b), b == 0); ui_end();
        break; }
    case WZ_FILES: {
        wz_panel(PINK, "wizard.files.panel");
        {   UiEl *e = ui_begin("wizard.files.title", WZ_X + 28, WZ_Y + 24, UK_TEXT | UK_COL);
            otext(ui_text(e, "YOUR FILES"), WZ_X + 28, WZ_Y + 6, 400, AL_L, true, 30, ui_c4(e, c4(PINK))); ui_end(); }
        {   UiEl *e = ui_begin("wizard.files.intro", WZ_X + 30, WZ_Y + 56, UK_TEXT);
            wtext(ui_text(e, "They stay where they are and never leave this PC. Choose your game dump, or a folder you extracted it to before."), WZ_X + 30, WZ_Y + 46, WZ_W - 60, 16, w8); ui_end(); }
        ui_begin("wizard.files.rows", W / 2, WR_Y0 + WF_N * WR_H / 2);
        for (int i = 0; i < WF_N; i++) {
            float y = WR_Y0 + i * WR_H;
            S.br->SetColor(D2D1::ColorF(1, 1, 1, (i & 1) ? 0.05f : 0.08f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(WZ_X + 18, y + 4, WZ_X + WZ_W - 18, y + WR_H - 4), 10, 10), S.br);
            const char *why; int s = wf_state(i, &why);
            Col sc = s == 1 ? INKS[1] : s == 2 ? Col{0.55f, 0.55f, 0.62f} : s == 0 ? YELLOW : ORANGE;
            S.br->SetColor(c4(sc)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(WZ_X + 44, y + WR_H / 2), 9, 9), S.br);
            const float my = y + WR_H / 2;                   // the row's middle: name above, file below, centred as a pair (user 2026-12-27)
            ctext(WF_LAB[i], WZ_X + 66, my - 10, true, 22, w1, true, true);
            const char *shown = Z.file[i][0] ? (i == WF_GAME && Z.game_folder ? Z.file[i] : base_of(Z.file[i])) : "";
            char a[200]; snprintf(a, sizeof a, "%s", shown); if (strlen(a) > 58) { memmove(a + 3, a + strlen(a) - 55, 56); a[0] = a[1] = a[2] = '.'; }
            ctext(a[0] ? a : "(not chosen)", WZ_X + 66, my + 14, false, 15, a[0] ? w8 : w6, false, true);
            ctext(why, WZ_X + 300, my - 10, false, 14, c4(sc, s == 2 ? 0.8f : 1), false, true);
        }
        static const char *const lb[WB_N] = {"Choose file...", "Folder...", "Choose file...", "Choose file...", "Clear", "Choose file...", "Choose file...", "Back", "Build the game"};
        ui_end();
        wz_buttons_begin(); for (int b = 0; b < WB_N; b++) if (wb_live(b)) wz_button(b, lb[b], b == WB_NEXT, b != WB_NEXT || wf_all_ok()); ui_end();
        break; }
    case WZ_BUILD: {
        wz_panel(INKS[1], "wizard.build.panel");
        ui_begin("wizard.build.title", WZ_X + 28, WZ_Y + 24);
        otext(Z.failed ? "THE BUILD STOPPED" : Z.finished ? "THE GAME IS BUILT" : "BUILDING THE GAME", WZ_X + 28, WZ_Y + 6, 600, AL_L, true, 30, Z.failed ? c4(ORANGE) : c4(INKS[1]));
        ui_end();
        ui_begin("wizard.build.progress", W / 2, WZ_Y + 90);
        float k = Z.frac; char pc[64];
        snprintf(pc, sizeof pc, "%d %%", (int)(k * 100 + 0.5f));
        bar(WZ_X + 30, WZ_Y + 64, WZ_X + WZ_W - 150, 26, k, Z.failed ? ORANGE : Z.finished ? YELLOW : INKS[1]);
        ctext(pc, WZ_X + WZ_W - 80, WZ_Y + 77, true, 26, w1, true);
        char ln[260]; EnterCriticalSection(&Z.cs); snprintf(ln, sizeof ln, "%s", Z.line); LeaveCriticalSection(&Z.cs);
        text(ln, WZ_X + 30, WZ_Y + 98, WZ_W - 60, AL_L, true, 18, w8);
        ui_end();
        ui_begin("wizard.build.steps", WZ_X + 52, WZ_Y + 140 + 4 * 34);
        for (int i = 0; i < 8; i++) {
            float y = WZ_Y + 140 + i * 34, cx = WZ_X + 52, cy = y + 14;
            int s = Z.st[i];
            if (s == 2) { S.br->SetColor(c4(INKS[1])); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 11, 11), S.br); check_mark(cx, cy, 13, D2D1::ColorF(0.05f, 0.03f, 0.08f, 1)); }
            else if (s == 1) { float p = 0.6f + 0.4f * sinf((float)S.t * 5); S.br->SetColor(c4(YELLOW, p)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 11, 11), S.br); }
            else if (s == 3) { S.br->SetColor(c4(ORANGE)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 11, 11), S.br); ctext("!", cx, cy, true, 16, D2D1::ColorF(0.05f, 0.03f, 0.08f, 1)); }
            else { S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.35f)); S.rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 10, 10), S.br, 2); }
            text(WP_LAB[i], WZ_X + 78, y - 6, 600, AL_L, s == 1, 18, s ? w1 : w6);
        }
        ui_end();
        float ry = WZ_Y + 140 + 8 * 34 + 8;
        ui_begin("wizard.build.note", W / 2, ry + 20);
        if (Z.failed && Z.err[0]) { wtext(Z.err, WZ_X + 30, ry, WZ_W - 60, 16, c4(ORANGE), true); }
        else {
            double el = (Z.t_end > -1e8 ? Z.t_end : S.t) - (Z.t_start > -1e8 ? Z.t_start : S.t);
            char a[200]; snprintf(a, sizeof a, Z.finished ? "Done in %d min. Next: the shaders." : "Running for %d min. You can use your PC meanwhile. Closing this window stops the build; the next start goes on from where it stopped.", (int)(el / 60));
            wtext(a, WZ_X + 30, ry, WZ_W - 60, 16, w8);
        }
        ui_end();
        wz_buttons_begin(); for (int b = 0; b < wz_nbtn(); b++) wz_button(b, wz_btn_label(b), b == 0); ui_end();
        break; }
    case WZ_SHADERS: {
        wz_panel(YELLOW, "wizard.shaders.panel");
        {   UiEl *e = ui_begin("wizard.shaders.title", WZ_X + 28, WZ_Y + 24, UK_TEXT | UK_COL);
            otext(ui_text(e, "SHADERS"), WZ_X + 28, WZ_Y + 6, 400, AL_L, true, 30, ui_c4(e, c4(YELLOW))); ui_end(); }
        {   UiEl *e = ui_begin("wizard.shaders.intro", W / 2, WZ_Y + 80, UK_TEXT);
            wtext(ui_text(e, "Shaders are the small programs your graphics card draws the game with. Built ahead of time, the game plays smoothly; "
              "a shader that is not built yet is made the first time it is needed, which shows as a stutter or a short freeze."), WZ_X + 30, WZ_Y + 50, WZ_W - 60, 17, w8); ui_end(); }
        ui_begin("wizard.shaders.progress", W / 2, WZ_Y + 180);
        LONG64 d = 0, t = 0;
        if (shd_running() && G.sb) for (int g = 0; g < SB_NGROUP; g++) { d += G.sb->wt_done[g]; t += G.sb->wt_total[g]; }
        else for (int g = 0; g < SB_NGROUP; g++) if (G.wtot[g] > 0) { t += G.wtot[g]; d += G.wleft[g] >= 0 ? G.wtot[g] - G.wleft[g] : 0; }
        bool all = shd_all_built();
        float k = all ? 1.0f : t > 0 ? (float)((double)d / (double)t) : 0;
        bar(WZ_X + 30, WZ_Y + 150, WZ_X + WZ_W - 150, 26, k, all ? YELLOW : INKS[1]);
        char pc[32]; snprintf(pc, sizeof pc, "%d %%", (int)(k * 100 + 0.5f)); ctext(pc, WZ_X + WZ_W - 80, WZ_Y + 163, true, 26, w1, true);
        char a[240], tl[48];
        if (shd_running() && G.sb) { fmt_time(G.sb->eta_s, tl, sizeof tl); snprintf(a, sizeof a, "%s  -  %s  -  %lld parts made", G.sb->line[0] ? G.sb->line : "Starting", tl, (long long)G.sb->stages); }
        else snprintf(a, sizeof a, "%s", all ? "Every shader is built: the best experience." : "Not started. Building all of them takes a while (about 1-3 hours, depending on the PC); it can pause and go on later.");
        wtext(a, WZ_X + 30, WZ_Y + 190, WZ_W - 60, 17, w8, true);
        ui_end();
        ui_begin("wizard.shaders.groups", W / 2, WZ_Y + 236 + 2 * 40);
        for (int g = 0; g < SB_NGROUP; g++) {
            bool kn; float f = shd_frac(g, &kn); float y = WZ_Y + 236 + g * 40;
            text(SH_NAME[g], WZ_X + 40, y - 6, 400, AL_L, true, 17, w1);
            bar(WZ_X + 440, y + 2, WZ_X + WZ_W - 150, 14, shd_group_done(g) ? 1.0f : kn ? f : 0, shd_group_done(g) ? YELLOW : INKS[1]);
            text(shd_group_done(g) ? "done" : kn ? "" : "not yet", WZ_X + WZ_W - 136, y - 6, 120, AL_L, false, 15, w6);
        }
        ui_end();
        {   UiEl *e = ui_begin("wizard.shaders.note", W / 2, WZ_Y + 450, UK_TEXT);
            wtext(ui_text(e, "Play now, build later: the builder keeps going while this menu is open, and the Shaders button of the main menu shows it. Starting a save pauses it."),
              WZ_X + 30, WZ_Y + 440, WZ_W - 60, 15, w6); ui_end(); }
        wz_buttons_begin(); for (int b = 0; b < wz_nbtn(); b++) wz_button(b, wz_btn_label(b), b == 0); ui_end();
        break; }
    default: {
        {   UiEl *e = ui_begin("wizard.done.title", W / 2, 290, UK_TEXT | UK_COL);
            otext(ui_text(e, "ALL SET!"), 0, 250, W, AL_C, true, 60, ui_c4(e, c4(YELLOW))); ui_end(); }
        {   UiEl *e = ui_begin("wizard.done.text", W / 2, 355, UK_TEXT | UK_COL);
            otext(ui_text(e, "Splat2nRecomp is ready. Have fun!"), 0, 340, W, AL_C, false, 24, ui_c4(e, w1)); ui_end(); }
        wz_buttons_begin(); wz_button(0, wz_btn_label(0), true); ui_end();
        break; }
    }
    ui_begin("wizard.footer", 70, H - 24);
    float fx = 70, fy = H - 24;
    fx = prompt("keyboard_arrows_vertical", "xbox_dpad_vertical", "Move", fx, fy, 30, 18, w8);
    fx = prompt("keyboard_enter", "xbox_button_color_a", "Select", fx, fy, 30, 18, w8);
    prompt("keyboard_escape", "xbox_button_color_b", Z.page == WZ_WELCOME ? "Quit" : "Back", fx, fy, 30, 18, w8);
    ui_end();
    if (S.msg[0] && S.t < S.msg_until) text(S.msg, 0, 588, W, AL_C, true, 18, c4(YELLOW), true);
}
/* at start: is the game built? (the status check also tells which steps are done, for the build page) */
void wz_init() {
    const char *e = getenv("SPLAT_WIZARD");
    bool force = e && atoi(e) == 1, off = e && atoi(e) == 0;
    if (off || (!force && wz_game_ready())) return;
    if (!Z.cs_made) { InitializeCriticalSection(&Z.cs); Z.cs_made = true; }
    S.screen = 2; wz_load();
    e = getenv("SPLAT_WIZARD_PAGE"); if (e) Z.page = atoi(e) % WZ_NPAGE;
    if (!getenv("SPLAT_PICKER_SHOT")) wz_start(true);
}
/* ------------------------------------------------------------------ Options (user 2026-12-10)
 * Three tabs, the same settings as the in-game Esc menu, saved at once to the same files:
 *   VIDEO    graphics.ini (runtime/nvn/gfx_options.c; gfx_ini_set writes a key, gfx_options_reload at the end of the
 *            launcher so the run uses it)
 *   AUDIO    config\audio.ini (runtime/audio_out.c)
 *   CONTROLS the active input profile (runtime/input_map.h; key binding stays in the Esc menu's Input tab)
 * One row per setting: left / right (or a click on the arrows / the bar) changes it; a help line explains the chosen row. */
enum { OK_CHOICE, OK_SLIDER, OK_BUTTON, OK_INFO };
struct ORow { const char *label; int kind; char value[96]; float frac; const char *help; bool dim; };
const char *const OT_NAME[4] = {"VIDEO", "AUDIO", "CONTROLS", "GAME"};
extern "C" int offbat_cfg_get(const char *key, int def);   // games/splat2/offline_battle.c: config\game.ini [offline_battles]
extern "C" void offbat_cfg_set(const char *key, int v);
struct OptState {
    int tab = 0, sel = 0; bool loaded = false;
    /* video: indexes into the tables below */
    int win = 0, size = 0, scale = 2, vsync = 0, aniso = 0, lat = 0, wait = 0, low = 0, ftime = 0, stats = 0;
    int cw = 1280, ch = 720;                             // the file's own window size (kept when it is not in the list)
    /* audio */
    bool audio = false; int ndev = 0, dev = 0, missing = -1; char devs[16][128] = {};
    /* controls */
    InputProfile ip = {};
    /* game (offline battles, config\game.ini) */
    int team = 4, sk_ally = 5, sk_enemy = 5, sp = 1, names = 1, looks = 1, octo = -1, wpn = 1;
} O;
const int SIZES[][2] = {{1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
const int NSIZE = 5;
const float SCALES[] = {0.5f, 0.6667f, 0.75f, 1.0f, 1.25f, 1.5f, 2.0f};      // 0.6667 = 1280 x 720, the Switch docked size (the default here)
const int NSCALE = 7;
const char *const WIN_K[] = {"windowed", "borderless", "fullscreen"}, *const WIN_N[] = {"Window", "Borderless window", "Full screen"};
const char *const VS_K[] = {"auto", "display", "clock", "off"}, *const VS_N[] = {"Auto", "Display", "Own 60 Hz clock", "Off (tearing)"};
const int ANISO_V[] = {0, 2, 4, 8, 16};
const char *const LAT_K[] = {"normal", "low", "lowest"}, *const LAT_N[] = {"Normal", "Low", "Lowest"};

void ini_get(const char *key, char *out, size_t n) {   // graphics.ini as written (not the profile-adjusted values)
    out[0] = 0;
    FILE *f = fopen(gfx_options()->path, "rb"); if (!f) return;
    char ln[512]; size_t kl = strlen(key);
    while (fgets(ln, sizeof ln, f)) {
        char *p = ln; while (*p == ' ' || *p == '\t') p++;
        if (*p == ';' || _strnicmp(p, key, kl)) continue;
        char *q = p + kl; while (*q == ' ' || *q == '\t') q++;
        if (*q != '=') continue;
        q++; while (*q == ' ' || *q == '\t') q++;
        char *e = q + strlen(q); while (e > q && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
        snprintf(out, n, "%s", q); break;
    }
    fclose(f);
}
int pick(const char *v, const char *const *keys, int n, int def) { for (int i = 0; i < n; i++) if (!_stricmp(v, keys[i])) return i; return def; }
void opt_load() {
    if (O.loaded) return; O.loaded = true;
    char v[96];
    ini_get("window", v, sizeof v); O.win = pick(v, WIN_K, 3, 0);
    ini_get("width", v, sizeof v); O.cw = atoi(v) >= 320 ? atoi(v) : 1280;
    ini_get("height", v, sizeof v); O.ch = atoi(v) >= 180 ? atoi(v) : 720;
    O.size = -1; for (int i = 0; i < NSIZE; i++) if (SIZES[i][0] == O.cw && SIZES[i][1] == O.ch) O.size = i;
    ini_get("resolution_scale", v, sizeof v); float sc = v[0] ? (float)atof(v) : 1.0f;
    O.scale = 3; for (int i = 0; i < NSCALE; i++) if (fabsf(SCALES[i] - sc) < 0.01f) O.scale = i;
    ini_get("vsync", v, sizeof v); O.vsync = pick(v, VS_K, 4, 0);
    ini_get("anisotropic_filtering", v, sizeof v); O.aniso = 0; for (int i = 1; i < 5; i++) if (atoi(v) == ANISO_V[i]) O.aniso = i;
    ini_get("latency", v, sizeof v); O.lat = pick(v, LAT_K, 3, 0);
    ini_get("shader_wait", v, sizeof v); O.wait = !_stricmp(v, "skip");
    ini_get("profile", v, sizeof v); O.low = !_stricmp(v, "low");
    ini_get("frame_time_overlay", v, sizeof v); O.ftime = !_stricmp(v, "on");
    ini_get("stats_overlay", v, sizeof v); O.stats = !_stricmp(v, "on");
    input_profile_get(&O.ip);
    O.team = offbat_cfg_get("team_size", 4) == 3 ? 3 : 4;
    O.sk_ally = offbat_cfg_get("ally_skill", 5); O.sk_enemy = offbat_cfg_get("enemy_skill", 5);
    if (O.sk_ally < 1 || O.sk_ally > 10) O.sk_ally = 5; if (O.sk_enemy < 1 || O.sk_enemy > 10) O.sk_enemy = 5;
    O.sp = offbat_cfg_get("specials", 1) != 0; O.names = offbat_cfg_get("names", 1) != 0;
    O.looks = offbat_cfg_get("looks", 1) != 0; O.wpn = offbat_cfg_get("weapons", 1) != 0; O.octo = offbat_cfg_get("octolings", -1); if (O.octo > 100) O.octo = 100; if (O.octo < -1) O.octo = -1;
}
void opt_audio() {                                       // the sound device opens with the Audio tab (the game reuses it)
    if (O.audio) return; O.audio = true;
    audio_out_init();
    O.ndev = 1; snprintf(O.devs[0], 128, "System default");
    char names[15][128]; int n = audio_out_list(0, names, 15);
    printf("launcher options: %d output devices, current \"%s\"\n", n, audio_out_device(0)); for (int i = 0; i < n; i++) printf("  device: %s\n", names[i]); fflush(stdout);
    for (int i = 0; i < n; i++) snprintf(O.devs[O.ndev++], 128, "%s", names[i]);
    O.dev = 0; const char *cur = audio_out_device(0);
    for (int i = 1; i < O.ndev; i++) if (cur && !strcmp(cur, O.devs[i])) O.dev = i;
    if (cur && cur[0] && !O.dev && O.ndev < 16) { snprintf(O.devs[O.ndev], 128, "%s", cur); O.missing = O.dev = O.ndev++; }      // the saved choice stays visible
}
/* GAME tab: offline battles (rows 0..8) are not in the first release (user 2026-12-27): the release shows only Octo Expansion
 * and Problem report. game_row maps the shown row to its case below. */
int game_row(int i) { return ui_release_look() ? i + 9 : i; }
int opt_rows() { return O.tab == 0 ? 10 : O.tab == 1 ? 4 : O.tab == 2 ? 10 : ui_release_look() ? 2 : 11; }
bool dlc_added() { return dir_has_files("dump\\dlc_romfs"); }       // Octo Expansion's data is extracted
float sens_frac(float s) { return logf(s / 0.1f) / logf(50.0f); }         // 0.1 .. 5.0, logarithmic like the Esc menu
float frac_sens(float f) { return 0.1f * powf(50.0f, f < 0 ? 0 : f > 1 ? 1 : f); }
void opt_row(int i, ORow *r) {
    memset(r, 0, sizeof *r); r->kind = OK_CHOICE;
    if (O.tab == 0) switch (i) {
    case 0: r->label = "Display"; snprintf(r->value, 96, "%s", WIN_N[O.win]);
        r->help = "Window, a borderless window over the monitor, or full screen. F11 switches between window and borderless while playing."; break;
    case 1: r->label = "Window size"; if (O.size >= 0) snprintf(r->value, 96, "%d x %d", SIZES[O.size][0], SIZES[O.size][1]); else snprintf(r->value, 96, "%d x %d (own)", O.cw, O.ch);
        r->dim = O.win != 0; r->help = O.win ? "Only for Display = Window (borderless and full screen use the monitor's size)." : "The size of the game window. The picture keeps its 16:9 shape."; break;
    case 2: { float s = SCALES[O.scale]; r->label = "Render resolution"; snprintf(r->value, 96, "%d x %d%s", (int)(1920 * s + 0.5f), (int)(1080 * s + 0.5f), fabsf(s - 0.6667f) < 0.01f ? " (Switch)" : s == 1.0f ? " (full HD)" : "");
        r->dim = O.low != 0; r->help = O.low ? "Set by the low-end PC preset (it uses 960 x 540)." : "The size the game is drawn at. 1280 x 720 = the Switch (docked); 1920 x 1080 and up are sharper but need a stronger GPU."; break; }
    case 3: r->label = "VSync"; snprintf(r->value, 96, "%s", VS_N[O.vsync]); r->dim = O.low != 0;
        r->help = O.low ? "Set by the low-end PC preset (own 60 Hz clock)." : "Auto: matches your monitor (60 / 120 / 240 Hz exact, else the own clock). Off: lowest delay, the picture can tear."; break;
    case 4: r->label = "Texture filtering"; if (O.aniso) snprintf(r->value, 96, "%dx", ANISO_V[O.aniso]); else snprintf(r->value, 96, "As the game");
        r->dim = O.low != 0; r->help = "Sharper textures on floors and walls seen at an angle. Costs little on any GPU. 'As the game' = the Switch look."; break;
    case 5: r->label = "Input delay"; snprintf(r->value, 96, "%s", LAT_N[O.lat]);
        r->help = "Low / Lowest read the controls later in each frame, closer to the screen. Lowest can make motion a little uneven."; break;
    case 6: r->label = "Shader not ready"; snprintf(r->value, 96, O.wait ? "Skip the object" : "Wait for it");
        r->help = "When something needs a shader that is not built yet: wait (a short stall, the right picture) or leave it out for a moment. Build all shaders first and this rarely happens."; break;
    case 7: r->label = "Low-end PC preset"; snprintf(r->value, 96, O.low ? "On" : "Off");
        r->help = "For a weak or integrated GPU: 960 x 540 render resolution, the game's texture filtering, own 60 Hz clock."; break;
    case 8: r->label = "Frame time in title"; snprintf(r->value, 96, O.ftime ? "On" : "Off");
        r->help = "Shows frames per second and the frame time in the window title."; break;
    case 9: r->label = "Stats box"; snprintf(r->value, 96, O.stats ? "On" : "Off");
        r->help = "A small box in the corner with frames per second and frame time. F2 switches it while playing."; break;
    } else if (O.tab == 1) switch (i) {
    case 0: r->label = "Volume"; r->kind = OK_SLIDER; { int v = audio_out_volume(); r->frac = v / 100.0f; if (v) snprintf(r->value, 96, "%d %%", v); else snprintf(r->value, 96, "Muted"); }
        r->help = "The game's whole sound. Music and effects apart: the game's own Options > Sound."; break;
    case 1: r->label = "In the background"; snprintf(r->value, 96, audio_out_mute_background() ? "Mute" : "Keep playing");
        r->help = "Whether the sound stops while the game window is not the active one."; break;
    case 2: r->label = "Output device"; snprintf(r->value, 96, "%s", O.ndev ? O.devs[O.dev] : "System default");
        r->help = !audio_out_available() ? "No sound device could be opened (SDL3.dll next to the game?)."
               : O.dev == O.missing && O.dev > 0 ? "This device is saved but not connected right now: the sound goes to Windows' default until it is back."
               : "Where the sound goes. System default follows Windows' choice."; break;
    case 3: r->label = "Test sound"; r->kind = OK_BUTTON; snprintf(r->value, 96, "Play a beep");
        r->help = "A short beep on the chosen device at the volume above."; break;
    } else if (O.tab == 3) {
        i = game_row(i);
        static const char *const SKN[11] = {"", "1 (beginner)", "2", "3", "4", "5 (normal)", "6", "7", "8", "9", "10 (expert)"};
        switch (i) {
        case 0: r->label = "Team size"; snprintf(r->value, 96, O.team == 3 ? "3 v 3" : "4 v 4");
            r->help = "Players per team in an offline battle: 4 v 4 like the real game, or 3 v 3 (a lighter match)."; break;
        case 1: r->label = "Teammate skill"; snprintf(r->value, 96, "%s", SKN[O.sk_ally]);
            r->help = "How well your bot teammates fight: how fast they react to an enemy and how steady their aim is."; break;
        case 2: r->label = "Opponent skill"; snprintf(r->value, 96, "%s", SKN[O.sk_enemy]);
            r->help = "The same for the bots on the other team. Set it lower to win more, higher for a challenge."; break;
        case 3: r->label = "Bot specials"; snprintf(r->value, 96, O.sp ? "On" : "Off");
            r->help = "Whether bots use their special weapon once its gauge is full (in a fight, or after a while anyway)."; break;
        case 4: r->label = "Bot names"; snprintf(r->value, 96, O.names ? "Word pairs" : "Player1, Player2 ...");
            r->help = "Word pairs: made-up names like \"Spicy Seaweed\" (two words, a new mix every start). Never real players' names."; break;
        case 5: r->label = "Bot looks"; snprintf(r->value, 96, O.looks ? "Random" : "All the same");
            r->help = "Random: each bot gets its own hairstyle, skin, eyes, legwear and gear (shop and SplatNet gear, with random abilities), rolled by the game. All the same: the game's plain test look."; break;
        case 6: r->label = "Octolings"; if (O.octo < 0) snprintf(r->value, 96, "Auto"); else snprintf(r->value, 96, "%d %% of the bots", O.octo); r->dim = !O.looks;
            r->help = O.octo < 0 ? "Auto: Inklings only for now. Once the save's Octo Expansion clear is known, Octolings mix in after you beat it. Pick a share to have them now."
                                 : "This share of the bots are Octolings, the rest Inklings."; break;
        case 7: r->label = "Bot weapons"; snprintf(r->value, 96, O.wpn ? "Mixed" : "Splattershot only");
            r->help = O.wpn ? "Each bot gets a random main weapon of any class (Shooter, Blaster, Roller, Brush, Charger, Slosher, Splatling, Dualies, Brella) with its own sub and special, and fights the way that class is played, at its range."
                            : "Every bot uses the Splattershot (Splat Bombs, Splashdown)."; break;
        case 8: r->label = "How to play"; r->kind = OK_INFO; snprintf(r->value, 96, "OfflineBattle.bat");
            r->help = "For now an offline battle starts from OfflineBattle.bat in the game folder (a menu entry comes later). Settings apply at the next start."; break;
        case 9: r->label = "Octo Expansion";       /* adding the DLC after setup (user 2026-12-27) */
            if (dlc_added()) { r->kind = OK_INFO; snprintf(r->value, 96, "Added"); r->help = "Octo Expansion is in: the Deepsea Metro is in the game (reach it from Inkopolis Square)."; }
            else { r->kind = OK_BUTTON; snprintf(r->value, 96, "Add your DLC file..."); r->help = "Pick your Octo Expansion dump (.nsp with your keys, or .nup). Only the DLC is extracted and its shaders found: a few minutes, nothing is compiled again."; }
            break;
        case 10: r->label = "Problem report"; r->kind = OK_BUTTON; snprintf(r->value, 96, "Make a report zip");
            r->help = "Something went wrong? This makes one zip with the logs and settings (no saves, game files or keys; your user name, PC name and save names are taken out) and opens its folder. Attach it to your bug report."; break;
        }
    } else switch (i) {
    case 0: r->label = "Mouse moves"; snprintf(r->value, 96, "%s", O.ip.mouse_mode == MOUSE_MOTION ? "Motion controls" : O.ip.mouse_mode == MOUSE_RSTICK ? "Right stick" : "Nothing");
        r->help = "Motion controls: the mouse aims like the Switch's gyro (the game's default). Right stick: the mouse acts as the camera stick."; break;
    case 1: r->label = "Mouse feel"; snprintf(r->value, 96, O.ip.mouse_feel == MOUSE_FEEL_DIRECT ? "Direct" : "Classic"); r->dim = O.ip.mouse_mode == MOUSE_OFF;
        r->help = "Direct: raw mouse movement, no Windows acceleration (same hand move = same turn). Classic: the Windows cursor, with its acceleration."; break;
    case 2: r->label = "Sensitivity (sideways)"; r->kind = OK_SLIDER; r->frac = sens_frac(O.ip.sens_x); snprintf(r->value, 96, "%.2f", O.ip.sens_x); r->dim = O.ip.mouse_mode == MOUSE_OFF;
        r->help = "How far the aim turns per mouse movement. 1.00 = the default. The game's own Motion Sensitivity applies on top."; break;
    case 3: r->label = "Sensitivity (up / down)"; r->kind = OK_SLIDER; r->frac = sens_frac(O.ip.sens_y); snprintf(r->value, 96, "%.2f", O.ip.sens_y); r->dim = O.ip.mouse_mode == MOUSE_OFF;
        r->help = "The same for up and down. Set both alike for an even feel."; break;
    case 4: r->label = "Invert mouse sideways"; snprintf(r->value, 96, O.ip.invert_x ? "On" : "Off"); r->dim = O.ip.mouse_mode == MOUSE_OFF;
        r->help = "Turns the sideways mouse direction around."; break;
    case 5: r->label = "Invert mouse up / down"; snprintf(r->value, 96, O.ip.invert_y ? "On" : "Off"); r->dim = O.ip.mouse_mode == MOUSE_OFF;
        r->help = "Turns the up / down mouse direction around."; break;
    case 6: r->label = "Stick dead zone"; r->kind = OK_SLIDER; r->frac = O.ip.deadzone / 0.5f; snprintf(r->value, 96, "%d %%", (int)(O.ip.deadzone * 100 + 0.5f));
        r->help = "How far a gamepad stick must move before it counts. Raise it if the camera or Inkling drifts on its own."; break;
    case 7: r->label = "Swap sticks"; snprintf(r->value, 96, O.ip.swap_sticks ? "On" : "Off");
        r->help = "Left stick turns the camera, right stick moves."; break;
    case 8: r->label = "Invert right stick up / down"; snprintf(r->value, 96, O.ip.invert_ry ? "On" : "Off");
        r->help = "Turns the camera stick's up / down around."; break;
    case 9: r->label = "Keys and buttons"; r->kind = OK_INFO; snprintf(r->value, 96, "In game: Esc > Input");
        r->help = "Rebinding every key, mouse and gamepad button (and profiles) is in the in-game menu: press Esc while playing, Input tab."; break;
    }
}
void gfx_set(const char *k, const char *v) { gfx_ini_set(k, v); }
/* Options > GAME > Octo Expansion: pick the DLC, then the setup's Build page runs prepare, which only extracts the DLC and
 * finds its shaders (the game code is unchanged); after it: the Shaders page, then the main menu */
/* Options > GAME > Problem report: prepare\\problem_report.py (shipped Python) zips the logs and settings, scrubbed, into
 * problem_reports\\ and opens that folder */
void opt_report() {
    char script[MAX_PATH], py[MAX_PATH], cwd[MAX_PATH], cmd[3 * MAX_PATH + 64];
    if (!find_up("prepare\\problem_report.py", script)) { say("prepare\\problem_report.py is missing"); return; }
    if (!find_up("python\\pythonw.exe", py) && !find_up("python\\python.exe", py)) snprintf(py, sizeof py, "python");
    GetCurrentDirectoryA(MAX_PATH, cwd);
    snprintf(cmd, sizeof cmd, "\"%s\" -I \"%s\" \"--work=%s\" --open", py, script, cwd);
    STARTUPINFOA si = {sizeof si}; PROCESS_INFORMATION pi = {0};
    if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, cwd, &si, &pi)) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); say("Making the problem report: its folder opens in a moment"); }
    else say("Could not start Python for the report");
}
void opt_add_dlc() {
    if (wz_running()) { say("The setup is busy: wait for it first"); return; }
    if (!Z.cs_made) { InitializeCriticalSection(&Z.cs); Z.cs_made = true; }
    wz_load();
    char p[MAX_PATH] = "";
    if (!pick_path(false, L"Your Octo Expansion DLC", L"Switch DLC (*.nsp; *.nup)", L"*.nsp;*.nup", p)) return;
    bool nup = !_stricmp(ext_of(p), ".nup");
    if (!nup && (!Z.file[WF_PROD][0] || !file_ok(Z.file[WF_PROD]))) { say("An .nsp needs your prod.keys: give them in the setup first (or use a .nup)"); return; }
    snprintf(Z.file[WF_DLC], MAX_PATH, "%s", p); wz_save(); Z.dlc_only = 1;
    S.panel = 0; S.screen = 2; wz_go(WZ_BUILD);
    for (int i = 0; i < 8; i++) Z.st[i] = 0;
    Z.t_start = S.t; Z.t_end = -1e9; wz_start(false);
}
void opt_change(int i, int d) {                          // d = -1 / +1 (a step), or 0 = press
    auto cyc = [&](int &v, int n) { v = ((v + (d ? d : 1)) % n + n) % n; };
    if (O.tab == 0) {
        char b[32];
        switch (i) {
        case 0: cyc(O.win, 3); gfx_set("window", WIN_K[O.win]); break;
        case 1: if (O.win) return; if (O.size < 0) O.size = d < 0 ? NSIZE - 1 : 0; else cyc(O.size, NSIZE);
            O.cw = SIZES[O.size][0]; O.ch = SIZES[O.size][1]; snprintf(b, sizeof b, "%d", O.cw); gfx_set("width", b); snprintf(b, sizeof b, "%d", O.ch); gfx_set("height", b); break;
        case 2: if (O.low) return; O.scale += d ? d : 1; if (O.scale < 0) O.scale = 0; if (O.scale >= NSCALE) O.scale = d ? NSCALE - 1 : 0;
            snprintf(b, sizeof b, "%.4g", SCALES[O.scale]); gfx_set("resolution_scale", b); break;
        case 3: if (O.low) return; cyc(O.vsync, 4); gfx_set("vsync", VS_K[O.vsync]); break;
        case 4: if (O.low) return; cyc(O.aniso, 5); if (O.aniso) snprintf(b, sizeof b, "%d", ANISO_V[O.aniso]); else snprintf(b, sizeof b, "game"); gfx_set("anisotropic_filtering", b); break;
        case 5: cyc(O.lat, 3); gfx_set("latency", LAT_K[O.lat]); break;
        case 6: O.wait = !O.wait; gfx_set("shader_wait", O.wait ? "skip" : "hold"); break;
        case 7: O.low = !O.low; gfx_set("profile", O.low ? "low" : "custom"); break;
        case 8: O.ftime = !O.ftime; gfx_set("frame_time_overlay", O.ftime ? "on" : "off"); break;
        case 9: O.stats = !O.stats; gfx_set("stats_overlay", O.stats ? "on" : "off"); break;
        }
    } else if (O.tab == 1) {
        switch (i) {
        case 0: { int v = audio_out_volume() + (d ? d : 1) * 5; audio_out_set_volume(v < 0 ? 0 : v > 100 ? 100 : v); break; }
        case 1: audio_out_set_mute_background(!audio_out_mute_background()); break;
        case 2: if (O.ndev > 1) {
                cyc(O.dev, O.ndev);
                char nm[128]; snprintf(nm, sizeof nm, "%s", O.dev ? O.devs[O.dev] : "");
                audio_out_set_device(0, nm);
            } break;
        case 3: if (!d) audio_out_test_tone(); break;
        }
    } else if (O.tab == 3) {
        i = game_row(i);
        int st = d ? d : 1;
        switch (i) {
        case 0: O.team = O.team == 4 ? 3 : 4; offbat_cfg_set("team_size", O.team); break;
        case 1: O.sk_ally += st; if (O.sk_ally < 1) O.sk_ally = d ? 1 : 10; if (O.sk_ally > 10) O.sk_ally = d ? 10 : 1; offbat_cfg_set("ally_skill", O.sk_ally); break;
        case 2: O.sk_enemy += st; if (O.sk_enemy < 1) O.sk_enemy = d ? 1 : 10; if (O.sk_enemy > 10) O.sk_enemy = d ? 10 : 1; offbat_cfg_set("enemy_skill", O.sk_enemy); break;
        case 3: O.sp = !O.sp; offbat_cfg_set("specials", O.sp); break;
        case 4: O.names = !O.names; offbat_cfg_set("names", O.names); break;
        case 5: O.looks = !O.looks; offbat_cfg_set("looks", O.looks); break;
        case 7: O.wpn = !O.wpn; offbat_cfg_set("weapons", O.wpn); break;
        case 6: { static const int V[6] = {-1, 0, 25, 50, 75, 100}; int k = 0; for (int j = 0; j < 6; j++) if (V[j] == O.octo) k = j; k = ((k + st) % 6 + 6) % 6; O.octo = V[k]; offbat_cfg_set("octolings", O.octo); break; }
        case 9: if (!d && !dlc_added()) opt_add_dlc(); return;
        case 10: if (!d) opt_report(); return;
        default: return;
        }
    } else {
        InputProfile &p = O.ip; float st = (d ? d : 1) * 0.05f;
        switch (i) {
        case 0: { int m[3] = {MOUSE_MOTION, MOUSE_RSTICK, MOUSE_OFF}, k = p.mouse_mode == MOUSE_RSTICK ? 1 : p.mouse_mode == MOUSE_OFF ? 2 : 0; cyc(k, 3); p.mouse_mode = m[k]; break; }
        case 1: p.mouse_feel = p.mouse_feel == MOUSE_FEEL_DIRECT ? MOUSE_FEEL_CLASSIC : MOUSE_FEEL_DIRECT; break;
        case 2: p.sens_x = frac_sens(sens_frac(p.sens_x) + st * 0.5f); break;
        case 3: p.sens_y = frac_sens(sens_frac(p.sens_y) + st * 0.5f); break;
        case 4: p.invert_x = !p.invert_x; break;
        case 5: p.invert_y = !p.invert_y; break;
        case 6: { float v = p.deadzone + st * 0.5f; p.deadzone = v < 0 ? 0 : v > 0.5f ? 0.5f : v; break; }
        case 7: p.swap_sticks = !p.swap_sticks; break;
        case 8: p.invert_ry = !p.invert_ry; break;
        default: return;
        }
        input_profile_set(&p);
    }
}
void opt_set_frac(int i, float f) {                      // a click on a slider bar
    f = f < 0 ? 0 : f > 1 ? 1 : f;
    if (O.tab == 1 && i == 0) audio_out_set_volume((int)(f * 20 + 0.5f) * 5);
    else if (O.tab == 2 && (i == 2 || i == 3)) { float v = floorf(frac_sens(f) * 20 + 0.5f) / 20; if (v < 0.1f) v = 0.1f; (i == 2 ? O.ip.sens_x : O.ip.sens_y) = v; input_profile_set(&O.ip); }
    else if (O.tab == 2 && i == 6) { O.ip.deadzone = floorf(f * 0.5f * 100 + 0.5f) / 100; input_profile_set(&O.ip); }
}
/* geometry */
const float PN_X = 140, PN_Y = 56, PN_W = 1000, PN_H = 600;
const float OR_Y0 = PN_Y + 92, OR_H = 38, OV_X0 = PN_X + 560, OV_X1 = PN_X + PN_W - 40;
const float OT_Y = PN_Y + 16, OT_H = 40, OT_W = 200, OT_X0 = PN_X + PN_W - 3 * 210 - 30;
const float OPT_RAX = PN_X + PN_W / 2, OPT_RAY = OR_Y0 + 5 * OR_H;      // options.rows scales around here
float opt_rh() { return opt_rows() > 10 ? 10 * OR_H / opt_rows() : OR_H; }      // 11+ rows: thinner, same space
int opt_row_at(float x, float y) { if (S.panel == 1) ui_unmap("options.rows", OPT_RAX, OPT_RAY, &x, &y); if (x < PN_X + 20 || x > PN_X + PN_W - 20) return -1; int r = (int)floorf((y - OR_Y0) / opt_rh()); return y >= OR_Y0 && r >= 0 && r < opt_rows() ? r : -1; }
const float OT4_STEP = 170, OT4_W = 160, OT4_X0 = PN_X + PN_W - 4 * OT4_STEP - 30;      // Options: 4 tabs (Mods keeps 3)
int opt_tab_at(float x, float y) {
    if (S.panel == 1) ui_unmap("options.tabs", OT4_X0 + 2 * OT4_STEP, OT_Y + OT_H / 2, &x, &y);
    if (y < OT_Y || y > OT_Y + OT_H) return -1;
    if (S.panel == 1) { for (int t = 0; t < 4; t++) if (x >= OT4_X0 + t * OT4_STEP && x < OT4_X0 + t * OT4_STEP + OT4_W) return t; return -1; }
    for (int t = 0; t < 3; t++) if (x >= OT_X0 + t * 210 && x < OT_X0 + t * 210 + OT_W) return t; return -1;
}
void opt_tab(int t) { O.tab = (t % 4 + 4) % 4; O.sel = 0; if (O.tab == 1) opt_audio(); }
void opt_move(int d) { int n = opt_rows(); O.sel = ((O.sel + d) % n + n) % n; }
void opt_click(float x, float y) {
    int tb = opt_tab_at(x, y); if (tb >= 0) { opt_tab(tb); return; }
    int r = opt_row_at(x, y); if (r < 0) { if (x < PN_X || x > PN_X + PN_W || y < PN_Y || y > PN_Y + PN_H) S.panel = 0; return; }
    O.sel = r; ORow row; opt_row(r, &row);
    { float uy = y; ui_unmap("options.rows", OPT_RAX, OPT_RAY, &x, &uy); }      // the slider and arrows in the moved rows
    if (row.kind == OK_SLIDER && x >= OV_X0 + 40 && x <= OV_X1 - 120) { opt_set_frac(r, (x - (OV_X0 + 40)) / (OV_X1 - 120 - (OV_X0 + 40))); return; }
    if (x >= OV_X0 && x < OV_X0 + 40) opt_change(r, -1);
    else if (x >= OV_X1 - 40 && x <= OV_X1) opt_change(r, 1);
    else if (x >= OV_X0) opt_change(r, row.kind == OK_BUTTON ? 0 : 1);
}
void arrow(float cx, float cy, int dir, D2D1_COLOR_F c) {
    ID2D1PathGeometry *g = NULL; if (FAILED(S.fac->CreatePathGeometry(&g))) return;
    ID2D1GeometrySink *k = NULL; g->Open(&k);
    k->BeginFigure(D2D1::Point2F(cx + dir * 7, cy), D2D1_FIGURE_BEGIN_FILLED);
    k->AddLine(D2D1::Point2F(cx - dir * 5, cy - 8)); k->AddLine(D2D1::Point2F(cx - dir * 5, cy + 8));
    k->EndFigure(D2D1_FIGURE_END_CLOSED); k->Close(); rel(k);
    S.br->SetColor(c); S.rt->FillGeometry(g, S.br); rel(g);
}
float wtext(const char *u8, float x, float y, float w, bool bold, float size, D2D1_COLOR_F col);      // (the visualizer)
void draw_options() {
    opt_load(); if (O.tab == 1) opt_audio();
    if (O.sel >= opt_rows()) O.sel = 0;
    S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.6f)); S.rt->FillRectangle(D2D1::RectF(0, 0, W, H), S.br);
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(PN_X, PN_Y, PN_X + PN_W, PN_Y + PN_H), 18, 18);
    Col ac = INKS[1];
    {   UiEl *e = ui_begin("options.panel", PN_X + PN_W / 2, PN_Y + PN_H / 2, UK_COL);
        S.br->SetColor(ui_c4(e, c4(BG, 1))); S.rt->FillRoundedRectangle(rr, S.br);
        S.br->SetColor(c4(ac)); S.rt->DrawRoundedRectangle(rr, S.br, 3); ui_end(); }
    {   UiEl *e = ui_begin("options.title", PN_X + 30, PN_Y + 24, UK_TEXT | UK_COL);
        otext(ui_text(e, "OPTIONS"), PN_X + 30, PN_Y + 4, 300, AL_L, true, 34, ui_c4(e, c4(ac))); ui_end(); }
    ui_begin("options.tabs", OT4_X0 + 2 * OT4_STEP, OT_Y + OT_H / 2);
    for (int t = 0; t < 4; t++) {                        // tabs, Q / E (LB / RB) either side
        float x0 = OT4_X0 + t * OT4_STEP;
        D2D1_ROUNDED_RECT tr = D2D1::RoundedRect(D2D1::RectF(x0, OT_Y, x0 + OT4_W, OT_Y + OT_H), 20, 20);
        S.br->SetColor(O.tab == t ? c4(ac) : c4(ac, 0.18f)); S.rt->FillRoundedRectangle(tr, S.br);
        ctext(OT_NAME[t], x0 + OT4_W / 2, OT_Y + OT_H / 2, true, 20, D2D1::ColorF(1, 1, 1, O.tab == t ? 1.0f : 0.6f), true);
    }
    prompt("keyboard_q", "xbox_lb", NULL, OT4_X0 - 42, OT_Y + OT_H / 2, 34, 14, D2D1::ColorF(1, 1, 1, 0.9f));
    prompt("keyboard_e", "xbox_rb", NULL, OT4_X0 + 4 * OT4_STEP - 2, OT_Y + OT_H / 2, 34, 14, D2D1::ColorF(1, 1, 1, 0.9f));
    ui_end();
    ui_begin("options.subtitle", PN_X + 34, PN_Y + 66);
    if (O.tab == 2) { char pf[96]; snprintf(pf, sizeof pf, "Profile: %s", input_profile_name(input_profile_active())); text(pf, PN_X + 34, PN_Y + 56, 400, AL_L, false, 14, D2D1::ColorF(1, 1, 1, 0.6f)); }
    else if (O.tab == 3) text(ui_release_look() ? "Octo Expansion and problem reports." : "Offline battles with bots. Saved at once, used from the next start.", PN_X + 34, PN_Y + 56, 520, AL_L, false, 14, D2D1::ColorF(1, 1, 1, 0.6f));
    else text("Saved at once. The in-game Esc menu uses the same settings.", PN_X + 34, PN_Y + 56, 520, AL_L, false, 14, D2D1::ColorF(1, 1, 1, 0.6f));
    ui_end();
    ORow cur = {};
    ui_begin("options.rows", OPT_RAX, OPT_RAY);
    for (int i = 0; i < opt_rows(); i++) {
        ORow r; opt_row(i, &r); if (i == O.sel) cur = r;
        const float RH = opt_rh(); float y = OR_Y0 + i * RH, cy = y + RH / 2; bool on = i == O.sel;
        D2D1_ROUNDED_RECT br = D2D1::RoundedRect(D2D1::RectF(PN_X + 24, y + 2, PN_X + PN_W - 24, y + RH - 2), 12, 12);
        S.br->SetColor(on ? c4(ac, 0.28f) : D2D1::ColorF(1, 1, 1, i % 2 ? 0.03f : 0.06f)); S.rt->FillRoundedRectangle(br, S.br);
        if (on) { S.br->SetColor(c4(YELLOW)); S.rt->DrawRoundedRectangle(br, S.br, 2.5f); }
        float a = r.dim ? 0.4f : 1.0f;
        ctext(r.label, PN_X + 48, cy, true, 19, D2D1::ColorF(1, 1, 1, a), false, true);
        D2D1_COLOR_F vc = D2D1::ColorF(1, 1, 1, a);
        if (r.kind == OK_CHOICE) {
            arrow(OV_X0 + 16, cy, -1, on ? c4(YELLOW, a) : D2D1::ColorF(1, 1, 1, 0.35f * a));
            arrow(OV_X1 - 16, cy, 1, on ? c4(YELLOW, a) : D2D1::ColorF(1, 1, 1, 0.35f * a));
            float room = OV_X1 - OV_X0 - 70, fs = 18; char v[96]; snprintf(v, sizeof v, "%s", r.value);      // long names (audio devices): smaller, then shortened
            while (fs > 13 && tw(v, true, fs) > room) fs -= 1;
            for (size_t n = strlen(v); n > 4 && tw(v, true, fs) > room; ) { n--; v[n] = 0; if (n > 3) { v[n - 1] = v[n - 2] = v[n - 3] = '.'; } }
            ctext(v, (OV_X0 + OV_X1) / 2, cy, true, fs, vc);
        } else if (r.kind == OK_SLIDER) {
            float b0 = OV_X0 + 40, b1 = OV_X1 - 120;
            arrow(OV_X0 + 16, cy, -1, on ? c4(YELLOW, a) : D2D1::ColorF(1, 1, 1, 0.35f * a));
            S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.15f * a)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b0, cy - 4, b1, cy + 4), 4, 4), S.br);
            float fx = b0 + (b1 - b0) * (r.frac < 0 ? 0 : r.frac > 1 ? 1 : r.frac);
            S.br->SetColor(c4(ac, a)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b0, cy - 4, fx, cy + 4), 4, 4), S.br);
            S.br->SetColor(on ? c4(YELLOW, a) : D2D1::ColorF(1, 1, 1, a)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fx, cy), 8, 8), S.br);
            arrow(b1 + 16, cy, 1, on ? c4(YELLOW, a) : D2D1::ColorF(1, 1, 1, 0.35f * a));
            ctext(r.value, (b1 + 30 + OV_X1) / 2, cy, true, 18, vc);
        } else if (r.kind == OK_BUTTON) {
            D2D1_ROUNDED_RECT bb = D2D1::RoundedRect(D2D1::RectF(OV_X0 + 80, y + 5, OV_X1 - 80, y + RH - 5), 14, 14);
            S.br->SetColor(on ? c4(PINK) : D2D1::ColorF(0.17f, 0.13f, 0.23f, 1)); S.rt->FillRoundedRectangle(bb, S.br);
            ctext(r.value, (OV_X0 + OV_X1) / 2, cy, true, 18, vc);
        } else ctext(r.value, (OV_X0 + OV_X1) / 2, cy, false, 17, D2D1::ColorF(1, 1, 1, 0.75f));
    }
    ui_end();
    /* the chosen row explained */
    float hy = PN_Y + PN_H - 112;
    ui_begin("options.help", PN_X + PN_W / 2, hy + 31);
    S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.06f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(PN_X + 24, hy, PN_X + PN_W - 24, hy + 62), 12, 12), S.br);
    if (cur.help) wtext(cur.help, PN_X + 44, hy + 8, PN_W - 88, false, 16, D2D1::ColorF(1, 1, 1, 0.85f));
    ui_end();
    float px = PN_X + PN_W / 2 - 260, py = PN_Y + PN_H - 26;
    ui_begin("options.footer", PN_X + PN_W / 2, py);
    px = prompt("keyboard_arrows_vertical", "xbox_dpad_vertical", "Choose", px, py, 30, 17, D2D1::ColorF(1, 1, 1, 0.8f));
    px = prompt("keyboard_arrows_horizontal", "xbox_dpad_horizontal", "Change", px, py, 30, 17, D2D1::ColorF(1, 1, 1, 0.8f));
    prompt("keyboard_escape", "xbox_button_color_b", "Back", px, py, 30, 17, D2D1::ColorF(1, 1, 1, 0.8f));
    ui_end();
}

/* ------------------------------------------------------------------ MODS panel (2026-12-10)
 * Three tabs: MODS (runtime/mods.h: on/off and order in mods\mods.ini, the same list as the F1 Mods tab; before the game
 * starts the changes apply to this run), CAMPAIGNS (every campaigns\<Name>\campaign.ini of every mod, with the latest
 * save's clears from <save>\trackers\<Mod>_Trackers.ini), LEVEL EDITOR (opens build\editor\LevelEditor.exe; the mods
 * that hold editor work). */
struct MCamp { char mod[64], modname[96], id[64], name[96], desc[200], author[64], hub[64]; int nlv, cleared; bool in_order, mod_on; };
struct ModsState {
    int tab = 0, sel = 0, top = 0; bool loaded = false;
    MCamp camp[48]; int ncamp = 0;
    int mod_camps[128] = {};                             // campaigns per mod (index of mods_get)
    struct { char folder[64], name[96]; int levels; } proj[32]; int nproj = 0;
    char msg[160] = ""; ULONGLONG msg_at = 0;
} M;
const char *const MT_NAME[3] = {"MODS", "CAMPAIGNS", "LEVEL EDITOR"};
const int M_ROWS_VIS = 9;
void m_msg(const char *t) { snprintf(M.msg, sizeof M.msg, "%s", t); M.msg_at = GetTickCount64(); }
void m_trim(char *t) { size_t L = strlen(t); while (L && (t[L - 1] == '\r' || t[L - 1] == '\n' || t[L - 1] == ' ' || t[L - 1] == '\t')) t[--L] = 0; size_t k = 0; while (t[k] == ' ' || t[k] == '\t') k++; if (k) memmove(t, t + k, L - k + 1); }
void m_load() {
    M.ncamp = 0; M.nproj = 0; memset(M.mod_camps, 0, sizeof M.mod_camps);
    int ls = latest_slot();
    for (int i = 0; i < mods_count() && i < 128; i++) {
        const ModInfo *m = mods_get(i); if (!m) continue;
        char pat[MAX_PATH]; snprintf(pat, sizeof pat, "%s\\%s\\campaigns\\*", mods_root(), m->folder);
        WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.' || M.ncamp >= 48) continue;
                char ip[MAX_PATH]; snprintf(ip, sizeof ip, "%s\\%s\\campaigns\\%s\\campaign.ini", mods_root(), m->folder, fd.cFileName);
                FILE *f = fopen(ip, "rb"); if (!f) continue;
                MCamp &c = M.camp[M.ncamp]; memset(&c, 0, sizeof c);
                snprintf(c.mod, sizeof c.mod, "%s", m->folder); snprintf(c.modname, sizeof c.modname, "%s", m->name);
                snprintf(c.id, sizeof c.id, "%s", fd.cFileName); snprintf(c.name, sizeof c.name, "%s", fd.cFileName); c.mod_on = m->enabled;
                char maps[32][64]; int nm = 0; bool in_lv = false; char ln[512];
                while (fgets(ln, sizeof ln, f)) {
                    m_trim(ln); if (!ln[0] || ln[0] == ';' || ln[0] == '#') continue;
                    if (!_stricmp(ln, "[level]")) { in_lv = true; if (nm < 32) maps[nm][0] = 0; nm++; continue; }
                    char *eq = strchr(ln, '='); if (!eq) continue; *eq = 0; char *k = ln, *v = eq + 1; m_trim(k); m_trim(v);
                    if (in_lv) { if (!_stricmp(k, "map") && nm >= 1 && nm <= 32) snprintf(maps[nm - 1], 64, "%s", v); continue; }
                    if (!_stricmp(k, "name")) snprintf(c.name, sizeof c.name, "%s", v);
                    else if (!_stricmp(k, "description")) snprintf(c.desc, sizeof c.desc, "%s", v);
                    else if (!_stricmp(k, "author")) snprintf(c.author, sizeof c.author, "%s", v);
                    else if (!_stricmp(k, "hub")) snprintf(c.hub, sizeof c.hub, "%s", v);
                    else if (!_stricmp(k, "order")) c.in_order = !_stricmp(v, "in_order");
                }
                fclose(f);
                char tp[MAX_PATH] = "", rel[MAX_PATH];
                if (ls >= 0) { snprintf(rel, sizeof rel, "saves\\%s\\trackers\\%s_Trackers.ini", g_slot[ls].name, m->folder); GetFullPathNameA(rel, MAX_PATH, tp, NULL); }
                for (int k = 0; k < nm && k < 32; k++) {
                    if (!maps[k][0]) continue;
                    c.nlv++;
                    char key[96]; snprintf(key, sizeof key, "%s.cleared", maps[k]);
                    if (tp[0] && GetPrivateProfileIntA(c.id, key, 0, tp)) c.cleared++;
                }
                M.mod_camps[i]++; M.ncamp++;
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
        char ep[MAX_PATH], lo[MAX_PATH]; snprintf(ep, sizeof ep, "%s\\%s\\editor", mods_root(), m->folder); snprintf(lo, sizeof lo, "%s\\%s\\level_options.ini", mods_root(), m->folder);
        DWORD ea = GetFileAttributesA(ep);
        if (((ea != INVALID_FILE_ATTRIBUTES && (ea & FILE_ATTRIBUTE_DIRECTORY)) || GetFileAttributesA(lo) != INVALID_FILE_ATTRIBUTES) && M.nproj < 32) {
            snprintf(M.proj[M.nproj].folder, 64, "%s", m->folder); snprintf(M.proj[M.nproj].name, 96, "%s", m->name);
            int lv = 0; FILE *f = fopen(lo, "rb"); char ln[256];
            if (f) { while (fgets(ln, sizeof ln, f)) if (ln[0] == '[') lv++; fclose(f); }
            M.proj[M.nproj++].levels = lv;
        }
    }
    M.loaded = true;
}
int m_rows() { return M.tab == 0 ? mods_count() + 2 : M.tab == 1 ? (M.ncamp ? M.ncamp : 1) : 1 + M.nproj; }
void m_scroll() { if (M.sel < M.top) M.top = M.sel; if (M.sel >= M.top + M_ROWS_VIS) M.top = M.sel - M_ROWS_VIS + 1; if (M.top < 0) M.top = 0; }
void m_tab(int t) { M.tab = (t % 3 + 3) % 3; M.sel = 0; M.top = 0; }
void m_move(int d) { int n = m_rows(); M.sel = ((M.sel + d) % n + n) % n; m_scroll(); }
bool editor_exe(char *out, size_t n) { char rel[] = "build\\editor\\LevelEditor.exe"; if (!GetFullPathNameA(rel, (DWORD)n, out, NULL)) return false; return GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES; }
void m_activate(int d) {                                 // d: 0 = press (A / Enter / click), -1 / +1 = left / right
    if (M.tab == 0) {
        int n = mods_count();
        if (M.sel < n) { const ModInfo *m = mods_get(M.sel); if (!m) return; bool on = d == 0 ? !m->enabled : d > 0; if (on != (bool)m->enabled) { mods_set_enabled(M.sel, on); M.loaded = false; char t[160]; snprintf(t, sizeof t, "%s: %s", m->name, on ? "on" : "off"); m_msg(t); } }
        else if (d == 0 && M.sel == n) ShellExecuteA(NULL, "open", mods_root(), NULL, NULL, SW_SHOWNORMAL);
        else if (d == 0 && M.sel == n + 1) { mods_rescan(); M.loaded = false; char t[96]; snprintf(t, sizeof t, "Mods folder read again: %d mod%s", mods_count(), mods_count() == 1 ? "" : "s"); m_msg(t); }
    } else if (M.tab == 2 && d == 0 && M.sel == 0) {
        char exe[MAX_PATH], dir[MAX_PATH];
        if (!editor_exe(exe, sizeof exe)) { m_msg("The Level Editor is not built yet (tools\\editor\\build.ps1)"); return; }
        GetCurrentDirectoryA(MAX_PATH, dir);
        if ((INT_PTR)ShellExecuteA(NULL, "open", exe, NULL, dir, SW_SHOWNORMAL) > 32) m_msg("Level Editor opened in its own window"); else m_msg("The Level Editor could not be started");
    }
}
void m_reorder(int d) {                                  // Page Up / Down, LT / RT: higher or lower priority
    if (M.tab != 0 || M.sel >= mods_count()) return;
    int j = M.sel + d; if (j < 0 || j >= mods_count()) return;
    mods_move(M.sel, d); M.sel = j; m_scroll(); M.loaded = false;
}
int m_row_at(float x, float y) { if (x < PN_X + 20 || x > PN_X + PN_W - 20 || y < OR_Y0) return -1; int r = (int)floorf((y - OR_Y0) / OR_H); if (r >= M_ROWS_VIS) return -1; r += M.top; return r < m_rows() ? r : -1; }
void m_click(float x, float y) {
    int tb = opt_tab_at(x, y); if (tb >= 0) { m_tab(tb); return; }
    int r = m_row_at(x, y); if (r < 0) { if (x < PN_X || x > PN_X + PN_W || y < PN_Y || y > PN_Y + PN_H) S.panel = 0; return; }
    M.sel = r;
    if (M.tab == 0 && r < mods_count() && x > PN_X + 40 && x < PN_X + 120) { m_activate(0); return; }      // the switch
    if (M.tab == 0 && r < mods_count()) return;          // a click on the name only selects
    m_activate(0);
}
void pill(float x0, float cy, float w, bool on, const char *t, Col ac) {
    D2D1_ROUNDED_RECT r = D2D1::RoundedRect(D2D1::RectF(x0, cy - 13, x0 + w, cy + 13), 13, 13);
    S.br->SetColor(on ? c4(ac) : D2D1::ColorF(1, 1, 1, 0.12f)); S.rt->FillRoundedRectangle(r, S.br);
    ctext(t, x0 + w / 2, cy, true, 14, D2D1::ColorF(1, 1, 1, on ? 1.0f : 0.55f));
}
void draw_mods() {
    if (!M.loaded) m_load();
    if (M.sel >= m_rows()) { M.sel = m_rows() - 1; } if (M.sel < 0) M.sel = 0;
    m_scroll();
    S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.6f)); S.rt->FillRectangle(D2D1::RectF(0, 0, W, H), S.br);
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(PN_X, PN_Y, PN_X + PN_W, PN_Y + PN_H), 18, 18);
    S.br->SetColor(c4(BG, 1)); S.rt->FillRoundedRectangle(rr, S.br);
    Col ac = INKS[4];
    S.br->SetColor(c4(ac)); S.rt->DrawRoundedRectangle(rr, S.br, 3);
    otext("MODS", PN_X + 30, PN_Y + 4, 300, AL_L, true, 34, c4(ac));
    for (int t = 0; t < 3; t++) {
        float x0 = OT_X0 + t * 210;
        D2D1_ROUNDED_RECT tr = D2D1::RoundedRect(D2D1::RectF(x0, OT_Y, x0 + OT_W, OT_Y + OT_H), 20, 20);
        S.br->SetColor(M.tab == t ? c4(ac) : c4(ac, 0.18f)); S.rt->FillRoundedRectangle(tr, S.br);
        ctext(MT_NAME[t], x0 + OT_W / 2, OT_Y + OT_H / 2, true, 20, D2D1::ColorF(1, 1, 1, M.tab == t ? 1.0f : 0.6f), true);
    }
    prompt("keyboard_q", "xbox_lb", NULL, OT_X0 - 42, OT_Y + OT_H / 2, 34, 14, D2D1::ColorF(1, 1, 1, 0.9f));
    prompt("keyboard_e", "xbox_rb", NULL, OT_X0 + 3 * 210 - 2, OT_Y + OT_H / 2, 34, 14, D2D1::ColorF(1, 1, 1, 0.9f));
    const char *sub = M.tab == 0 ? (mods_applies_now() ? "Changes apply to the game you start from here. Top of the list wins." : "Changes apply on the next start. Top of the list wins.")
                    : M.tab == 1 ? "Played through the Campaign Kettle in Octo Canyon. Clears are for your latest save."
                    : "Make levels and campaigns; your work is saved as a mod in the mods folder.";
    text(sub, PN_X + 34, PN_Y + 56, 640, AL_L, false, 14, D2D1::ColorF(1, 1, 1, 0.6f));
    char help[700] = "";
    int n = m_rows();
    for (int vi = 0; vi < M_ROWS_VIS && M.top + vi < n; vi++) {
        int i = M.top + vi;
        float y = OR_Y0 + vi * OR_H, cy = y + OR_H / 2; bool on = i == M.sel;
        D2D1_ROUNDED_RECT br = D2D1::RoundedRect(D2D1::RectF(PN_X + 24, y + 2, PN_X + PN_W - 24, y + OR_H - 2), 12, 12);
        S.br->SetColor(on ? c4(ac, 0.28f) : D2D1::ColorF(1, 1, 1, i % 2 ? 0.03f : 0.06f)); S.rt->FillRoundedRectangle(br, S.br);
        if (on) { S.br->SetColor(c4(YELLOW)); S.rt->DrawRoundedRectangle(br, S.br, 2.5f); }
        char right[160] = "";
        if (M.tab == 0) {
            int nm = mods_count();
            if (i < nm) {
                const ModInfo *m = mods_get(i);
                pill(PN_X + 44, cy, 64, m->enabled, m->enabled ? "ON" : "OFF", ac);
                float a = m->enabled ? 1.0f : 0.5f;
                ctext(m->name, PN_X + 124, cy, true, 19, D2D1::ColorF(1, 1, 1, a), false, true);
                char by[120] = ""; if (m->version[0] || m->author[0]) snprintf(by, sizeof by, "%s%s%s%s", m->version[0] ? "v" : "", m->version, m->version[0] && m->author[0] ? "  by " : m->author[0] ? "by " : "", m->author);
                if (by[0]) ctext(by, PN_X + 134 + tw(m->name, true, 19), cy + 1, false, 14, D2D1::ColorF(1, 1, 1, 0.5f * a), false, true);
                int nc = i < 128 ? M.mod_camps[i] : 0;
                snprintf(right, sizeof right, "%d file%s%s%s", m->files, m->files == 1 ? "" : "s", nc ? (nc == 1 ? " \xC2\xB7 1 campaign" : " \xC2\xB7 ") : "", nc > 1 ? "" : "");
                if (nc > 1) { char t[32]; snprintf(t, sizeof t, "%d campaigns", nc); strncat(right, t, sizeof right - strlen(right) - 1); }
                if (m->hidden) strncat(right, "  \xE2\x9A\xA0", sizeof right - strlen(right) - 1);
                ctext(right, PN_X + PN_W - 48 - tw(right, false, 15), cy, false, 15, D2D1::ColorF(1, 1, 1, 0.7f * a), false, true);
                if (on) {
                    snprintf(help, sizeof help, "%s%sFolder: mods\\%s.", m->desc[0] ? m->desc : "No description (mod.ini description=).", m->desc[0] ? "  " : "  ", m->folder);
                    if (m->hidden) { char t[300]; snprintf(t, sizeof t, "  %d of its files are hidden by \"%s\", which is higher in the list (e.g. %s).", m->hidden, m->hidden_by, m->hidden_example); strncat(help, t, sizeof help - strlen(help) - 1); }
                    if (m->added) strncat(help, "  New since the game started.", sizeof help - strlen(help) - 1);
                }
            } else {
                const char *lab = i == nm ? "Open the mods folder" : "Look for new mods";
                D2D1_ROUNDED_RECT bb = D2D1::RoundedRect(D2D1::RectF(PN_X + PN_W / 2 - 200, y + 5, PN_X + PN_W / 2 + 200, y + OR_H - 5), 14, 14);
                S.br->SetColor(on ? c4(PINK) : D2D1::ColorF(0.17f, 0.13f, 0.23f, 1)); S.rt->FillRoundedRectangle(bb, S.br);
                ctext(lab, PN_X + PN_W / 2, cy, true, 18, D2D1::ColorF(1, 1, 1, 1));
                if (on) snprintf(help, sizeof help, i == nm ? "Opens %s in Explorer. A mod is a folder there: romfs\\ (files that replace the game's), campaigns\\, mod.ini (name, author, version, description)." : "Reads the mods folder again, for mods you added or removed while this screen is open.", mods_root());
            }
        } else if (M.tab == 1) {
            if (!M.ncamp) { ctext("No campaigns yet: make one in the Level Editor, or add a mod that has a campaigns folder.", PN_X + 48, cy, false, 17, D2D1::ColorF(1, 1, 1, 0.7f), false, true); if (on) snprintf(help, sizeof help, "A campaign is mods\\<Mod>\\campaigns\\<Name>\\campaign.ini: its levels, in play order."); continue; }
            const MCamp &c = M.camp[i]; float a = c.mod_on ? 1.0f : 0.45f;
            ctext(c.name, PN_X + 48, cy, true, 19, D2D1::ColorF(1, 1, 1, a), false, true);
            char from[140]; snprintf(from, sizeof from, "from %s%s", c.modname, c.mod_on ? "" : " (mod off)");
            ctext(from, PN_X + 58 + tw(c.name, true, 19), cy + 1, false, 14, D2D1::ColorF(1, 1, 1, 0.5f * a), false, true);
            if (c.hub[0]) snprintf(right, sizeof right, "hub campaign: coming later");
            else snprintf(right, sizeof right, "%d level%s%s  \xC2\xB7  %d / %d cleared", c.nlv, c.nlv == 1 ? "" : "s", c.in_order ? ", in order" : "", c.cleared, c.nlv);
            ctext(right, PN_X + PN_W - 48 - tw(right, false, 15), cy, false, 15, D2D1::ColorF(1, 1, 1, 0.75f * a), false, true);
            if (on) { size_t dl = strlen(c.desc); bool stop = dl && strchr(".!?", c.desc[dl - 1]);
                      snprintf(help, sizeof help, "%s%s%s%s%s  Folder: mods\\%s\\campaigns\\%s.%s", c.desc[0] ? c.desc : "No description.", c.desc[0] && !stop ? "." : "", c.author[0] ? "  By " : "", c.author, c.author[0] ? "." : "", c.mod, c.id,
                              c.in_order ? "  Levels open one after another." : "  Levels can be played in any order."); }
        } else {
            if (i == 0) {
                char exe[MAX_PATH]; bool have = editor_exe(exe, sizeof exe);
                D2D1_ROUNDED_RECT bb = D2D1::RoundedRect(D2D1::RectF(PN_X + PN_W / 2 - 220, y + 5, PN_X + PN_W / 2 + 220, y + OR_H - 5), 14, 14);
                S.br->SetColor(on ? c4(PINK) : D2D1::ColorF(0.17f, 0.13f, 0.23f, 1)); S.rt->FillRoundedRectangle(bb, S.br);
                ctext(have ? "Open the Level Editor" : "Level Editor not built", PN_X + PN_W / 2, cy, true, 18, D2D1::ColorF(1, 1, 1, have ? 1.0f : 0.5f));
                if (on) snprintf(help, sizeof help, "%s", have ? "Opens the Level Editor in its own window: edit the game's levels as copies, place objects, test-run them, and group them into campaigns. The launcher stays open." : "The editor is built with tools\\editor\\build.ps1 (build\\editor\\LevelEditor.exe).");
            } else {
                int k = i - 1;
                ctext(M.proj[k].name, PN_X + 48, cy, true, 19, D2D1::ColorF(1, 1, 1, 1), false, true);
                snprintf(right, sizeof right, "%d level%s with options", M.proj[k].levels, M.proj[k].levels == 1 ? "" : "s");
                ctext(right, PN_X + PN_W - 48 - tw(right, false, 15), cy, false, 15, D2D1::ColorF(1, 1, 1, 0.7f), false, true);
                if (on) snprintf(help, sizeof help, "Editor work in mods\\%s (its levels, names, colours and pictures). Open it from the Level Editor.", M.proj[k].folder);
            }
        }
    }
    if (n > M_ROWS_VIS) {                                // scroll bar
        float y0 = OR_Y0 + 4, y1 = OR_Y0 + M_ROWS_VIS * OR_H - 4, h = (y1 - y0) * M_ROWS_VIS / n, t = y0 + (y1 - y0 - h) * M.top / (n - M_ROWS_VIS);
        S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.25f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(PN_X + PN_W - 18, t, PN_X + PN_W - 12, t + h), 3, 3), S.br);
    }
    float hy = PN_Y + PN_H - 126;
    S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.06f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(PN_X + 24, hy, PN_X + PN_W - 24, hy + 80), 12, 12), S.br);
    bool flash = M.msg[0] && GetTickCount64() - M.msg_at < 3000;
    wtext(flash ? M.msg : help, PN_X + 44, hy + 8, PN_W - 88, flash, 16, flash ? c4(YELLOW) : D2D1::ColorF(1, 1, 1, 0.85f));
    float px = PN_X + PN_W / 2 - (M.tab == 0 ? 330 : 200), py = PN_Y + PN_H - 26;
    px = prompt("keyboard_arrows_vertical", "xbox_dpad_vertical", "Choose", px, py, 30, 17, D2D1::ColorF(1, 1, 1, 0.8f));
    if (M.tab == 0) { px = prompt("keyboard_enter", "xbox_button_color_a", "On / off", px, py, 30, 17, D2D1::ColorF(1, 1, 1, 0.8f));
                      px = prompt("keyboard_page_up,keyboard_page_down", "xbox_lt,xbox_rt", "Move", px, py, 30, 17, D2D1::ColorF(1, 1, 1, 0.8f)); }
    else if (M.tab == 2) px = prompt("keyboard_enter", "xbox_button_color_a", "Open", px, py, 30, 17, D2D1::ColorF(1, 1, 1, 0.8f));
    prompt("keyboard_escape", "xbox_button_color_b", "Back", px, py, 30, 17, D2D1::ColorF(1, 1, 1, 0.8f));
}
void draw_panel() {
    if (S.panel == 1) { draw_options(); return; }
    if (S.panel == 2) { draw_mods(); return; }
    S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.6f)); S.rt->FillRectangle(D2D1::RectF(0, 0, W, H), S.br);
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(PN_X, PN_Y, PN_X + PN_W, PN_Y + PN_H), 18, 18);
    S.br->SetColor(c4(BG, 0.97f)); S.rt->FillRoundedRectangle(rr, S.br);
    Col ac = S.panel == 1 ? INKS[1] : INKS[4];
    S.br->SetColor(c4(ac)); S.rt->DrawRoundedRectangle(rr, S.br, 3);
    otext(S.panel == 1 ? "OPTIONS" : "MODS", PN_X + 30, PN_Y - 8, 400, AL_L, true, 36, c4(ac));
    otext("COMING NEXT", PN_X + PN_W - 330, PN_Y + 4, 300, AL_R, true, 18, c4(YELLOW));
    static const char *const opt[][2] = {
        {"Video", "resolution (720p now, 1080p and up), window or full screen, frame rate"},
        {"Audio", "volume, output and input device, mute in the background"},
        {"Controls", "key and button binding, mouse aim, profiles"},
        {"Shared", "the same settings as the in-game Esc menu: set them here before you play"}};
    static const char *const mods[][2] = {
        {"Campaigns", "modded levels and hub campaigns, each with its own collectibles"},
        {"Level editor", "make and test your own levels and hubs"},
        {"Tutorial", "a hub campaign that teaches hub- and level-making"},
        {"On / off", "turn each mod on or off for a save"}};
    const char *const (*rows)[2] = S.panel == 1 ? opt : mods;
    for (int i = 0; i < 4; i++) {
        float y = PN_Y + 70 + i * 84;
        S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.07f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(PN_X + 24, y, PN_X + PN_W - 24, y + 72), 12, 12), S.br);
        otext(rows[i][0], PN_X + 46, y - 2, 500, AL_L, true, 26, D2D1::ColorF(1, 1, 1, 1));
        text(rows[i][1], PN_X + 46, y + 36, PN_W - 90, AL_L, false, 17, D2D1::ColorF(1, 1, 1, 0.75f));
    }
    prompt("keyboard_escape", "xbox_button_color_b", "Back", PN_X + PN_W / 2 - 50, PN_Y + PN_H - 30, 30, 17, D2D1::ColorF(1, 1, 1, 0.8f));
}

void draw_menu();
void draw() {
    S.rt->BeginDraw();
    S.rt->SetTransform(D2D1::Matrix3x2F::Identity());
    ui_clear(D2D1::ColorF(0, 0, 0, 1));
    g_ui_frame++; g_nuis = 0;
    D2D1::Matrix3x2F root = D2D1::Matrix3x2F::Scale(S.scale, S.scale) * D2D1::Matrix3x2F::Translation(S.ox, S.oy);
    S.rt->SetTransform(root);
    /* the whole window in layout units: a window that is not 16:9 shows more background and band, not black bars (user 2026-12-27) */
    g_vx0 = -S.ox / S.scale; g_vy0 = -S.oy / S.scale; g_vx1 = W + S.ox / S.scale; g_vy1 = H + S.oy / S.scale;
    S.rt->PushAxisAlignedClip(D2D1::RectF(g_vx0, g_vy0, g_vx1, g_vy1), D2D1_ANTIALIAS_MODE_ALIASED);
    g_ui_hid = g_ui_target && g_ui_target[0];            // a dump pass of one element: everything else off the screen
    if (g_ui_hid) S.rt->SetTransform(root * D2D1::Matrix3x2F::Translation(UI_OFF, 0));
    draw_background();
    if (S.screen == 2) draw_wizard();
    else if (S.screen == 0) { draw_main(); draw_footer_band("main.footer_band"); draw_footer(); }
    else {
        /* cards fade out just under the title and just above the key hints (user 2026-12-27), not cut or covered */
        ID2D1GradientStopCollection *gs = NULL; ID2D1LinearGradientBrush *fade = NULL; ID2D1Layer *ly = NULL;
        float t0 = list_top() - 26, t1 = list_top() + 4, b0 = H - 82, b1 = H - 62;
        D2D1_GRADIENT_STOP st[4] = {{0, D2D1::ColorF(0, 0, 0, 0)}, {(t1 - t0) / (b1 - t0), D2D1::ColorF(0, 0, 0, 1)}, {(b0 - t0) / (b1 - t0), D2D1::ColorF(0, 0, 0, 1)}, {1, D2D1::ColorF(0, 0, 0, 0)}};
        if (SUCCEEDED(S.rt->CreateGradientStopCollection(st, 4, &gs)) && SUCCEEDED(S.rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, t0), D2D1::Point2F(0, b1)), gs, &fade)) && SUCCEEDED(S.rt->CreateLayer(&ly)))
            S.rt->PushLayer(D2D1::LayerParameters(D2D1::RectF(g_vx0, t0, g_vx1, b1), NULL, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), 1.0f, fade), ly);
        else { rel(ly); ly = NULL; }
        for (int i = 0; i < g_nslot; i++) if (i != S.sel) draw_card(i);
        draw_card(S.sel);                                // the chosen one on top (it is bigger)
        if (ly) S.rt->PopLayer();
        rel(ly); rel(fade); rel(gs);
        draw_bands();
        draw_footer();
    }
    if (S.menu) draw_menu();
    if (S.panel) draw_panel();
    if (G.open) draw_shaders();
    if (S.chosen_at >= 0) {                              // ink wipe from the card / button, then the game starts
        float k = (float)((S.t - S.chosen_at) / 0.55);
        float r = k * k * 1600, cx = S.wipe_x, cy = S.wipe_y;
        S.br->SetColor(c4(g_slot[S.chosen].ink)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), S.br);
        if (k > 0.6f) { S.br->SetColor(D2D1::ColorF(0, 0, 0, (k - 0.6f) / 0.4f > 1 ? 1 : (k - 0.6f) / 0.4f)); S.rt->FillRectangle(D2D1::RectF(0, 0, W, H), S.br); }
    }
    if (G.stopping && (S.chosen_at >= 0 || G.quit_after)) draw_shd_saving();
    S.rt->PopAxisAlignedClip();
    if (S.rt->EndDraw() == D2DERR_RECREATE_TARGET) { free_resources(); rel(S.hrt); S.rt = NULL; }
}

// ------------------------------------------------------------------ input
void say(const char *m) { snprintf(S.msg, sizeof S.msg, "%s", m); S.msg_until = S.t + 2.5; }
void move(int d) { if (S.naming || S.chosen_at >= 0) return; S.sel = (S.sel + d + g_nslot) % g_nslot; }
void activate() {
    if (S.chosen_at >= 0) return;
    Slot &s = g_slot[S.sel];
    if (s.is_new && !S.naming) { S.naming = 1; S.newname[0] = 0; return; }
    if (s.is_new) {
        if (!S.newname[0]) { say("Type a name for the new save first"); return; }
        for (int i = 0; i < g_nslot; i++) if (!g_slot[i].is_new && !_stricmp(g_slot[i].name, S.newname)) { say("That name is taken: pick another"); return; }
        snprintf(s.name, sizeof s.name, "%s", S.newname); S.naming = 0;
    }
    S.chosen = S.sel; S.chosen_at = S.t;
    S.wipe_x = LIST_X + CARD_W / 2; S.wipe_y = card_y(S.sel) + card_h(S.sel) / 2;
}
/* the start menu (user 2026-11-30): right-click / K on a save = load into Octo Canyon, the Deepsea Metro or the campaign
 * kettle. A place the save has not reached yet is greyed out (its reason shows when chosen). */
const char *const MENU_LAB[3] = {"Octo Canyon", "Deepsea Metro", "Campaign Kettle"};
const char *start_block(const Slot &s, int i) {          // NULL = this save can start there
    if (i == 0 && s.stat[ST_ZAPFISH][0] && !(s.canyon || atoi(s.stat[ST_KETTLES]) > 0 || atoi(s.stat[ST_ZAPFISH]) > 0)) return "Enter Octo Canyon from the Plaza once first";
    if (i == 1 && s.stat[ST_STATIONS][0] && !(atoi(s.stat[ST_STATIONS]) > 0 || !_stricmp(s.stat[ST_LAST], "metro"))) return "Start the Octo Expansion from the Plaza once first";
    // E046 (user 2026-11-30): a save that never reached Octo Canyon has no campaign kettle there to come back out of
    if (i == 2 && !s.canyon) return "Enter Octo Canyon with this save once first";
    return NULL;
}
/* ------------------------------------------------------------------ the save visualizer (launcher, user 2026-12-10)
 * Right-click / K / pad X on a save: everything the save holds, like the game's own screens. Octo Canyon: the 27 levels and
 * 5 bosses (cleared / reached, scroll and sardinium, the weapons each was cleared with and the best time), hero weapon
 * levels, eggs and sardinium; Octo Expansion: stations, mem cakes, CQ. At the bottom the start buttons (the old start
 * menu). Items: 0..26 levels, 27..31 bosses, 32..34 the start buttons. Level titles: cache\ui\levelcard\card.ini [maps]
 * (tools/42, from the player's dump). */
/* Two tabs (user 2026-12-10): HERO MODE = the game's records screen (sectors on the left; per level: got it, the 9 weapon
 * circles, best time with its weapon), OCTO EXPANSION = the Deepsea Metro map (cache\ui\octmap.txt, tools/58: lines,
 * stations with codes / names / weapon choices; per station from the save: cleared, open, mem cake). Each tab keeps
 * its 100 % tracker; the start buttons stay at the bottom. Items: hero 0..4 = sectors; octo 0..84 = stations;
 * V_BTN0.. = the start buttons. Q / E, Tab, LB / RB or a click on a tab switches. */
enum { V_BTN0 = 100, V_N = V_BTN0 + V_NBTN };
const float VX = 36, VY = 18, VW = W - 72, VH = H - 36;
const float BT_Y = 610, BT_W = 320, BT_H = 50, BT_X0 = (W - (V_NBTN * 320 + (V_NBTN - 1) * 28)) / 2;
const float V_BOT = V_NBTN ? 590 : 648;                 // the tabs' bottom edge: down to the Close hint since the start buttons went (user 2026-12-27)
const float V_GROW = (V_BOT - 84) / (590 - 84);          // how much taller the tabs are than with the buttons
/* Octo Canyon sectors (hub kettles, Map/Fld_World01..05_Wld Obj_Gateway -> level numbers of card.ini) */
const int SEC_FIRST[5] = {1, 4, 10, 16, 22}, SEC_N[5] = {3, 6, 6, 6, 6};
struct LvTitle { int id; char title[64], sub[64]; };
LvTitle g_lt[40]; int g_nlt = -1;
void load_titles() {
    if (g_nlt >= 0) return; g_nlt = 0;
    FILE *f = fopen("cache\\ui\\levelcard\\card.ini", "rb"); if (!f) return;
    char ln[256]; bool maps = false;
    while (fgets(ln, sizeof ln, f) && g_nlt < 40) {
        if (ln[0] == '[') { maps = !strncmp(ln, "[maps]", 6); continue; }
        char *eq = strchr(ln, '='); if (!maps || !eq) continue;
        int id = atoi(eq + 1); char *c = strchr(eq, ','); if (!c || lv_index(id) < 0) continue;
        c++; for (char *e = c + strlen(c); e > c && (e[-1] == '\n' || e[-1] == '\r'); ) *--e = 0;
        LvTitle &t = g_lt[g_nlt++]; t.id = id; t.sub[0] = 0;
        char *nl = strstr(c, "\\n");                       // a literal \n splits title and subtitle
        if (nl) { *nl = 0; char *sb = nl + 2; while (*sb == '~' || *sb == ' ') sb++; char *e = sb + strlen(sb); while (e > sb && (e[-1] == '~' || e[-1] == ' ')) *--e = 0; snprintf(t.sub, sizeof t.sub, "%s", sb); }
        snprintf(t.title, sizeof t.title, "%s", c);
    }
    fclose(f);
}
const LvTitle *lv_title(int id) { load_titles(); for (int i = 0; i < g_nlt; i++) if (g_lt[i].id == id) return &g_lt[i]; return NULL; }
/* the metro map (tools/58) */
struct OSt { bool ok; float x, y, s; int line, nb[4]; char code[16], name[48], quote[96], goal[128], w[3][40]; };
struct OLine { char letter[4]; Col col; int ids[24], n; };
OSt g_ost[85]; OLine g_oln[12]; int g_noln = -1;
void load_octmap() {
    if (g_noln >= 0) return; g_noln = 0;
    for (auto &t : g_ost) { t.ok = false; t.nb[0] = t.nb[1] = t.nb[2] = t.nb[3] = -1; }
    FILE *f = fopen("cache\\ui\\octmap.txt", "rb"); if (!f) return;
    char ln[1024];
    while (fgets(ln, sizeof ln, f)) {
        for (char *e = ln + strlen(ln); e > ln && (e[-1] == '\n' || e[-1] == '\r'); ) *--e = 0;
        if (!strncmp(ln, "line ", 5) && g_noln < 12) {
            OLine &L = g_oln[g_noln]; int id, r, g, b, n = 0; char lt[8], ids[256];
            if (sscanf(ln, "line %d %7s %d %d %d %255s", &id, lt, &r, &g, &b, ids) != 6) continue;
            snprintf(L.letter, sizeof L.letter, "%s", lt); L.col = {r / 255.0f, g / 255.0f, b / 255.0f};
            for (char *t = strtok(ids, ","); t && n < 24; t = strtok(NULL, ",")) L.ids[n++] = atoi(t);
            L.n = n; g_noln++;
        } else if (!strncmp(ln, "lk ", 3)) {             // map neighbours (up, down, left, right)
            int u, a, b, c, d;
            if (sscanf(ln, "lk %d %d %d %d %d", &u, &a, &b, &c, &d) == 5 && u >= 0 && u < 85) { g_ost[u].nb[0] = a; g_ost[u].nb[1] = b; g_ost[u].nb[2] = c; g_ost[u].nb[3] = d; }
        } else if (!strncmp(ln, "st ", 3)) {
            int u, o = 0; float x, y, sc;
            if (sscanf(ln, "st %d %f %f %f %n", &u, &x, &y, &sc, &o) < 4 || u < 0 || u >= 85 || !o) continue;
            OSt &t = g_ost[u]; t.ok = true; t.x = x; t.y = y; t.s = sc; t.line = -1;
            char *fld[7] = {}; int nf = 0; char *p = ln + o;
            while (nf < 7) { fld[nf++] = p; char *bar = strchr(p, '|'); if (!bar) break; *bar = 0; p = bar + 1; }
            snprintf(t.code, sizeof t.code, "%s", fld[0] ? fld[0] : "?"); snprintf(t.name, sizeof t.name, "%s", fld[1] ? fld[1] : "");
            snprintf(t.quote, sizeof t.quote, "%s", fld[2] ? fld[2] : ""); snprintf(t.goal, sizeof t.goal, "%s", fld[3] ? fld[3] : "");
            for (int k = 0; k < 3; k++) snprintf(t.w[k], sizeof t.w[k], "%s", fld[4 + k] ? fld[4 + k] : "");
        }
    }
    fclose(f);
    for (int l = 0; l < g_noln; l++) for (int k = 0; k < g_oln[l].n; k++) { int u = g_oln[l].ids[k]; if (u >= 0 && u < 84 && g_ost[u].line < 0) g_ost[u].line = l; }
}
/* a station can be played once it or a map neighbour is cleared (the save's +8 value is not that: checked on the
 * Claude save, user 2026-12-10: A04 + A05 cleared -> A03 and A06 open); Central Station always */
bool oc_open(const Slot &s, int u) {
    if (u == 84 || s.oc_clear[u] > 0) return true;
    for (int k = 0; k < 4; k++) { int n = g_ost[u].nb[k]; if (n >= 0 && n < 85 && n != 84 && s.oc_clear[n] > 0) return true; }
    return false;
}
Col line_col(char letter) { for (int l = 0; l < g_noln; l++) if (g_oln[l].letter[0] == letter) return g_oln[l].col; return {0.6f, 0.6f, 0.6f}; }
/* map area: layout units (y up) -> screen */
const float OM_CX = 478, OM_CY = 336 + (V_BOT - 590) / 2, OM_S = 0.72f * (V_GROW < 1.08f ? V_GROW : 1.08f);      // the map grows with the tab (at most 8 %: its width)
float om_x(float lx) { return OM_CX + lx * OM_S; }
float om_y(float ly) { return OM_CY - (ly + 30) * OM_S; }
bool v_valid(int i) {
    if (i >= V_BTN0) return i < V_N;
    if (S.vtab == 0) return i < 5;
    if (S.vtab == 2) return i < 2;                       // TIME PLAYED: previous / next week
    load_octmap(); return i < 85 && g_ost[i].ok;
}
void v_rect(int i, float *x0, float *y0, float *x1, float *y1) {
    if (i >= V_BTN0) { int c = i - V_BTN0; *x0 = BT_X0 + c * (BT_W + 28); *y0 = BT_Y; *x1 = *x0 + BT_W; *y1 = *y0 + BT_H; return; }
    if (S.vtab == 0) { *x0 = 64; *y0 = 92 + i * 62; *x1 = 290; *y1 = *y0 + 48; return; }
    if (S.vtab == 2) { void pt_rect(int, float *, float *, float *, float *); pt_rect(i, x0, y0, x1, y1); return; }
    float r = i == 84 ? 20 : 14, x = om_x(g_ost[i].x), y = om_y(g_ost[i].y);
    *x0 = x - r; *y0 = y - r; *x1 = x + r; *y1 = y + r;
}
/* the layout layer a visualizer item is drawn in, and the point it scales around (layout.ini details.*) */
const char *v_layer(int i, float *ax, float *ay) {
    if (i >= V_BTN0) { *ax = *ay = 0; return NULL; }
    if (S.vtab == 0) { *ax = 177; *ay = 92 + 2 * 62 + 24; return "details.hero.sectors"; }
    if (S.vtab == 2) { *ax = 805; *ay = 108; return "details.time.week"; }
    *ax = (58 + 900) / 2.0f; *ay = (84 + V_BOT) / 2; return "details.octo.map";
}
int v_at(float x, float y) {
    for (int i = 0; i < V_N; i++) {
        if (!v_valid(i)) continue; float a, b, c, d; v_rect(i, &a, &b, &c, &d);
        float ax, ay, ux = x, uy = y; const char *ly = v_layer(i, &ax, &ay); if (ly) ui_unmap(ly, ax, ay, &ux, &uy);
        if (ux >= a && ux < c && uy >= b && uy < d) return i;
    }
    return -1;
}
void v_move(int dx, int dy) {                            // to the nearest item in that direction
    float a, b, c, d; v_rect(S.menu_sel, &a, &b, &c, &d); float cx = (a + c) / 2, cy = (b + d) / 2;
    int best = -1; float bd = 1e9f;
    for (int i = 0; i < V_N; i++) {
        if (i == S.menu_sel || !v_valid(i)) continue;
        float e, f, g, h; v_rect(i, &e, &f, &g, &h); float ix = (e + g) / 2 - cx, iy = (f + h) / 2 - cy;
        float along = dx ? ix * dx : iy * dy, across = dx ? fabsf(iy) : fabsf(ix);
        if (along <= 4) continue;
        float dist = along + across * 3; if (dist < bd) { bd = dist; best = i; }
    }
    if (best >= 0) { S.menu_sel = best; if (S.vtab == 0 && best < 5) S.hsec = best; }
}
int sec_reached(const Slot &s, int sc) {                 // any level or the boss of this sector reached
    for (int k = 0; k < SEC_N[sc]; k++) if (s.lv_state[SEC_FIRST[sc] - 1 + k] > 0) return 1;
    return s.lv_state[27 + sc] > 0 || s.hub_scroll[sc] || s.hub_sard[sc];
}
void v_tab(int t) {                                      // switch tab; the selection goes to that tab's natural item
    const Slot &s = g_slot[S.sel];
    S.vtab = t;
    if (t == 2) { void load_playtime(const Slot &); extern int g_ptwk; load_playtime(s); g_ptwk = 0; }
    if (V_NBTN && S.menu_sel >= V_BTN0) return;
    if (t == 0) S.menu_sel = S.hsec;
    else if (t == 2) S.menu_sel = 0;
    else {
        load_octmap(); S.menu_sel = 84;
        for (int r = 0; r < 84; r++) if (g_ost[r].ok && oc_open(s, r) && !s.oc_clear[r]) { S.menu_sel = r; break; }
        if (!v_valid(S.menu_sel) && V_NBTN) S.menu_sel = V_BTN0;
    }
}
void kettle_start() {                                    // right-click / K / X: open the visualizer on the selected save
    if (S.chosen_at >= 0 || S.naming) return;
    if (g_slot[S.sel].is_new) { say("Pick an existing save to see its details"); return; }
    const Slot &s = g_slot[S.sel];
    S.menu = 1; S.menu_sel = V_NBTN ? V_BTN0 : 0;
    for (int i = 0; i < V_NBTN; i++) if (!start_block(s, i)) { S.menu_sel = V_BTN0 + i; break; }
    S.hsec = 0; for (int sc = 0; sc < 5; sc++) if (sec_reached(s, sc)) S.hsec = sc;
    v_tab(!_stricmp(s.stat[ST_LAST], "metro") ? 1 : 0);
}
void menu_choose(int i) {                                // a start button: 0 Octo Canyon, 1 Deepsea Metro, 2 the kettle
    if (i < 0 || i >= V_NBTN) return;
    const char *why = start_block(g_slot[S.sel], i);
    if (why) { say(why); return; }
    S.menu = 0; S.start = i + 1; S.kettle = i == 2; activate();
    float a, b, c, d; v_rect(V_BTN0 + i, &a, &b, &c, &d); S.wipe_x = (a + c) / 2; S.wipe_y = (b + d) / 2;
}
void pt_week_step(int i);
void v_activate() { if (S.menu_sel >= V_BTN0) menu_choose(S.menu_sel - V_BTN0); else if (S.vtab == 2 && S.menu_sel < 2) pt_week_step(S.menu_sel); }
void fmt_best(int fr, char *o, size_t n) {               // best time: frames at 60 per second (?)
    if (fr < 0) { snprintf(o, n, "-"); return; }
    int sec = fr / 60; snprintf(o, n, "%02d:%02d", sec / 60, sec % 60);
}
void icon_fit(ID2D1Bitmap *b, float x, float cy, float h, float a = 1) {
    if (!b) return; D2D1_SIZE_F z = b->GetSize(); float w = h * z.width / z.height;
    S.rt->DrawBitmap(b, D2D1::RectF(x, cy - h / 2, x + w, cy + h / 2), a, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}
void icon_box(ID2D1Bitmap *b, float cx, float cy, float box, float a = 1) {      // fit inside a square, centred
    if (!b) return; D2D1_SIZE_F z = b->GetSize(); float k = box / (z.width > z.height ? z.width : z.height), w = z.width * k, h = z.height * k;
    S.rt->DrawBitmap(b, D2D1::RectF(cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2), a, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}
float wtext(const char *u8, float x, float y, float w, bool bold, float size, D2D1_COLOR_F col) {     // wrapped text; returns its height
    WCHAR s[400]; MultiByteToWideChar(CP_UTF8, 0, u8, -1, s, 400);
    IDWriteTextFormat *f = fmt(bold, size); IDWriteTextLayout *l = NULL;
    if (!f || FAILED(S.dw->CreateTextLayout(s, (UINT32)wcslen(s), f, w, 400, &l))) return size * 1.3f;
    l->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP); l->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    S.br->SetColor(col); S.rt->DrawTextLayout(D2D1::Point2F(x, y), l, S.br);
    DWRITE_TEXT_METRICS m = {}; l->GetMetrics(&m); rel(l);
    return m.height;
}
void check_mark(float cx, float cy, float r, D2D1_COLOR_F col) {
    S.br->SetColor(col);
    S.rt->DrawLine(D2D1::Point2F(cx - r * 0.55f, cy + r * 0.02f), D2D1::Point2F(cx - r * 0.15f, cy + r * 0.45f), S.br, r * 0.32f);
    S.rt->DrawLine(D2D1::Point2F(cx - r * 0.15f, cy + r * 0.45f), D2D1::Point2F(cx + r * 0.6f, cy - r * 0.45f), S.br, r * 0.32f);
}
/* a mode's 100 % tracker: ribbon, name + %, one bar per part */
void draw_comp(const Comp &c, const char *name, Col rc, float x, float y, float w) {
    ribbon(x + 20, y + 22, 18, rc, comp_full(c), !c.beaten);
    char hd[64]; snprintf(hd, sizeof hd, "%s  %d%%", name, (int)(comp_frac(c) * 100));
    otext(hd, x + 48, y - 6, w - 48, AL_L, true, 20, c4(rc));
    const char *bt = c.beaten ? "beaten" : c.beaten_known ? "not beaten yet" : "beaten: not tracked yet (?)";
    text(bt, x + 48, y + 20, w - 48, AL_L, false, 13, D2D1::ColorF(1, 1, 1, c.beaten ? 0.9f : 0.55f));
    for (int i = 0; i < c.n; i++) {
        float ry = y + 50 + i * 21, bx0 = x + w - 170, bx1 = x + w - 70;
        text(c.lab[i], x + 6, ry - 10, bx0 - x - 10, AL_L, false, 14, D2D1::ColorF(1, 1, 1, 0.8f));
        S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.12f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx0, ry, bx1, ry + 8), 4, 4), S.br);
        float f = c.known[i] && c.tot[i] ? (float)(c.done[i] < c.tot[i] ? c.done[i] : c.tot[i]) / c.tot[i] : 0;
        if (f > 0) { S.br->SetColor(c4(f >= 1 ? YELLOW : rc)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx0, ry, bx0 + (bx1 - bx0) * f, ry + 8), 4, 4), S.br); }
        char nv[24]; if (c.known[i]) snprintf(nv, sizeof nv, "%d/%d", c.done[i], c.tot[i]); else snprintf(nv, sizeof nv, "?/%d", c.tot[i]);
        text(nv, bx1 + 8, ry - 10, 70, AL_L, true, 14, D2D1::ColorF(1, 1, 1, c.known[i] ? 1.0f : 0.5f));
    }
}
const float TAB_Y = 26, TAB_H = 40, TAB0_X = 506, TAB_W = 220;      // three tabs since 2026-12-20 (TIME PLAYED)
const float TAB_AX = TAB0_X + 1.5f * TAB_W + 14, TAB_AY = TAB_Y + TAB_H / 2;      // details.tabs scales around here
void ui_unmap(const char *id, float ax, float ay, float *x, float *y);
int tab_at(float x, float y) { ui_unmap("details.tabs", TAB_AX, TAB_AY, &x, &y); if (y < TAB_Y || y > TAB_Y + TAB_H) return -1; for (int t = 0; t < 3; t++) if (x >= TAB0_X + t * (TAB_W + 14) && x < TAB0_X + t * (TAB_W + 14) + TAB_W) return t; return -1; }
/* HERO MODE tab: the records screen */
void draw_hero_tab(const Slot &s) {
    { float ax, ay; v_layer(0, &ax, &ay); ui_begin("details.hero.sectors", ax, ay); }
    for (int sc = 0; sc < 5; sc++) {                     // sectors
        float x0, y0, x1, y1; v_rect(sc, &x0, &y0, &x1, &y1);
        bool reached = sec_reached(s, sc), on = S.hsec == sc, focus = S.menu_sel == sc;
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(x0, y0, x1, y1), 23, 23);
        S.br->SetColor(on ? c4(PINK) : reached ? D2D1::ColorF(0.06f, 0.05f, 0.08f, 1) : D2D1::ColorF(1, 1, 1, 0.1f)); S.rt->FillRoundedRectangle(rr, S.br);
        if (focus) { S.br->SetColor(c4(YELLOW)); S.rt->DrawRoundedRectangle(rr, S.br, 3); }
        char nm[24]; snprintf(nm, sizeof nm, reached ? "Sector %d" : "?", sc + 1);
        ctext(nm, (x0 + x1) / 2, (y0 + y1) / 2, true, 22, D2D1::ColorF(1, 1, 1, reached ? 1.0f : 0.45f), true);
        bool all = reached && s.lv_state[27 + sc] == 3; for (int k = 0; k < SEC_N[sc]; k++) if (s.lv_state[SEC_FIRST[sc] - 1 + k] != 3) all = false;
        if (all) check_mark(x1 - 24, y0 + 23, 11, c4(YELLOW));
    }
    ui_end();
    ui_begin("details.hero.progress", 210, V_BOT - 140);
    draw_comp(comp_hero(s), "HERO MODE", ORANGE, 60, V_BOT - 206, 300);
    ui_end();
    ui_begin("details.hero.wallet", 66, V_BOT - 44);
    float ey = V_BOT - 44; float tx = 66;
    tx = tracker(S.glyph[GL_EGG], s.stat[ST_EGGS], NULL, tx, ey, 1);
    char sn[16] = ""; if (s.sard_now >= 0) snprintf(sn, sizeof sn, "%d", s.sard_now);
    tracker(S.glyph[GL_SARDINIUM], sn, NULL, tx, ey, 1);
    text("eggs and sardinium to spend", 66, ey + 18, 260, AL_L, false, 13, D2D1::ColorF(1, 1, 1, 0.55f));
    ui_end();
    /* the table */
    const float TX0 = 380, TX1 = VX + VW - 22, TY0 = 84, TY1 = V_BOT;
    ui_begin("details.hero.table", (TX0 + TX1) / 2, (TY0 + TY1) / 2);
    S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.07f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(TX0, TY0, TX1, TY1), 22, 22), S.br);
    const float C_NUM = TX0 + 34, C_TITLE = TX0 + 64, C_GOT = TX0 + 312, C_W0 = TX0 + 362, C_WS = 34, C_BEST = TX1 - 164;
    otext("Got it", C_GOT - 30, TY0 + 6, 110, AL_C, true, 20, D2D1::ColorF(1, 1, 1, 1));
    otext("Weapon", C_W0, TY0 + 6, 9 * C_WS, AL_C, true, 20, D2D1::ColorF(1, 1, 1, 1));
    otext("Best time", C_BEST - 10, TY0 + 6, 160, AL_C, true, 20, D2D1::ColorF(1, 1, 1, 1));
    for (int w = 0; w < 9; w++) {                        // column heads: the hero weapon and its level
        float cx = C_W0 + w * C_WS + C_WS / 2; bool un = s.wlv[w] >= 0;
        icon_box(un ? S.weapon[w] : S.weapon_dim[w], cx, TY0 + 66, 30);
        char lv[12]; snprintf(lv, sizeof lv, un ? "Lv%d" : "-", s.wlv[w] + 1);
        ctext(lv, cx, TY0 + 90, true, 12, D2D1::ColorF(1, 1, 1, un ? 0.85f : 0.35f));
    }
    S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.25f));
    int sc = S.hsec, nrow = SEC_N[sc] + 2;
    const float RY0 = TY0 + 106, RH = (TY1 - 34 - RY0) / nrow < 58 ? (TY1 - 34 - RY0) / nrow : 58;
    for (int r = 0; r < nrow; r++) {
        float y = RY0 + r * RH, cy = y + RH / 2;
        S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.18f));
        for (float dx = TX0 + 24; dx < TX1 - 24; dx += 10) S.rt->DrawLine(D2D1::Point2F(dx, y + RH - 1), D2D1::Point2F(dx + 5, y + RH - 1), S.br, 1.5f);
        S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.92f)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(C_NUM, cy), 19, 19), S.br);
        if (r == 0) {                                    // the hub: its scroll and sardinium
            icon_box(S.glyph[GL_AGENT], C_NUM, cy, 30);
            text("Hub", C_TITLE, cy - 20, 190, AL_L, true, 17, D2D1::ColorF(1, 1, 1, 0.9f));
            if (s.hub_scroll[sc]) icon_box(S.glyph[GL_SCROLL], C_GOT - 18, cy, 32); else { S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.35f)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(C_GOT - 18, cy), 14, 14), S.br); }
            if (s.hub_sard[sc]) icon_box(S.glyph[GL_SARDINIUM], C_GOT + 20, cy, 32); else { S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.35f)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(C_GOT + 20, cy), 14, 14), S.br); }
            continue;
        }
        bool boss = r == nrow - 1; int k = boss ? 27 + sc : SEC_FIRST[sc] - 1 + (r - 1), id = lv_id(k), st = s.lv_state[k];
        char num[8]; if (boss) snprintf(num, sizeof num, "B"); else snprintf(num, sizeof num, "%02d", id);
        ctext(num, C_NUM, cy, true, 20, D2D1::ColorF(0.10f, 0.05f, 0.15f, 1));
        const LvTitle *t = lv_title(id);
        char ti[96]; if (st <= 0) snprintf(ti, sizeof ti, "???"); else if (t) snprintf(ti, sizeof ti, "%s", t->title); else snprintf(ti, sizeof ti, boss ? "Boss %d" : "Level %d", boss ? sc + 1 : id);
        text(ti, C_TITLE, cy - 19, 210, AL_L, true, 15, D2D1::ColorF(1, 1, 1, st > 0 ? 0.95f : 0.4f));
        const char *sw = st == 3 ? "cleared" : st > 0 ? "reached" : "";
        text(sw, C_TITLE, cy - 1, 196, AL_L, false, 12, st == 3 ? c4(YELLOW, 0.9f) : D2D1::ColorF(1, 1, 1, 0.55f));
        if (!boss) { if (s.lv_pick[k] & 1) icon_box(S.glyph[GL_SCROLL], C_GOT - 18, cy, 32); else { S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.35f)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(C_GOT - 18, cy), 14, 14), S.br); } }
        if (s.lv_pick[k] & 2) icon_box(S.glyph[GL_SARDINIUM], C_GOT + 20, cy, 32); else { S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.35f)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(C_GOT + 20, cy), 14, 14), S.br); }
        int bw = -1, bt = -1;
        for (int w = 0; w < 9; w++) {
            float cx = C_W0 + w * C_WS + C_WS / 2; bool done = s.lv_best[k][w] >= 0;
            S.br->SetColor(done ? D2D1::ColorF(0.12f, 0.10f, 0.16f, 0.9f) : D2D1::ColorF(0, 0, 0, 0.35f)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 16, 16), S.br);
            if (done) { icon_box(S.weapon[w], cx, cy, 28); if (bt < 0 || s.lv_best[k][w] < bt) { bt = s.lv_best[k][w]; bw = w; } }
        }
        if (bt >= 0) {
            char b[16]; fmt_best(bt, b, sizeof b);
            S.br->SetColor(D2D1::ColorF(0.12f, 0.10f, 0.16f, 0.9f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(C_BEST, cy - 15, C_BEST + 88, cy + 15), 15, 15), S.br);
            text(b, C_BEST, cy - 17, 88, AL_C, true, 20, D2D1::ColorF(1, 1, 1, 1));
            S.br->SetColor(D2D1::ColorF(0.12f, 0.10f, 0.16f, 0.9f)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(C_BEST + 112, cy), 16, 16), S.br);
            icon_box(S.weapon[bw], C_BEST + 112, cy, 28);
        }
    }
    text("times in minutes:seconds, frames counted at 60 per second (?)", TX0 + 30, TY1 - 26, 520, AL_L, false, 12, D2D1::ColorF(1, 1, 1, 0.45f));
    ui_end();
}
/* OCTO EXPANSION tab: the Deepsea Metro map */
void draw_octo_tab(const Slot &s) {
    load_octmap();
    const float MX0 = 58, MX1 = 900, MY0 = 84, MY1 = V_BOT;
    ui_begin("details.octo.map", (MX0 + MX1) / 2, (MY0 + MY1) / 2);
    S.br->SetColor(D2D1::ColorF(0.02f, 0.06f, 0.10f, 0.9f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(MX0, MY0, MX1, MY1), 22, 22), S.br);
    if (!g_noln) { wtext("The metro map is not made yet: run  python -I tools\\58_octo_map.py  once (it reads your dump).", MX0 + 40, MY0 + 200, MX1 - MX0 - 80, true, 20, c4(YELLOW)); }
    S.rt->PushAxisAlignedClip(D2D1::RectF(MX0, MY0, MX1, MY1), D2D1_ANTIALIAS_MODE_ALIASED);
    ID2D1StrokeStyle *round = NULL;
    S.fac->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND), NULL, 0, &round);
    for (int l = 0; l < g_noln; l++) {                   // the lines: station to station, an elbow where they do not line up
        const OLine &L = g_oln[l];
        Col lc = {L.col.r * 0.75f + 0.25f * 0.3f, L.col.g * 0.75f + 0.25f * 0.3f, L.col.b * 0.75f + 0.25f * 0.3f};
        S.br->SetColor(c4(lc));
        for (int k = 0; k + 1 < L.n; k++) {
            int a = L.ids[k], b = L.ids[k + 1];
            if (a == 84 || b == 84 || a < 0 || b < 0 || a >= 85 || b >= 85 || !g_ost[a].ok || !g_ost[b].ok) continue;
            float ax = om_x(g_ost[a].x), ay = om_y(g_ost[a].y), bx = om_x(g_ost[b].x), by = om_y(g_ost[b].y);
            if (fabsf(ax - bx) < 1 || fabsf(ay - by) < 1) S.rt->DrawLine(D2D1::Point2F(ax, ay), D2D1::Point2F(bx, by), S.br, 8, round);
            else { S.rt->DrawLine(D2D1::Point2F(ax, ay), D2D1::Point2F(bx, ay), S.br, 8, round); S.rt->DrawLine(D2D1::Point2F(bx, ay), D2D1::Point2F(bx, by), S.br, 8, round); }
        }
    }
    rel(round);
    float pulse = 0.5f + 0.5f * sinf((float)S.t * 4);
    for (int u = 0; u < 85; u++) {                       // the stations
        if (!g_ost[u].ok) continue;
        const OSt &t = g_ost[u]; float x = om_x(t.x), y = om_y(t.y), r = (u == 84 ? 15.0f : 10.5f) * t.s;
        Col lc = t.line >= 0 ? g_oln[t.line].col : Col{0.9f, 0.9f, 0.9f};
        bool clr = s.oc_clear[u] > 0, open = oc_open(s, u);
        if (S.menu_sel == u) { S.br->SetColor(c4(YELLOW, 0.7f + 0.3f * pulse)); S.rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), r + 6, r + 6), S.br, 3); }
        if (u == 84) {                                   // Central Station: a white sign with CS
            D2D1_ROUNDED_RECT cr = D2D1::RoundedRect(D2D1::RectF(x - r - 4, y - r + 2, x + r + 4, y + r - 2), 7, 7);
            S.br->SetColor(D2D1::ColorF(1, 1, 1, 1)); S.rt->FillRoundedRectangle(cr, S.br);
            S.br->SetColor(c4(PURPLE)); S.rt->DrawRoundedRectangle(cr, S.br, 3);
            ctext("CS", x, y, true, 16, c4(PURPLE));
            continue;
        }
        S.br->SetColor(clr ? c4(lc) : open ? D2D1::ColorF(1, 1, 1, 1) : D2D1::ColorF(0.22f, 0.24f, 0.28f, 1)); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), r, r), S.br);
        S.br->SetColor(open || clr ? c4(lc) : D2D1::ColorF(0.4f, 0.42f, 0.46f, 1)); S.rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), r, r), S.br, 3);
        if (clr) check_mark(x, y, r * 0.9f, D2D1::ColorF(1, 1, 1, 1));
        if (s.oc_cake[u] > 0) icon_box(S.cake, x + r * 0.9f, y - r * 0.9f, 15);
    }
    S.rt->PopAxisAlignedClip();
    /* legend */
    float lx = MX0 + 22, ly = MY1 - 22;
    auto leg = [&](D2D1_COLOR_F fill, bool chk, const char *lab) {
        S.br->SetColor(fill); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(lx + 8, ly), 8, 8), S.br);
        if (chk) check_mark(lx + 8, ly, 7, D2D1::ColorF(1, 1, 1, 1));
        text(lab, lx + 22, ly - 12, 140, AL_L, false, 13, D2D1::ColorF(1, 1, 1, 0.75f)); lx += 30 + tw(lab, false, 13) + 18;
    };
    leg(c4(INKS[2]), true, "cleared"); leg(D2D1::ColorF(1, 1, 1, 1), false, "can play"); leg(D2D1::ColorF(0.22f, 0.24f, 0.28f, 1), false, "locked");
    icon_box(S.cake, lx + 8, ly, 22); text("mem cake", lx + 22, ly - 12, 140, AL_L, false, 13, D2D1::ColorF(1, 1, 1, 0.75f));
    ui_end();
    /* right column: the chosen station, then the 100 % tracker */
    const float RX = 918, RW = VX + VW - 22 - 918;
    int u = S.menu_sel < 85 && g_noln > 0 && g_ost[S.menu_sel].ok ? S.menu_sel : -1;
    ui_begin("details.octo.station", RX, 86);
    if (u >= 0) {
        const OSt &t = g_ost[u]; Col lc = t.line >= 0 ? g_oln[t.line].col : Col{1, 1, 1};
        (void)lc; float px = RX;
        char cs[16]; snprintf(cs, sizeof cs, "%s", t.code);
        for (char *c = strtok(cs, "/"); c; c = strtok(NULL, "/")) {      // a transfer station: one pill per line
            S.br->SetColor(c4(u == 84 ? PURPLE : line_col(c[0]))); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px, 86, px + 66, 120), 10, 10), S.br);
            ctext(c, px + 33, 103, true, 22, D2D1::ColorF(1, 1, 1, 1), true); px += 72;
        }
        float nh = wtext(t.name, RX, 128, RW, true, 19, D2D1::ColorF(1, 1, 1, 1));
        float y = 128 + nh + 6;
        if (t.quote[0]) y += wtext(t.quote, RX, y, RW, false, 14, D2D1::ColorF(1, 1, 1, 0.65f)) + 4;
        if (t.goal[0]) y += wtext(t.goal, RX, y, RW, false, 15, D2D1::ColorF(1, 1, 1, 0.9f)) + 10;
        const char *st = s.oc_clear[u] > 0 ? "Cleared" : oc_open(s, u) ? "Can play" : "Locked";
        otext(st, RX, y, RW, AL_L, true, 18, s.oc_clear[u] > 0 ? c4(YELLOW) : D2D1::ColorF(1, 1, 1, 0.85f)); y += 28;
        if (u != 84) { text(s.oc_cake[u] > 0 ? "Mem cake: got it" : "Mem cake: not yet", RX, y, RW, AL_L, false, 15, D2D1::ColorF(1, 1, 1, 0.8f)); if (s.oc_cake[u] > 0) icon_box(S.cake, RX + RW - 20, y + 10, 24); y += 26; }
        int nw = 0; for (int k = 0; k < 3; k++) if (t.w[k][0] && strcmp(t.w[k], "none")) nw++;
        if (nw) {
            text(nw > 1 ? "Weapon choices:" : "Weapon:", RX, y, RW, AL_L, true, 15, D2D1::ColorF(1, 1, 1, 0.85f)); y += 22;
            for (int k = 0; k < 3; k++) if (t.w[k][0] && strcmp(t.w[k], "none")) { text(t.w[k], RX + 14, y, RW - 14, AL_L, false, 15, D2D1::ColorF(1, 1, 1, 0.8f)); y += 20; }
            if (nw > 1) { text("(which one cleared it: not in the save (?))", RX + 14, y, RW - 14, AL_L, false, 12, D2D1::ColorF(1, 1, 1, 0.45f)); y += 18; }
        }
    } else if (g_noln > 0) wtext("Point at a station for its name, goal and weapons.", RX, 96, RW, false, 16, D2D1::ColorF(1, 1, 1, 0.6f));
    ui_end();
    ui_begin("details.octo.progress", RX + RW / 2, V_BOT - 80);
    draw_comp(comp_octo(s), "OCTO EXPANSION", PURPLE, RX - 6, V_BOT - 138, RW + 6);
    ui_end();
}
/* 2026-12-20 (user): Details > TIME PLAYED. Time played per day and mode from saves\<name>\playtime.txt, which the game
 * writes while it runs on that save (games/splat2/playtime.c; days before it existed rebuilt by tools/73 from the logs).
 * Left: today, the shown week, all time. Right: the week (Monday first) as stacked bars; items 0 / 1 = previous / next week. */
const Col TEAL = {0.17f, 0.85f, 0.83f}, GREYC = {0.55f, 0.58f, 0.64f};
const Col PT_COL[3] = {ORANGE, PURPLE, GREYC};
const char *const PT_NAME[3] = {"Hero Mode", "Octo Expansion", "Other"};
struct PtDay { char date[11]; float s[3]; };
PtDay g_ptd[1200]; int g_nptd, g_ptwk;                     // g_ptwk: weeks back from this one (0 = this week)
void load_playtime(const Slot &s) {
    g_nptd = 0;
    char p[MAX_PATH]; snprintf(p, sizeof p, "saves\\%s\\playtime.txt", s.name);
    FILE *f = fopen(p, "r"); if (!f) return;
    char line[128], d[16], k[16]; double v;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || sscanf(line, "%15s %15s %lf", d, k, &v) != 3 || strlen(d) != 10) continue;
        int m = !strcmp(k, "hero") ? 0 : !strcmp(k, "octo") ? 1 : !strcmp(k, "other") ? 2 : -1; if (m < 0) continue;
        int i = 0; while (i < g_nptd && strcmp(g_ptd[i].date, d)) i++;
        if (i == g_nptd) { if (g_nptd >= 1200) continue; memset(&g_ptd[i], 0, sizeof g_ptd[i]); memcpy(g_ptd[i].date, d, 10); g_nptd++; }
        g_ptd[i].s[m] += (float)v;
    }
    fclose(f);
}
float pt_secs(const char *date, int m) { for (int i = 0; i < g_nptd; i++) if (!strcmp(g_ptd[i].date, date)) return g_ptd[i].s[m]; return 0; }
struct tm pt_day(int off) {                                // today + off days (local), normalised by mktime
    time_t now = time(NULL); struct tm t; localtime_s(&t, &now); t.tm_mday += off; t.tm_hour = 12; t.tm_min = t.tm_sec = 0; mktime(&t); return t;
}
void pt_date(const struct tm &t, char *o, size_t n) { snprintf(o, n, "%04d-%02d-%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday); }
void pt_fmt(float s, char *o, size_t n) {
    int m = (int)(s / 60 + 0.5f);
    if (s < 1) snprintf(o, n, "-"); else if (m < 1) snprintf(o, n, "under 1 min"); else if (m < 60) snprintf(o, n, "%d min", m);
    else snprintf(o, n, "%d h %02d min", m / 60, m % 60);
}
int pt_monday_off() { struct tm t = pt_day(0); return -((t.tm_wday + 6) % 7) + 7 * g_ptwk; }
void pt_rect(int i, float *x0, float *y0, float *x1, float *y1) { *x0 = i ? 1150 : 400; *y0 = 88; *x1 = *x0 + 56; *y1 = 128; }
void pt_week_step(int i) { if (i == 0) g_ptwk--; else if (g_ptwk < 0) g_ptwk++; }
void draw_time_tab(const Slot &s) {
    (void)s;
    const char *MON[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const char *WD[7] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
    char buf[64], today[12]; pt_date(pt_day(0), today, sizeof today);
    int mon = pt_monday_off();
    float wk[7][3] = {}, wsum[3] = {}, all[3] = {}, tsum[3] = {};
    char dates[7][12];
    for (int k = 0; k < 7; k++) { pt_date(pt_day(mon + k), dates[k], sizeof dates[k]); for (int m = 0; m < 3; m++) { wk[k][m] = pt_secs(dates[k], m); wsum[m] += wk[k][m]; } }
    for (int i = 0; i < g_nptd; i++) for (int m = 0; m < 3; m++) all[m] += g_ptd[i].s[m];
    for (int m = 0; m < 3; m++) tsum[m] = pt_secs(today, m);
    /* left column: today, this week, all time */
    auto block = [&](const char *head, const float *v, float y) {
        otext(head, 64, y, 280, AL_L, true, 22, c4(TEAL)); y += 38;
        float tot = 0;
        for (int m = 0; m < 3; m++) {
            S.br->SetColor(c4(PT_COL[m])); S.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(74, y + 21), 7, 7), S.br);
            text(PT_NAME[m], 90, y, 150, AL_L, false, 16, D2D1::ColorF(1, 1, 1, 0.85f));
            pt_fmt(v[m], buf, sizeof buf); text(buf, 210, y, 130, AL_R, true, 16, D2D1::ColorF(1, 1, 1, v[m] >= 1 ? 1.0f : 0.4f));
            tot += v[m]; y += 26;
        }
        S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.15f)); S.rt->DrawLine(D2D1::Point2F(70, y + 8), D2D1::Point2F(340, y + 8), S.br, 1);
        text("Total", 90, y + 10, 150, AL_L, true, 16, D2D1::ColorF(1, 1, 1, 0.85f));
        pt_fmt(tot, buf, sizeof buf); text(buf, 210, y + 10, 130, AL_R, true, 16, c4(YELLOW));
    };
    const float BS = 168 * V_GROW;                       // the blocks spread over the taller tab
    ui_begin("details.time.totals", 200, 84 + BS + 70);
    block("TODAY", tsum, 84);
    block(g_ptwk == 0 ? "THIS WEEK" : g_ptwk == -1 ? "LAST WEEK" : "THAT WEEK", wsum, 84 + BS);
    block("ALL TIME", all, 84 + 2 * BS);
    ui_end();
    if (!g_nptd) wtext("No time recorded for this save yet: it is counted while you play it.", 400, 300, 780, false, 18, D2D1::ColorF(1, 1, 1, 0.6f));
    /* right: the week header with previous / next */
    struct tm t0 = pt_day(mon), t6 = pt_day(mon + 6);
    snprintf(buf, sizeof buf, "%s %d - %s %d, %d", MON[t0.tm_mon], t0.tm_mday, MON[t6.tm_mon], t6.tm_mday, t6.tm_year + 1900);
    ui_begin("details.time.week", 805, 108);
    ctext(buf, 805, 108, true, 22, D2D1::ColorF(1, 1, 1, 1), true);
    for (int i = 0; i < 2; i++) {
        float x0, y0, x1, y1; pt_rect(i, &x0, &y0, &x1, &y1);
        bool ok = i == 0 || g_ptwk < 0, focus = S.menu_sel == i;
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(x0, y0, x1, y1), 20, 20);
        S.br->SetColor(ok ? D2D1::ColorF(1, 1, 1, 0.12f) : D2D1::ColorF(1, 1, 1, 0.04f)); S.rt->FillRoundedRectangle(rr, S.br);
        if (focus) { S.br->SetColor(c4(YELLOW)); S.rt->DrawRoundedRectangle(rr, S.br, 3); }
        ctext(i ? ">" : "<", (x0 + x1) / 2, (y0 + y1) / 2, true, 24, D2D1::ColorF(1, 1, 1, ok ? 1.0f : 0.3f));
    }
    ui_end();
    /* the bars: stacked Hero (bottom), Octo, Other; scale in whole hours (15-minute steps under an hour) */
    const float CX0 = 470, CX1 = 1200, CY0 = 160, CY1 = V_BOT - 70;
    ui_begin("details.time.chart", (CX0 + CX1) / 2, (CY0 + CY1) / 2);
    float mx = 0; for (int k = 0; k < 7; k++) { float d = wk[k][0] + wk[k][1] + wk[k][2]; if (d > mx) mx = d; }
    float step = mx <= 3600 ? 900 : 3600, top = step * (float)((int)(mx / step) + 1); if (top < 3600) top = 3600;
    if (top / step > 8) { step *= 2; top = step * (float)((int)(mx / step) + 1); }
    for (float g = 0; g <= top + 1; g += step) {
        float y = CY1 - (CY1 - CY0) * g / top;
        S.br->SetColor(D2D1::ColorF(1, 1, 1, g == 0 ? 0.35f : 0.1f)); S.rt->DrawLine(D2D1::Point2F(CX0, y), D2D1::Point2F(CX1, y), S.br, 1);
        if (g > 0) { int mm = (int)(g / 60); if (mm % 60) snprintf(buf, sizeof buf, "%d min", mm); else snprintf(buf, sizeof buf, "%d h", mm / 60); text(buf, CX0 - 70, y - 10, 62, AL_R, false, 13, D2D1::ColorF(1, 1, 1, 0.55f)); }
    }
    float slot = (CX1 - CX0) / 7, bw = slot * 0.5f;
    for (int k = 0; k < 7; k++) {
        float cx = CX0 + slot * (k + 0.5f), y = CY1, tot = 0;
        bool is_today = !strcmp(dates[k], today);
        for (int m = 0; m < 3; m++) {
            if (wk[k][m] < 1) continue;
            float h = (CY1 - CY0) * wk[k][m] / top; if (h < 2) h = 2;
            S.br->SetColor(c4(PT_COL[m])); S.rt->FillRectangle(D2D1::RectF(cx - bw / 2, y - h, cx + bw / 2, y), S.br);
            y -= h; tot += wk[k][m];
        }
        if (tot >= 1) { pt_fmt(tot, buf, sizeof buf); ctext(buf, cx, y - 14, true, 14, D2D1::ColorF(1, 1, 1, 0.9f)); }
        struct tm td = pt_day(mon + k);
        D2D1_COLOR_F lc = is_today ? c4(YELLOW) : D2D1::ColorF(1, 1, 1, 0.75f);
        ctext(WD[k], cx, CY1 + 18, true, 16, lc);
        snprintf(buf, sizeof buf, "%s %d", MON[td.tm_mon], td.tm_mday); ctext(buf, cx, CY1 + 38, false, 13, lc);
        if (is_today) ctext("today", cx, CY1 + 56, false, 12, c4(YELLOW));
    }
    float lx = CX0; const float ly = V_BOT;
    for (int m = 0; m < 3; m++) {
        S.br->SetColor(c4(PT_COL[m])); S.rt->FillRectangle(D2D1::RectF(lx, ly - 7, lx + 14, ly + 7), S.br);
        text(PT_NAME[m], lx + 20, ly - 19, 160, AL_L, false, 14, D2D1::ColorF(1, 1, 1, 0.75f)); lx += 40 + tw(PT_NAME[m], false, 14);
    }
    text("Other = Plaza, battles, Salmon Run, lobby, tutorial", lx + 10, ly - 17, CX1 - lx - 10, AL_L, false, 12, D2D1::ColorF(1, 1, 1, 0.45f));
    ui_end();
}
void draw_menu() {
    const Slot &s = g_slot[S.sel];
    S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.7f)); S.rt->FillRectangle(D2D1::RectF(0, 0, W, H), S.br);
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(VX, VY, VX + VW, VY + VH), 20, 20);
    {   UiEl *e = ui_begin("details.panel", VX + VW / 2, VY + VH / 2, UK_COL);
        S.br->SetColor(ui_c4(e, c4(BG, 0.98f))); S.rt->FillRoundedRectangle(rr, S.br);
        S.br->SetColor(c4(S.vtab == 2 ? TEAL : S.vtab ? PURPLE : ORANGE)); S.rt->DrawRoundedRectangle(rr, S.br, 3); ui_end(); }
    /* header: the save book, name, last played; the two tabs */
    ui_begin("details.header", VX + 50, VY + 42);
    bitmap(S.cover, VX + 50, VY + 42, 60, 60, -8);
    otext(s.title, VX + 92, VY - 2, 440, AL_L, true, 28, D2D1::ColorF(1, 1, 1, 1));
    text(s.when, VX + 94, VY + 38, 440, AL_L, false, 13, D2D1::ColorF(1, 1, 1, 0.7f));
    ui_end();
    ui_begin("details.tabs", TAB_AX, TAB_AY);
    const char *tn[3] = {"HERO MODE", "OCTO EXPANSION", "TIME PLAYED"}; const Col tc[3] = {ORANGE, PURPLE, TEAL};
    for (int t = 0; t < 3; t++) {
        float x0 = TAB0_X + t * (TAB_W + 14);
        D2D1_ROUNDED_RECT tr = D2D1::RoundedRect(D2D1::RectF(x0, TAB_Y, x0 + TAB_W, TAB_Y + TAB_H), 20, 20);
        S.br->SetColor(S.vtab == t ? c4(tc[t]) : c4(tc[t], 0.2f)); S.rt->FillRoundedRectangle(tr, S.br);
        if (t < 2) { Comp c = t ? comp_octo(s) : comp_hero(s); if (c.beaten) ribbon(x0 + 18, TAB_Y + 18, 10, tc[t], comp_full(c), false); }
        ctext(tn[t], x0 + TAB_W / 2, TAB_Y + TAB_H / 2, true, 19, D2D1::ColorF(1, 1, 1, S.vtab == t ? 1.0f : 0.6f), true);
    }
    prompt("keyboard_q", "xbox_lb", NULL, TAB0_X - 46, TAB_Y + TAB_H / 2, 38, 14, D2D1::ColorF(1, 1, 1, 0.9f));
    prompt("keyboard_e", "xbox_rb", NULL, TAB0_X + 3 * TAB_W + 2 * 14 + 8, TAB_Y + TAB_H / 2, 38, 14, D2D1::ColorF(1, 1, 1, 0.9f));
    ui_end();
    if (S.vtab == 2) draw_time_tab(s);
    else if (!s.prog) otext("No game data in this save yet (progress.bin): play it once.", 80, 300, 800, AL_L, true, 22, c4(YELLOW));
    else if (S.vtab == 0) draw_hero_tab(s); else draw_octo_tab(s);
    /* the start buttons (none since 2026-12-27: V_NBTN = 0) */
    if (V_NBTN) { S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.15f)); S.rt->DrawLine(D2D1::Point2F(VX + 30, BT_Y - 12), D2D1::Point2F(VX + VW - 30, BT_Y - 12), S.br, 2); }
    for (int i = 0; i < V_NBTN; i++) {
        float x0, y0, x1, y1; v_rect(V_BTN0 + i, &x0, &y0, &x1, &y1);
        bool on = S.menu_sel == V_BTN0 + i, ok = !start_block(s, i);
        D2D1_ROUNDED_RECT br = D2D1::RoundedRect(D2D1::RectF(x0, y0, x1, y1), 25, 25);
        S.br->SetColor(on ? (ok ? c4(PINK) : D2D1::ColorF(0.35f, 0.33f, 0.38f, 1)) : D2D1::ColorF(0.17f, 0.13f, 0.23f, 1)); S.rt->FillRoundedRectangle(br, S.br);
        if (on) { S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.75f)); S.rt->DrawRoundedRectangle(br, S.br, 3); }
        ctext(MENU_LAB[i], (x0 + x1) / 2, (y0 + y1) / 2, true, 26, D2D1::ColorF(1, 1, 1, ok ? 1.0f : 0.35f), true);
    }
    ui_begin("details.close", W / 2, BT_Y + BT_H + 18);
    const char *why = S.menu_sel >= V_BTN0 ? start_block(s, S.menu_sel - V_BTN0) : NULL;
    if (why) text(why, 0, BT_Y + BT_H + 4, W, AL_C, false, 16, c4(YELLOW));
    else { float hx = W / 2 - (V_NBTN ? 170 : 50); if (V_NBTN) hx = prompt("keyboard_enter,mouse_left", "xbox_button_color_a", "Start", hx, BT_Y + BT_H + 18, 30, 17, D2D1::ColorF(1, 1, 1, 0.8f));
           prompt("keyboard_escape,mouse_right", "xbox_button_color_b", "Close", hx, BT_Y + BT_H + 18, 30, 17, D2D1::ColorF(1, 1, 1, 0.8f)); }
    ui_end();
}
void back() {
    if (S.chosen_at >= 0) return;
    if (S.naming) { S.naming = 0; return; }
    if (S.screen == 1) { S.screen = 0; return; }        // the save cards go back to the main menu
    PostMessageA(S.hwnd, WM_CLOSE, 0, 0);
}
void key_char(unsigned c) {
    if (!S.naming) return;
    size_t n = strlen(S.newname);
    if (c == 8) { if (n) S.newname[n - 1] = 0; return; }
    if (n < 24 && (isalnum((int)c) || c == '-' || c == '_') && c < 128) { S.newname[n] = (char)c; S.newname[n + 1] = 0; }
}
void to_logical(int px, int py, float *x, float *y) { *x = (px - S.ox) / S.scale; *y = (py - S.oy) / S.scale; }

struct PadState { DWORD pkt; WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; };
typedef DWORD(WINAPI *XGet)(DWORD, PadState *);
XGet g_xget;
void poll_pad(double now) {
    static bool loaded; static WORD prev; static double repeat_at; static int held;
    if (!loaded) { loaded = true; HMODULE m = LoadLibraryA("xinput1_4.dll"); if (!m) m = LoadLibraryA("xinput9_1_0.dll"); if (m) g_xget = (XGet)GetProcAddress(m, "XInputGetState"); }
    if (!g_xget) return;
    PadState st; if (g_xget(0, &st) != ERROR_SUCCESS) { S.pad = false; return; }
    WORD b = st.buttons;
    if (st.ly > 16000 || st.lx < -16000) b |= 0x0004; if (st.ly < -16000 || st.lx > 16000) b |= 0x0008;
    if (b & 0x0001) b |= 0x0004; if (b & 0x0002) b |= 0x0008;          /* d-pad up / down = previous / next */
    if (b != prev && b) S.pad = true;
    WORD down = b & ~prev;
    if (G.stopping && (S.chosen_at >= 0 || G.quit_after)) { prev = b; return; }
    if (S.screen == 2) {                                 // the first-run wizard: up / down (left / right) move, A press, B back
        if (down & (0x0004 | 0x0001)) wz_move(-1);
        if (down & (0x0008 | 0x0002)) wz_move(1);
        if (down & 0x1000) wz_activate(Z.sel);
        if (down & 0x2000) wz_back();
        prev = b; return;
    }
    if (G.open) {                                        // the shader panel: up / down, A press, B or View close
        if (down & 0x0004) shd_move(-1);
        if (down & 0x0008) shd_move(1);
        if (down & 0x1000) shd_activate(G.sel);
        if (down & (0x2000 | 0x0020)) G.open = 0;
        prev = b; return;
    }
    if (S.panel == 1) {                                  // Options: up / down rows, left / right change (held = repeat), A press, LB / RB tabs, B back
        int dir = (st.buttons & 1) || st.ly > 16000 ? 1 : (st.buttons & 2) || st.ly < -16000 ? 2 : (st.buttons & 4) || st.lx < -16000 ? 3 : (st.buttons & 8) || st.lx > 16000 ? 4 : 0;
        static int pdir; static double rep_at;
        if (dir && (dir != pdir || now >= rep_at)) {
            rep_at = now + (dir != pdir ? 0.4 : 0.07);
            if (dir == 1) opt_move(-1); else if (dir == 2) opt_move(1); else opt_change(O.sel, dir == 3 ? -1 : 1);
        }
        pdir = dir;
        if (down & 0x1000) opt_change(O.sel, 0);
        if (down & 0x0100) opt_tab(O.tab - 1); else if (down & 0x0200) opt_tab(O.tab + 1);
        if (down & 0x2000) S.panel = 0;
        prev = b; return;
    }
    if (S.panel == 2) {                                  // Mods: up / down rows, A on/off or open, left / right on/off, LT / RT move, LB / RB tabs, B back
        int dir = (st.buttons & 1) || st.ly > 16000 ? 1 : (st.buttons & 2) || st.ly < -16000 ? 2 : 0;
        static int pdir; static double rep_at;
        if (dir && (dir != pdir || now >= rep_at)) { rep_at = now + (dir != pdir ? 0.4 : 0.07); m_move(dir == 1 ? -1 : 1); }
        pdir = dir;
        if (down & 0x0004) m_activate(-1); else if (down & 0x0008) m_activate(1);
        if (down & 0x1000) m_activate(0);
        static bool lt, rt; bool lt2 = st.lt > 120, rt2 = st.rt > 120;
        if (lt2 && !lt) m_reorder(-1); if (rt2 && !rt) m_reorder(1); lt = lt2; rt = rt2;
        if (down & 0x0100) m_tab(M.tab - 1); else if (down & 0x0200) m_tab(M.tab + 1);
        if (down & 0x2000) S.panel = 0;
        prev = b; return;
    }
    if (S.panel) { if (down & (0x2000 | 0x1000)) S.panel = 0; prev = b; return; }
    if (S.screen == 0 && S.chosen_at < 0) {              // the main menu: d-pad / stick in 4 directions, A choose, B quit
        static WORD p4;                                  // (the bits above fold left / right into previous / next: read them here)
        WORD d4 = (WORD)((st.buttons & 0xF) | (st.ly > 16000 ? 1 : 0) | (st.ly < -16000 ? 2 : 0) | (st.lx < -16000 ? 4 : 0) | (st.lx > 16000 ? 8 : 0));
        WORD n4 = d4 & ~p4; p4 = d4;
        if (n4 & 1) mm_nav(0, -1); if (n4 & 2) mm_nav(0, 1); if (n4 & 4) mm_nav(-1, 0); if (n4 & 8) mm_nav(1, 0);
        if (down & 0x1000) mm_choose(S.main_sel);
        if (down & 0x2000) back();
        if (down & 0x0020) mm_choose(MM_SHD);
        prev = b; return;
    }
    if (S.menu) {                                        // the visualizer: d-pad / stick move, A start, B close
        static int pdir;
        int dir = (st.buttons & 1) || st.ly > 16000 ? 1 : (st.buttons & 2) || st.ly < -16000 ? 2 : (st.buttons & 4) || st.lx < -16000 ? 3 : (st.buttons & 8) || st.lx > 16000 ? 4 : 0;
        if (dir && dir != pdir) v_move(dir == 3 ? -1 : dir == 4 ? 1 : 0, dir == 1 ? -1 : dir == 2 ? 1 : 0);
        pdir = dir;
        if (down & 0x1000) v_activate();
        if (down & 0x0100) v_tab((S.vtab + 2) % 3); else if (down & 0x0200) v_tab((S.vtab + 1) % 3);       // LB / RB: the tabs
        if (down & (0x2000 | 0x4000)) S.menu = 0;
        prev = b; return;
    }
    if (down & 0x4000) kettle_start();                   // X: the start menu
    if (down & 0x1000) activate();                       // A
    if (down & 0x2000) back();                           // B
    if (down & 0x8000) { if (!S.naming && !g_slot[S.sel].is_new) { S.sel = g_nslot - 1; } activate(); }      // Y: new save
    int dir = (b & 0x0004) ? -1 : (b & 0x0008) ? 1 : 0;
    if (dir && (down & 0x000C)) { move(dir); held = dir; repeat_at = now + 0.35; }
    else if (dir && dir == held && now >= repeat_at) { move(dir); repeat_at = now + 0.12; }
    else if (!dir) held = 0;
    prev = b;
}

LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CLOSE:
        printf("save picker: close asked (screen %d)\n", S.screen);
        if (wz_running() && !Z.status_only && MessageBoxA(h, "The game is still being built.\n\nClose anyway? What is done so far is kept: the next start goes on from there.", "Splat2nRecomp", MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
        wz_stop();
        if (shd_running()) { shd_stop(); G.quit_after = true; return 0; } DestroyWindow(h); return 0;      /* the shader builder saves first */
    case WM_DESTROY: PostQuitMessage(0); return 0;
    case WM_SIZE: if (S.hrt) S.hrt->Resize(D2D1::SizeU(LOWORD(l), HIWORD(l))); return 0;
    case WM_KEYDOWN:
        S.pad = false;
        if (G.stopping && (S.chosen_at >= 0 || G.quit_after)) return 0;
        if (S.screen == 2) {                             // the first-run wizard
            if (w == VK_UP || w == VK_LEFT || w == 'W' || w == 'A' || (w == VK_TAB && GetKeyState(VK_SHIFT) < 0)) wz_move(-1);
            else if (w == VK_DOWN || w == VK_RIGHT || w == 'S' || w == 'D' || w == VK_TAB) wz_move(1);
            else if (w == VK_RETURN || w == VK_SPACE) wz_activate(Z.sel);
            else if (w == VK_ESCAPE) wz_back();
            return 0;
        }
        if (G.open) {                                    // the shader panel
            if (w == VK_UP || w == 'W') shd_move(-1);
            else if (w == VK_DOWN || w == 'S') shd_move(1);
            else if (w == VK_LEFT || w == 'A') { if (G.sel == SH_ROW_STOP) G.sel = SH_ROW_GO; }
            else if (w == VK_RIGHT || w == 'D') { if (G.sel == SH_ROW_GO && shd_row_live(SH_ROW_STOP)) G.sel = SH_ROW_STOP; }
            else if (w == VK_RETURN || w == VK_SPACE) shd_activate(G.sel);
            else if (w == VK_ESCAPE || w == 'H') G.open = 0;
            return 0;
        }
        if (S.panel == 1) {                              // Options
            if (w == VK_UP || w == 'W') opt_move(-1);
            else if (w == VK_DOWN || w == 'S') opt_move(1);
            else if (w == VK_LEFT || w == 'A') opt_change(O.sel, -1);
            else if (w == VK_RIGHT || w == 'D') opt_change(O.sel, 1);
            else if (w == VK_RETURN || w == VK_SPACE) opt_change(O.sel, 0);
            else if (w == 'Q') opt_tab(O.tab - 1);
            else if (w == 'E' || w == VK_TAB) opt_tab(O.tab + 1);
            else if (w == VK_ESCAPE) S.panel = 0;
            return 0;
        }
        if (S.panel == 2) {                              // Mods
            if (w == VK_UP || w == 'W') m_move(-1);
            else if (w == VK_DOWN || w == 'S') m_move(1);
            else if (w == VK_LEFT || w == 'A') m_activate(-1);
            else if (w == VK_RIGHT || w == 'D') m_activate(1);
            else if (w == VK_RETURN || w == VK_SPACE) m_activate(0);
            else if (w == VK_PRIOR) m_reorder(-1);
            else if (w == VK_NEXT) m_reorder(1);
            else if (w == 'Q') m_tab(M.tab - 1);
            else if (w == 'E' || w == VK_TAB) m_tab(M.tab + 1);
            else if (w == VK_ESCAPE) S.panel = 0;
            return 0;
        }
        if (S.panel) { if (w == VK_ESCAPE || w == VK_RETURN || w == VK_SPACE) S.panel = 0; return 0; }
        if (S.screen == 0) {                             // the main menu
            if (S.chosen_at >= 0) return 0;
            if (w == VK_UP || w == 'W') mm_nav(0, -1);
            else if (w == VK_DOWN || w == 'S') mm_nav(0, 1);
            else if (w == VK_LEFT || w == 'A') mm_nav(-1, 0);
            else if (w == VK_RIGHT || w == 'D') mm_nav(1, 0);
            else if (w == VK_TAB) mm_move(GetKeyState(VK_SHIFT) < 0 ? -1 : 1);
            else if (w == VK_RETURN || w == VK_SPACE) mm_choose(S.main_sel);
            else if (w == VK_ESCAPE) back();
            else if (w == 'H') mm_choose(MM_SHD);
            return 0;
        }
        if (S.menu) {                                    // the start menu
            if (w == VK_UP || w == 'W') v_move(0, -1);
            else if (w == VK_DOWN || w == 'S') v_move(0, 1);
            else if (w == VK_LEFT || w == 'A') v_move(-1, 0);
            else if (w == VK_RIGHT || w == 'D') v_move(1, 0);
            else if (w == VK_RETURN || w == VK_SPACE) v_activate();
            else if (w == 'Q') v_tab((S.vtab + 2) % 3);
            else if (w == 'E' || w == VK_TAB) v_tab((S.vtab + 1) % 3);
            else if (w >= '1' && w <= '3') menu_choose((int)(w - '1'));
            else if (w == VK_ESCAPE || w == 'K') S.menu = 0;
            return 0;
        }
        if (w == VK_UP || w == VK_LEFT || (!S.naming && (w == 'W' || w == 'A'))) move(-1);
        else if (w == VK_DOWN || w == VK_RIGHT || (!S.naming && (w == 'S' || w == 'D'))) move(1);
        else if (w == VK_RETURN || (!S.naming && w == VK_SPACE)) activate();
        else if (w == VK_ESCAPE) back();
        else if (!S.naming && w == 'K') kettle_start();
        else if (!S.naming && w == 'N') { S.sel = g_nslot - 1; activate(); S.skip_char = 1; }
        return 0;
    case WM_CHAR: if (S.skip_char) S.skip_char = 0; else key_char((unsigned)w); return 0;      /* skip: the N that opened the name box */
    case WM_MOUSEMOVE: { float x, y; to_logical((short)LOWORD(l), (short)HIWORD(l), &x, &y);
        if (S.screen == 2) { int r = wz_btn_at(x, y); if (r >= 0) Z.sel = r; S.pad = false; return 0; }
        if (G.open) { int r = shd_row_at(x, y); if (r >= 0) G.sel = r; S.pad = false; return 0; }
        if (S.panel == 1) { int r = opt_row_at(x, y); if (r >= 0) O.sel = r; S.pad = false; return 0; }
        if (S.panel == 2) { int r = m_row_at(x, y); if (r >= 0) M.sel = r; S.pad = false; return 0; }
        if (S.panel) return 0;
        if (S.screen == 0) { int r = mm_at(x, y); if (r >= 0 && S.chosen_at < 0) S.main_sel = r; S.pad = false; return 0; }
        if (S.menu) { int r = v_at(x, y); if (r >= 0) { S.menu_sel = r; if (!S.vtab && r < 5) S.hsec = r; } S.pad = false; return 0; }
        int c = card_at(x, y); if (c >= 0 && !S.naming && S.chosen_at < 0) S.sel = c; S.pad = false; return 0; }
    case WM_LBUTTONDOWN: { float x, y; to_logical((short)LOWORD(l), (short)HIWORD(l), &x, &y);
        if (G.stopping && (S.chosen_at >= 0 || G.quit_after)) return 0;
        if (S.screen == 2) { int r = wz_btn_at(x, y); if (r >= 0) { Z.sel = r; wz_activate(r); } return 0; }
        if (G.open) { int r = shd_row_at(x, y); if (r >= 0) shd_activate(r); else if (x < SP_X || x > SP_X + SP_W || y < SP_Y || y > SP_Y + SP_H) G.open = 0; return 0; }
        if (S.panel == 1) { opt_click(x, y); return 0; }
        if (S.panel == 2) { m_click(x, y); return 0; }
        if (S.panel) { S.panel = 0; return 0; }
        if (S.screen == 0 && S.chosen_at < 0 && shader_banner_at(x, y)) { G.open = 1; if (!shd_row_live(G.sel)) G.sel = 0; return 0; }
        if (S.screen == 0) { int r = mm_at(x, y); if (r >= 0 && S.chosen_at < 0) mm_choose(r); return 0; }
        { float a, b2, c, d; if (S.screen == 1 && !S.menu && S.chosen_at < 0 && details_rect(S.sel, &a, &b2, &c, &d) && x >= a && x < c && y >= b2 && y < d) { kettle_start(); return 0; } }      // the card's Details button
        if (S.menu) { int r = v_at(x, y), tb = tab_at(x, y); if (tb >= 0) v_tab(tb); else if (r >= V_BTN0) menu_choose(r - V_BTN0); else if (r >= 0) { S.menu_sel = r; if (!S.vtab) S.hsec = r; if (S.vtab == 2) v_activate(); } else if (x < VX || x > VX + VW || y < VY || y > VY + VH) S.menu = 0; return 0; }
        int c = card_at(x, y); if (c >= 0 && (!S.naming || c == S.sel)) { S.sel = c; activate(); } return 0; }
    case WM_RBUTTONDOWN: { float x, y; to_logical((short)LOWORD(l), (short)HIWORD(l), &x, &y);
        if (S.screen == 2) return 0;
        if (G.open) { G.open = 0; return 0; }
        if (S.panel) { S.panel = 0; return 0; }
        if (S.screen == 0) return 0;
        if (S.menu) { S.menu = 0; return 0; }
        int c = card_at(x, y); if (c >= 0 && !S.naming && S.chosen_at < 0) { S.sel = c; kettle_start(); } return 0; }
    case WM_MOUSEWHEEL: if (S.screen == 2) return 0; if (S.panel == 2) { m_move(GET_WHEEL_DELTA_WPARAM(w) > 0 ? -1 : 1); return 0; } if (S.panel == 1) { opt_change(O.sel, GET_WHEEL_DELTA_WPARAM(w) > 0 ? 1 : -1); return 0; } if (S.panel) return 0; if (S.screen == 0 && !G.open) { mm_move(GET_WHEEL_DELTA_WPARAM(w) > 0 ? -1 : 1); return 0; } if (G.open) { shd_move(GET_WHEEL_DELTA_WPARAM(w) > 0 ? -1 : 1); return 0; } if (S.menu) return 0; move(GET_WHEEL_DELTA_WPARAM(w) > 0 ? -1 : 1); return 0;
    }
    return DefWindowProcA(h, m, w, l);
}

void update(double dt) {
    if (!g_ui_target) ui_poll(S.t);                      // layout.ini changed (the editor saved): take it
    for (int i = 0; i < MM_N; i++) { float target = i == S.main_sel && !G.open && !S.panel ? 1.0f : 0.0f; S.mm_anim[i] += (target - S.mm_anim[i]) * (float)(1 - exp(-dt * 16)); }
    for (int i = 0; i < g_nslot && i < 64; i++) { float target = i == S.sel ? 1.0f : 0.0f; S.sel_anim[i] += (target - S.sel_anim[i]) * (float)(1 - exp(-dt * 14)); }
    /* keep the selection in view: centre it, without scrolling past either end (targets use the opened sizes) */
    float total = 0, ys = 0;
    for (int i = 0; i < g_nslot; i++) { float h = g_slot[i].is_new ? H_NEW : i == S.sel ? H_OPEN : H_BASE; if (i == S.sel) ys = total + h / 2; total += h + GAP; }
    float view = LIST_BOT - list_top(), want = ys - view / 2;
    if (want > total - GAP - view) want = total - GAP - view;
    if (want < 0) want = 0;
    S.scroll += (want - S.scroll) * (float)(1 - exp(-dt * 10));
}
void fit(int cw, int ch) { S.scale = fminf(cw / W, ch / H); S.ox = (cw - W * S.scale) / 2; S.oy = (ch - H * S.scale) / 2; }

/* a part of a WIC bitmap as a PNG */
bool png_write(IWICImagingFactory *wic, IWICBitmapSource *src, const char *path) {
    IWICStream *st = NULL; IWICBitmapEncoder *enc = NULL; IWICBitmapFrameEncode *fr = NULL; bool ok = false; UINT w = 0, h = 0;
    WCHAR wp[MAX_PATH]; MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, MAX_PATH); src->GetSize(&w, &h);
    if (SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(wp, GENERIC_WRITE)) && SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc))
        && SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, NULL)) && SUCCEEDED(fr->Initialize(NULL))) {
        WICPixelFormatGUID pf = GUID_WICPixelFormat32bppPBGRA; fr->SetSize(w, h); fr->SetPixelFormat(&pf);
        ok = SUCCEEDED(fr->WriteSource(src, NULL)) && SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
    }
    rel(fr); rel(enc); rel(st);
    return ok;
}
/* SPLAT_UI_DUMP=<folder> (tools/90, the layout editor): bg.png = the screen without its elements, <id>.png = each element alone
 * (transparent, cut to what it drew), layers.txt = one line per element: id|parent|x|y|w|h|ax|ay|dx|dy|scale|opacity|hide|kinds|text */
void ui_dump(IWICImagingFactory *wic, IWICBitmap *bmp, const char *dir) {
    CreateDirectoryA(dir, NULL);
    char p[MAX_PATH]; snprintf(p, sizeof p, "%s\\layers.txt", dir);
    FILE *f = fopen(p, "wb"); if (!f) return;
    int frame = g_ui_frame, n = 0, on[96], non = 0;
    for (int i = 0; i < g_nui; i++) if (g_ui[i].frame == frame) on[non++] = i;      // drawn on this screen (each pass below counts a frame)
    g_ui_target = ""; draw();                            // everything but the elements
    snprintf(p, sizeof p, "%s\\bg.png", dir); png_write(wic, bmp, p);
    for (int k = 0; k < non; k++) {
        UiEl &e = g_ui[on[k]];
        g_ui_target = e.id; draw();
        WICRect all = {0, 0, (INT)W, (INT)H}; IWICBitmapLock *lk = NULL; UINT stride = 0, sz = 0; BYTE *px = NULL;
        int x0 = (int)W, y0 = (int)H, x1 = -1, y1 = -1;
        if (SUCCEEDED(bmp->Lock(&all, WICBitmapLockRead, &lk)) && SUCCEEDED(lk->GetStride(&stride)) && SUCCEEDED(lk->GetDataPointer(&sz, &px)))
            for (int y = 0; y < (int)H; y++) for (int x = 0; x < (int)W; x++) if (px[y * stride + x * 4 + 3] > 2) { if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
        rel(lk);
        if (x1 < 0) { x0 = (int)e.ax; y0 = (int)e.ay; x1 = x0; y1 = y0; }      // drew nothing visible (still listed: the editor shows its point)
        WICRect r = {x0, y0, x1 - x0 + 1, y1 - y0 + 1};
        IWICBitmapClipper *cl = NULL;
        if (SUCCEEDED(wic->CreateBitmapClipper(&cl)) && SUCCEEDED(cl->Initialize(bmp, &r))) { snprintf(p, sizeof p, "%s\\%s.png", dir, e.id); png_write(wic, cl, p); }
        rel(cl);
        char tx[100]; snprintf(tx, sizeof tx, "%s", e.def_text); for (char *c = tx; *c; c++) if (*c == '|' || *c == '\n') *c = ' ';
        fprintf(f, "%s|%s|%d|%d|%d|%d|%.1f|%.1f|%.1f|%.1f|%.3f|%.3f|%d|%d|%s\n", e.id, e.parent, x0, y0, r.Width, r.Height, e.ax, e.ay, e.dx, e.dy, e.sc, e.op, e.hide, e.kinds, tx);
        n++;
    }
    {   UiEl *c = ui_find("bg.color", false);            // not drawn as an element: listed for its colour
        if (c) fprintf(f, "bg.color||0|0|0|0|0|0|0|0|1|1|0|%d|\n", UK_COL); }
    fclose(f);
    g_ui_target = NULL; g_ui_frame = frame;
    printf("save picker: UI layers: %d elements in %s\n", n, dir);
}

int shot(const char *path) {                             // test aid: render offscreen to a PNG
    IWICImagingFactory *wic = NULL; IWICBitmap *bmp = NULL; int ok = 0;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return 0;
    UINT sw = (UINT)W, sh = (UINT)H; if (const char *z = getenv("SPLAT_PICKER_SHOT_SIZE")) { unsigned a = 0, b = 0; if (sscanf(z, "%ux%u", &a, &b) == 2 && a >= 320 && b >= 200 && a <= 7680 && b <= 4320) { sw = a; sh = b; } }      // test aid: another window shape
    wic->CreateBitmap(sw, sh, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp);
    if (bmp && SUCCEEDED(S.fac->CreateWicBitmapRenderTarget(bmp, D2D1::RenderTargetProperties(), &S.rt))) {
        make_resources(); fit((int)sw, (int)sh);
        const char *e = getenv("SPLAT_PICKER_RIBBONS"); g_fake_ribbons = e ? atoi(e) : 0;
        e = getenv("SPLAT_PICKER_SCREEN"); if (S.screen != 2) S.screen = e ? atoi(e) : 0;      // 0 main menu, 1 save cards (2 = the wizard, from wz_init)
        e = getenv("SPLAT_WIZARD_FAKE"); if (e && S.screen == 2) {      // the wizard with made-up states: 1 files chosen, 2 building, 3 failed, 4 built
            int k = atoi(e); g_wz_fake = k >= 1;
            if (k >= 1) { snprintf(Z.file[WF_GAME], MAX_PATH, "D:\\Switch\\Splatoon 2 [0100F8F0000A2000].nsp"); snprintf(Z.file[WF_UPDATE], MAX_PATH, "D:\\Switch\\Splatoon 2 v5.5.2 [0100F8F0000A2800].nsp");
                          snprintf(Z.file[WF_DLC], MAX_PATH, "D:\\Switch\\Octo Expansion [0100F8F0000A3001].nsp"); snprintf(Z.file[WF_PROD], MAX_PATH, "C:\\Users\\you\\.switch\\prod.keys"); Z.game_folder = 0; Z.sel = WB_NEXT; }
            if (k == 2) { Z.frac = 0.43f; snprintf(Z.line, sizeof Z.line, "Compiling the game: 2104/4880 files (about 21 min left)"); for (int i = 0; i < 4; i++) Z.st[i] = 2; Z.st[4] = 1; Z.t_start = -60 * 14; }
            if (k == 3) { Z.frac = 0.06f; Z.st[0] = 2; Z.st[1] = 3; Z.failed = 1; Z.sel = 0; snprintf(Z.err, sizeof Z.err, "This is game version 5.5.1 (build id 0F2B...), Splat2nRecomp needs 5.5.2: choose the 5.5.2 update file."); }
            if (k == 4) { Z.frac = 1; for (int i = 0; i < 8; i++) Z.st[i] = 2; Z.finished = 1; Z.t_start = -60 * 47; Z.t_end = 0; snprintf(Z.line, sizeof Z.line, "Splat2nRecomp is built"); }
            e = getenv("SPLAT_PICKER_PAD"); if (e) S.pad = atoi(e) != 0;
        }
        e = getenv("SPLAT_PICKER_MAIN"); S.main_sel = e ? atoi(e) % MM_N : 0; if (!mm_live(S.main_sel)) mm_move(1);
        e = getenv("SPLAT_PICKER_OPT"); S.panel = e ? atoi(e) : 0;      // 1 Options, 2 Mods
        e = getenv("SPLAT_PICKER_OPT_TAB"); if (e && S.panel == 2) { m_tab(atoi(e)); e = getenv("SPLAT_PICKER_OPT_ROW"); if (e) M.sel = atoi(e); }      // Mods
        e = getenv("SPLAT_PICKER_OPT_TAB"); if (e && S.panel == 1) { opt_tab(atoi(e)); e = getenv("SPLAT_PICKER_OPT_ROW"); if (e) O.sel = atoi(e); }      // Options tab 0..2, row
        g_nosaves_test = getenv("SPLAT_PICKER_NOSAVES") && atoi(getenv("SPLAT_PICKER_NOSAVES"));
        e = getenv("SPLAT_PICKER_SEL"); S.sel = e ? (atoi(e) < 0 ? (g_nslot ? g_nslot - 1 : 0) : atoi(e) % (g_nslot ? g_nslot : 1)) : 0;      // -1 = the last card (New save)
        e = getenv("SPLAT_PICKER_NAME"); if (e && g_slot[S.sel].is_new) { S.naming = 1; snprintf(S.newname, sizeof S.newname, "%s", e); }
        e = getenv("SPLAT_PICKER_MENU"); if (e && !g_slot[S.sel].is_new) { S.screen = 1; kettle_start(); int n = atoi(e); if (n >= 300) { v_tab(2); n -= 300; } else if (n >= 200) { v_tab(1); n -= 200; } if (n > 0) { S.menu_sel = n - 1; if (!S.vtab && n - 1 < 5) S.hsec = n - 1; } }      /* the visualizer open: n = item+1 (101..103 the start buttons), +200 = the Octo tab; 0 = as opened */
        e = getenv("SPLAT_PICKER_TIME"); double tt = e ? atof(e) : 1.2;
        for (S.t = 0; S.t < tt; S.t += 1 / 60.0) update(1 / 60.0);
        draw();
        IWICStream *st = NULL; IWICBitmapEncoder *enc = NULL; IWICBitmapFrameEncode *fr = NULL;
        WCHAR wp[MAX_PATH]; MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, MAX_PATH);
        if (SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(wp, GENERIC_WRITE)) && SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc))
            && SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, NULL)) && SUCCEEDED(fr->Initialize(NULL))) {
            WICPixelFormatGUID pf = GUID_WICPixelFormat32bppPBGRA; fr->SetSize(sw, sh); fr->SetPixelFormat(&pf);
            ok = SUCCEEDED(fr->WriteSource(bmp, NULL)) && SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
        }
        rel(fr); rel(enc); rel(st);
        if (const char *dd = getenv("SPLAT_UI_DUMP")) ui_dump(wic, bmp, dd);
        free_resources(); rel(S.rt);
    }
    rel(bmp); rel(wic);
    printf("save picker: test picture %s %s\n", path, ok ? "written" : "NOT written");
    return ok;
}

} // namespace

// The chosen slot's folder name (saves\<name>), or NULL when the player closed the screen.
extern "C" int splat2_save_picker_kettle(void) { return S.kettle; }
// The start menu's choice: 1 Octo Canyon (World), 2 Deepsea Metro (CentralOcta), 3 campaign kettle; 0 = as the save left off.
extern "C" int splat2_save_picker_start(void) { return S.start; }
extern "C" const char *splat2_save_picker(void) {
    static char result[48];
    load_art();
    scan_slots();
    ui_find_path(); ui_load();                           // the editable layout (layout.ini), if there is one
    if (!mm_live(S.main_sel)) mm_move(1);                // no save yet: Continue is greyed out
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &S.fac))) return "";
    make_fonts();
    const char *shot_path = getenv("SPLAT_PICKER_SHOT");
    wz_init();                                           // the game not built on this PC yet: the first-run wizard
    shd_init(!(shot_path && shot_path[0]) && S.screen != 2);
    if (getenv("SPLAT_PICKER_PANEL")) G.open = 1;        // test aid: the shot with the shader panel open
    if (getenv("SPLAT_PICKER_PANEL") && atoi(getenv("SPLAT_PICKER_PANEL")) == 2 && shot_path && shot_path[0]) {      // ... and made-up numbers of a running builder
        static SbShared fake = {};
        G.sb = &fake; G.proc = GetCurrentProcess(); G.sel = SH_ROW_GO;
        fake.state = SB_WORKING; fake.eta_s = 754; fake.stages = 4210; fake.nbig = 2; fake.big_kb[0] = 27; fake.big_pct[0] = 45; fake.big_kb[1] = 19; fake.big_pct[1] = 80;
        fake.wt_total[0] = 100; fake.wt_done[0] = 100; fake.wt_total[1] = 100; fake.wt_done[1] = 34;
        snprintf(fake.line, sizeof fake.line, "Game start: Fld_Plaza00");
    }
    if (shot_path && shot_path[0]) { shot(shot_path); return ""; }

    WNDCLASSA wc = {}; wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "Splat2nRecompSavePicker";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hIcon = LoadIconA(GetModuleHandleA(NULL), MAKEINTRESOURCEA(1));
    RegisterClassA(&wc);
    RECT r = {0, 0, (LONG)W, (LONG)H}; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    S.hwnd = CreateWindowExA(0, wc.lpszClassName, "Splat2nRecomp", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                             (GetSystemMetrics(SM_CXSCREEN) - ww) / 2, (GetSystemMetrics(SM_CYSCREEN) - wh) / 2, ww, wh, NULL, NULL, wc.hInstance, NULL);
    if (!S.hwnd) return "";
    SetForegroundWindow(S.hwnd);
    LARGE_INTEGER fq, t0, now; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
    double last = 0; bool quit = false;
    while (!quit) {
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) { if (msg.message == WM_QUIT) quit = true; TranslateMessage(&msg); DispatchMessageA(&msg); }
        if (quit) break;
        QueryPerformanceCounter(&now); S.t = (double)(now.QuadPart - t0.QuadPart) / fq.QuadPart;
        double dt = S.t - last; last = S.t; if (dt > 0.1) dt = 0.1;
        if (!S.rt) {
            RECT cr; GetClientRect(S.hwnd, &cr);
            if (FAILED(S.fac->CreateHwndRenderTarget(D2D1::RenderTargetProperties(), D2D1::HwndRenderTargetProperties(S.hwnd, D2D1::SizeU(cr.right, cr.bottom)), &S.hrt))) break;
            S.rt = S.hrt; make_resources();
        }
        { RECT cr; GetClientRect(S.hwnd, &cr); fit(cr.right, cr.bottom); }
        if (GetForegroundWindow() == S.hwnd) poll_pad(S.t);
        update(dt);
        shd_poll();
        wz_poll();
        draw();                                          // Present waits for the display's refresh
        if (S.chosen_at >= 0 && S.t - S.chosen_at > 0.6) {
            if (shd_running()) shd_stop();               // the shader builder saves the cache and ends before the game starts
            else if (!result[0]) { snprintf(result, sizeof result, "%s", g_slot[S.chosen].name); DestroyWindow(S.hwnd); }
        }
        if (G.quit_after && !shd_running() && S.hwnd && IsWindow(S.hwnd)) DestroyWindow(S.hwnd);
        if (IsIconic(S.hwnd)) Sleep(30);
    }
    free_resources(); rel(S.hrt); S.rt = NULL;
    for (int i = 0; i < g_nfmt; i++) rel(g_fmt[i].f);
    g_nfmt = 0;
    if (result[0]) printf("save picker: slot saves\\%s\n", result);
    if (result[0] && !G.first) { _putenv("SPLAT_PREP_FIRST=0"); SetEnvironmentVariableA("SPLAT_PREP_FIRST", "0"); }      // the shader panel: no first-start wait screen
    return result[0] ? result : NULL;
}
