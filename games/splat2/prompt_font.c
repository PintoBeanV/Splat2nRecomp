/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splatoon 2: the game's own button prompts ("Shoot with [ZR]!") in the player's device (recomp-only addition, M003).
 *
 * The prompts are pictograms of the bitmap font GambitPic.bffnt inside Font/BmpFont_{US,EU,JP}.szs (Yaz0 SARC): one
 * 1024x1024 RGBA8 sheet, block-linear (block height 16), stored bottom-up, 10 x 10 cells of 100x100 px at a 102 px pitch.
 * When the game opens one of those archives, a copy is built in cache\prompts with the button cells repainted from Kenney
 * Input Prompts (CC0) and the read goes to it (hle_fs.c fs_add_rom_hook). The icons follow the active input profile: a
 * cell shows what the player's binding of that Switch control is (a key, a mouse button, a pad button), drawn the way the
 * game draws its own (a dark button, a light symbol). Style "Nintendo Switch" keeps the game's icons. The choice is made
 * when the game loads its fonts; afterwards a thread looks once a second (a pad plugged in, the style or a binding changed)
 * and rewrites the loaded sheet in guest memory (nvn_gl.c nvn_front_find_tex_mem). SPLAT_PROMPTS_LIVE=0: no live switch.
 * SPLAT_PROMPTS=0: off. SPLAT_PROMPTS_REBUILD=1: build the copy again even when it is in the cache. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "input_map.h"
#include "input_glyph.h"
#include "nx_formats.h"

void fs_add_rom_hook(int (*fn)(const char *rest, const char *host, char *out));      /* hle_fs.c */

enum { SHEET = 1024, PITCH = 102, CELL = 100, ICON = 84 };
enum { C_TARGET, C_LSTICK, C_RSTICK, C_DPAD };
typedef struct { int cell, kind, target; } Cell;
/* cell index (row * 10 + col, rows counted from the top of the upright sheet) -> what it shows */
static const Cell g_cells[] = {
    {0, C_TARGET, IM_A}, {1, C_TARGET, IM_B}, {2, C_TARGET, IM_X}, {3, C_TARGET, IM_Y}, {4, C_DPAD, 0}, {6, C_TARGET, IM_PLUS},
    {7, C_TARGET, IM_MINUS}, {9, C_LSTICK, 0}, {10, C_RSTICK, 0}, {11, C_TARGET, IM_L}, {12, C_TARGET, IM_R}, {13, C_TARGET, IM_ZL},
    {14, C_TARGET, IM_ZR},
    {68, C_TARGET, IM_A}, {69, C_TARGET, IM_B}, {70, C_TARGET, IM_X}, {71, C_TARGET, IM_Y}, {73, C_TARGET, IM_PLUS}, {74, C_TARGET, IM_MINUS},
    {76, C_TARGET, IM_L}, {77, C_TARGET, IM_R}, {78, C_TARGET, IM_ZL}, {79, C_TARGET, IM_ZR},
    {81, C_LSTICK, 0}, {82, C_LSTICK, 1}, {83, C_LSTICK, 0}, {84, C_LSTICK, 0}, {85, C_RSTICK, 0}, {86, C_RSTICK, 1}, {87, C_RSTICK, 0}, {88, C_RSTICK, 0},
};
#define NCELLS ((int)(sizeof g_cells / sizeof g_cells[0]))

