// SPDX-License-Identifier: GPL-3.0-or-later
// Splat2PC save-slot screen (MODDED_FEATURES.md M005): opens before the game boots when Play.bat starts it (SPLAT_PICKER=1).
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
#include <d2d1.h>
#include <dwrite_3.h>
#include <wincodec.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
extern "C" {
#include "nx_formats.h"
#include "input_glyph.h"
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
void load_art() {
    static bool done; if (done) return; done = true;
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
};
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
    int zap = 0, scr = 0, sar = 0;
    for (int r = 0; r < 128; r++) if (u32(0x3ad48 + (size_t)r * 0x3c) == 28) s.canyon = true;      // campaign kettle (stage 28)
    for (int r = 0; r < 40; r++) {
        size_t o = 0x3ad48 + (size_t)r * 0x3c;
        if (u32(o) < 1 || u32(o) > 40) continue;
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
    HWND hwnd = NULL;
    int sel = 0; float scroll = 0, sel_anim[64] = {};
    int kettle = 0;                                      // start in the campaign kettle (start menu)
    int start = 0;                                       // start menu choice: 0 = as saved, 1 Octo Canyon, 2 Deepsea Metro, 3 kettle
    int menu = 0, menu_sel = 0;                          // right-click / K: the start menu is open
    int naming = 0, skip_char = 0; char newname[40] = ""; char msg[96] = ""; double msg_until = 0;
    double t = 0, chosen_at = -1; int chosen = -1;
    bool pad = false; float scale = 1, ox = 0, oy = 0;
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
    for (int i = 0; i < 9; i++) { S.weapon[i] = make_bitmap(g_art.weapon[i], {1, 1, 1}, 1); S.weapon_off[i] = make_bitmap(g_art.weapon[i], {0.02f, 0.01f, 0.03f}, 0.85f, true); }
    S.cake = make_bitmap(g_art.cake, {1, 1, 1}, 1); S.thang = make_bitmap(g_art.thang, {1, 1, 1}, 1);
    S.tram = make_bitmap(g_art.tram, {1, 1, 1}, 1); S.oct_logo = make_bitmap(g_art.oct_logo, {1, 1, 1}, 1);
    if (input_glyph_ready()) for (int i = 0; i < 4; i++) { S.icons[i] = make_icon(GLYPH_KBM, ICON_KBM[i], &S.icon_w[i]); S.icons[4 + i] = make_icon(GLYPH_XBOX, ICON_PAD[i], &S.icon_w[4 + i]); }
}
void free_resources() {
    rel(S.br); rel(S.band_y); rel(S.band_p); rel(S.squid); rel(S.cover);
    for (auto &b : S.splash) rel(b);
    for (auto &b : S.icons) rel(b);
    for (auto &b : S.glyph) rel(b);
    for (int i = 0; i < 9; i++) { rel(S.weapon[i]); rel(S.weapon_off[i]); }
    rel(S.cake); rel(S.thang); rel(S.tram); rel(S.oct_logo);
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

// ------------------------------------------------------------------ layout: a vertical list of wide cards
/* a card is a slot's ink with a splattered right edge, the save book overlapping its left edge. The small card shows the
 * trackers of the mode played last; the selected card opens up to show both modes. */
const float LIST_X = 300, CARD_W = 830, H_BASE = 138, H_OPEN = 228, H_NEW = 84, GAP = 18, LIST_TOP = 116, LIST_BOT = 612;
float card_h(int i) {
    if (g_slot[i].is_new) return H_NEW + (S.naming && S.sel == i ? 44.0f : 0.0f);
    return H_BASE + (H_OPEN - H_BASE) * S.sel_anim[i];
}
float card_y0(int i) { float y = LIST_TOP; for (int k = 0; k < i; k++) y += card_h(k) + GAP; return y; }     // unscrolled
float card_y(int i) { return card_y0(i) - S.scroll; }
int card_at(float x, float y) {
    for (int i = 0; i < g_nslot; i++) { float cy = card_y(i); if (x >= LIST_X - 110 && x < LIST_X + CARD_W && y >= cy && y < cy + card_h(i) && y > LIST_TOP - 20 && y < LIST_BOT + 10) return i; }
    return -1;
}

void draw_band(ID2D1Bitmap *b, float y, float h, float speed, float op) {
    if (!b) return;
    /* the texture's first and last columns blur into transparent under filtering: draw from 2 texels in, overlapping by 1 px */
    D2D1_SIZE_F z = b->GetSize();
    float tw = h * (z.width - 4) / z.height, off = fmodf((float)S.t * speed, tw - 1);
    D2D1_RECT_F src = D2D1::RectF(2, 0, z.width - 2, z.height);
    for (float x = -off - tw; x < W + tw; x += tw - 1) S.rt->DrawBitmap(b, D2D1::RectF(x, y, x + tw, y + h), op, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &src);
}
void draw_background() {
    S.rt->Clear(c4(BG));
    if (S.squid) {                                       // the squid pattern, tilted, drifting
        D2D1_MATRIX_3X2_F old; S.rt->GetTransform(&old);
        S.rt->SetTransform(D2D1::Matrix3x2F::Rotation(-14, D2D1::Point2F(W / 2, H / 2)) * old);
        float step = 150, off = fmodf((float)S.t * 14, step);
        for (int r = -3; r < 9; r++) for (int c = -3; c < 13; c++) {
            float x = c * step + (r & 1) * step / 2 - off, y = r * step + off * 0.5f;
            S.rt->DrawBitmap(S.squid, D2D1::RectF(x, y, x + 96, y + 96), 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
        S.rt->SetTransform(old);
    }
}
void draw_bands() {                                      // over the list, so cards scroll under them
    draw_band(S.band_y, -96, 220, 40, 1);                // header: yellow zigzag band
    D2D1_MATRIX_3X2_F old; S.rt->GetTransform(&old);
    S.rt->SetTransform(D2D1::Matrix3x2F::Rotation(-2.0f, D2D1::Point2F(W / 2, 50)) * old);
    for (int k = 0; k < 8; k++)                         /* dark outline, then white */
        text("CHOOSE A SAVE FILE", 3.0f * cosf(k * 0.785f), -18 + 3.0f * sinf(k * 0.785f) + 2, W, AL_C, true, 44, D2D1::ColorF(0.10f, 0.05f, 0.15f, 1));
    text("CHOOSE A SAVE FILE", 0, -18, W, AL_C, true, 44, D2D1::ColorF(1, 1, 1, 1));
    S.rt->SetTransform(old);
    draw_band(S.band_p, H - 100, 160, -30, 1);           // footer: pink zigzag band
}

/* text with a dark outline (stays readable on any ink) */
void otext(const char *s, float x, float y, float w, int al, bool bold, float size, D2D1_COLOR_F col) {
    float o = size > 26 ? 2.5f : 1.8f;
    for (int k = 0; k < 8; k++) text(s, x + o * cosf(k * 0.785f), y + o * sinf(k * 0.785f) + 1, w, al, bold, size, D2D1::ColorF(0.05f, 0.02f, 0.08f, 0.85f * col.a));
    text(s, x, y, w, al, bold, size, col);
}
float tw(const char *s, bool bold, float size) { WCHAR w[96]; MultiByteToWideChar(CP_UTF8, 0, s, -1, w, 96); return text_w(w, bold, size); }
/* one tracker: icon + value; returns the x after it */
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

void draw_card(int i) {
    Slot &s = g_slot[i];
    float x = LIST_X, y = card_y(i), h = card_h(i), sel = S.sel_anim[i];
    if (y + h < LIST_TOP - 60 || y > LIST_BOT + 60) return;
    float sc = 1 + 0.03f * sel, cx = x + CARD_W / 2, cy = y + h / 2;
    D2D1_MATRIX_3X2_F old; S.rt->GetTransform(&old);
    S.rt->SetTransform(D2D1::Matrix3x2F::Scale(sc, sc, D2D1::Point2F(cx, cy)) * old);
    Col ink = s.is_new ? Col{0.17f, 0.13f, 0.23f} : card_col(s);
    float body_r = x + CARD_W - 70;                      // the right end melts into a splat
    D2D1_ROUNDED_RECT rr = {D2D1::RectF(x, y, body_r, y + h), 18, 18};
    S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.45f));
    D2D1_ROUNDED_RECT sh = rr; sh.rect.left += 7; sh.rect.top += 9; sh.rect.right += 7; sh.rect.bottom += 9; S.rt->FillRoundedRectangle(sh, S.br);
    if (!s.is_new) bitmap(i < 64 ? S.splash[i] : NULL, body_r + 4, cy, h * 0.95f + 40, h * 0.85f + 30, s.tilt * 6);
    S.br->SetColor(c4(ink)); S.rt->FillRoundedRectangle(rr, S.br);
    if (sel > 0.01f) { S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.55f * sel)); S.rt->DrawRoundedRectangle(rr, S.br, 3); }
    float bob = sel * 3 * sinf((float)S.t * 3.0f);
    if (s.is_new) {
        bitmap(i < 64 ? S.splash[i] : NULL, x - 4, y + H_NEW / 2, 130, 130, s.tilt * 8);
        float px = x - 4, py = y + H_NEW / 2 + bob;              /* a plus, drawn (the font's "+" sits oddly) */
        S.br->SetColor(D2D1::ColorF(0.10f, 0.05f, 0.15f, 1));
        S.rt->FillRoundedRectangle({D2D1::RectF(px - 26, py - 8, px + 26, py + 8), 4, 4}, S.br);
        S.rt->FillRoundedRectangle({D2D1::RectF(px - 8, py - 26, px + 8, py + 26), 4, 4}, S.br);
        otext("NEW SAVE", x + 70, y - 2, 400, AL_L, true, 34, D2D1::ColorF(1, 1, 1, 1));
        if (S.naming && S.sel == i) {
            D2D1_ROUNDED_RECT box = {D2D1::RectF(x + 70, y + 62, x + 470, y + 104), 10, 10};
            S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.5f)); S.rt->FillRoundedRectangle(box, S.br);
            S.br->SetColor(D2D1::ColorF(1, 1, 1, 1)); S.rt->DrawRoundedRectangle(box, S.br, 2);
            char shown[64]; snprintf(shown, sizeof shown, "%s%s", S.newname, fmodf((float)S.t, 1.0f) < 0.55f ? "_" : " ");
            text(shown, x + 84, y + 58, 380, AL_L, true, 24, D2D1::ColorF(1, 1, 1, 1));
            otext("Letters, digits, - and _", x + 486, y + 70, 260, AL_L, false, 16, D2D1::ColorF(1, 1, 1, 0.9f));
        } else otext("Start a new game in a new slot", x + 70, y + 46, 500, AL_L, false, 20, D2D1::ColorF(1, 1, 1, 0.9f));
    } else {
        /* the save book, over the left edge */
        float bs = H_BASE * 0.95f;
        bitmap(S.cover, x - 8, y + H_BASE / 2 + bob, bs, bs, -6 + s.tilt * 0.5f);
        float tx = x + 84;
        otext(s.title, tx, y - 8, 420, AL_L, true, 38, D2D1::ColorF(1, 1, 1, 1));
        /* the hero weapons, top right: locked ones blacked out */
        const float ws = 48, wx0 = body_r - 12 - 9 * (ws + 2);
        for (int k = 0; k < 9; k++) {
            const char *wf = s.stat[ST_WEAPONS];
            bool on = wf[0] ? (k < (int)strlen(wf) && wf[k] == '1') : (k == 0 && s.has_save);
            ID2D1Bitmap *b = on ? S.weapon[k] : S.weapon_off[k];
            if (b) S.rt->DrawBitmap(b, D2D1::RectF(wx0 + k * (ws + 2), y + 12, wx0 + k * (ws + 2) + ws, y + 12 + ws), 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
        char lv[48]; snprintf(lv, sizeof lv, "Lv. %s", s.stat[ST_LEVEL][0] ? s.stat[ST_LEVEL] : "?");
        otext(lv, tx, y + 44, 200, AL_L, true, 24, D2D1::ColorF(1, 1, 1, 1));
        otext(s.when, tx + tw(lv, true, 24) + 22, y + 49, 400, AL_L, false, 17, D2D1::ColorF(1, 1, 1, 0.75f));
        bool metro_last = !_stricmp(s.stat[ST_LAST], "metro");
        mode_row(s, metro_last, tx, y + 102, 1);
        if (sel > 0.02f) {                               // opened: the other mode too
            float a = sel * sel;
            S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.22f * a));
            S.rt->DrawLine(D2D1::Point2F(tx, y + 140), D2D1::Point2F(body_r - 20, y + 140), S.br, 2);
            S.rt->PushAxisAlignedClip(D2D1::RectF(x, y, body_r + 40, y + h), D2D1_ANTIALIAS_MODE_ALIASED);
            mode_row(s, !metro_last, tx, y + 184, a);
            S.rt->PopAxisAlignedClip();
        }
    }
    S.rt->SetTransform(old);
}

