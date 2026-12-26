/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp options menu: Dear ImGui (MIT, deps\imgui-1.91.9b) drawn over the game's picture. Game-agnostic.
 * The plumbing (window messages queued for the render thread, menu_frame building ImGui's draw data for nvn_vk_menu.c, the
 * game's input held while open) follows ssbu-recomp's runtime/menu.cpp (U1, GPL-3.0); the pages are this project's own.
 *
 * Open / close: Esc or F1 on the keyboard, the Guide / Home button of a gamepad (input_host.c). While open the game gets a
 * neutral controller (menu_input_blocked), and after closing nothing until every bound input is released. The game keeps
 * running under the menu.
 *
 * Input page: a drawn Switch-style controller (each control lights up while its bindings are held; click one to bind it),
 * a table of every control with up to IM_NBIND bindings (keys, mouse buttons / wheel, gamepad buttons / axes; click a slot
 * to rebind, right-click to clear), conflicts marked, profiles (new, duplicate, rename, delete, reset), mouse look
 * (motion sensor or right stick, sensitivity, invert) and gamepad stick options. Everything is applied at once and saved
 * to the active profile (input_host.c, config\input\<name>.ini).
 *
 * Testing page: start scenes (runtime/testing.c, fed by the game layer): restart into a scene, or start in it every launch. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include "imgui.h"
extern "C" {
#include "menu.h"
#include "gfx_options.h"
#include "net_stats.h"
#include "input_map.h"
#include "input_glyph.h"
#include "testing.h"
#include "mods.h"
#include "audio_out.h"
}

/* ------------------------------------------------------------------ state shared between threads */
static volatile LONG g_open, g_guard, g_toggle_req;
static volatile LONG g_pk_open;      /* card chooser showing (menu_pick_wait) */
int g_pk_opens;                      /* choosers opened so far (SPLAT_PICK_SHOT) */
static int g_enabled = -1;
extern "C" int menu_enabled(void) {
    if (g_enabled < 0) {
        const char *e = getenv("SSBU_MENU");
        g_enabled = e && e[0] ? atoi(e) != 0 : gfx_menu();
        printf("menu: options menu %s (Esc or F1; the Guide / Home button of a gamepad)\n", g_enabled ? "on" : "off (graphics.ini menu = off or SSBU_MENU=0)");
        fflush(stdout);
    }
    return g_enabled;
}
extern "C" int menu_is_open(void) { return g_enabled > 0 && g_open; }
extern "C" int menu_input_blocked(void) { return g_enabled > 0 && (g_open || g_guard || g_pk_open); }
extern "C" void menu_request_toggle(void) { if (menu_enabled()) InterlockedIncrement(&g_toggle_req); }
static SRWLOCK g_msg_lock = SRWLOCK_INIT;
static char g_notice[512], g_popup_title[96], g_popup_text[512];
static volatile LONG64 g_popup_until;
extern "C" void menu_notice(const char *text) {
    AcquireSRWLockExclusive(&g_msg_lock); snprintf(g_notice, sizeof g_notice, "%s", text ? text : ""); ReleaseSRWLockExclusive(&g_msg_lock);
}
extern "C" void menu_popup(const char *title, const char *text) {
    AcquireSRWLockExclusive(&g_msg_lock);
    snprintf(g_popup_title, sizeof g_popup_title, "%s", title ? title : ""); snprintf(g_popup_text, sizeof g_popup_text, "%s", text ? text : "");
    InterlockedExchange64(&g_popup_until, (LONG64)GetTickCount64() + 7000);
    ReleaseSRWLockExclusive(&g_msg_lock);
}
extern "C" void net_stats_get_default(NetStats *o) { memset(o, 0, sizeof *o); o->state = NET_OFFLINE; o->ping_ms = -1; }
#pragma comment(linker, "/alternatename:net_stats_get=net_stats_get_default")
static int g_asserts;
extern "C" void menu_assert_fail(const char *what, const char *file, int line) {
    if (g_asserts++ < 10) { printf("menu: ImGui check failed: %s (%s:%d)\n", what, file, line); fflush(stdout); }
}
/* SSBU_MENU_TEST=<file.bmp> (test, tools/30): the picture with the menu is read back once, 60 frames after it opened */
static int g_open_frames, g_shot_taken;
extern "C" int menu_shot_wanted(char *path, int n) {
    const char *e = getenv("SSBU_MENU_TEST");
    static int pk_calls; if (g_pk_open) pk_calls++; else pk_calls = 0;      /* the card chooser too (its first 60 frames) */
    {   const char *ps = getenv("SPLAT_PICK_SHOT");      /* test aid: only in the n-th chooser (1 = the first) */
        if (ps && ps[0] && g_pk_opens < atoi(ps)) pk_calls = 0; }
    if (!e || !e[0] || g_shot_taken || !((g_open && g_open_frames >= 60) || pk_calls >= 60)) return 0;
    g_shot_taken = 1; snprintf(path, n, "%s", e); return 1;
}
extern "C" void menu_shot_done(const char *path, int w, int h, int ok) { printf("menu: test picture %s %dx%d %s\n", path, w, h, ok ? "written" : "FAILED"); fflush(stdout); }

/* the window's messages, queued by the window thread, read by the render thread */
enum { EV_MOVE = 1, EV_BTN, EV_WHEEL, EV_KEY, EV_CHAR };
struct Ev { int type, a, b, cw, ch; };
static CRITICAL_SECTION g_qcs;
static INIT_ONCE g_qonce = INIT_ONCE_STATIC_INIT;
static Ev g_q[256];
static int g_qn;
static BOOL CALLBACK q_init(PINIT_ONCE, PVOID, PVOID *) { InitializeCriticalSection(&g_qcs); return TRUE; }
static void q_push(int type, int a, int b, int cw = 0, int ch = 0) {
    InitOnceExecuteOnce(&g_qonce, q_init, NULL, NULL);
    EnterCriticalSection(&g_qcs);
    if (g_qn < 256) { Ev &e = g_q[g_qn++]; e.type = type; e.a = a; e.b = b; e.cw = cw; e.ch = ch; }
    LeaveCriticalSection(&g_qcs);
}
static int q_take(Ev *out, int max) {
    InitOnceExecuteOnce(&g_qonce, q_init, NULL, NULL);
    EnterCriticalSection(&g_qcs);
    int n = g_qn < max ? g_qn : max;
    memcpy(out, g_q, sizeof(Ev) * (size_t)n);
    g_qn = 0;
    LeaveCriticalSection(&g_qcs);
    return n;
}
extern "C" int menu_wndproc(void *hwnd, unsigned m, uintptr_t w, intptr_t l) {
    if (m == WM_MOUSEWHEEL && (!g_open || input_capture_active())) input_mouse_wheel(GET_WHEEL_DELTA_WPARAM(w));      /* the wheel as a binding */
    if (m == WM_SETCURSOR && LOWORD(l) == HTCLIENT && input_mouse_captured() && !g_open) { SetCursor(NULL); return 1; }      /* mouse look: no cursor */
    if (!menu_enabled()) return 0;
    if (m == WM_KEYDOWN && (w == VK_F1 || (w == VK_ESCAPE && !g_open))) { if (!(l & (1 << 30))) menu_request_toggle(); return 1; }
    if (!g_open) return 0;
    RECT rc; int cw = 0, ch = 0;
    if (GetClientRect((HWND)hwnd, &rc)) { cw = rc.right; ch = rc.bottom; }
    switch (m) {
    case WM_MOUSEMOVE: q_push(EV_MOVE, (short)LOWORD(l), (short)HIWORD(l), cw, ch); return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: q_push(EV_BTN, 0, m == WM_LBUTTONDOWN); return 1;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: q_push(EV_BTN, 1, m == WM_RBUTTONDOWN); return 1;
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: q_push(EV_BTN, 2, m == WM_MBUTTONDOWN); return 1;
    case WM_MOUSEWHEEL: q_push(EV_WHEEL, GET_WHEEL_DELTA_WPARAM(w), 0); return 1;
    case WM_KEYDOWN: case WM_KEYUP: q_push(EV_KEY, (int)w, m == WM_KEYDOWN); return 1;
    case WM_CHAR: {
        char a = (char)w; wchar_t u = 0;
        if (w < 0x80 || MultiByteToWideChar(CP_ACP, 0, &a, 1, &u, 1) != 1) u = (wchar_t)w;
        q_push(EV_CHAR, (int)u, 0); return 1; }
    }
    return 0;
}

static ImGuiKey vk_key(int vk) {                         /* (ssbu-recomp menu.cpp) */
    if (vk >= 'A' && vk <= 'Z') return (ImGuiKey)(ImGuiKey_A + (vk - 'A'));
    if (vk >= '0' && vk <= '9') return (ImGuiKey)(ImGuiKey_0 + (vk - '0'));
    if (vk >= VK_F1 && vk <= VK_F12) return (ImGuiKey)(ImGuiKey_F1 + (vk - VK_F1));
    switch (vk) {
    case VK_TAB: return ImGuiKey_Tab; case VK_LEFT: return ImGuiKey_LeftArrow; case VK_RIGHT: return ImGuiKey_RightArrow; case VK_UP: return ImGuiKey_UpArrow;
    case VK_DOWN: return ImGuiKey_DownArrow; case VK_PRIOR: return ImGuiKey_PageUp; case VK_NEXT: return ImGuiKey_PageDown; case VK_HOME: return ImGuiKey_Home;
    case VK_END: return ImGuiKey_End; case VK_INSERT: return ImGuiKey_Insert; case VK_DELETE: return ImGuiKey_Delete; case VK_BACK: return ImGuiKey_Backspace;
    case VK_SPACE: return ImGuiKey_Space; case VK_RETURN: return ImGuiKey_Enter; case VK_ESCAPE: return ImGuiKey_Escape;
    case VK_SHIFT: return ImGuiKey_LeftShift; case VK_CONTROL: return ImGuiKey_LeftCtrl; case VK_MENU: return ImGuiKey_LeftAlt;
    }
    return ImGuiKey_None;
}


/* ------------------------------------------------------------------ chooser pictures (menu_image_load) and card font */
#include <wincodec.h>
#define MAX_PICS 255
struct MenuPic { char path[MAX_PATH]; unsigned char *px; int w, h; };
static MenuPic g_pics[MAX_PICS + 1];                  /* ids 1..g_npic */
static volatile LONG g_npic;
static SRWLOCK g_pic_lock = SRWLOCK_INIT;
static IWICImagingFactory *g_wic;
extern "C" int menu_image_load(const char *path, int *w, int *h) {
    AcquireSRWLockExclusive(&g_pic_lock);
    int id = 0;
    for (int i = 1; i <= g_npic; i++) if (!_stricmp(g_pics[i].path, path)) { id = i; break; }
    if (!id && g_npic < MAX_PICS) {
        HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED); (void)hr;      /* (already initialised in another mode is fine) */
        if (!g_wic) CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_wic));
        IWICBitmapDecoder *dec = NULL; IWICBitmapFrameDecode *fr = NULL; IWICFormatConverter *cv = NULL;
        wchar_t wp[MAX_PATH]; MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, MAX_PATH);
        UINT iw = 0, ih = 0; unsigned char *px = NULL;
        if (g_wic && SUCCEEDED(g_wic->CreateDecoderFromFilename(wp, NULL, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
            SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(g_wic->CreateFormatConverter(&cv)) &&
            SUCCEEDED(cv->Initialize(fr, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom)) &&
            SUCCEEDED(cv->GetSize(&iw, &ih)) && iw && ih) {
            px = (unsigned char *)malloc((size_t)iw * ih * 4);
            if (px && FAILED(cv->CopyPixels(NULL, iw * 4, iw * ih * 4, px))) { free(px); px = NULL; }
        }
        if (cv) cv->Release();
        if (fr) fr->Release();
        if (dec) dec->Release();
        if (px) {
            MenuPic &p = g_pics[g_npic + 1];
            snprintf(p.path, sizeof p.path, "%s", path); p.px = px; p.w = (int)iw; p.h = (int)ih;
            id = (int)InterlockedIncrement(&g_npic);
        } else { printf("menu: picture %s could not be read\n", path); fflush(stdout); }
    }
    if (id) { if (w) *w = g_pics[id].w; if (h) *h = g_pics[id].h; }
    ReleaseSRWLockExclusive(&g_pic_lock);
    return id;
}
extern "C" int menu_image_count(void) { return (int)g_npic; }
extern "C" const unsigned char *menu_image_rgba(int id, int *w, int *h) {
    if (id < 1 || id > g_npic) { *w = *h = 0; return NULL; }
    *w = g_pics[id].w; *h = g_pics[id].h; return g_pics[id].px;
}
static void *g_card_font; static int g_card_font_n;
static float g_card_em = 1.0f;                       /* font size per em (layout sizes are ems) */
static ImFont *g_fcard;                               /* the game's font (menu_font_add), big: card titles and numbers */
extern "C" void menu_font_add(const void *data, int bytes) {
    if (g_card_font || !data || bytes <= 0) return;
    void *c = malloc((size_t)bytes); if (!c) return;
    memcpy(c, data, (size_t)bytes); g_card_font_n = bytes; g_card_font = c;
    /* ImGui sizes a font by ascent - descent (hhea); layouts give em sizes: keep the ratio to convert */
    const unsigned char *b = (const unsigned char *)data;
    int ntab = bytes > 12 ? b[4] << 8 | b[5] : 0, upem = 0, asc = 0, desc = 0;
    for (int i = 0; i < ntab && 12 + i * 16 + 16 <= bytes; i++) {
        const unsigned char *t = b + 12 + i * 16; unsigned off = (unsigned)t[8] << 24 | t[9] << 16 | t[10] << 8 | t[11];
        if (off + 8 > (unsigned)bytes) continue;
        if (!memcmp(t, "head", 4) && off + 20 <= (unsigned)bytes) upem = b[off + 18] << 8 | b[off + 19];
        if (!memcmp(t, "hhea", 4)) { asc = (short)(b[off + 4] << 8 | b[off + 5]); desc = (short)(b[off + 6] << 8 | b[off + 7]); }
    }
    if (upem > 0 && asc - desc > 0) g_card_em = (float)(asc - desc) / (float)upem;
    printf("menu: card font: em %d, ascent %d, descent %d -> size x%.2f\n", upem, asc, desc, g_card_em); fflush(stdout);
}