/* ---------------------------------------------------------------- what each cell shows: up to 4 glyph names */
typedef struct { int set, n; char name[4][48]; } Spec;
static const char *const g_pfx[4] = {"keyboard", "xbox", "playstation", "switch"};
/* a pad-style name for a Switch control when the profile has no pad binding for it (Switch button positions) */
static const char *pad_default(int set, int t, char *buf, size_t n) {
    static const char *const xb[] = {"xbox_button_b", "xbox_button_a", "xbox_button_y", "xbox_button_x", "xbox_lb", "xbox_rb", "xbox_lt", "xbox_rt", "xbox_button_menu", "xbox_button_view"};
    static const char *const ps[] = {"playstation_button_circle", "playstation_button_cross", "playstation_button_triangle", "playstation_button_square", "playstation_trigger_l1",
                                     "playstation_trigger_r1", "playstation_trigger_l2", "playstation_trigger_r2", "playstation4_button_options", "playstation4_button_share"};
    if (t < IM_A || t > IM_MINUS) return NULL;
    snprintf(buf, n, "%s", set == GLYPH_PS ? ps[t] : xb[t]);
    return buf;
}
static int bound_name(const InputProfile *p, int t, int set, char *out, size_t n) {
    for (int i = 0; i < IM_NBIND; i++) {
        ImSrc s = p->bind[t][i];
        int pad = s.kind == SRC_PADBTN || s.kind == SRC_PADAXIS;
        if (!s.kind || pad != (set != GLYPH_KBM)) continue;
        int got; char buf[48];
        const char *nm = input_src_glyph_name(s, set == GLYPH_KBM ? -1 : set, &got, buf, sizeof buf);
        if (nm && got == set) { snprintf(out, n, "%s", nm); return 1; }
    }
    return 0;
}
static void cell_spec(const InputProfile *p, const Cell *c, int set, Spec *sp) {
    memset(sp, 0, sizeof *sp); sp->set = set;
    char buf[48];
    if (c->kind == C_TARGET) {
        if (bound_name(p, c->target, set, sp->name[0], 48) || (set != GLYPH_KBM && pad_default(set, c->target, sp->name[0], 48))) sp->n = 1;
        return;
    }
    if (set != GLYPH_KBM) {                              /* a stick or the d-pad of the pad */
        if (c->kind == C_DPAD) snprintf(sp->name[0], 48, "%s_dpad", g_pfx[set]);
        else snprintf(sp->name[0], 48, "%s_stick_%c%s", g_pfx[set], c->kind == C_LSTICK ? 'l' : 'r', c->target ? "_press" : "");
        sp->n = 1;
        return;
    }
    if (c->kind == C_RSTICK && p->mouse_mode != MOUSE_OFF && !c->target) { snprintf(sp->name[0], 48, "mouse_move"); sp->n = 1; return; }
    if (c->target) {                                     /* a stick press: its own binding */
        if (bound_name(p, c->kind == C_LSTICK ? IM_LS : IM_RS, set, sp->name[0], 48)) sp->n = 1;
        return;
    }
    /* keys for a stick or the d-pad: up, left, down, right drawn as the keys of an inverted T */
    static const int dirs[3][4] = {{IM_LUP, IM_LLEFT, IM_LDOWN, IM_LRIGHT}, {IM_RUP, IM_RLEFT, IM_RDOWN, IM_RRIGHT}, {IM_DUP, IM_DLEFT, IM_DDOWN, IM_DRIGHT}};
    const int *d = dirs[c->kind == C_LSTICK ? 0 : c->kind == C_RSTICK ? 1 : 2];
    for (int k = 0; k < 4; k++) { if (!bound_name(p, d[k], set, sp->name[k], 48)) return; }
    sp->n = 4;
    (void)buf;
}

/* ---------------------------------------------------------------- drawing */
static uint32_t lum(uint32_t c) { return (((c >> 16) & 255) * 3 + ((c >> 8) & 255) * 6 + (c & 255)) / 10; }
static int grayish(uint32_t c) {
    int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255, mx = r > g ? (r > b ? r : b) : (g > b ? g : b), mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    return mx - mn < 40;
}
/* the colour of a pack's coloured variant ("xbox_button_color_a"), for the symbol; 0 = none */
static uint32_t brand_colour(int set, const char *name) {
    char cn[64]; const char *b = strstr(name, "_button_");
    if (!b || set == GLYPH_KBM) return 0;
    snprintf(cn, sizeof cn, "%.*s_button_color_%s", (int)(b - name), name, b + 8);
    int w, h; uint32_t *px = input_glyph_image(set, cn, &w, &h);
    if (!px) return 0;
    uint64_t r = 0, g = 0, bl = 0, n = 0;
    for (int i = 0; i < w * h; i++) if ((px[i] >> 24) > 200 && !grayish(px[i])) { r += (px[i] >> 16) & 255; g += (px[i] >> 8) & 255; bl += px[i] & 255; n++; }
    free(px);
    return n ? 0xff000000u | (uint32_t)(r / n) << 16 | (uint32_t)(g / n) << 8 | (uint32_t)(bl / n) : 0;
}
/* A pack glyph (white shape, symbol cut out) the way the game draws its icons: a dark shape and a light (or brand
 * coloured) symbol. Holes = see-through pixels not reachable from the picture's edge. Coloured parts (a mouse button)
 * stay. */