void shd_footer_text(char *o, size_t n); bool shd_running();      // the shader panel (below)
void draw_footer() {
    const char *lab[4] = {"Choose", "Play", "New save", "Quit"};
    if (S.naming) { lab[1] = "Create"; lab[3] = "Cancel"; }
    float x = 70, y = H - 72;
    for (int i = 0; i < 4; i++) {
        if (S.naming && i == 2) continue;
        ID2D1Bitmap *ic = S.icons[(S.pad ? 4 : 0) + i];
        if (ic) { D2D1_SIZE_F z = ic->GetSize(); float h = 40, w = z.width * h / z.height; S.rt->DrawBitmap(ic, D2D1::RectF(x, y - 4, x + w, y - 4 + h), 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR); x += w + 8; }
        WCHAR wl[32]; MultiByteToWideChar(CP_UTF8, 0, lab[i], -1, wl, 32);
        text(lab[i], x, y - 10, 300, AL_L, true, 24, D2D1::ColorF(1, 1, 1, 1), true);
        x += text_w(wl, true, 24) + 44;
    }
    if (!S.naming) text(S.pad ? "X: start in..." : "Right-click / K: start in...", x, y - 2, 360, AL_L, false, 18, D2D1::ColorF(1, 1, 1, 0.75f));
    text("Splat2PC", W - 260, y - 2, 200, AL_R, false, 18, D2D1::ColorF(1, 1, 1, 0.75f));
    { char sf[96]; shd_footer_text(sf, sizeof sf); otext(sf, W - 620, 66, 560, AL_R, true, 18, shd_running() ? c4(YELLOW) : D2D1::ColorF(1, 1, 1, 0.8f)); }      // top right: the shader builder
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
void shd_start() {
    if (shd_running()) return;
    if (!(G.groups & 31)) { say("Tick at least one shader group first"); return; }
    if (!G.map) {
        snprintf(G.shm, sizeof G.shm, "Local\\Splat2PC_Shaders_%lu", GetCurrentProcessId());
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
    S.br->SetColor(c4(BG, 0.97f)); S.rt->FillRoundedRectangle(rr, S.br);
    S.br->SetColor(c4(YELLOW)); S.rt->DrawRoundedRectangle(rr, S.br, 3);
    otext("SHADERS", SP_X + 30, SP_Y - 8, 400, AL_L, true, 36, c4(YELLOW));
    char st[64]; snprintf(st, sizeof st, "Builder: %s", shd_state_word());
    text(st, SP_X + SP_W - 330, SP_Y + 4, 300, AL_R, true, 20, D2D1::ColorF(1, 1, 1, 0.85f));
    text("Compiling shaders before you play removes stutter and black flashes. It runs while this screen is open;", SP_X + 30, SP_Y + 44, SP_W - 60, AL_L, false, 17, D2D1::ColorF(1, 1, 1, 0.8f));
    text("starting a save stops it, and it goes on from there next time (nothing made is lost).", SP_X + 30, SP_Y + 66, SP_W - 60, AL_L, false, 17, D2D1::ColorF(1, 1, 1, 0.8f));
    for (int r = 0; r < SH_NROW; r++) {
        if (!shd_row_live(r)) continue;
        float x0, x1, y = shd_row_y(r), h = shd_row_h(r); shd_row_x(r, &x0, &x1);
        bool on = r == G.sel;
        if (r >= SH_ROW_GO) {                            // the buttons
            S.br->SetColor(on ? c4(PINK) : D2D1::ColorF(1, 1, 1, 0.12f));
            S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x0, y, x1, y + h), 12, 12), S.br);
            const char *lab = r == SH_ROW_STOP ? (G.stopping ? "SAVING..." : "STOP") : !shd_running() ? "START" : G.sb && G.sb->cmd == SB_PAUSE ? "RESUME" : "PAUSE";
            otext(lab, x0, y - 7, x1 - x0, AL_C, true, 26, D2D1::ColorF(1, 1, 1, 1));
            continue;
        }
        if (on) { S.br->SetColor(c4(PINK, 0.55f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x0, y, x1, y + h), 10, 10), S.br); }
        bool ticked = r < SB_NGROUP ? (G.groups >> r & 1) != 0 : r == SH_ROW_AUTO ? G.autorun != 0 : G.first != 0;
        float bs = 24, bx = x0 + 16, by = y + (h - bs) / 2;      // the check box
        S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.9f)); S.rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, by, bx + bs, by + bs), 5, 5), S.br, 2.5f);
        if (ticked) { S.br->SetColor(c4(YELLOW)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx + 5, by + 5, bx + bs - 5, by + bs - 5), 3, 3), S.br); }
        if (r < SB_NGROUP) {
            float dim = ticked ? 1.0f : 0.55f;
            otext(SH_NAME[r], bx + 40, y - 11, 420, AL_L, true, 22, D2D1::ColorF(1, 1, 1, dim));
            text(SH_DESC[r], bx + 40, y + 22, 330, AL_L, false, 15, D2D1::ColorF(1, 1, 1, 0.7f * dim));
            bool known; float k = shd_frac(r, &known);
            float px0 = SP_X + 470, px1 = SP_X + SP_W - 140, py = y + h / 2 - 8;      // the bar
            S.br->SetColor(D2D1::ColorF(1, 1, 1, 0.15f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px0, py, px1, py + 16), 8, 8), S.br);
            if (known && k > 0) { S.br->SetColor(c4(k >= 1 ? YELLOW : INKS[1], dim)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px0, py, px0 + (px1 - px0) * k, py + 16), 8, 8), S.br); }
            char pc[32];
            bool done = shd_running() ? (G.sb->wt_total[r] > 0 && G.sb->wt_done[r] >= G.sb->wt_total[r]) || (G.sb->files_total[r] > 0 && G.sb->files_done[r] >= G.sb->files_total[r]) : shd_group_done(r);
            if (done) snprintf(pc, sizeof pc, "done");
            else if (!known) snprintf(pc, sizeof pc, "not yet");
            else snprintf(pc, sizeof pc, "%d%%", (int)(k * 100));
            text(pc, px1 + 12, y + h / 2 - 25, 120, AL_L, true, 20, D2D1::ColorF(1, 1, 1, dim));
        } else {
            const char *lab = r == SH_ROW_AUTO ? "Start automatically when this screen opens" : "Wait screen at the first game start (off: at its loading screens)";
            text(lab, bx + 40, y + h / 2 - 23, SP_W - 120, AL_L, true, 19, D2D1::ColorF(1, 1, 1, 0.95f));
        }
    }
    float ly = shd_row_y(SH_ROW_GO) + 54;                // the builder's own lines
    if (shd_running() && G.sb) {
        char a[200], tl[40]; fmt_time(G.sb->eta_s, tl, sizeof tl);
        snprintf(a, sizeof a, "%s  |  %s  |  %lld parts made  |  %.1f GB", G.sb->line[0] ? G.sb->line : "Starting", tl, (long long)G.sb->stages, G.sb->mem_mb / 1024.0);
        text(a, SP_X + 30, ly, SP_W - 60, AL_L, false, 16, D2D1::ColorF(1, 1, 1, 0.85f));
        for (int i = 0; i < G.sb->nbig && i < 3; i++) {
            snprintf(a, sizeof a, "LARGE %d KB  %d %%  %d:%02d", G.sb->big_kb[i], G.sb->big_pct[i], G.sb->big_s[i] / 60, G.sb->big_s[i] % 60);      // the seconds keep moving when the estimate runs out
            text(a, SP_X + 30 + i * 250, ly + 22, 240, AL_L, true, 15, c4(YELLOW, 0.9f));
        }
    } else text(G.last_exit == 0 ? "All chosen groups are ready." : "Not running. START compiles the ticked groups; you can pause, or start a save at any time.", SP_X + 30, ly, SP_W - 60, AL_L, false, 16, D2D1::ColorF(1, 1, 1, 0.75f));
    text(S.pad ? "A: tick / press    B or View: close" : "Enter: tick / press    Esc or H: close", SP_X, SP_Y + SP_H - 40, SP_W, AL_C, false, 16, D2D1::ColorF(1, 1, 1, 0.6f));
}
/* starting a save or closing the screen while the builder runs: it saves the cache and stops first */
void draw_shd_saving() {
    S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.75f)); S.rt->FillRectangle(D2D1::RectF(0, 0, W, H), S.br);
    otext("SAVING SHADERS...", 0, H / 2 - 40, W, AL_C, true, 40, c4(YELLOW));
    char a[96]; snprintf(a, sizeof a, "keeping what was made so far (%d s)", (int)(S.t - G.stop_at));
    text(a, 0, H / 2 + 14, W, AL_C, false, 20, D2D1::ColorF(1, 1, 1, 0.85f));
}

