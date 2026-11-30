/* SPDX-License-Identifier: GPL-3.0-or-later
 * Input prompt glyphs: Kenney Input Prompts 1.5 (CC0, www.kenney.nl; credited in the README). See input_glyph.h. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "input_glyph.h"

static const char *const g_family[GLYPH_NSET] = {"Keyboard & Mouse", "Xbox Series", "PlayStation Series", "Nintendo Switch"};
static const char *const g_file[GLYPH_NSET] = {"kenney_input_keyboard_&_mouse", "kenney_input_xbox_series", "kenney_input_playstation_series",
                                               "kenney_input_nintendo_switch"};
typedef struct { char name[56]; uint32_t cp; } GEnt;
static GEnt *g_map[GLYPH_NSET];
static int g_n[GLYPH_NSET];
static char g_font[GLYPH_NSET][MAX_PATH];
static volatile LONG g_style = GLYPH_STYLE_AUTO;
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static int g_ok;
static char g_root[MAX_PATH];

static int root_has(const char *root) {
    char p[MAX_PATH];
    snprintf(p, sizeof p, "%s\\%s\\Fonts\\%s.ttf", root, g_family[GLYPH_XBOX], g_file[GLYPH_XBOX]);
    return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES;
}
static void load_map(int set, const char *root) {
    char p[MAX_PATH], line[160];
    snprintf(p, sizeof p, "%s\\%s\\Fonts\\%s_map.txt", root, g_family[set], g_file[set]);
    FILE *f = fopen(p, "r");
    if (!f) return;
    int cap = 0;
    while (fgets(line, sizeof line, f)) {                /* "xbox_button_a: U+E004" */
        char *c = strstr(line, ": U+");
        if (!c) continue;
        *c = 0;
        if (g_n[set] == cap) { cap = cap ? cap * 2 : 128; GEnt *m = realloc(g_map[set], (size_t)cap * sizeof *m); if (!m) break; g_map[set] = m; }
        snprintf(g_map[set][g_n[set]].name, sizeof g_map[set][0].name, "%s", line);
        g_map[set][g_n[set]++].cp = (uint32_t)strtoul(c + 4, NULL, 16);
    }
    fclose(f);
    snprintf(g_font[set], MAX_PATH, "%s\\%s\\Fonts\\%s.ttf", root, g_family[set], g_file[set]);
    if (GetFileAttributesA(g_font[set]) == INVALID_FILE_ATTRIBUTES) g_font[set][0] = 0;
}
static BOOL CALLBACK init_once(PINIT_ONCE o, PVOID a, PVOID *c) {
    (void)o; (void)a; (void)c;
    char exe[MAX_PATH], root[MAX_PATH] = "";
    DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
    char *s = n ? strrchr(exe, '\\') : NULL;
    if (s) *s = 0;
    const char *cand[] = {"%s\\assets\\kenney_input", "%s\\..\\..\\..\\kenney_input-prompts_1.5"};      /* shipped; the dev tree */
    for (int i = 0; i < 2 && !root[0]; i++) { char r[MAX_PATH]; snprintf(r, sizeof r, cand[i], exe); if (root_has(r)) snprintf(root, sizeof root, "%s", r); }
    if (getenv("SPLAT_GLYPHS_OFF")) root[0] = 0;
    if (root[0]) for (int k = 0; k < GLYPH_NSET; k++) load_map(k, root);
    g_ok = root[0] && g_n[GLYPH_KBM] && g_n[GLYPH_XBOX];
    snprintf(g_root, sizeof g_root, "%s", root);
    {   char sp[MAX_PATH]; const char *d = input_profile_dir(); FILE *f;      /* the chosen pad glyph style (menu, Input page) */
        if (d && snprintf(sp, sizeof sp, "%s/glyph_style.txt", d) > 0 && (f = fopen(sp, "r")) != NULL) { int v = -1; if (fscanf(f, "%d", &v) == 1 && v >= GLYPH_KBM && v <= GLYPH_SWITCH) g_style = v; fclose(f); } }
    printf("input_glyph: %s%s\n", g_ok ? "Kenney Input Prompts from " : "no input prompt fonts (assets\\kenney_input): names only", g_ok ? root : "");
    return TRUE;
}
int input_glyph_ready(void) { InitOnceExecuteOnce(&g_once, init_once, NULL, NULL); return g_ok; }
const char *input_glyph_font(int set) { return input_glyph_ready() && set >= 0 && set < GLYPH_NSET && g_font[set][0] ? g_font[set] : NULL; }
int input_glyph_find(int set, const char *name, uint32_t *cp) {
    if (!input_glyph_ready() || set < 0 || set >= GLYPH_NSET || !name) return 0;
    for (int i = 0; i < g_n[set]; i++) if (!strcmp(g_map[set][i].name, name)) { *cp = g_map[set][i].cp; return 1; }
    return 0;
}
int input_glyph_style(void) { return (int)g_style; }
void input_glyph_set_style(int style) {
    InterlockedExchange(&g_style, style >= GLYPH_KBM && style <= GLYPH_SWITCH ? style : GLYPH_STYLE_AUTO);
    char sp[MAX_PATH]; const char *d = input_profile_dir(); FILE *f;
    if (d && snprintf(sp, sizeof sp, "%s/glyph_style.txt", d) > 0 && (f = fopen(sp, "w")) != NULL) { fprintf(f, "%d%c", (int)g_style, 10); fclose(f); }
}
int input_glyph_pad_set(void) {
    int s = (int)g_style;
    if (s != GLYPH_STYLE_AUTO && s != GLYPH_KBM) return s;
    switch (input_pad_type()) {                          /* SDL3 SDL_GamepadType */
    case 4: case 5: case 6: return GLYPH_PS;             /* PS3, PS4, PS5 */
    case 7: case 8: case 9: case 10: case 11: return GLYPH_SWITCH;      /* Switch Pro, Joy-Cons, GameCube */
    }
    return GLYPH_XBOX;
}