static uint32_t *glyph_game(int set, const char *name, int *w, int *h) {
    uint32_t *px = input_glyph_image(set, name, w, h);
    if (!px) return NULL;
    int W = *w, H = *h, n = W * H;
    uint8_t *out = calloc((size_t)n, 1);
    int *st = malloc(((size_t)n * 4 + (size_t)(W + H) * 2 + 8) * sizeof *st), sp = 0;      /* each pixel pushes its 4 neighbours once */
    if (!out || !st) { free(out); free(st); free(px); return NULL; }
    for (int x = 0; x < W; x++) { st[sp++] = x; st[sp++] = (H - 1) * W + x; }
    for (int y = 0; y < H; y++) { st[sp++] = y * W; st[sp++] = y * W + W - 1; }
    while (sp) {
        int i = st[--sp];
        if (out[i] || (px[i] >> 24) >= 128) continue;
        out[i] = 1;
        int x = i % W, y = i / W;
        if (x > 0) st[sp++] = i - 1; if (x < W - 1) st[sp++] = i + 1; if (y > 0) st[sp++] = i - W; if (y < H - 1) st[sp++] = i + W;
    }
    uint32_t sym = brand_colour(set, name);
    if (!sym) sym = 0xfff4f4f4u;
    for (int i = 0; i < n; i++) {
        uint32_t c = px[i], a = c >> 24;
        if (out[i]) { px[i] = c & 0xff000000u; continue; }                    /* outside: keep its (soft) edge alpha */
        if (a < 128) { px[i] = sym; continue; }                               /* a hole: the symbol */
        px[i] = grayish(c) && lum(c) > 120 ? (a << 24) | 0x1e1e1e : c;        /* the shape: dark; coloured parts stay */
        if (a < 255) px[i] = (px[i] & 0x00ffffff) | (a << 24);
    }
    /* the edge: anti-aliased outside pixels next to the shape get the shape's colour */
    for (int i = 0; i < n; i++) if (out[i] && (px[i] >> 24)) px[i] = (px[i] & 0xff000000u) | 0x1e1e1e;
    free(out); free(st);
    return px;
}
/* area-average scale of src (sw x sh) into the w x h box at (x, y) of a 100x100 canvas, drawn over what is there */
static void place(uint32_t *cv, const uint32_t *src, int sw, int sh, int x0, int y0, int w, int h) {
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        int ax = x * sw / w, bx = (x + 1) * sw / w, ay = y * sh / h, by = (y + 1) * sh / h;
        if (bx <= ax) bx = ax + 1; if (by <= ay) by = ay + 1;
        double r = 0, g = 0, b = 0, a = 0; int k = 0;
        for (int yy = ay; yy < by; yy++) for (int xx = ax; xx < bx; xx++) {
            uint32_t c = src[yy * sw + xx]; double al = (c >> 24) / 255.0;
            r += ((c >> 16) & 255) * al; g += ((c >> 8) & 255) * al; b += (c & 255) * al; a += al; k++;
        }
        if (a <= 0) continue;
        int dx = x0 + x, dy = y0 + y;
        if (dx < 0 || dy < 0 || dx >= CELL || dy >= CELL) continue;
        double sa = a / k; uint32_t d = cv[dy * CELL + dx]; double da = (d >> 24) / 255.0, oa = sa + da * (1 - sa);
        double cr = (r / a) * sa + ((d >> 16) & 255) * da * (1 - sa), cg = (g / a) * sa + ((d >> 8) & 255) * da * (1 - sa), cb = (b / a) * sa + (d & 255) * da * (1 - sa);
        if (oa > 0) { cr /= oa; cg /= oa; cb /= oa; }
        cv[dy * CELL + dx] = (uint32_t)(oa * 255 + 0.5) << 24 | (uint32_t)(cr + 0.5) << 16 | (uint32_t)(cg + 0.5) << 8 | (uint32_t)(cb + 0.5);
    }
}
static int draw_cell(const Spec *sp, uint32_t cv[CELL * CELL]) {
    memset(cv, 0, CELL * CELL * 4);
    static const int tpos[4][2] = {{29, 6}, {0, 50}, {29, 50}, {58, 50}};      /* inverted T: up; left, down, right */
    int drawn = 0;
    for (int k = 0; k < sp->n; k++) {
        int w, h; uint32_t *g = glyph_game(sp->set, sp->name[k], &w, &h);
        if (!g) continue;
        if (sp->n == 1) place(cv, g, w, h, (CELL - ICON) / 2, (CELL - ICON) / 2, ICON, ICON);
        else place(cv, g, w, h, tpos[k][0] + 6, tpos[k][1] + 2, 42, 42);
        free(g); drawn++;
    }
    return drawn == sp->n && sp->n;
}