void draw_menu();
void draw() {
    S.rt->BeginDraw();
    S.rt->SetTransform(D2D1::Matrix3x2F::Identity());
    S.rt->Clear(D2D1::ColorF(0, 0, 0, 1));
    S.rt->SetTransform(D2D1::Matrix3x2F::Scale(S.scale, S.scale) * D2D1::Matrix3x2F::Translation(S.ox, S.oy));
    S.rt->PushAxisAlignedClip(D2D1::RectF(0, 0, W, H), D2D1_ANTIALIAS_MODE_ALIASED);
    draw_background();
    for (int i = 0; i < g_nslot; i++) if (i != S.sel) draw_card(i);
    draw_card(S.sel);                                    // the chosen one on top (it is bigger)
    draw_bands();
    draw_footer();
    if (S.menu) draw_menu();
    if (G.open) draw_shaders();
    if (S.chosen_at >= 0) {                              // ink wipe from the card, then the game starts
        float k = (float)((S.t - S.chosen_at) / 0.55);
        float r = k * k * 1600, cx = LIST_X + CARD_W / 2, cy = card_y(S.chosen) + card_h(S.chosen) / 2;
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
const float MENU_W = 330, MENU_ROW = 54;
float menu_x() { return LIST_X + CARD_W - MENU_W - 24; }
float menu_y() { return card_y(S.sel) + 22; }
int menu_at(float x, float y) {
    if (x < menu_x() || x > menu_x() + MENU_W) return -1;
    int r = (int)floorf((y - menu_y() - 12) / MENU_ROW);
    return r >= 0 && r < 3 ? r : -1;
}
void kettle_start() {                                    // right-click / K: open the start menu on the selected save
    if (S.chosen_at >= 0 || S.naming) return;
    if (g_slot[S.sel].is_new) { say("Pick an existing save for the start menu"); return; }
    S.menu = 1; S.menu_sel = 0;
    for (int i = 0; i < 3; i++) if (!start_block(g_slot[S.sel], i)) { S.menu_sel = i; break; }
}
void menu_choose(int i) {
    if (i < 0 || i > 2) return;
    const char *why = start_block(g_slot[S.sel], i);
    if (why) { say(why); return; }
    S.menu = 0; S.start = i + 1; S.kettle = i == 2; activate();
}
void draw_menu() {
    float x = menu_x(), y = menu_y(), h = 3 * MENU_ROW + 24;
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(x, y, x + MENU_W, y + h), 16, 16);
    D2D1_ROUNDED_RECT sh = rr; sh.rect.left += 6; sh.rect.top += 8; sh.rect.right += 6; sh.rect.bottom += 8;
    S.br->SetColor(D2D1::ColorF(0, 0, 0, 0.5f)); S.rt->FillRoundedRectangle(sh, S.br);
    S.br->SetColor(c4(BG, 0.96f)); S.rt->FillRoundedRectangle(rr, S.br);
    S.br->SetColor(c4(g_slot[S.sel].ink)); S.rt->DrawRoundedRectangle(rr, S.br, 3);
    for (int i = 0; i < 3; i++) {
        float ry = y + 12 + i * MENU_ROW;
        bool on = i == S.menu_sel, ok = !start_block(g_slot[S.sel], i);
        if (on) { S.br->SetColor(c4(g_slot[S.sel].ink, 0.85f)); S.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x + 10, ry, x + MENU_W - 10, ry + MENU_ROW - 6), 10, 10), S.br); }
        otext(MENU_LAB[i], x + 26, ry + 8, MENU_W - 40, AL_L, true, 24, D2D1::ColorF(1, 1, 1, ok ? 1.0f : 0.35f));
    }
}
void back() {
    if (S.chosen_at >= 0) return;
    if (S.naming) { S.naming = 0; return; }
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
    if (G.open) {                                        // the shader panel: up / down, A press, B or View close
        if (down & 0x0004) shd_move(-1);
        if (down & 0x0008) shd_move(1);
        if (down & 0x1000) shd_activate(G.sel);
        if (down & (0x2000 | 0x0020)) G.open = 0;
        prev = b; return;
    }
    if ((down & 0x0020) && !S.naming && !S.menu && S.chosen_at < 0) { G.open = 1; if (!shd_row_live(G.sel)) G.sel = 0; prev = b; return; }      // View (Back): the shader panel
    if (S.menu) {                                        // the start menu: up / down, A choose, B close
        if (down & 0x0004) S.menu_sel = (S.menu_sel + 2) % 3;
        if (down & 0x0008) S.menu_sel = (S.menu_sel + 1) % 3;
        if (down & 0x1000) menu_choose(S.menu_sel);
        if (down & 0x2000) S.menu = 0;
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
    case WM_CLOSE: if (shd_running()) { shd_stop(); G.quit_after = true; return 0; } DestroyWindow(h); return 0;      /* the shader builder saves first */
    case WM_DESTROY: PostQuitMessage(0); return 0;
    case WM_SIZE: if (S.hrt) S.hrt->Resize(D2D1::SizeU(LOWORD(l), HIWORD(l))); return 0;
    case WM_KEYDOWN:
        S.pad = false;
        if (G.stopping && (S.chosen_at >= 0 || G.quit_after)) return 0;
        if (G.open) {                                    // the shader panel
            if (w == VK_UP || w == 'W') shd_move(-1);
            else if (w == VK_DOWN || w == 'S') shd_move(1);
            else if (w == VK_LEFT || w == 'A') { if (G.sel == SH_ROW_STOP) G.sel = SH_ROW_GO; }
            else if (w == VK_RIGHT || w == 'D') { if (G.sel == SH_ROW_GO && shd_row_live(SH_ROW_STOP)) G.sel = SH_ROW_STOP; }
            else if (w == VK_RETURN || w == VK_SPACE) shd_activate(G.sel);
            else if (w == VK_ESCAPE || w == 'H') G.open = 0;
            return 0;
        }
        if (w == 'H' && !S.naming && !S.menu && S.chosen_at < 0) { G.open = 1; if (!shd_row_live(G.sel)) G.sel = 0; return 0; }
        if (S.menu) {                                    // the start menu
            if (w == VK_UP || w == 'W') S.menu_sel = (S.menu_sel + 2) % 3;
            else if (w == VK_DOWN || w == 'S') S.menu_sel = (S.menu_sel + 1) % 3;
            else if (w == VK_RETURN || w == VK_SPACE) menu_choose(S.menu_sel);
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
        if (G.open) { int r = shd_row_at(x, y); if (r >= 0) G.sel = r; S.pad = false; return 0; }
        if (S.menu) { int r = menu_at(x, y); if (r >= 0) S.menu_sel = r; S.pad = false; return 0; }
        int c = card_at(x, y); if (c >= 0 && !S.naming && S.chosen_at < 0) S.sel = c; S.pad = false; return 0; }
    case WM_LBUTTONDOWN: { float x, y; to_logical((short)LOWORD(l), (short)HIWORD(l), &x, &y);
        if (G.stopping && (S.chosen_at >= 0 || G.quit_after)) return 0;
        if (G.open) { int r = shd_row_at(x, y); if (r >= 0) shd_activate(r); else if (x < SP_X || x > SP_X + SP_W || y < SP_Y || y > SP_Y + SP_H) G.open = 0; return 0; }
        if (y > 60 && y < 108 && x > W - 420 && !S.naming && !S.menu && S.chosen_at < 0) { G.open = 1; if (!shd_row_live(G.sel)) G.sel = 0; return 0; }      // the status at the top right
        if (S.menu) { int r = menu_at(x, y); if (r >= 0) menu_choose(r); else S.menu = 0; return 0; }
        int c = card_at(x, y); if (c >= 0 && (!S.naming || c == S.sel)) { S.sel = c; activate(); } return 0; }
    case WM_RBUTTONDOWN: { float x, y; to_logical((short)LOWORD(l), (short)HIWORD(l), &x, &y);
        if (G.open) { G.open = 0; return 0; }
        if (S.menu) { S.menu = 0; return 0; }
        int c = card_at(x, y); if (c >= 0 && !S.naming && S.chosen_at < 0) { S.sel = c; kettle_start(); } return 0; }
    case WM_MOUSEWHEEL: if (G.open) { shd_move(GET_WHEEL_DELTA_WPARAM(w) > 0 ? -1 : 1); return 0; } if (S.menu) { S.menu_sel = (S.menu_sel + (GET_WHEEL_DELTA_WPARAM(w) > 0 ? 2 : 1)) % 3; return 0; } move(GET_WHEEL_DELTA_WPARAM(w) > 0 ? -1 : 1); return 0;
    }
    return DefWindowProcA(h, m, w, l);
}