static const char *key_name(int vk, char *buf, size_t n) {
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) { snprintf(buf, n, "keyboard_%c", vk >= 'A' ? vk - 'A' + 'a' : vk); return buf; }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) { snprintf(buf, n, "keyboard_%d", vk - VK_NUMPAD0); return buf; }
    if (vk >= VK_F1 && vk <= VK_F12) { snprintf(buf, n, "keyboard_f%d", vk - VK_F1 + 1); return buf; }
    switch (vk) {
    case VK_SPACE: return "keyboard_space"; case VK_RETURN: return "keyboard_enter"; case VK_ESCAPE: return "keyboard_escape";
    case VK_TAB: return "keyboard_tab"; case VK_BACK: return "keyboard_backspace"; case VK_CAPITAL: return "keyboard_capslock";
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: return "keyboard_shift";
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: return "keyboard_ctrl";
    case VK_MENU: case VK_LMENU: case VK_RMENU: return "keyboard_alt";
    case VK_LWIN: case VK_RWIN: return "keyboard_win";
    case VK_UP: return "keyboard_arrow_up"; case VK_DOWN: return "keyboard_arrow_down";
    case VK_LEFT: return "keyboard_arrow_left"; case VK_RIGHT: return "keyboard_arrow_right";
    case VK_PRIOR: return "keyboard_page_up"; case VK_NEXT: return "keyboard_page_down"; case VK_HOME: return "keyboard_home";
    case VK_END: return "keyboard_end"; case VK_INSERT: return "keyboard_insert"; case VK_DELETE: return "keyboard_delete";
    case VK_PAUSE: return "keyboard_pause"; case VK_SNAPSHOT: return "keyboard_printscreen"; case VK_NUMLOCK: return "keyboard_numlock";
    case VK_SCROLL: return "keyboard_scroll_lock"; case VK_ADD: return "keyboard_numpad_plus"; case VK_MULTIPLY: return "keyboard_asterisk";
    case VK_SUBTRACT: case VK_OEM_MINUS: return "keyboard_minus"; case VK_DECIMAL: case VK_OEM_PERIOD: return "keyboard_period";
    case VK_DIVIDE: case VK_OEM_2: return "keyboard_slash_forward"; case VK_OEM_1: return "keyboard_semicolon";
    case VK_OEM_PLUS: return "keyboard_equals"; case VK_OEM_COMMA: return "keyboard_comma"; case VK_OEM_3: return "keyboard_tilde";
    case VK_OEM_4: return "keyboard_bracket_open"; case VK_OEM_5: return "keyboard_slash_back"; case VK_OEM_6: return "keyboard_bracket_close";
    case VK_OEM_7: return "keyboard_apostrophe";
    }
    return NULL;
}
/* SDL3 gamepad buttons, in SDL order: south east west north back guide start lstick rstick lshoulder rshoulder dpad up down left
 * right misc1 rpaddle1 lpaddle1 rpaddle2 lpaddle2 touchpad. SDL names buttons by position, so a Nintendo pad's south is B. */