/* ---------------------------------------------------------------- the archive */
static int read_file(const char *path, uint8_t **d, size_t *n) {
    FILE *f = fopen(path, "rb"); if (!f) return 0;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    *d = sz > 0 ? malloc((size_t)sz) : NULL;
    int ok = *d && fread(*d, 1, (size_t)sz, f) == (size_t)sz; fclose(f);
    if (!ok) { free(*d); *d = NULL; return 0; }
    *n = (size_t)sz; return 1;
}
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static size_t texel(size_t data, int x, int y_up) { return data + nx_blocklinear_offset((uint32_t)x, (uint32_t)(SHEET - 1 - y_up), SHEET * 4, 4, 16); }

/* The archive decoded, with GambitPic.bffnt's sheet located: d (n bytes, malloc'd) and the sheet's offset in d. When
 * specs is not NULL the button cells are redrawn. 0 = not laid out as expected (the caller keeps the game's icons). */
static int make_archive(const char *src, const Spec *specs, uint8_t **out, size_t *out_n, size_t *sheet, int *drawn) {
    uint8_t *z = NULL; size_t zn = 0, n = 0, off, len;
    *out = NULL;
    if (!read_file(src, &z, &zn)) return 0;
    uint8_t *d = yaz0_decode(z, zn, &n); free(z);
    if (!d) return 0;
    if (!sarc_find(d, n, "GambitPic.bffnt", &off, &len) || len <= 0x2000 + SHEET * SHEET * 4 || memcmp(d + off, "FFNT", 4)) {
        printf("prompt_font: %s: no GambitPic.bffnt; the game's icons stay\n", src); free(d); return 0;
    }
    uint8_t *f = d + off;
    size_t p = rd16(f + 6), tg = 0;
    while (p + 8 <= len) { uint32_t sz = rd32(f + p + 4); if (!memcmp(f + p, "TGLP", 4)) { tg = p; break; } if (!sz) break; p += sz; }
    if (!tg || f[tg + 8] != CELL || f[tg + 9] != CELL || rd16(f + tg + 0x12) != 0xe || rd16(f + tg + 0x14) != 10 || rd16(f + tg + 0x18) != SHEET || rd16(f + tg + 0x1a) != SHEET) {
        printf("prompt_font: %s: GambitPic.bffnt is not laid out as expected; the game's icons stay\n", src); free(d); return 0;
    }
    /* where the sheet starts: the header's offset, or one block (0x1000) later; the right one has the A icon in the middle
     * of cell 0 and nothing in the empty last cell (5.5.2: 0x1000 later). Checked on the game's file (specs == NULL first). */
    size_t dof = rd32(f + tg + 0x1c), data = 0;
    size_t cand[2] = {dof + 0x1000, dof};
    for (int k = 0; k < 2 && !data; k++) {
        size_t c = cand[k]; int a = 0, e = 0;
        if (c + SHEET * SHEET * 4 > len) continue;
        for (int y = 30; y < 70; y++) for (int x = 30; x < 70; x++) { a += f[texel(c, x, y) + 3] > 128; e += f[texel(c, 9 * PITCH + x, 9 * PITCH + y) + 3] > 0; }
        if (a > 400 && e == 0) data = c;
    }
    if (!data) { printf("prompt_font: %s: the icon sheet was not where expected; the game's icons stay\n", src); free(d); return 0; }
    int done = 0;
    if (specs) {
        static uint32_t cv[CELL * CELL];
        for (int i = 0; i < NCELLS; i++) {
            if (!draw_cell(&specs[i], cv)) continue;      /* nothing to draw: the game's icon stays */
            int cx = (g_cells[i].cell % 10) * PITCH, cy = (g_cells[i].cell / 10) * PITCH;
            for (int y = 0; y < PITCH; y++) for (int x = 0; x < PITCH; x++) {
                uint32_t c = x < CELL && y < CELL ? cv[y * CELL + x] : 0;
                uint8_t *t = f + texel(data, cx + x, cy + y);
                t[0] = (uint8_t)(c >> 16); t[1] = (uint8_t)(c >> 8); t[2] = (uint8_t)c; t[3] = (uint8_t)(c >> 24);
            }
            done++;
        }
    }
    *out = d; *out_n = n; *sheet = off + data; if (drawn) *drawn = done;
    return 1;
}
static int build(const char *src, const char *dst, const Spec *specs) {
    uint8_t *d; size_t n, sh; int done = 0, ok = 0;
    if (!make_archive(src, specs, &d, &n, &sh, &done)) return 0;
    size_t on; uint8_t *o = yaz0_store(d, n, &on);
    FILE *of = o ? fopen(dst, "wb") : NULL;
    if (of) { ok = fwrite(o, 1, on, of) == on; fclose(of); if (!ok) DeleteFileA(dst); }
    free(o); free(d);
    printf("prompt_font: %s: %d icons redrawn -> %s%s\n", src, done, dst, ok ? "" : " (NOT written)");
    return ok;
}