void update(double dt) {
    for (int i = 0; i < g_nslot && i < 64; i++) { float target = i == S.sel ? 1.0f : 0.0f; S.sel_anim[i] += (target - S.sel_anim[i]) * (float)(1 - exp(-dt * 14)); }
    /* keep the selection in view: centre it, without scrolling past either end (targets use the opened sizes) */
    float total = 0, ys = 0;
    for (int i = 0; i < g_nslot; i++) { float h = g_slot[i].is_new ? H_NEW : i == S.sel ? H_OPEN : H_BASE; if (i == S.sel) ys = total + h / 2; total += h + GAP; }
    float view = LIST_BOT - LIST_TOP, want = ys - view / 2;
    if (want > total - GAP - view) want = total - GAP - view;
    if (want < 0) want = 0;
    S.scroll += (want - S.scroll) * (float)(1 - exp(-dt * 10));
}
void fit(int cw, int ch) { S.scale = fminf(cw / W, ch / H); S.ox = (cw - W * S.scale) / 2; S.oy = (ch - H * S.scale) / 2; }

int shot(const char *path) {                             // test aid: render offscreen to a PNG
    IWICImagingFactory *wic = NULL; IWICBitmap *bmp = NULL; int ok = 0;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return 0;
    wic->CreateBitmap((UINT)W, (UINT)H, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp);
    if (bmp && SUCCEEDED(S.fac->CreateWicBitmapRenderTarget(bmp, D2D1::RenderTargetProperties(), &S.rt))) {
        make_resources(); fit((int)W, (int)H);
        const char *e = getenv("SPLAT_PICKER_SEL"); S.sel = e ? atoi(e) % (g_nslot ? g_nslot : 1) : 0;
        e = getenv("SPLAT_PICKER_NAME"); if (e && g_slot[S.sel].is_new) { S.naming = 1; snprintf(S.newname, sizeof S.newname, "%s", e); }
        e = getenv("SPLAT_PICKER_MENU"); if (e && !g_slot[S.sel].is_new) { S.menu = 1; S.menu_sel = atoi(e) - 1; }      /* the start menu open, that row lit */
        e = getenv("SPLAT_PICKER_TIME"); double tt = e ? atof(e) : 1.2;
        for (S.t = 0; S.t < tt; S.t += 1 / 60.0) update(1 / 60.0);
        draw();
        IWICStream *st = NULL; IWICBitmapEncoder *enc = NULL; IWICBitmapFrameEncode *fr = NULL;
        WCHAR wp[MAX_PATH]; MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, MAX_PATH);
        if (SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(wp, GENERIC_WRITE)) && SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc))
            && SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, NULL)) && SUCCEEDED(fr->Initialize(NULL))) {
            WICPixelFormatGUID pf = GUID_WICPixelFormat32bppPBGRA; fr->SetSize((UINT)W, (UINT)H); fr->SetPixelFormat(&pf);
            ok = SUCCEEDED(fr->WriteSource(bmp, NULL)) && SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
        }
        rel(fr); rel(enc); rel(st);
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
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &S.fac))) return "";
    make_fonts();
    const char *shot_path = getenv("SPLAT_PICKER_SHOT");
    shd_init(!(shot_path && shot_path[0]));
    if (getenv("SPLAT_PICKER_PANEL")) G.open = 1;        // test aid: the shot with the shader panel open
    if (getenv("SPLAT_PICKER_PANEL") && atoi(getenv("SPLAT_PICKER_PANEL")) == 2 && shot_path && shot_path[0]) {      // ... and made-up numbers of a running builder
        static SbShared fake = {};
        G.sb = &fake; G.proc = GetCurrentProcess(); G.sel = SH_ROW_GO;
        fake.state = SB_WORKING; fake.eta_s = 754; fake.stages = 4210; fake.nbig = 2; fake.big_kb[0] = 27; fake.big_pct[0] = 45; fake.big_kb[1] = 19; fake.big_pct[1] = 80;
        fake.wt_total[0] = 100; fake.wt_done[0] = 100; fake.wt_total[1] = 100; fake.wt_done[1] = 34;
        snprintf(fake.line, sizeof fake.line, "Game start: Fld_Plaza00");
    }
    if (shot_path && shot_path[0]) { shot(shot_path); return ""; }

    WNDCLASSA wc = {}; wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "Splat2PCSavePicker";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hIcon = LoadIconA(GetModuleHandleA(NULL), MAKEINTRESOURCEA(1));
    RegisterClassA(&wc);
    RECT r = {0, 0, (LONG)W, (LONG)H}; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    S.hwnd = CreateWindowExA(0, wc.lpszClassName, "Splat2PC - Save files", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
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