/* ------------------------------------------------------------------ ImGui setup */
static int g_im_ready, g_font_w, g_font_h;
static ImFont *g_gfont[GLYPH_NSET];                      /* M003: input prompt icon fonts (Kenney, CC0) */
static ImFont *g_fbold, *g_fhuge;                        /* the card chooser: Segoe UI Black at the sizes it is drawn (no scaling = sharp) */
static void utf8_cp(uint32_t cp, char o[5]) {
    if (cp < 0x80) { o[0] = (char)cp; o[1] = 0; }
    else if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 0x3F)); o[2] = 0; }
    else { o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); o[2] = (char)(0x80 | (cp & 0x3F)); o[3] = 0; }
}
/* one input prompt glyph, vertically centred on the current text line; false when there is none (nothing drawn) */
static bool glyph(int set, uint32_t cp, bool same_line = true) {
    if (set < 0 || set >= GLYPH_NSET || !g_gfont[set]) return false;
    char u[5]; utf8_cp(cp, u);
    float lh = ImGui::GetTextLineHeight(), gh = g_gfont[set]->FontSize;
    float y = ImGui::GetCursorPosY();
    ImGui::SetCursorPosY(y - (gh - lh) * 0.5f);
    ImGui::PushFont(g_gfont[set]); ImGui::TextUnformatted(u); ImGui::PopFont();
    if (same_line) { ImGui::SameLine(0.0f, ImGui::GetStyle().ItemSpacing.x * 0.5f); ImGui::SetCursorPosY(y); }
    return true;
}
static bool src_glyph(ImSrc s) { int set; uint32_t cp; return input_src_glyph(s, &set, &cp) && glyph(set, cp); }
static bool target_glyph(int t) { uint32_t cp; return input_target_glyph(t, &cp) && glyph(GLYPH_SWITCH, cp); }
static unsigned char *g_font_px;
static float g_base_h;
static LARGE_INTEGER g_qpf;
static const ImVec4 ACC(0.93f, 0.28f, 0.66f, 1.0f), ACC2(0.70f, 0.93f, 0.18f, 1.0f), WARN(1.0f, 0.62f, 0.2f, 1.0f);      /* magenta, lime, orange */
static void im_init(int h) {
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = NULL; io.LogFilename = NULL;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.BackendPlatformName = "splat2nrecomp_menu (display.c window messages)";
    io.BackendRendererName = "nvn_vk_menu (Vulkan, dynamic rendering)";
    ImGui::StyleColorsDark();
    ImGuiStyle &st = ImGui::GetStyle();
    st.WindowRounding = 10.0f; st.FrameRounding = 6.0f; st.GrabRounding = 6.0f; st.ChildRounding = 8.0f; st.PopupRounding = 6.0f; st.TabRounding = 6.0f;
    st.WindowBorderSize = 1.0f; st.FramePadding = ImVec2(8, 5); st.ItemSpacing = ImVec2(8, 6);
    ImVec4 *c = st.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.07f, 0.10f, 0.95f);
    c[ImGuiCol_ChildBg] = ImVec4(0.10f, 0.10f, 0.14f, 0.85f);
    c[ImGuiCol_Border] = ImVec4(0.93f, 0.28f, 0.66f, 0.35f);
    c[ImGuiCol_FrameBg] = ImVec4(0.16f, 0.16f, 0.22f, 1.0f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.26f, 0.20f, 0.30f, 1.0f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.36f, 0.20f, 0.34f, 1.0f);
    c[ImGuiCol_Button] = ImVec4(0.20f, 0.20f, 0.28f, 1.0f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.55f, 0.20f, 0.45f, 1.0f);
    c[ImGuiCol_ButtonActive] = ACC;
    c[ImGuiCol_Header] = ImVec4(0.40f, 0.16f, 0.34f, 1.0f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.55f, 0.20f, 0.45f, 1.0f);
    c[ImGuiCol_HeaderActive] = ACC;
    c[ImGuiCol_Tab] = ImVec4(0.16f, 0.16f, 0.22f, 1.0f);
    c[ImGuiCol_TabHovered] = ImVec4(0.55f, 0.20f, 0.45f, 1.0f);
    c[ImGuiCol_TabSelected] = ImVec4(0.45f, 0.16f, 0.38f, 1.0f);
    c[ImGuiCol_CheckMark] = ACC2; c[ImGuiCol_SliderGrab] = ACC; c[ImGuiCol_SliderGrabActive] = ACC2;
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = ImVec4(0.12f, 0.08f, 0.14f, 1.0f);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
    float px = (float)h / 42.0f;
    if (px < 15.0f) px = 15.0f;
    if (px > 36.0f) px = 36.0f;
    g_base_h = (float)h;
    char font[MAX_PATH];
    UINT n = GetWindowsDirectoryA(font, MAX_PATH);
    snprintf(font + n, sizeof font - n, "\\Fonts\\segoeui.ttf");
    ImFont *f = GetFileAttributesA(font) != INVALID_FILE_ATTRIBUTES ? io.Fonts->AddFontFromFileTTF(font, px) : NULL;
    if (!f) { ImFontConfig fc; fc.SizePixels = px; io.Fonts->AddFontDefault(&fc); }
    st.ScaleAllSizes(px / 15.0f);
    {   /* M003: Kenney Input Prompts (CC0) icon fonts, one ImFont per family (they share the same private-use codepoints) */
        static const ImWchar rg[] = {0xE000, 0xE3FF, 0};
        for (int k = 0; k < GLYPH_NSET; k++) {
            const char *gp = input_glyph_font(k);
            if (!gp) continue;
            ImFontConfig fc; fc.OversampleH = 2; fc.PixelSnapH = true;
            g_gfont[k] = io.Fonts->AddFontFromFileTTF(gp, px * 1.35f, &fc, rg);
        }
    }
    int bpp = 0;
    {   char bf[MAX_PATH]; UINT bn = GetWindowsDirectoryA(bf, MAX_PATH);
        snprintf(bf + bn, sizeof bf - bn, "\\Fonts\\seguibl.ttf");
        if (GetFileAttributesA(bf) == INVALID_FILE_ATTRIBUTES) { bf[bn] = 0; snprintf(bf + bn, sizeof bf - bn, "\\Fonts\\segoeuib.ttf"); }
        ImFontConfig fc; fc.OversampleH = 2; fc.OversampleV = 2;
        if (GetFileAttributesA(bf) != INVALID_FILE_ATTRIBUTES) {
            g_fbold = io.Fonts->AddFontFromFileTTF(bf, px * 1.45f, &fc);
            g_fhuge = io.Fonts->AddFontFromFileTTF(bf, px * 3.2f, &fc);
        } }
    if (g_card_font) {      /* the game's font (menu_font_add): card titles and numbers, built big and drawn smaller */
        ImFontConfig fc; fc.FontDataOwnedByAtlas = false; fc.OversampleH = 2; fc.OversampleV = 2;
        g_fcard = io.Fonts->AddFontFromMemoryTTF(g_card_font, g_card_font_n, px * 3.0f, &fc);
        printf("menu: card font %s\n", g_fcard ? "loaded" : "NOT loaded (unreadable font)");
    }
    io.Fonts->GetTexDataAsRGBA32(&g_font_px, &g_font_w, &g_font_h, &bpp);
    io.Fonts->SetTexID((ImTextureID)1);
    QueryPerformanceFrequency(&g_qpf);
    g_im_ready = 1;
    printf("menu: Dear ImGui %s ready: font %s %.0f px, atlas %dx%d\n", ImGui::GetVersion(), f ? font : "(built-in)", px, g_font_w, g_font_h);
    fflush(stdout);
}
extern "C" const unsigned char *menu_font_rgba(int *w, int *h) { *w = g_font_w; *h = g_font_h; return g_font_px; }

/* ------------------------------------------------------------------ Input page */
static InputProfile g_p;                                 /* the menu's copy of the active profile */
static int g_p_loaded;
static int g_cap_t = -1, g_cap_i = -1;                   /* rebinding: target, slot */
static ULONGLONG g_cap_t0;
static int g_hover_t = -1, g_sel_t = -1;
static int g_swallow_btn;                                /* a binding just took a mouse button: its clicks never reach the menu */
static int mouse_btn_down(void) { return (GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) | GetAsyncKeyState(VK_MBUTTON)) & 0x8000; }
static char g_status[160];
static ULONGLONG g_status_at;
static void status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vsnprintf(g_status, sizeof g_status, fmt, ap); va_end(ap);
    g_status_at = GetTickCount64();
}
static void save(void) { input_profile_set(&g_p); }
static void reload(void) { input_profile_get(&g_p); g_p_loaded = 1; }
/* user 2026-11-30: the button hints of the choosers show what is BOUND to a Switch control, drawn in the icon style set
 * in the Input tab ("Button icons": the game's own prompts use the same rule, games/splat2/prompt_font.c): the first
 * binding of the prompt set's kind (keyboard/mouse or pad), else the pad's own button at the Switch position, else the
 * Switch icon. */
static bool prompt_glyph(int t) {
    static InputProfile p; static ULONGLONG at;
    if (!at || GetTickCount64() - at > 1000) { input_profile_get(&p); at = GetTickCount64(); }      /* bindings may change */
    if (!input_glyph_ready()) return false;
    int set = input_glyph_prompt_set();
    for (int i = 0; i < IM_NBIND; i++) {
        ImSrc b = p.bind[t][i];
        int pad = b.kind == SRC_PADBTN || b.kind == SRC_PADAXIS;
        if (!b.kind || pad != (set != GLYPH_KBM)) continue;
        int got; char buf[48]; uint32_t cp;
        const char *nm = input_src_glyph_name(b, set == GLYPH_KBM ? -1 : set, &got, buf, sizeof buf);
        if (nm && got == set && input_glyph_find(set, nm, &cp)) return glyph(set, cp);
    }
    if (set != GLYPH_KBM && t >= IM_A && t <= IM_MINUS) {
        static const char *const xb[] = {"xbox_button_b", "xbox_button_a", "xbox_button_y", "xbox_button_x", "xbox_lb", "xbox_rb", "xbox_lt", "xbox_rt", "xbox_button_menu", "xbox_button_view"};
        static const char *const ps[] = {"playstation_button_circle", "playstation_button_cross", "playstation_button_triangle", "playstation_button_square", "playstation_trigger_l1",
                                         "playstation_trigger_r1", "playstation_trigger_l2", "playstation_trigger_r2", "playstation4_button_options", "playstation4_button_share"};
        uint32_t cp;
        if (set != GLYPH_SWITCH && input_glyph_find(set, set == GLYPH_PS ? ps[t - IM_A] : xb[t - IM_A], &cp)) return glyph(set, cp);
    }
    uint32_t cp; return input_target_glyph(t, &cp) && glyph(GLYPH_SWITCH, cp);
}
static bool same_src(ImSrc a, ImSrc b) { return a.kind && a.kind == b.kind && a.code == b.code; }
static void cap_start(int t, int i) { g_cap_t = t; g_cap_i = i; g_cap_t0 = GetTickCount64(); input_capture_begin(); }
static void cap_stop(void) { if (g_cap_t >= 0) input_capture_cancel(); g_cap_t = g_cap_i = -1; }
static void cap_tick(void) {
    if (g_cap_t < 0) return;
    if (GetTickCount64() - g_cap_t0 > 8000) { status("Binding %s: timed out", input_target_name(g_cap_t)); cap_stop(); return; }
    ImSrc s;
    if (!input_capture_poll(&s)) return;
    ImSrc *b = g_p.bind[g_cap_t];
    for (int i = 0; i < IM_NBIND; i++) if (i != g_cap_i && same_src(b[i], s)) b[i].kind = SRC_NONE;      /* no duplicate within a control */
    b[g_cap_i] = s;
    char nm[64]; input_src_name(s, nm, sizeof nm);
    int other = -1;
    for (int t = 0; t < IM_NTARGET && other < 0; t++) if (t != g_cap_t) for (int i = 0; i < IM_NBIND; i++) if (same_src(g_p.bind[t][i], s)) other = t;
    if (other >= 0) status("%s bound to %s (also bound to %s: both will be pressed)", nm, input_target_name(g_cap_t), input_target_name(other));
    else status("%s bound to %s", nm, input_target_name(g_cap_t));
    printf("menu: input: %s bound to %s (slot %d)\n", nm, input_target_name(g_cap_t), g_cap_i + 1); fflush(stdout);
    save();
    g_swallow_btn = 1;
    g_cap_t = g_cap_i = -1;
}
static int conflict_of(int t, int i) {                   /* another control with the same source, or -1 */
    ImSrc s = g_p.bind[t][i];
    if (!s.kind) return -1;
    for (int u = 0; u < IM_NTARGET; u++) if (u != t) for (int k = 0; k < IM_NBIND; k++) if (same_src(g_p.bind[u][k], s)) return u;
    return -1;
}
static bool target_down(int t) {
    static const int bit[16] = {0, 1, 2, 3, 6, 7, 8, 9, 10, 11, 13, 15, 12, 14, 4, 5};      /* IM_* -> nn::hid bit */
    if (t < 16) return (input_live_buttons() >> bit[t]) & 1;
    int s[4]; input_live_sticks(s);
    switch (t) {
    case IM_LUP: return s[1] > 16000; case IM_LDOWN: return s[1] < -16000; case IM_LLEFT: return s[0] < -16000; case IM_LRIGHT: return s[0] > 16000;
    case IM_RUP: return s[3] > 16000; case IM_RDOWN: return s[3] < -16000; case IM_RLEFT: return s[2] < -16000; case IM_RRIGHT: return s[2] > 16000;
    }
    return false;
}