/* what the prompts should show now: the set, the cells, and a hash of both (0 = the game's own icons) */
static uint64_t wanted(Spec *specs, int *set_out) {
    int set = input_glyph_prompt_set();
    *set_out = set;
    if (set == GLYPH_SWITCH || !input_glyph_ready()) return 0;
    InputProfile p; input_profile_get(&p);
    uint64_t h = 1469598103934665603ull ^ (uint64_t)set;
    for (int i = 0; i < NCELLS; i++) {
        cell_spec(&p, &g_cells[i], set, &specs[i]);
        h = (h ^ (uint64_t)specs[i].n) * 1099511628211ull;
        for (int k = 0; k < specs[i].n; k++) for (const char *q = specs[i].name[k]; *q; q++) h = (h ^ (uint8_t)*q) * 1099511628211ull;
    }
    return (h ^ 4u) * 1099511628211ull;                   /* the drawing's version: change when the look changes */
}

/* ---------------------------------------------------------------- live switch (a pad plugged in, the style or a binding changed) */
static SRWLOCK g_lock = SRWLOCK_INIT;
static char g_src[MAX_PATH], g_loaded[MAX_PATH];        /* the game's archive; the file the game read (it or a cache copy) */
static uint64_t g_loaded_h;                             /* what that file shows (0 = the game's own icons) */
static void *g_mem[4]; static int g_nmem, g_find_tries;  /* the sheet texture(s) in guest memory */
int nvn_front_find_tex_mem(int w, int h, const void *bytes, size_t n, void **out, int max);      /* nvn_gl.c */
void nvn_front_tex_rewritten(const void *mem);