static const char *const g_pb[3][21] = {
    {"xbox_button_a", "xbox_button_b", "xbox_button_x", "xbox_button_y", "xbox_button_view", "xbox_guide", "xbox_button_menu", "xbox_stick_l_press",
     "xbox_stick_r_press", "xbox_lb", "xbox_rb", "xbox_dpad_up", "xbox_dpad_down", "xbox_dpad_left", "xbox_dpad_right", "xbox_button_share",
     "xbox_elite_paddle_top_right", "xbox_elite_paddle_top_left", "xbox_elite_paddle_bottom_right", "xbox_elite_paddle_bottom_left", NULL},
    {"playstation_button_cross", "playstation_button_circle", "playstation_button_square", "playstation_button_triangle", "playstation4_button_share",
     NULL, "playstation4_button_options", "playstation_button_l3", "playstation_button_r3", "playstation_trigger_l1", "playstation_trigger_r1",
     "playstation_dpad_up", "playstation_dpad_down", "playstation_dpad_left", "playstation_dpad_right", "playstation5_button_mute",
     NULL, NULL, NULL, NULL, "playstation5_touchpad_press"},
    {"switch_button_b", "switch_button_a", "switch_button_y", "switch_button_x", "switch_button_minus", "switch_button_home", "switch_button_plus",
     "switch_stick_l_press", "switch_stick_r_press", "switch_button_l", "switch_button_r", "switch_dpad_up", "switch_dpad_down", "switch_dpad_left",
     "switch_dpad_right", NULL, "switch_button_sr", "switch_button_sl", NULL, NULL, NULL}};
static const char *const g_pfx[3] = {"xbox", "playstation", "switch"};
static const char *const g_trig[3][2] = {{"xbox_lt", "xbox_rt"}, {"playstation_trigger_l2", "playstation_trigger_r2"}, {"switch_button_zl", "switch_button_zr"}};

const char *input_src_glyph_name(ImSrc s, int pad_set, int *set, char *buf, size_t bufn) {
    const char *nm = NULL;
    int st = GLYPH_KBM;
    if (pad_set < GLYPH_XBOX || pad_set > GLYPH_SWITCH) pad_set = input_glyph_pad_set();
    switch (s.kind) {
    case SRC_KEY: nm = key_name(s.code, buf, bufn); break;
    case SRC_MOUSE: {
        static const char *const m[MS_N] = {"mouse_left", "mouse_right", "mouse_scroll", "mouse_side_back", "mouse_side_forward", "mouse_scroll_up", "mouse_scroll_down"};
        nm = s.code >= 0 && s.code < MS_N ? m[s.code] : NULL; break;
    }
    case SRC_PADBTN: st = pad_set; nm = s.code >= 0 && s.code < 21 ? g_pb[st - GLYPH_XBOX][s.code] : NULL; break;
    case SRC_PADAXIS: {                                  /* SDL axis * 2 + (1 = negative): LX LY RX RY LT RT */
        static const char *const dir[4][2] = {{"right", "left"}, {"down", "up"}, {"right", "left"}, {"down", "up"}};
        int ax = s.code / 2, neg = s.code & 1;
        st = pad_set;
        if (ax < 4) { snprintf(buf, bufn, "%s_stick_%c_%s", g_pfx[st - GLYPH_XBOX], ax < 2 ? 'l' : 'r', dir[ax][neg]); nm = buf; }
        else if (ax < 6 && !neg) nm = g_trig[st - GLYPH_XBOX][ax - 4];
        break;
    }
    }
    *set = st;
    return nm;
}
int input_src_glyph(ImSrc s, int *set, uint32_t *cp) {
    char buf[48];
    const char *nm = input_glyph_ready() ? input_src_glyph_name(s, -1, set, buf, sizeof buf) : NULL;
    return nm && input_glyph_find(*set, nm, cp);
}
int input_glyph_prompt_set(void) {
    int s = (int)g_style;
    if (s != GLYPH_STYLE_AUTO) return s;
    return input_pad_type() ? input_glyph_pad_set() : GLYPH_KBM;
}