/* the controller drawing: an original, simplified Switch-Pro-style pad; positions are fractions of the canvas */
static ImU32 col(float r, float g, float b, float a = 1.0f) { return ImGui::ColorConvertFloat4ToU32(ImVec4(r, g, b, a)); }
static void ctl_hit(int t, ImVec2 a, ImVec2 b) {         /* a clickable area for control t */
    ImGui::SetCursorScreenPos(a);
    ImGui::PushID(1000 + t);
    if (ImGui::InvisibleButton("##hit", ImVec2(b.x - a.x > 1 ? b.x - a.x : 1, b.y - a.y > 1 ? b.y - a.y : 1))) {
        g_sel_t = t;
        int slot = 0;
        for (int i = 0; i < IM_NBIND; i++) if (!g_p.bind[t][i].kind) { slot = i; break; }
        cap_start(t, slot);
    }
    if (ImGui::IsItemHovered()) {
        g_hover_t = t;
        ImGui::BeginTooltip();
        ImGui::TextColored(ACC2, "%s", input_target_name(t));
        const char *h = input_game_hint(t);
        if (h) ImGui::TextDisabled("%s", h);
        for (int i = 0; i < IM_NBIND; i++) if (g_p.bind[t][i].kind) { char nm[64]; input_src_name(g_p.bind[t][i], nm, sizeof nm); ImGui::BulletText("%s", nm); }
        ImGui::TextDisabled("Click to bind");
        ImGui::EndTooltip();
    }
    ImGui::PopID();
}
static ImU32 btn_col(int t) {
    if (g_cap_t == t) return col(1.0f, 0.75f, 0.2f);
    if (target_down(t)) return ImGui::ColorConvertFloat4ToU32(ACC2);
    if (g_hover_t == t) return ImGui::ColorConvertFloat4ToU32(ACC);
    return col(0.24f, 0.24f, 0.30f);
}
static void draw_controller(ImVec2 o, ImVec2 sz) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    auto P = [&](float x, float y) { return ImVec2(o.x + x * sz.x, o.y + y * sz.y); };
    float u = sz.x;                                      /* radii in canvas widths */
    ImU32 body = col(0.13f, 0.13f, 0.17f), edge = col(0.93f, 0.28f, 0.66f, 0.55f), txt = col(0.95f, 0.95f, 0.98f);
    /* shoulders (behind the body) */
    struct Sh { int t; float x0, y0, x1, y1; const char *l; } sh[4] = {
        {IM_ZL, 0.14f, 0.00f, 0.34f, 0.075f, "ZL"}, {IM_L, 0.11f, 0.09f, 0.37f, 0.21f, "L"},
        {IM_ZR, 0.66f, 0.00f, 0.86f, 0.075f, "ZR"}, {IM_R, 0.63f, 0.09f, 0.89f, 0.21f, "R"}};
    for (auto &s : sh) {
        dl->AddRectFilled(P(s.x0, s.y0), P(s.x1, s.y1), btn_col(s.t), 0.02f * u);
        ImVec2 ts = ImGui::CalcTextSize(s.l);
        ImVec2 c = P((s.x0 + s.x1) / 2, (s.y0 + s.y1) / 2);
        dl->AddText(ImVec2(c.x - ts.x / 2, c.y - ts.y / 2 - (s.t == IM_L || s.t == IM_R ? 0.03f * sz.y : 0.0f)), txt, s.l);
    }
    /* body: centre plate and two grips */
    dl->AddRectFilled(P(0.12f, 0.17f), P(0.88f, 0.66f), body, 0.09f * u);
    dl->AddCircleFilled(P(0.22f, 0.66f), 0.13f * u, body, 48);
    dl->AddCircleFilled(P(0.78f, 0.66f), 0.13f * u, body, 48);
    dl->AddRect(P(0.12f, 0.17f), P(0.88f, 0.66f), edge, 0.09f * u, 0, 2.0f);
    dl->AddCircle(P(0.22f, 0.66f), 0.13f * u, edge, 48, 2.0f);
    dl->AddCircle(P(0.78f, 0.66f), 0.13f * u, edge, 48, 2.0f);
    dl->AddRectFilled(P(0.13f, 0.40f), P(0.87f, 0.65f), body, 0.0f);      /* hide the inner outline parts */
    dl->AddCircleFilled(P(0.22f, 0.66f), 0.128f * u, body, 48);
    dl->AddCircleFilled(P(0.78f, 0.66f), 0.128f * u, body, 48);
    /* - and + */
    dl->AddRectFilled(P(0.385f, 0.255f), P(0.425f, 0.275f), btn_col(IM_MINUS), 3.0f);
    dl->AddRectFilled(P(0.575f, 0.255f), P(0.615f, 0.275f), btn_col(IM_PLUS), 3.0f);
    dl->AddRectFilled(P(0.588f, 0.235f), P(0.602f, 0.295f), btn_col(IM_PLUS), 3.0f);
    /* home / capture (not bindable here: decoration) */
    dl->AddCircleFilled(P(0.56f, 0.36f), 0.014f * u, col(0.20f, 0.20f, 0.26f), 24);
    dl->AddRectFilled(P(0.43f, 0.345f), P(0.455f, 0.375f), col(0.20f, 0.20f, 0.26f), 3.0f);
    /* sticks: base, knob at the live position, four direction arrows */
    int s4[4]; input_live_sticks(s4);
    struct St { ImVec2 c; float lx, ly; int click, up, down, left, right; } st[2] = {
        {P(0.27f, 0.34f), s4[0] / 32767.0f, s4[1] / 32767.0f, IM_LS, IM_LUP, IM_LDOWN, IM_LLEFT, IM_LRIGHT},
        {P(0.63f, 0.53f), s4[2] / 32767.0f, s4[3] / 32767.0f, IM_RS, IM_RUP, IM_RDOWN, IM_RLEFT, IM_RRIGHT}};
    for (auto &s : st) {
        float R = 0.065f * u;
        dl->AddCircleFilled(s.c, R, col(0.06f, 0.06f, 0.08f), 40);
        dl->AddCircle(s.c, R, col(0.35f, 0.35f, 0.42f), 40, 1.5f);
        ImVec2 k(s.c.x + s.lx * R * 0.45f, s.c.y - s.ly * R * 0.45f);
        dl->AddCircleFilled(k, R * 0.55f, btn_col(s.click), 32);
        int dirs[4] = {s.up, s.down, s.left, s.right};
        ImVec2 dv[4] = {ImVec2(0, -1), ImVec2(0, 1), ImVec2(-1, 0), ImVec2(1, 0)};
        for (int d = 0; d < 4; d++) {
            ImVec2 tip(s.c.x + dv[d].x * R * 1.55f, s.c.y + dv[d].y * R * 1.55f), b0(s.c.x + dv[d].x * R * 1.2f, s.c.y + dv[d].y * R * 1.2f);
            ImVec2 pv(-dv[d].y, dv[d].x);
            dl->AddTriangleFilled(tip, ImVec2(b0.x + pv.x * R * 0.25f, b0.y + pv.y * R * 0.25f), ImVec2(b0.x - pv.x * R * 0.25f, b0.y - pv.y * R * 0.25f), btn_col(dirs[d]));
        }
    }
    /* d-pad */
    ImVec2 dc = P(0.37f, 0.53f); float a = 0.022f * u, L = 0.062f * u;
    dl->AddRectFilled(ImVec2(dc.x - a, dc.y - L), ImVec2(dc.x + a, dc.y - a * 0.6f), btn_col(IM_DUP), 3.0f);
    dl->AddRectFilled(ImVec2(dc.x - a, dc.y + a * 0.6f), ImVec2(dc.x + a, dc.y + L), btn_col(IM_DDOWN), 3.0f);
    dl->AddRectFilled(ImVec2(dc.x - L, dc.y - a), ImVec2(dc.x - a * 0.6f, dc.y + a), btn_col(IM_DLEFT), 3.0f);
    dl->AddRectFilled(ImVec2(dc.x + a * 0.6f, dc.y - a), ImVec2(dc.x + L, dc.y + a), btn_col(IM_DRIGHT), 3.0f);
    /* face buttons */
    struct Fb { int t; float x, y; const char *l; } fb[4] = {{IM_X, 0.73f, 0.27f, "X"}, {IM_A, 0.79f, 0.34f, "A"}, {IM_B, 0.73f, 0.41f, "B"}, {IM_Y, 0.67f, 0.34f, "Y"}};
    for (auto &f : fb) {
        ImVec2 c = P(f.x, f.y);
        dl->AddCircleFilled(c, 0.03f * u, btn_col(f.t), 32);
        ImVec2 ts = ImGui::CalcTextSize(f.l);
        dl->AddText(ImVec2(c.x - ts.x / 2, c.y - ts.y / 2), txt, f.l);
    }
    /* hit areas (after drawing: InvisibleButtons move the cursor) */
    ImVec2 keep = ImGui::GetCursorScreenPos();
    for (auto &s : sh) ctl_hit(s.t, P(s.x0, s.y0), P(s.x1, s.t == IM_L || s.t == IM_R ? 0.17f : s.y1));
    ctl_hit(IM_MINUS, P(0.375f, 0.24f), P(0.435f, 0.29f));
    ctl_hit(IM_PLUS, P(0.565f, 0.225f), P(0.625f, 0.305f));
    for (auto &s : st) {
        float R = 0.065f * u;
        ctl_hit(s.click, ImVec2(s.c.x - R * 0.6f, s.c.y - R * 0.6f), ImVec2(s.c.x + R * 0.6f, s.c.y + R * 0.6f));
        ctl_hit(s.up, ImVec2(s.c.x - R * 0.5f, s.c.y - R * 1.7f), ImVec2(s.c.x + R * 0.5f, s.c.y - R * 0.75f));
        ctl_hit(s.down, ImVec2(s.c.x - R * 0.5f, s.c.y + R * 0.75f), ImVec2(s.c.x + R * 0.5f, s.c.y + R * 1.7f));
        ctl_hit(s.left, ImVec2(s.c.x - R * 1.7f, s.c.y - R * 0.5f), ImVec2(s.c.x - R * 0.75f, s.c.y + R * 0.5f));
        ctl_hit(s.right, ImVec2(s.c.x + R * 0.75f, s.c.y - R * 0.5f), ImVec2(s.c.x + R * 1.7f, s.c.y + R * 0.5f));
    }
    ctl_hit(IM_DUP, ImVec2(dc.x - a, dc.y - L), ImVec2(dc.x + a, dc.y - a * 0.6f));
    ctl_hit(IM_DDOWN, ImVec2(dc.x - a, dc.y + a * 0.6f), ImVec2(dc.x + a, dc.y + L));
    ctl_hit(IM_DLEFT, ImVec2(dc.x - L, dc.y - a), ImVec2(dc.x - a * 0.6f, dc.y + a));
    ctl_hit(IM_DRIGHT, ImVec2(dc.x + a * 0.6f, dc.y - a), ImVec2(dc.x + L, dc.y + a));
    for (auto &f : fb) { ImVec2 c = P(f.x, f.y); float r = 0.03f * u; ctl_hit(f.t, ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r)); }
    ImGui::SetCursorScreenPos(keep);
}