static void live_check(void) {
    static Spec specs[NCELLS];
    int set;
    uint64_t h = wanted(specs, &set);
    AcquireSRWLockExclusive(&g_lock);
    if (!g_src[0] || h == g_loaded_h) { ReleaseSRWLockExclusive(&g_lock); return; }
    uint8_t *cur = NULL, *nw = NULL; size_t n, n2, sh, sh2;
    if (!g_nmem && g_find_tries < 3) {                   /* find the texture once: its memory holds the sheet the game read */
        g_find_tries++;
        if (make_archive(g_loaded, NULL, &cur, &n, &sh, NULL)) g_nmem = nvn_front_find_tex_mem(SHEET, SHEET, cur + sh, SHEET * SHEET * 4, g_mem, 4);
        printf("prompt_font: live switch: the icon sheet texture %s (%d)\n", g_nmem ? "found" : "NOT found (the game's prompts change on the next start)", g_nmem);
        free(cur); cur = NULL;
    }
    if (g_nmem && make_archive(g_src, h ? specs : NULL, &nw, &n2, &sh2, NULL)) {
        for (int k = 0; k < g_nmem; k++) { memcpy(g_mem[k], nw + sh2, SHEET * SHEET * 4); nvn_front_tex_rewritten(g_mem[k]); }
        printf("prompt_font: live switch: prompts now %s\n", !h ? "the game's own" : set == GLYPH_KBM ? "keyboard & mouse" : set == GLYPH_XBOX ? "Xbox" : "PlayStation");
        g_loaded_h = h;
    } else if (g_nmem || g_find_tries >= 3) { printf("prompt_font: live switch: could not redraw from %s\n", g_src); g_loaded_h = h; }
    fflush(stdout);
    free(nw);
    ReleaseSRWLockExclusive(&g_lock);
}
static DWORD WINAPI live_thread(void *arg) {
    (void)arg;
    /* test aid: SPLAT_PROMPTS_TEST=<seconds>:<style 0 kbm,1 xbox,2 ps,3 switch>, the style changed mid-run like the menu does
     * (it is saved like a menu change: delete config\input\glyph_style.txt afterwards) */
    int t_at = -1, t_style = 0, secs = 0;
    const char *t = getenv("SPLAT_PROMPTS_TEST");
    if (t && sscanf(t, "%d:%d", &t_at, &t_style) != 2) t_at = -1;
    for (;; secs++) {
        Sleep(1000);
        if (secs == t_at) { printf("prompt_font: test: style %d\n", t_style); input_glyph_set_style(t_style); }
        live_check();
    }
    return 0;
}

static int hook(const char *rest, const char *host, char *out) {
    if (_strnicmp(rest, "Font/BmpFont_", 13) || !strstr(rest, ".szs")) return 0;
    if (GetFileAttributesA(host) == INVALID_FILE_ATTRIBUTES) return 0;   /* not on this mount (dlc_romfs): the game looks elsewhere */
    static Spec specs[NCELLS];
    int set, used = 0;
    uint64_t h = wanted(specs, &set);
    char dst[MAX_PATH] = "";
    if (h) {
        const char *base = strrchr(rest, '/'); base = base ? base + 1 : rest;
        CreateDirectoryA("cache", NULL); CreateDirectoryA("cache\\prompts", NULL);
        snprintf(dst, sizeof dst, "cache\\prompts\\%.*s_%016llx.szs", (int)(strlen(base) - 4), base, (unsigned long long)h);
        int rebuild = getenv("SPLAT_PROMPTS_REBUILD") && atoi(getenv("SPLAT_PROMPTS_REBUILD"));
        used = (!rebuild && GetFileAttributesA(dst) != INVALID_FILE_ATTRIBUTES) || build(host, dst, specs);
        if (used) GetFullPathNameA(dst, MAX_PATH, out, NULL);
    }
    AcquireSRWLockExclusive(&g_lock);                    /* the game (re)loads its fonts: what it reads now is the reference */
    snprintf(g_src, sizeof g_src, "%s", host);
    snprintf(g_loaded, sizeof g_loaded, "%s", used ? out : host);
    g_loaded_h = used ? h : 0; g_nmem = 0; g_find_tries = 0;
    ReleaseSRWLockExclusive(&g_lock);
    static volatile LONG started;
    if (!getenv("SPLAT_PROMPTS_LIVE") || atoi(getenv("SPLAT_PROMPTS_LIVE")))
        if (!InterlockedExchange(&started, 1)) CloseHandle(CreateThread(NULL, 0, live_thread, NULL, 0, NULL));
    return used;
}
void splat2_prompt_font_init(void) {
    const char *e = getenv("SPLAT_PROMPTS");
    if (e && !atoi(e)) return;
    fs_add_rom_hook(hook);
}