/* ---- glyph pictures (the pack's 128 px PNGs, <family>\Double\<name>.png), read with GDI+'s flat C API */
typedef struct { UINT32 version; void *debug_cb; BOOL no_thread; BOOL no_codecs; } GpStartIn;
int __stdcall GdiplusStartup(ULONG_PTR *token, const GpStartIn *in, void *out);
int __stdcall GdipCreateBitmapFromFile(const WCHAR *file, void **bitmap);
int __stdcall GdipGetImageWidth(void *img, UINT *w);
int __stdcall GdipGetImageHeight(void *img, UINT *h);
int __stdcall GdipBitmapGetPixel(void *bmp, INT x, INT y, DWORD *argb);
int __stdcall GdipDisposeImage(void *img);
static BOOL CALLBACK gp_start(PINIT_ONCE o, PVOID a, PVOID *c) {
    static ULONG_PTR token;
    GpStartIn in = {1, NULL, FALSE, FALSE};
    (void)o; (void)a; (void)c;
    return GdiplusStartup(&token, &in, NULL) == 0;
}
uint32_t *input_glyph_image(int set, const char *name, int *w, int *h) {
    static INIT_ONCE gp_once = INIT_ONCE_STATIC_INIT;
    if (!input_glyph_ready() || set < 0 || set >= GLYPH_NSET || !name) return NULL;
    if (!InitOnceExecuteOnce(&gp_once, gp_start, NULL, NULL)) return NULL;
    char p[MAX_PATH]; WCHAR wp[MAX_PATH];
    snprintf(p, sizeof p, "%s/%s/Double/%s.png", g_root, g_family[set], name);
    if (!MultiByteToWideChar(CP_UTF8, 0, p, -1, wp, MAX_PATH)) return NULL;
    void *bmp = NULL; UINT bw = 0, bh = 0;
    if (GdipCreateBitmapFromFile(wp, &bmp) || !bmp) return NULL;
    GdipGetImageWidth(bmp, &bw); GdipGetImageHeight(bmp, &bh);
    uint32_t *px = bw && bh && bw <= 1024 && bh <= 1024 ? malloc((size_t)bw * bh * 4) : NULL;
    if (px) for (UINT y = 0; y < bh; y++) for (UINT x = 0; x < bw; x++) { DWORD c = 0; GdipBitmapGetPixel(bmp, (INT)x, (INT)y, &c); px[y * bw + x] = c; }      /* 0xAARRGGBB */
    GdipDisposeImage(bmp);
    if (!px) return NULL;
    *w = (int)bw; *h = (int)bh;
    return px;
}
int input_target_glyph(int t, uint32_t *cp) {
    static const char *const n[IM_NTARGET] = {"switch_button_a", "switch_button_b", "switch_button_x", "switch_button_y", "switch_button_l",
        "switch_button_r", "switch_button_zl", "switch_button_zr", "switch_button_plus", "switch_button_minus", "switch_dpad_up", "switch_dpad_down",
        "switch_dpad_left", "switch_dpad_right", "switch_stick_l_press", "switch_stick_r_press", "switch_stick_l_up", "switch_stick_l_down",
        "switch_stick_l_left", "switch_stick_l_right", "switch_stick_r_up", "switch_stick_r_down", "switch_stick_r_left", "switch_stick_r_right"};
    return t >= 0 && t < IM_NTARGET && input_glyph_find(GLYPH_SWITCH, n[t], cp);
}