static void bind_table(const char *id, const int *ts, int n) {
    if (!ImGui::BeginTable(id, 1 + IM_NBIND, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH)) return;
    ImGui::TableSetupColumn("Control", ImGuiTableColumnFlags_WidthStretch, 1.25f);
    for (int i = 0; i < IM_NBIND; i++) ImGui::TableSetupColumn(i == 0 ? "Binding 1" : i == 1 ? "Binding 2" : "Binding 3", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableHeadersRow();
    for (int k = 0; k < n; k++) {
        int t = ts[k];
        ImGui::TableNextRow();
        if (target_down(t)) ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, col(0.45f, 0.70f, 0.10f, 0.35f));
        else if (g_hover_t == t || g_sel_t == t) ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, col(0.93f, 0.28f, 0.66f, 0.22f));
        ImGui::TableSetColumnIndex(0);
        target_glyph(t);
        ImGui::TextUnformatted(input_target_name(t));
        if (ImGui::IsItemHovered()) g_hover_t = t;
        const char *h = input_game_hint(t);
        if (h) { ImGui::PushFont(NULL); ImGui::SetWindowFontScale(0.85f); ImGui::TextDisabled("%s", h); ImGui::SetWindowFontScale(1.0f); ImGui::PopFont(); }
        for (int i = 0; i < IM_NBIND; i++) {
            ImGui::TableSetColumnIndex(1 + i);
            ImGui::PushID(t * 8 + i);
            char nm[64];
            bool waiting = g_cap_t == t && g_cap_i == i;
            if (waiting) snprintf(nm, sizeof nm, "press...");
            else if (g_p.bind[t][i].kind) input_src_name(g_p.bind[t][i], nm, sizeof nm);
            else snprintf(nm, sizeof nm, "-");
            int other = waiting ? -1 : conflict_of(t, i);
            bool down = !waiting && g_p.bind[t][i].kind && input_src_down(g_p.bind[t][i]);
            if (waiting) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.8f, 0.55f, 0.1f, 1.0f));
            else if (down) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.45f, 0.70f, 0.10f, 1.0f));
            else if (other >= 0) ImGui::PushStyleColor(ImGuiCol_Text, WARN);
            if (!waiting && g_p.bind[t][i].kind) src_glyph(g_p.bind[t][i]);      /* M003: the key / button's icon before its name */
            if (ImGui::Button(nm, ImVec2(-FLT_MIN, 0))) { g_sel_t = t; cap_start(t, i); }
            if (waiting || down || other >= 0) ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) {
                g_hover_t = t;
                if (other >= 0) ImGui::SetTooltip("Also bound to %s\nClick: rebind   Right-click: clear", input_target_name(other));
                else ImGui::SetTooltip("Click: rebind   Right-click: clear");
            }
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) { g_p.bind[t][i].kind = SRC_NONE; save(); status("%s: binding %d cleared", input_target_name(t), i + 1); }
            ImGui::PopID();
        }
    }
    ImGui::EndTable();
}

static char g_name_buf[48];
static int g_name_mode;                                  /* 1 new, 2 duplicate, 3 rename */
static void profile_bar(void) {
    int n = input_profile_count(), a = input_profile_active();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(ACC2, "Profile");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
    if (ImGui::BeginCombo("##profile", input_profile_name(a))) {
        for (int i = 0; i < n; i++) if (ImGui::Selectable(input_profile_name(i), i == a) && i != a) { input_profile_select(i); reload(); status("Profile \"%s\" in use", input_profile_name(i)); }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button("New")) { g_name_mode = 1; g_name_buf[0] = 0; ImGui::OpenPopup("Profile name"); }
    ImGui::SameLine();
    if (ImGui::Button("Duplicate")) { g_name_mode = 2; snprintf(g_name_buf, sizeof g_name_buf, "%s copy", input_profile_name(a)); ImGui::OpenPopup("Profile name"); }
    ImGui::SameLine();
    if (ImGui::Button("Rename")) { g_name_mode = 3; snprintf(g_name_buf, sizeof g_name_buf, "%s", input_profile_name(a)); ImGui::OpenPopup("Profile name"); }
    ImGui::SameLine();
    ImGui::BeginDisabled(n <= 1);
    if (ImGui::Button("Delete")) ImGui::OpenPopup("Delete profile?");
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Reset to defaults")) ImGui::OpenPopup("Reset profile?");
    ImGui::SameLine();
    char pad[128];
    if (input_gamepad_name(pad, sizeof pad)) ImGui::TextColored(ACC2, "   Gamepad: %s", pad); else ImGui::TextDisabled("   No gamepad connected");
    if (ImGui::BeginPopupModal("Profile name", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted(g_name_mode == 1 ? "New profile (default bindings)" : g_name_mode == 2 ? "Copy of the current profile" : "Rename the current profile");
        ImGui::TextDisabled("Letters, digits, space, - and _ (up to 40)");
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        bool enter = ImGui::InputText("##name", g_name_buf, sizeof g_name_buf, ImGuiInputTextFlags_EnterReturnsTrue);
        if (ImGui::Button("OK") || enter) {
            int ok = g_name_mode == 3 ? input_profile_rename(g_name_buf) : input_profile_create(g_name_buf, g_name_mode == 2);
            if (ok) { reload(); status("Profile \"%s\" %s", g_name_buf, g_name_mode == 3 ? "renamed" : "made and in use"); ImGui::CloseCurrentPopup(); }
            else status("That name cannot be used (taken, empty or with other characters)");
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopupModal("Delete profile?", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Delete the profile \"%s\"? Its file is removed.", input_profile_name(a));
        if (ImGui::Button("Delete")) { char was[48]; snprintf(was, sizeof was, "%s", input_profile_name(a)); if (input_profile_delete()) { reload(); status("Profile \"%s\" deleted", was); } ImGui::CloseCurrentPopup(); }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopupModal("Reset profile?", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Put every binding and setting of \"%s\" back to the defaults?", input_profile_name(a));
        if (ImGui::Button("Reset")) { input_profile_defaults(&g_p); save(); status("\"%s\" reset to the defaults", input_profile_name(a)); ImGui::CloseCurrentPopup(); }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

static void settings_panel(void) {
    bool ch = false;
    if (!ImGui::BeginTable("set", 2, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV)) return;
    ImGui::TableNextRow(); ImGui::TableSetColumnIndex(0);
    if (input_glyph_ready()) {                           /* M003 */
        static const char *const styles[] = {"Automatic (gamepad if connected, else keyboard)", "Keyboard & mouse", "Xbox", "PlayStation", "Nintendo Switch (the game's own)"};
        int cur = input_glyph_style() == GLYPH_STYLE_AUTO ? 0 : input_glyph_style() - GLYPH_KBM + 1;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
        if (ImGui::Combo("Button icons", &cur, styles, 5)) { input_glyph_set_style(cur == 0 ? GLYPH_STYLE_AUTO : GLYPH_KBM + cur - 1); status("Button icons: the game's prompts change within a second"); }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Icons in this menu and in the game's prompts (\"Shoot with ZR\").\nThe game's prompts show your bindings and follow a pad plugged in (Automatic).\nIcons: Kenney Input Prompts (CC0, kenney.nl)");
    }
    ImGui::TextDisabled("Mouse aiming, feel and sensitivity: the Controls tab.");
    ImGui::TableSetColumnIndex(1);
    ImGui::TextColored(ACC2, "Gamepad sticks");
    bool ps = g_p.pad_sticks != 0, sw = g_p.swap_sticks != 0, il = g_p.invert_ly != 0, ir = g_p.invert_ry != 0;
    if (ImGui::Checkbox("Use the gamepad's sticks", &ps)) { g_p.pad_sticks = ps; ch = true; }
    ImGui::SameLine();
    if (ImGui::Checkbox("Swap left / right", &sw)) { g_p.swap_sticks = sw; ch = true; }
    if (ImGui::Checkbox("Invert left Y", &il)) { g_p.invert_ly = il; ch = true; }
    ImGui::SameLine();
    if (ImGui::Checkbox("Invert right Y", &ir)) { g_p.invert_ry = ir; ch = true; }
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 11);
    float dz = g_p.deadzone * 100.0f;
    ImGui::SameLine();
    if (ImGui::SliderFloat("Dead zone", &dz, 0.0f, 50.0f, "%.0f %%")) { g_p.deadzone = dz / 100.0f; ch = true; }
    ImGui::EndTable();
    if (ch) save();
}

/* M004 (2026-11-29): mouse aiming. The settings are part of the active input profile (saved with it). */
static void page_controls(void) {
    if (!g_p_loaded) reload();
    bool ch = false;
    const float fs = ImGui::GetFontSize();
    ImGui::TextColored(ACC2, "Mouse aiming");
    ImGui::SameLine(); ImGui::TextDisabled("(profile \"%s\"; F2 frees the cursor while playing)", input_profile_name(input_profile_active()));
    ImGui::Spacing();
    ImGui::Text("The mouse moves");
    ch |= ImGui::RadioButton("Motion controls (gyro aiming)", &g_p.mouse_mode, MOUSE_MOTION); ImGui::SameLine();
    ch |= ImGui::RadioButton("Right stick", &g_p.mouse_mode, MOUSE_RSTICK); ImGui::SameLine();
    ch |= ImGui::RadioButton("Off", &g_p.mouse_mode, MOUSE_OFF);
    ImGui::BeginDisabled(g_p.mouse_mode == MOUSE_OFF);
    ImGui::Spacing();
    ImGui::Text("Mouse feel");
    ch |= ImGui::RadioButton("Direct", &g_p.mouse_feel, MOUSE_FEEL_DIRECT);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("The mouse's own movement, passed on the moment it happens.\nNo Windows pointer acceleration: the same hand movement always turns the same amount.");
    ImGui::SameLine();
    ch |= ImGui::RadioButton("Classic", &g_p.mouse_feel, MOUSE_FEEL_CLASSIC);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("The first version: reads the Windows cursor about 60 times a second.\nFollows Windows' pointer speed and \"Enhance pointer precision\" (acceleration).");
    ImGui::SameLine(); ImGui::TextDisabled(g_p.mouse_feel == MOUSE_FEEL_DIRECT ? "raw mouse, no acceleration" : "Windows cursor, with its acceleration");
    ImGui::Spacing();
    static bool link = true;
    ImGui::Text("Sensitivity");
    ImGui::SetNextItemWidth(fs * 12);
    if (ImGui::SliderFloat("Horizontal", &g_p.sens_x, 0.1f, 5.0f, "%.2f", ImGuiSliderFlags_Logarithmic)) { ch = true; if (link) g_p.sens_y = g_p.sens_x; }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fs * 12);
    ImGui::BeginDisabled(link);
    ch |= ImGui::SliderFloat("Vertical", &g_p.sens_y, 0.1f, 5.0f, "%.2f", ImGuiSliderFlags_Logarithmic);
    ImGui::EndDisabled();
    ImGui::SameLine(); ImGui::Checkbox("Same for both", &link);
    if (g_p.mouse_mode == MOUSE_MOTION && g_p.sens_x > 0)
        ImGui::TextDisabled("%.0f mouse counts per full turn of the controller (Ctrl+click a slider to type a value)", 4000.0 / g_p.sens_x);
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset to 1.00")) { g_p.sens_x = g_p.sens_y = 1.0f; ch = true; }
    bool ix = g_p.invert_x != 0, iy = g_p.invert_y != 0;
    if (ImGui::Checkbox("Invert horizontal", &ix)) { g_p.invert_x = ix; ch = true; }
    ImGui::SameLine();
    if (ImGui::Checkbox("Invert vertical", &iy)) { g_p.invert_y = iy; ch = true; }
    ImGui::EndDisabled();
    ImGui::Spacing();
    ImGui::TextDisabled("The game's own Motion Sensitivity (in its Options) also applies on top of this.");
    if (ch) { save(); status("Controls: saved to profile \"%s\"", input_profile_name(input_profile_active())); }
}

static void page_input(void) {
    if (!g_p_loaded) reload();
    g_hover_t = -1;
    profile_bar();
    ImGui::Separator();
    if (g_cap_t >= 0) ImGui::TextColored(ImVec4(1, 0.8f, 0.2f, 1), "Press a key, mouse button, wheel or gamepad input for %s (binding %d)...   Esc: cancel   (%d s)",
                                         input_target_name(g_cap_t), g_cap_i + 1, (int)(8 - (GetTickCount64() - g_cap_t0) / 1000));
    else if (g_status[0] && GetTickCount64() - g_status_at < 6000) ImGui::TextColored(ACC2, "%s", g_status);
    else ImGui::TextDisabled("Click a control on the controller or a binding slot, then press the input. Right-click a slot to clear it. Changes are saved at once.");
    float avail_w = ImGui::GetContentRegionAvail().x, avail_h = ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 5.3f;
    if (avail_h < 200) avail_h = 200;
    static const int left[] = {IM_ZL, IM_L, IM_MINUS, IM_LS, IM_LUP, IM_LDOWN, IM_LLEFT, IM_LRIGHT, IM_DUP, IM_DDOWN, IM_DLEFT, IM_DRIGHT};
    static const int right[] = {IM_ZR, IM_R, IM_PLUS, IM_A, IM_B, IM_X, IM_Y, IM_RS, IM_RUP, IM_RDOWN, IM_RLEFT, IM_RRIGHT};
    float side = avail_w * 0.34f, mid = avail_w - 2 * side - ImGui::GetStyle().ItemSpacing.x * 2;
    ImGui::BeginChild("left", ImVec2(side, avail_h), ImGuiChildFlags_Borders);
    bind_table("tl", left, (int)(sizeof left / sizeof left[0]));
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("pad", ImVec2(mid, avail_h), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);
    {   ImVec2 o = ImGui::GetCursorScreenPos(), av = ImGui::GetContentRegionAvail();
        float w = av.x, h = w * 0.82f;
        if (h > av.y) { h = av.y; w = h / 0.82f; }
        ImVec2 org(o.x + (av.x - w) / 2, o.y + (av.y - h) / 2);
        draw_controller(org, ImVec2(w, h)); }
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("right", ImVec2(side, avail_h), ImGuiChildFlags_Borders);
    bind_table("tr", right, (int)(sizeof right / sizeof right[0]));
    ImGui::EndChild();
    ImGui::BeginChild("settings", ImVec2(0, 0), ImGuiChildFlags_Borders);
    settings_panel();
    ImGui::EndChild();
}

/* ------------------------------------------------------------------ Audio page (2026-12-09, runtime/audio_out.c)
 * Volume, mute in the background, the playback device (with a test tone and a level meter of what the game plays) and the
 * input device (microphone, with a level test). Saved at once in config\audio.ini. */
static void level_bar(const char *label, float v) {
    float db = v > 0.00001f ? 20.0f * log10f(v) : -100.0f, f = (db + 60.0f) / 60.0f;      /* -60..0 dB */
    if (f < 0) f = 0; if (f > 1) f = 1;
    char t[48]; snprintf(t, sizeof t, v > 0.00001f ? "%.0f dB" : "silent", db);
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, f > 0.95f ? ImVec4(1, 0.3f, 0.2f, 1) : ImVec4(0.35f, 0.85f, 0.4f, 1));
    ImGui::ProgressBar(f, ImVec2(ImGui::GetContentRegionAvail().x * 0.6f, 0), t);
    ImGui::PopStyleColor(); ImGui::SameLine(); ImGui::TextUnformatted(label);
}
static void device_combo(const char *id, int input) {
    static char names[2][32][128]; static int n[2] = {-1, -1}; static ULONGLONG at[2];
    if (n[input] < 0 || GetTickCount64() - at[input] > 3000) { n[input] = audio_out_list(input, names[input], 32); at[input] = GetTickCount64(); }      /* devices plugged in or out */
    const char *cur = audio_out_device(input);
    char shown[160]; snprintf(shown, sizeof shown, "%s", cur[0] ? cur : "System default");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.6f);
    if (ImGui::BeginCombo(id, shown)) {
        if (ImGui::Selectable("System default", !cur[0])) { audio_out_set_device(input, ""); status("%s: the system default device.", input ? "Input" : "Output"); }
        for (int i = 0; i < n[input]; i++) {
            ImGui::PushID(i);
            if (ImGui::Selectable(names[input][i], !strcmp(cur, names[input][i]))) { audio_out_set_device(input, names[input][i]); status("%s: %s.", input ? "Input" : "Output", names[input][i]); }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
}
static bool g_mic_test;
/* ------------------------------------------------------------------ Video page (2026-12-10)
 * The keys of graphics.ini (gfx_options.c), the same ones a front end (the Splat2nRecomp launcher's Options) sets before play.
 * Written at once with gfx_ini_set; the renderer reads them at start, so most apply at the next start (marked). */
static char g_v_val[16][32]; static int g_v_loaded;
static const char *const V_KEYS[] = {"window", "width", "height", "resolution_scale", "vsync", "anisotropic_filtering", "latency",
                                     "shader_wait", "profile", "frame_time_overlay", "stats_overlay"};
enum { VK_WIN, VK_W, VK_H, VK_SCALE, VK_VSYNC, VK_ANISO, VK_LAT, VK_WAIT, VK_PROF, VK_FTIME, VK_STATS, VK_NKEY };
static void v_load(void) {
    for (int k = 0; k < VK_NKEY; k++) g_v_val[k][0] = 0;
    FILE *f = fopen(gfx_options()->path, "rb"); char ln[512];
    while (f && fgets(ln, sizeof ln, f)) {
        char *p = ln; while (*p == ' ' || *p == '\t') p++;
        if (*p == ';') continue;
        for (int k = 0; k < VK_NKEY; k++) {
            size_t kl = strlen(V_KEYS[k]); if (_strnicmp(p, V_KEYS[k], kl)) continue;
            char *q = p + kl; while (*q == ' ' || *q == '\t') q++;
            if (*q != '=') continue;
            q++; while (*q == ' ' || *q == '\t') q++;
            char *e = q + strlen(q); while (e > q && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
            snprintf(g_v_val[k], sizeof g_v_val[k], "%s", q);
        }
    }
    if (f) fclose(f);
    g_v_loaded = 1;
}
static bool v_combo(const char *label, int key, const char *const *keys, const char *const *names, int n, const char *tip, bool later = true) {
    int cur = 0; for (int i = 0; i < n; i++) if (!_stricmp(g_v_val[key], keys[i])) cur = i;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16);
    bool ch = ImGui::Combo(label, &cur, names, n);
    if (tip && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip);
    if (later) { ImGui::SameLine(); ImGui::TextDisabled("(next start)"); }
    if (ch) { snprintf(g_v_val[key], sizeof g_v_val[key], "%s", keys[cur]); gfx_ini_set(V_KEYS[key], keys[cur]); status("Video: %s = %s saved", V_KEYS[key], keys[cur]); }
    return ch;
}
static void page_video(void) {
    if (!g_v_loaded) v_load();
    if (g_status[0] && GetTickCount64() - g_status_at < 6000) ImGui::TextColored(ACC2, "%s", g_status);
    else ImGui::TextDisabled("Saved at once to graphics.ini (the launcher's Options use the same file). Most apply at the next start.");
    ImGui::SeparatorText("Window");
    static const char *const wk[] = {"windowed", "borderless", "fullscreen"}, *const wn[] = {"Window", "Borderless window", "Full screen"};
    v_combo("Display", VK_WIN, wk, wn, 3, "F11 switches between window and borderless right now.");
    static const char *const sk[] = {"1280x720", "1600x900", "1920x1080", "2560x1440", "3840x2160"}, *const sn[] = {"1280 x 720", "1600 x 900", "1920 x 1080", "2560 x 1440", "3840 x 2160"};
    char cur[32]; snprintf(cur, sizeof cur, "%sx%s", g_v_val[VK_W][0] ? g_v_val[VK_W] : "1280", g_v_val[VK_H][0] ? g_v_val[VK_H] : "720");
    int si = -1; for (int i = 0; i < 5; i++) if (!strcmp(cur, sk[i])) si = i;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16);
    if (ImGui::BeginCombo("Window size", si >= 0 ? sn[si] : cur)) {
        for (int i = 0; i < 5; i++) if (ImGui::Selectable(sn[i], i == si)) {
            char w[8], h[8]; sscanf(sk[i], "%7[0-9]x%7[0-9]", w, h);
            snprintf(g_v_val[VK_W], 32, "%s", w); snprintf(g_v_val[VK_H], 32, "%s", h);
            gfx_ini_set("width", w); gfx_ini_set("height", h); status("Video: window size %s saved", sn[i]);
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine(); ImGui::TextDisabled("(next start; window mode only)");
    ImGui::SeparatorText("Picture");
    {   /* render resolution: by value (the file may hold 0.6667 or 1.0 written either way) */
        static const float rv[] = {0.5f, 0.6667f, 0.75f, 1.0f, 1.25f, 1.5f, 2.0f};
        static const char *const rn[] = {"960 x 540", "1280 x 720 (Switch)", "1440 x 810", "1920 x 1080 (full HD)", "2400 x 1350", "2880 x 1620", "3840 x 2160"};
        float cv = g_v_val[VK_SCALE][0] ? (float)atof(g_v_val[VK_SCALE]) : 1.0f; int ri = -1;
        for (int i = 0; i < 7; i++) if (fabsf(rv[i] - cv) < 0.01f) ri = i;
        char other[32]; snprintf(other, sizeof other, "scale %.2f", cv);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16);
        if (ImGui::BeginCombo("Render resolution", ri >= 0 ? rn[ri] : other)) {
            for (int i = 0; i < 7; i++) if (ImGui::Selectable(rn[i], i == ri)) {
                snprintf(g_v_val[VK_SCALE], sizeof g_v_val[VK_SCALE], "%.4g", rv[i]); gfx_ini_set("resolution_scale", g_v_val[VK_SCALE]);
                status("Video: render resolution %s saved", rn[i]);
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("The size the game is drawn at; lower for a weak GPU.");
        ImGui::SameLine(); ImGui::TextDisabled("(next start)");
    }
    static const char *const vk[] = {"auto", "display", "clock", "off"}, *const vn[] = {"Auto", "Display", "Own 60 Hz clock", "Off (tearing)"};
    v_combo("VSync", VK_VSYNC, vk, vn, 4, "Auto: matches the monitor. Off: lowest delay, can tear.");
    static const char *const ak[] = {"game", "2", "4", "8", "16"}, *const an[] = {"As the game", "2x", "4x", "8x", "16x"};
    v_combo("Texture filtering", VK_ANISO, ak, an, 5, "Sharper textures seen at an angle.");
    static const char *const pk[] = {"custom", "low"}, *const pn[] = {"Off", "On (960 x 540, clock, game filtering)"};
    v_combo("Low-end PC preset", VK_PROF, pk, pn, 2, "For a weak or integrated GPU; overrides the three rows above.");
    ImGui::SeparatorText("Timing");
    static const char *const lk[] = {"normal", "low", "lowest"}, *const ln2[] = {"Normal", "Low", "Lowest"};
    v_combo("Input delay", VK_LAT, lk, ln2, 3, "Low / Lowest read the controls later in each frame.");
    static const char *const hk[] = {"hold", "skip"}, *const hn[] = {"Wait for it", "Skip the object"};
    v_combo("Shader not ready", VK_WAIT, hk, hn, 2, "Wait: a short stall with the right picture. Skip: the object is missing for a moment.");
    static const char *const ok[] = {"off", "on"}, *const on[] = {"Off", "On"};
    if (v_combo("Frame time in title", VK_FTIME, ok, on, 2, "Frames per second and frame time in the window title.", false)) gfx_set_overlay(!_stricmp(g_v_val[VK_FTIME], "on"));
    v_combo("Stats box", VK_STATS, ok, on, 2, "F2 switches it right now.");
}

static void page_audio(void) {
    if (g_status[0] && GetTickCount64() - g_status_at < 6000) ImGui::TextColored(ACC2, "%s", g_status);
    else ImGui::TextDisabled("Changes are saved at once (config\\audio.ini).");
    if (!audio_out_available()) {
        ImGui::TextColored(ImVec4(1, 0.5f, 0.3f, 1), "No sound: SDL3.dll's audio could not start (is SDL3.dll next to splat2nrecomp.exe?).");
        return;
    }
    ImGui::SeparatorText("Output");
    int vol = audio_out_volume();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.6f);
    if (ImGui::SliderInt("Volume", &vol, 0, 100, vol ? "%d %%" : "muted")) audio_out_set_volume(vol);
    bool bg = audio_out_mute_background() != 0;
    if (ImGui::Checkbox("Mute while the game window is in the background", &bg)) audio_out_set_mute_background(bg);
    device_combo("Output device", 0);
    ImGui::SameLine(); if (ImGui::Button("Test sound")) audio_out_test_tone();
    ImGui::TextDisabled("Test sound: a short beep on the chosen device, at the volume above.");
    level_bar("left", audio_out_peak(0));
    level_bar("right", audio_out_peak(1));
    ImGui::TextDisabled("The bars show what the game is playing right now.");
    ImGui::SeparatorText("Input (microphone)");
    device_combo("Input device", 1);
    ImGui::Checkbox("Test the microphone", &g_mic_test);
    float lv = audio_out_input_level(g_mic_test ? 1 : 0);
    if (g_mic_test) level_bar("microphone", lv);
    ImGui::TextDisabled("Splatoon 2 offline does not use a microphone; the choice is kept for features that will.");
}

/* ------------------------------------------------------------------ Testing page: start scenes (runtime/testing.c) */
static int g_scene_sel = -1;
static void scene_list(const char *id, int from, int to, float h) {
    ImGui::BeginChild(id, ImVec2(0, h), ImGuiChildFlags_Borders);
    const char *saved = testing_saved_scene();
    for (int i = from; i < to; i++) {
        const char *nm = testing_scene(i);
        char label[96]; snprintf(label, sizeof label, "%s%s##sc%d", nm, saved[0] && !strcmp(saved, nm) ? "   (start scene)" : "", i);
        if (ImGui::Selectable(label, g_scene_sel == i, ImGuiSelectableFlags_AllowDoubleClick)) {
            g_scene_sel = i;
            if (ImGui::IsMouseDoubleClicked(0)) testing_restart(nm);
        }
    }
    ImGui::EndChild();
}
/* Cheats tab (2026-11-29): the toggles the game module registered (testing.h testing_add_toggle), one per line with its
 * description. Offline single player only (this build never goes online). */
static void page_cheats(void) {
    ImGui::TextColored(ACC2, "Cheats change how the game plays. Single player, offline only.");
    ImGui::Separator();
    if (testing_toggle_count() <= 0) { ImGui::TextDisabled("This game has no cheats yet."); return; }
    for (int i = 0; i < testing_toggle_count(); i++) {
        const char *tip = NULL; volatile int *flag = NULL;
        const char *label = testing_toggle(i, &tip, &flag);
        bool on = *flag != 0;
        if (ImGui::Checkbox(label, &on)) { *flag = on; status("%s %s.", label, on ? "on" : "off"); }
        if (tip) { ImGui::Indent(); ImGui::TextDisabled("%s", tip); ImGui::Unindent(); }
        ImGui::Spacing();
    }
}
/* Mods tab (F6, 2026-11-30): the folders in mods\ (runtime/mods.c), on/off and order. Saved to mods\mods.ini at once;
 * the game reads files as it goes, so a change applies on the next start (button below restarts). */
static int g_mod_sel = -1;
static void page_mods(void) {
    ImGui::TextColored(ACC2, "Mods replace or add game files: maps, textures, models, text, parameters. Single player, offline only.");
    ImGui::TextDisabled("Put each mod in its own folder: mods\\<name>\\romfs\\... (same paths as the game's files). Higher in the list wins when two mods change the same file.");
    ImGui::Text("Mods folder: %s", mods_root());
    if (ImGui::SmallButton("Open the mods folder")) ShellExecuteA(NULL, "open", mods_root(), NULL, NULL, SW_SHOWNORMAL);
    ImGui::SameLine();
    if (ImGui::SmallButton("Look for new mods")) { mods_rescan(); status("Mod list read again: %d mod%s.", mods_count(), mods_count() == 1 ? "" : "s"); }
    if (mods_pending()) {
        ImGui::TextColored(WARN, "Changes apply after a restart.");
        ImGui::SameLine();
        if (ImGui::SmallButton("Restart now")) testing_restart("");
    }
    if (g_status[0] && GetTickCount64() - g_status_at < 6000) ImGui::TextColored(ACC2, "%s", g_status);
    ImGui::Separator();
    int n = mods_count();
    if (n <= 0) { ImGui::TextDisabled("No mods installed. Make a folder in the mods folder, then press \"Look for new mods\"."); return; }
    if (ImGui::BeginTable("mods", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupColumn("On"); ImGui::TableSetupColumn("Mod", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Version"); ImGui::TableSetupColumn("Files"); ImGui::TableSetupColumn("Order");
        ImGui::TableHeadersRow();
        for (int i = 0; i < n; i++) {
            const ModInfo *m = mods_get(i);
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            bool on = m->enabled != 0;
            if (ImGui::Checkbox("##on", &on)) { mods_set_enabled(i, on); status("%s %s (on the next start).", m->name, on ? "on" : "off"); }
            ImGui::TableNextColumn();
            if (ImGui::Selectable(m->name, g_mod_sel == i, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap)) g_mod_sel = i;
            if (m->author[0]) { ImGui::SameLine(); ImGui::TextDisabled("by %s", m->author); }
            if (m->added) { ImGui::SameLine(); ImGui::TextColored(WARN, "(new: next start)"); }
            else if (m->active && !m->enabled) { ImGui::SameLine(); ImGui::TextColored(WARN, "(still on until restart)"); }
            else if (!m->active && m->enabled) { ImGui::SameLine(); ImGui::TextColored(WARN, "(on after restart)"); }
            if (m->hidden) { ImGui::SameLine(); ImGui::TextColored(WARN, "(%d file%s overridden)", m->hidden, m->hidden == 1 ? "" : "s"); }
            ImGui::TableNextColumn(); ImGui::TextUnformatted(m->version[0] ? m->version : "-");
            ImGui::TableNextColumn(); ImGui::Text("%d", m->files);
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(i == 0);
            if (ImGui::ArrowButton("##up", ImGuiDir_Up)) { mods_move(i, -1); if (g_mod_sel == i) g_mod_sel--; else if (g_mod_sel == i - 1) g_mod_sel++; }
            ImGui::EndDisabled(); ImGui::SameLine();
            ImGui::BeginDisabled(i == n - 1);
            if (ImGui::ArrowButton("##dn", ImGuiDir_Down)) { mods_move(i, 1); if (g_mod_sel == i) g_mod_sel++; else if (g_mod_sel == i + 1) g_mod_sel--; }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    const ModInfo *m = mods_get(g_mod_sel);
    if (m) {
        ImGui::Separator();
        ImGui::TextColored(ACC, "%s", m->name);
        ImGui::TextDisabled("Folder: mods\\%s   Files: %d", m->folder, m->files);
        if (m->desc[0]) ImGui::TextWrapped("%s", m->desc);
        if (!m->files) ImGui::TextColored(WARN, "This mod has no files in romfs\\ or dlc_romfs\\, so it changes nothing.");
        if (m->hidden) ImGui::TextColored(WARN, "%d of its files are also in %s, which is higher in the list and wins (e.g. %s).", m->hidden, m->hidden_by, m->hidden_example);
    }
}
static void page_testing(void) {
    int n_main = 0, n = testing_scene_count(&n_main);
    const char *saved = testing_saved_scene();
    ImGui::TextColored(ACC2, "Start scenes: the game starts in the scene you pick instead of going through the title and character creation.");
    ImGui::TextDisabled("Double-click a scene to restart into it now. The game restarts (a few seconds); the save file is not changed.");
    ImGui::Text("Save slot: %s", testing_save_slot()[0] ? testing_save_slot() : "default (Play.bat -Save <name> picks another)");
    ImGui::Text("Every launch starts in: %s", saved[0] ? saved : "the game's normal start");
    if (saved[0]) { ImGui::SameLine(); if (ImGui::SmallButton("Use the normal start")) testing_save_scene(NULL); }
    ImGui::Separator();
    if (n <= 0) { ImGui::TextDisabled("The scene list appears once the game has changed scene for the first time (a few seconds after start)."); return; }
    const char *sel = g_scene_sel >= 0 && g_scene_sel < n ? testing_scene(g_scene_sel) : NULL;
    ImGui::BeginDisabled(!sel);
    char b1[96], b2[96];
    snprintf(b1, sizeof b1, "Restart into %s", sel ? sel : "...");
    snprintf(b2, sizeof b2, "Start in %s every launch", sel ? sel : "...");
    if (ImGui::Button(b1)) testing_restart(sel);
    ImGui::SameLine();
    if (ImGui::Button(b2)) { testing_save_scene(sel); status("Every launch now starts in %s.", sel); }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Restart normally")) testing_restart("");
    if (g_status[0] && GetTickCount64() - g_status_at < 6000) ImGui::TextColored(ACC2, "%s", g_status);
    float h = ImGui::GetContentRegionAvail().y;
    float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    ImGui::BeginGroup(); ImGui::PushItemWidth(half);
    ImGui::Text("Game scenes");
    ImGui::BeginChild("mainwrap", ImVec2(half, h - ImGui::GetFrameHeightWithSpacing() * 1.5f));
    scene_list("main", 0, n_main, 0); ImGui::EndChild();
    ImGui::PopItemWidth(); ImGui::EndGroup();
    ImGui::SameLine();
    ImGui::BeginGroup();
    ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Developer / test scenes (left in the game; may not work or may crash)");
    ImGui::BeginChild("devwrap", ImVec2(0, h - ImGui::GetFrameHeightWithSpacing() * 1.5f));
    scene_list("dev", n_main, n, 0); ImGui::EndChild();
    ImGui::EndGroup();
}

static void draw_menu(int width, int height) {
    ImGui::SetNextWindowPos(ImVec2(width * 0.5f, height * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(width * 0.94f, height * 0.92f), ImGuiCond_Always);
    bool open = true;
    ImGui::Begin("Splat2nRecomp Options", &open, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
    if (ImGui::BeginTabBar("tabs")) {
        static int tab_ctl = -1;      /* SPLAT_MENU_TAB=Controls (test aid) */
        if (tab_ctl < 0) { const char *e = getenv("SPLAT_MENU_TAB"); tab_ctl = e && !_stricmp(e, "Controls") ? 1 : 0; }
        static int tab_vid = -1;      /* SPLAT_MENU_TAB=Video (test aid) */
        if (tab_vid < 0) { const char *e = getenv("SPLAT_MENU_TAB"); tab_vid = e && !_stricmp(e, "Video") ? 1 : 0; }
        if (ImGui::BeginTabItem("Video", NULL, tab_vid == 1 ? ImGuiTabItemFlags_SetSelected : 0)) { tab_vid = 2; page_video(); ImGui::EndTabItem(); }
        else g_v_loaded = 0;          /* read the file again when the tab is shown next */
        if (ImGui::BeginTabItem("Controls", NULL, tab_ctl == 1 ? ImGuiTabItemFlags_SetSelected : 0)) { tab_ctl = 2; page_controls(); ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("Input")) { page_input(); ImGui::EndTabItem(); }
        static int tab_au = -1;       /* SPLAT_MENU_TAB=Audio (test aid) */
        if (tab_au < 0) { const char *e = getenv("SPLAT_MENU_TAB"); tab_au = e && !_stricmp(e, "Audio") ? 1 : 0; }
        if (ImGui::BeginTabItem("Audio", NULL, tab_au == 1 ? ImGuiTabItemFlags_SetSelected : 0)) { tab_au = 2; page_audio(); ImGui::EndTabItem(); }
        else if (g_mic_test) { g_mic_test = false; audio_out_input_level(0); }      /* leaving the tab closes the microphone */
        static int tab_env = -1;      /* SPLAT_MENU_TAB=Testing (test aid): that tab selected when the menu first opens */
        if (tab_env < 0) { const char *e = getenv("SPLAT_MENU_TAB"); tab_env = e && !_stricmp(e, "Testing") ? 1 : 0; }
        static int tab_ch = -1;       /* SPLAT_MENU_TAB=Cheats (test aid) */
        if (tab_ch < 0) { const char *e = getenv("SPLAT_MENU_TAB"); tab_ch = e && !_stricmp(e, "Cheats") ? 1 : 0; }
        static int tab_mod = -1;      /* SPLAT_MENU_TAB=Mods (test aid) */
        if (tab_mod < 0) { const char *e = getenv("SPLAT_MENU_TAB"); tab_mod = e && !_stricmp(e, "Mods") ? 1 : 0; }
#ifndef RECOMP_RELEASE      /* release build (RELEASE_PLAN.md): no Mods (first release = the main game), no Testing tab */
        if (ImGui::BeginTabItem("Mods", NULL, tab_mod == 1 ? ImGuiTabItemFlags_SetSelected : 0)) { tab_mod = 2; page_mods(); ImGui::EndTabItem(); }
#endif
        if (ImGui::BeginTabItem("Cheats", NULL, tab_ch == 1 ? ImGuiTabItemFlags_SetSelected : 0)) { tab_ch = 2; page_cheats(); ImGui::EndTabItem(); }
#ifndef RECOMP_RELEASE
        if (ImGui::BeginTabItem("Testing", NULL, tab_env == 1 ? ImGuiTabItemFlags_SetSelected : 0)) { tab_env = 2; page_testing(); ImGui::EndTabItem(); }
#endif
        ImGui::EndTabBar();
    }
    ImGui::End();
    if (!open) menu_request_toggle();
}

/* ------------------------------------------------------------------ once per presented frame (render thread) */
static long long g_closed_frames;

/* ------------------------------------------------------------------ card chooser (menu_pick_wait; campaign / level pickers)
 * Drawn on the render thread by menu_frame while g_pk_open; the waiting thread reads g_pk_result. */
static SRWLOCK g_pk_lock = SRWLOCK_INIT;
static MenuCard *g_pk_cards;
static int g_pk_n, g_pk_sel, g_pk_scroll_to;
static volatile LONG g_pk_result = -1, g_pk_frames, g_pk_esc;
static char g_pk_title[128], g_pk_hint[256];
static uint64_t g_pk_prev;                      /* buttons at the last frame (presses = new bits) */
static ULONGLONG g_pk_rep_at;                   /* a held direction repeats from then */
static void pk_back_key(void) { InterlockedExchange(&g_pk_esc, 1); }
enum { NB_A = 0, NB_B = 1, NB_LEFT = 12, NB_UP = 13, NB_RIGHT = 14, NB_DOWN = 15, NB_LSL = 16, NB_LSU = 17, NB_LSR = 18, NB_LSD = 19 };     /* nn::hid bits */
static ImU32 pk_col(uint32_t rgb, float k, float a = 1.0f) {
    float r = ((rgb >> 16) & 255) / 255.0f * k, g = ((rgb >> 8) & 255) / 255.0f * k, b = (rgb & 255) / 255.0f * k;
    return ImGui::ColorConvertFloat4ToU32(ImVec4(r > 1 ? 1 : r, g > 1 ? 1 : g, b > 1 ? 1 : b, a));
}
static void pk_finish(int r) {
    if (r >= 0) printf("menu: chooser '%s': picked %d (%s)\n", g_pk_title, r, g_pk_cards[r].title);
    else printf("menu: chooser '%s': back\n", g_pk_title);
    fflush(stdout);
    InterlockedExchange(&g_guard, 1); g_closed_frames = 0;      /* the game sees nothing until the press is released */
    InterlockedExchange(&g_pk_open, 0);
    InterlockedExchange(&g_pk_result, r);
}

/* MENU_PICK_LEVELS: the cards' layered art in a vertical list, the chosen one in the middle at full size */
static int g_pk_style;
static float g_pk_pos = -1.0f;                        /* the list's position (animated toward g_pk_sel) */
static void text_rot(ImDrawList *dl, ImFont *f, float size, ImVec2 c, float deg, ImU32 col, const char *s, const char *e) {
    ImVec2 ts = f->CalcTextSizeA(size, FLT_MAX, 0.0f, s, e);
    int v0 = dl->VtxBuffer.Size;
    dl->AddText(f, size, ImVec2(c.x - ts.x * 0.5f, c.y - ts.y * 0.5f), col, s, e);
    float r = deg * 3.14159265f / 180.0f, cs = cosf(r), sn = sinf(r);
    for (int i = v0; i < dl->VtxBuffer.Size; i++) {
        ImVec2 &p = dl->VtxBuffer[i].pos; float x = p.x - c.x, y = p.y - c.y;
        p.x = c.x + x * cs - y * sn; p.y = c.y + x * sn + y * cs;
    }
}
/* text in a card box: lines split at '\n' (a line starting with '~' smaller, as the game's subtitles), shrunk to fit */
static void card_text(ImDrawList *dl, ImFont *f, const char *txt, float x0, float y0, float s, const float *box, ImU32 col, float a) {
    if (!txt || !txt[0]) return;
    const char *ln[4]; const char *le[4]; int n = 0;
    for (const char *p = txt; n < 4; ) { const char *q = strchr(p, '\n'); ln[n] = p; le[n] = q ? q : p + strlen(p); n++; if (!q) break; p = q + 1; }
    float size = box[5] * s * (f == g_fcard ? g_card_em : 1.0f), bw = box[2] * s, bh = box[3] * s;
    float k[4], widest = 0, total = 0;
    for (int i = 0; i < n; i++) { k[i] = *ln[i] == '~' ? 0.72f : 1.0f; float wd = f->CalcTextSizeA(size * k[i], FLT_MAX, 0.0f, ln[i], le[i]).x; if (wd > widest) widest = wd; total += size * k[i] * 1.02f; }
    float fit = 1.0f;
    if (widest > bw * 0.94f) fit = bw * 0.94f / widest;
    if (total * fit > bh * 1.05f) fit = fit < bh * 1.05f / total ? fit : bh * 1.05f / total;
    size *= fit; total *= fit;
    ImVec2 c(x0 + box[0] * s, y0 + box[1] * s);
    float r = box[4] * 3.14159265f / 180.0f, cs = cosf(r), sn = sinf(r);
    float y = -total * 0.5f;
    for (int i = 0; i < n; i++) {
        float hgt = size * k[i] * 1.02f, oy = y + hgt * 0.5f;
        ImVec2 at(c.x - oy * sn, c.y + oy * cs);
        float sh = size * k[i] * 0.06f;
        text_rot(dl, f, size * k[i], ImVec2(at.x + sh * 0.6f, at.y + sh), box[4], IM_COL32(0, 0, 0, (int)(150 * a)), ln[i], le[i]);
        text_rot(dl, f, size * k[i], at, box[4], col, ln[i], le[i]);
        y += hgt;
    }
}
static void draw_level_list(int width, float top, float bottom, int *result, bool moved) {
    ImGuiIO &io = ImGui::GetIO();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    int n = g_pk_n;
    const MenuCard &c0 = g_pk_cards[0];
    float area = bottom - top, aw = (float)c0.art_w, ah = (float)c0.art_h;
    float sc = width * 0.66f / aw; if (sc > area * 0.5f / ah) sc = area * 0.5f / ah;
    float step = ah * sc * 0.70f;
    if (g_pk_pos < 0) g_pk_pos = (float)g_pk_sel;
    float t = io.DeltaTime * 12.0f; if (t > 1) t = 1;
    g_pk_pos += ((float)g_pk_sel - g_pk_pos) * t;
    if (io.MouseWheel != 0.0f && ImGui::IsWindowHovered()) {
        int s = g_pk_sel - (io.MouseWheel > 0 ? 1 : -1); if (s >= 0 && s < n) g_pk_sel = s;
    }
    ImFont *fc = g_fcard ? g_fcard : (g_fbold ? g_fbold : ImGui::GetFont());
    dl->PushClipRect(ImVec2(0, top), ImVec2((float)width, bottom), true);
    int order[64]; int no = 0;
    for (int i = 0; i < n && no < 64; i++) if (fabsf(i - g_pk_pos) < 3.5f) order[no++] = i;
    for (int a = 0; a < no; a++) for (int b = a + 1; b < no; b++)      /* far cards first, the chosen one last (on top) */
        if (fabsf(order[b] - g_pk_pos) > fabsf(order[a] - g_pk_pos)) { int x = order[a]; order[a] = order[b]; order[b] = x; }
    int hover = -1;
    for (int k = no - 1; k >= 0 && hover < 0; k--) {      /* mouse: the top-most card under it */
        int i = order[k]; float d = i - g_pk_pos, ad = fabsf(d) < 1.5f ? fabsf(d) : 1.5f, s = sc * (1.0f - 0.16f * ad);
        float cx = width * 0.5f + d * aw * sc * 0.04f, cy = top + area * 0.5f + d * step;
        ImVec2 p0(cx - aw * s * 0.5f, cy - ah * s * 0.5f), p1(cx + aw * s * 0.5f, cy + ah * s * 0.5f);
        if (io.MousePos.x >= p0.x && io.MousePos.x < p1.x && io.MousePos.y >= p0.y + ah * s * 0.15f && io.MousePos.y < p1.y && io.MousePos.y >= top && io.MousePos.y < bottom) hover = i;
    }
    if (hover >= 0 && moved) g_pk_sel = hover;
    if (hover >= 0 && ImGui::IsMouseClicked(0)) { if (hover == g_pk_sel && !g_pk_cards[hover].locked) *result = hover; else g_pk_sel = hover; }
    for (int k = 0; k < no; k++) {
        int i = order[k];
        const MenuCard &c = g_pk_cards[i];
        float d = i - g_pk_pos, ad = fabsf(d) < 1.5f ? fabsf(d) : 1.5f;
        float s = sc * (1.0f - 0.16f * ad), a = 1.0f - 0.15f * (ad < 1.0f ? ad : 1.0f);
        float cx = width * 0.5f + d * aw * sc * 0.04f, cy = top + area * 0.5f + d * step;
        float x0 = cx - aw * s * 0.5f, y0 = cy - ah * s * 0.5f;
        int lum = c.locked ? 110 : (int)(255 * (1.0f - 0.35f * (ad < 1.0f ? ad : 1.0f)));
        ImU32 tint = IM_COL32(lum, lum, lum, (int)(255 * a));
        for (int l = 0; l < c.nlayer; l++) {
            int w, h; if (!menu_image_rgba(c.layer[l].id, &w, &h)) continue;
            ImVec2 q0(x0 + c.layer[l].x * s, y0 + c.layer[l].y * s);
            dl->AddImage((ImTextureID)(c.layer[l].id + 1), q0, ImVec2(q0.x + w * s, q0.y + h * s), ImVec2(0, 0), ImVec2(1, 1), tint);
        }
        ImU32 tc = IM_COL32(c.locked ? 170 : 255, c.locked ? 170 : 255, c.locked ? 170 : 255, (int)(255 * a));
        card_text(dl, fc, c.title, x0, y0, s, &c.text[0].cx, tc, a);
        if (c.number[0]) card_text(dl, fc, c.number, x0, y0, s, &c.text[1].cx, tc, a);
        if (c.locked) {
            const char *lk = "Locked";
            float fsz = c.text[0].size * s * 0.9f * g_card_em;
            ImVec2 ts = fc->CalcTextSizeA(fsz, FLT_MAX, 0.0f, lk), m(x0 + aw * s * 0.80f, y0 + ah * s * 0.56f);      /* on the picture panel */
            dl->AddRectFilled(ImVec2(m.x - ts.x * 0.5f - fsz * 0.5f, m.y - ts.y * 0.5f - fsz * 0.15f), ImVec2(m.x + ts.x * 0.5f + fsz * 0.5f, m.y + ts.y * 0.5f + fsz * 0.15f), IM_COL32(0, 0, 0, (int)(190 * a)), fsz * 0.4f);
            dl->AddText(fc, fsz, ImVec2(m.x - ts.x * 0.5f, m.y - ts.y * 0.5f), IM_COL32(235, 235, 235, (int)(255 * a)), lk);
        }
    }
    dl->PopClipRect();
}

static void draw_pick(int width, int height) {
    InterlockedIncrement(&g_pk_frames);
    AcquireSRWLockShared(&g_pk_lock);
    int n = g_pk_n;
    bool levels = g_pk_style == MENU_PICK_LEVELS && n > 0 && g_pk_cards[0].nlayer > 0;
    const int cols = levels ? 1 : n <= 3 ? (n < 1 ? 1 : n) : 4;
    /* the controller: presses, and repeats while a direction is held */
    uint64_t b = input_live_buttons(), press = b & ~g_pk_prev;
    uint64_t L = 1ull << NB_LEFT | 1ull << NB_LSL, R = 1ull << NB_RIGHT | 1ull << NB_LSR, U = 1ull << NB_UP | 1ull << NB_LSU, D = 1ull << NB_DOWN | 1ull << NB_LSD;
    ULONGLONG now = GetTickCount64();
    if (press & (L | R | U | D)) g_pk_rep_at = now + 380;
    else if ((b & (L | R | U | D)) && now >= g_pk_rep_at) { press |= b & (L | R | U | D); g_pk_rep_at = now + 120; }
    int dx = 0, dy = 0;
    if (press & L) dx = -1;
    if (press & R) dx = 1;
    if (press & U) dy = -1;
    if (press & D) dy = 1;
    g_pk_prev = b;
    int sel = g_pk_sel;
    if (dx) { sel += dx; if (sel < 0) sel = 0; if (sel >= n) sel = n - 1; }
    if (dy) { int t = sel + dy * cols; if (t >= 0 && t < n) sel = t; else if (dy > 0 && sel / cols < (n - 1) / cols) sel = n - 1; }
    if (sel != g_pk_sel) { g_pk_sel = sel; g_pk_scroll_to = 1; }
    int result = -1;
    if ((press & (1ull << NB_A)) && n > 0 && !g_pk_cards[g_pk_sel].locked) result = g_pk_sel;
    if ((press & (1ull << NB_B)) || InterlockedExchange(&g_pk_esc, 0)) result = -2;
    {   /* SPLAT_PICK_AUTO=<card>[,<card>...] (tests): that card is chosen by itself after 120 drawn frames; with a list,
         * one entry per chooser opened (the last one repeats); -1 = Back */
        const char *e = getenv("SPLAT_PICK_AUTO");
        if (e && e[0] && g_pk_frames == 120) {
            for (int i = 1; i < g_pk_opens && strchr(e, ','); i++) e = strchr(e, ',') + 1;
            int k = atoi(e); if (k == -1) result = -2; else if (k >= 0 && k < n && !g_pk_cards[k].locked) result = k; } }

    ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2((float)width, (float)height), ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.02f, 0.02f, 0.04f, 0.86f));
    ImGui::Begin("##chooser", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();
    float fs = ImGui::GetFontSize(), pad = height * 0.04f;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImFont *font = ImGui::GetFont();
    float gs = io.FontGlobalScale;
    ImFont *fb = g_fbold ? g_fbold : font, *fh = g_fhuge ? g_fhuge : font;
    {   /* title: big text on a slanted ink stripe */
        float th = fh->FontSize * gs * 0.75f, y = pad;
        font = fh;
        float tw = font->CalcTextSizeA(th, FLT_MAX, 0.0f, g_pk_title).x;
        ImVec2 a(pad, y), z(pad + tw + fs * 2.0f, y + th * 1.25f);
        dl->AddQuadFilled(ImVec2(a.x - fs, z.y), ImVec2(a.x, a.y), ImVec2(z.x + fs, a.y), ImVec2(z.x, z.y), IM_COL32(236, 72, 168, 235));
        dl->AddText(font, th, ImVec2(a.x + fs * 0.6f, y + th * 0.12f), IM_COL32(255, 255, 255, 255), g_pk_title);
        ImGui::SetCursorPos(ImVec2(pad, z.y + pad * 0.6f)); }
    font = ImGui::GetFont();
    float hint_h = fs * 3.4f;
    if (levels) {
        bool moved_l = io.MouseDelta.x * io.MouseDelta.x + io.MouseDelta.y * io.MouseDelta.y > 0.5f;
        draw_level_list(width, ImGui::GetCursorScreenPos().y, (float)height - hint_h - pad, &result, moved_l);
    } else {
    ImGui::BeginChild("##cards", ImVec2((float)width - pad * 2.0f, (float)height - ImGui::GetCursorPosY() - hint_h - pad), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoNav);
    float aw = ImGui::GetContentRegionAvail().x, gap = fs * 1.2f;
    float cw = (aw - gap * (cols - 1)) / cols;
    if (cw > height * 0.42f) cw = height * 0.42f;
    float ch = cw * 1.15f;
    float x0 = (aw - (cw * cols + gap * (cols - 1))) * 0.5f;
    ImDrawList *cl = ImGui::GetWindowDrawList();
    bool moved = io.MouseDelta.x * io.MouseDelta.x + io.MouseDelta.y * io.MouseDelta.y > 0.5f;
    for (int i = 0; i < n; i++) {
        const MenuCard &c = g_pk_cards[i];
        int col = i % cols, row = i / cols;
        ImGui::SetCursorPos(ImVec2(x0 + col * (cw + gap), row * (ch + gap) + gap * 0.6f));
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::PushID(i);
        bool clicked = ImGui::InvisibleButton("card", ImVec2(cw, ch));
        bool hov = ImGui::IsItemHovered();
        if (i == g_pk_sel && g_pk_scroll_to) { ImGui::SetScrollHereY(0.5f); g_pk_scroll_to = 0; }
        ImGui::PopID();
        if (hov && moved) g_pk_sel = i;
        if (clicked && !c.locked) result = i;
        bool on = i == g_pk_sel;
        float lift = on ? fs * 0.35f : 0.0f, rr = fs * 0.9f;
        ImVec2 a(p.x, p.y - lift), z(p.x + cw, p.y + ch - lift);
        float dim = c.locked ? 0.35f : 1.0f;
        cl->AddRectFilled(ImVec2(a.x + fs * 0.3f, a.y + fs * 0.4f), ImVec2(z.x + fs * 0.3f, z.y + fs * 0.4f), IM_COL32(0, 0, 0, 120), rr);      /* shadow */
        cl->AddRectFilled(a, z, pk_col(c.rgb, 0.8f * dim), rr);
        cl->AddRectFilledMultiColor(ImVec2(a.x + rr * 0.3f, a.y + rr * 0.3f), ImVec2(z.x - rr * 0.3f, z.y - ch * 0.34f),
                                    pk_col(c.rgb, 1.15f * dim), pk_col(c.rgb, 1.0f * dim), pk_col(c.rgb, 0.7f * dim), pk_col(c.rgb, 0.8f * dim));
        {   char num[8]; snprintf(num, sizeof num, "%d", i + 1);      /* big number in the top part, like a level badge */
            cl->AddText(fh, fh->FontSize * gs, ImVec2(a.x + fs * 0.8f, a.y + fs * 0.3f), IM_COL32(255, 255, 255, c.locked ? 70 : 160), num); }
        float band = ch * 0.34f;      /* name band */
        cl->AddRectFilled(ImVec2(a.x, z.y - band), z, IM_COL32(10, 10, 16, 210), rr, ImDrawFlags_RoundCornersBottom);
        float tsz = fb->FontSize * gs;
        cl->AddText(fb, tsz, ImVec2(a.x + fs * 0.7f, z.y - band + fs * 0.45f), c.locked ? IM_COL32(170, 170, 170, 255) : IM_COL32(255, 255, 255, 255), c.title, NULL, cw - fs * 1.4f);
        if (c.sub[0]) cl->AddText(font, fs, ImVec2(a.x + fs * 0.7f, z.y - band + fs * 0.6f + tsz * 1.15f), IM_COL32(205, 205, 215, 255), c.sub, NULL, cw - fs * 1.4f);
        if (c.badge[0]) {      /* corner tag */
            ImVec2 ts = ImGui::CalcTextSize(c.badge);
            ImVec2 b0(z.x - ts.x - fs * 1.4f, a.y + fs * 0.6f), b1(z.x - fs * 0.6f, a.y + fs * 0.6f + ts.y + fs * 0.4f);
            cl->AddRectFilled(b0, b1, IM_COL32(20, 20, 28, 210), fs);
            cl->AddText(ImVec2(b0.x + fs * 0.4f, b0.y + fs * 0.2f), IM_COL32(190, 240, 60, 255), c.badge);
        }
        if (c.locked) {
            const char *lk = "Locked";
            ImVec2 ts = ImGui::CalcTextSize(lk), m((a.x + z.x) * 0.5f, a.y + (ch - band) * 0.5f);
            cl->AddRectFilled(ImVec2(m.x - ts.x * 0.5f - fs * 0.8f, m.y - ts.y * 0.5f - fs * 0.4f), ImVec2(m.x + ts.x * 0.5f + fs * 0.8f, m.y + ts.y * 0.5f + fs * 0.4f), IM_COL32(0, 0, 0, 190), fs);
            cl->AddText(ImVec2(m.x - ts.x * 0.5f, m.y - ts.y * 0.5f), IM_COL32(230, 230, 230, 255), lk);
        }
        if (on) cl->AddRect(a, z, IM_COL32(255, 255, 255, 255), rr, 0, fs * 0.3f);
    }
    if (!n) ImGui::TextDisabled("(nothing to choose)");
    ImGui::EndChild();
    }
    ImGui::SetCursorPos(ImVec2(pad, (float)height - hint_h - pad * 0.3f));
    {   const MenuCard *c = n ? &g_pk_cards[g_pk_sel] : NULL;
        if (c && c->locked) ImGui::TextColored(WARN, "Locked: beat the level before it first.");
        else ImGui::TextUnformatted(" ");
        if (!prompt_glyph(IM_A)) { ImGui::TextUnformatted("A"); ImGui::SameLine(); }
        ImGui::TextUnformatted("Choose");
        ImGui::SameLine(0.0f, fs * 2.0f);
        if (!prompt_glyph(IM_B)) { ImGui::TextUnformatted("B / Esc"); ImGui::SameLine(); }
        ImGui::TextUnformatted(g_pk_hint[0] ? g_pk_hint : "Back"); }
    ImGui::End();
    ReleaseSRWLockShared(&g_pk_lock);
    if (result != -1) pk_finish(result);
}
extern "C" long long nvn_vk_last_present_ms(void);      /* nvn_vk_draw.c */
extern "C" void nvn_front_osk_redraw(void);             /* nvn_gl.c */
extern "C" int menu_pick_wait(const char *title, const char *hint, const MenuCard *cards, int n, int start, int style) {
    g_pk_style = style; g_pk_pos = -1.0f;
    if (start < 0 || start >= n) start = 0;
    if (!menu_enabled() || n <= 0) { printf("menu: chooser '%s': menu off, card %d\n", title ? title : "", start); fflush(stdout); return start; }
    AcquireSRWLockExclusive(&g_pk_lock);
    free(g_pk_cards);
    g_pk_cards = (MenuCard *)malloc(sizeof(MenuCard) * (size_t)n);
    memcpy(g_pk_cards, cards, sizeof(MenuCard) * (size_t)n);
    g_pk_n = n; g_pk_sel = start; g_pk_scroll_to = 1;
    snprintf(g_pk_title, sizeof g_pk_title, "%s", title ? title : "");
    snprintf(g_pk_hint, sizeof g_pk_hint, "%s", hint ? hint : "");
    g_pk_prev = input_live_buttons();      /* a button already held (the dive into the kettle) is not a press */
    g_pk_rep_at = GetTickCount64() + 380;
    InterlockedExchange(&g_pk_esc, 0);
    InterlockedExchange(&g_pk_result, -1);
    InterlockedExchange(&g_pk_frames, 0);
    ReleaseSRWLockExclusive(&g_pk_lock);
    g_pk_opens++;
    InterlockedExchange(&g_pk_open, 1);
    printf("menu: chooser '%s' open (%d cards)\n", g_pk_title, n); fflush(stdout);
    ULONGLONG seen_at = GetTickCount64();
    LONG seen = 0;
    for (;;) {
        LONG r = g_pk_result;
        if (r != -1) return (int)r;
        ULONGLONG now = GetTickCount64();
        if (now - (ULONGLONG)nvn_vk_last_present_ms() > 60) nvn_front_osk_redraw();      /* the game is held: show its last frame again */
        LONG f = g_pk_frames;
        if (f != seen) { seen = f; seen_at = now; }
        else if (now - seen_at > 5000) {
            printf("menu: chooser '%s': no frame drawn for 5 s, taking card %d\n", g_pk_title, start); fflush(stdout);
            InterlockedExchange(&g_pk_open, 0);
            return start;
        }
        Sleep(16);
    }
}

static ImVector<ImDrawVert> g_vtx;
static ImVector<ImDrawIdx> g_idx;
static ImVector<MenuCmd> g_cmd;
static void set_open(int o) {
    if (o == (int)g_open) return;
    InterlockedExchange(&g_open, o);
    if (o) { InterlockedExchange(&g_guard, 1); g_p_loaded = 0; printf("menu: opened\n"); }
    else { cap_stop(); g_closed_frames = 0; printf("menu: closed\n"); }
    fflush(stdout);
}
extern "C" int menu_frame(int width, int height, MenuDraw *out) {
    if (!menu_enabled() || width <= 0 || height <= 0) return 0;
    {   static long long fr; static int at = -2;        /* SPLAT_MENU_OPEN=<frame>: open by itself at that presented frame (test captures) */
        if (at == -2) { const char *e = getenv("SPLAT_MENU_OPEN"); at = e && e[0] ? atoi(e) : -1; }
        if (at >= 0 && ++fr == at) set_open(1); }
    for (LONG t = InterlockedExchange(&g_toggle_req, 0); t > 0; t--) set_open(!g_open);
    if (!g_open && g_guard && !input_any_down() && ++g_closed_frames >= 3) InterlockedExchange(&g_guard, 0);      /* closed and every bound input released */
    bool popup = (ULONGLONG)g_popup_until > GetTickCount64();
    char notice[512];
    AcquireSRWLockShared(&g_msg_lock); snprintf(notice, sizeof notice, "%s", g_notice); ReleaseSRWLockShared(&g_msg_lock);
    int pk = g_pk_open != 0;
    if (!g_open && !popup && !notice[0] && !pk) { Ev drop[64]; while (q_take(drop, 64) == 64) continue; return 0; }
    if (!g_im_ready) im_init(height);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)width, (float)height);
    io.FontGlobalScale = g_base_h > 0 ? (float)height / g_base_h : 1.0f;
    {   static LARGE_INTEGER prev; LARGE_INTEGER now; QueryPerformanceCounter(&now);
        float dt = prev.QuadPart ? (float)((double)(now.QuadPart - prev.QuadPart) / (double)g_qpf.QuadPart) : 1.0f / 60.0f;
        io.DeltaTime = dt > 0.0f && dt < 1.0f ? dt : 1.0f / 60.0f; prev = now; }
    if (g_open) cap_tick();
    Ev ev[256];
    int n = q_take(ev, 256);
    for (int i = 0; i < n && (g_open || pk); i++) {
        Ev &e = ev[i];
        if (pk && !g_open) {                             /* the chooser: mouse, Esc = back */
            if (e.type == EV_MOVE) io.AddMousePosEvent(e.cw ? (float)e.a * width / e.cw : (float)e.a, e.ch ? (float)e.b * height / e.ch : (float)e.b);
            else if (e.type == EV_BTN) io.AddMouseButtonEvent(e.a, e.b != 0);
            else if (e.type == EV_WHEEL) io.AddMouseWheelEvent(0.0f, (float)e.a / (float)WHEEL_DELTA);
            else if (e.type == EV_KEY && e.a == VK_ESCAPE && e.b) pk_back_key();
            continue;
        }
        if (g_swallow_btn && e.type == EV_BTN) continue;      /* the press (and release) that made the binding */
        if (g_cap_t >= 0) {                              /* rebinding: the menu takes no input; Esc cancels */
            if (e.type == EV_KEY && e.b && e.a == VK_ESCAPE) { status("Binding %s cancelled", input_target_name(g_cap_t)); cap_stop(); }
            if (e.type == EV_MOVE) io.AddMousePosEvent(e.cw ? (float)e.a * width / e.cw : (float)e.a, e.ch ? (float)e.b * height / e.ch : (float)e.b);
            continue;
        }
        switch (e.type) {
        case EV_MOVE: io.AddMousePosEvent(e.cw ? (float)e.a * width / e.cw : (float)e.a, e.ch ? (float)e.b * height / e.ch : (float)e.b); break;
        case EV_BTN: io.AddMouseButtonEvent(e.a, e.b != 0); break;
        case EV_WHEEL: io.AddMouseWheelEvent(0.0f, (float)e.a / (float)WHEEL_DELTA); break;
        case EV_CHAR: io.AddInputCharacterUTF16((ImWchar16)e.a); break;
        case EV_KEY:
            if (e.a == VK_ESCAPE && e.b && !ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen(NULL, ImGuiPopupFlags_AnyPopupId)) { menu_request_toggle(); break; }
            if (e.a == VK_CONTROL) io.AddKeyEvent(ImGuiMod_Ctrl, e.b != 0);
            if (e.a == VK_SHIFT) io.AddKeyEvent(ImGuiMod_Shift, e.b != 0);
            if (e.a == VK_MENU) io.AddKeyEvent(ImGuiMod_Alt, e.b != 0);
            if (vk_key(e.a) != ImGuiKey_None) io.AddKeyEvent(vk_key(e.a), e.b != 0);
            break;
        }
    }
    if (g_swallow_btn && !mouse_btn_down()) g_swallow_btn = 0;
    io.MouseDrawCursor = false;
    ImGui::NewFrame();
    if (notice[0]) {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::Begin("##notice", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings);
        ImGui::TextUnformatted(notice);
        ImGui::End();
    }
    if (popup) {
        char title[96], text[512];
        AcquireSRWLockShared(&g_msg_lock); snprintf(title, sizeof title, "%s", g_popup_title); snprintf(text, sizeof text, "%s", g_popup_text); ReleaseSRWLockShared(&g_msg_lock);
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.06f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
        ImGui::Begin("##popup", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings);
        ImGui::TextColored(WARN, "%s", title); ImGui::Separator(); ImGui::TextUnformatted(text);
        ImGui::End();
    }
    if (pk && !g_open) draw_pick(width, height);
    if (g_open) { draw_menu(width, height); g_open_frames++; }
    ImGui::Render();
    ImDrawData *dd = ImGui::GetDrawData();
    g_vtx.resize(0); g_idx.resize(0); g_cmd.resize(0);
    for (int i = 0; i < dd->CmdListsCount; i++) {
        const ImDrawList *dl = dd->CmdLists[i];
        uint32_t vbase = (uint32_t)g_vtx.Size, ibase = (uint32_t)g_idx.Size;
        for (int k = 0; k < dl->VtxBuffer.Size; k++) g_vtx.push_back(dl->VtxBuffer[k]);
        for (int k = 0; k < dl->IdxBuffer.Size; k++) g_idx.push_back(dl->IdxBuffer[k]);
        for (int k = 0; k < dl->CmdBuffer.Size; k++) {
            const ImDrawCmd &c = dl->CmdBuffer[k];
            if (c.UserCallback || !c.ElemCount) continue;
            MenuCmd m;
            m.clip[0] = c.ClipRect.x - dd->DisplayPos.x; m.clip[1] = c.ClipRect.y - dd->DisplayPos.y;
            m.clip[2] = c.ClipRect.z - dd->DisplayPos.x; m.clip[3] = c.ClipRect.w - dd->DisplayPos.y;
            m.idx_off = ibase + c.IdxOffset; m.vtx_off = vbase + c.VtxOffset; m.count = c.ElemCount;
            m.tex = (int)(c.TextureId) - 1; if (m.tex < 0) m.tex = 0;      /* ImTextureID: 1 = font atlas, n + 1 = picture n */
            g_cmd.push_back(m);
        }
    }
    if (!g_cmd.Size) return 0;
    out->vtx = g_vtx.Data; out->idx = g_idx.Data; out->cmd = g_cmd.Data;
    out->nvtx = g_vtx.Size; out->nidx = g_idx.Size; out->ncmd = g_cmd.Size;
    out->disp_w = dd->DisplaySize.x; out->disp_h = dd->DisplaySize.y;
    return 1;
}
