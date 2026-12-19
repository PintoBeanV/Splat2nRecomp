/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp offline battles: bot debug window (SPLAT_OFFBAT_DEBUG=1, OfflineBattleDebug.bat).
 *
 * A top-down live map of the match beside the game: the stage's walkable ground (walk graph cells; dark red = takes no
 * ink), the bots' paint estimate (the influence map their goals use), and every player: facing and aim cone (pitch in
 * the label), the 200-unit radius in which a bot notices enemies, its planned path and goal, its trail, its current
 * mode, ink and stuck state. The side panel lists each bot's numbers and how its time splits between modes.
 * Click a bot (or keys 1-8) and the game camera follows it (the local player is moved behind it: spectating, you do not
 * play meanwhile); 0 / Esc = back to you. Keys: P paint, N ground, T trails, C cones, H heights.
 * Reads only g_obd (a per-frame copy the game thread makes) and the walk graph (copied once per stage). */
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "offbat_debug.h"
#include "offbat_nav.h"

ObDbg g_obd[OBD_MAX];
int g_obd_n;
long long g_obd_frame;
volatile int g_obd_follow = -1;

static const char *const k_mode[OBD_MODES] = {"paint", "swim", "climb-ink", "climb-swim", "ESCAPE", "refill", "spin", "detail", "retreat", "FIGHT"};
static const COLORREF k_team[2] = {RGB(250, 200, 40), RGB(160, 90, 255)};

static float *g_nodes; static unsigned char *g_noink; static int g_nn, g_nn_src;
static float g_minx, g_maxx, g_minz, g_maxz, g_miny, g_maxy, g_scale, g_ox, g_oz;
static int g_show_paint = 1, g_show_nodes = 1, g_show_trails = 1, g_show_cones = 1, g_show_height = 0;
#define MAP_W 640
#define PANEL_W 500
#define WIN_H 900

static void copy_nodes(void) {
    int n = nav_count();
    if (n <= 0 || n == g_nn_src) return;
    float *nd = malloc((size_t)n * 3 * sizeof(float)); unsigned char *ni = malloc((size_t)n);
    if (!nd || !ni) { free(nd); free(ni); return; }
    g_minx = g_minz = g_miny = 1e9f; g_maxx = g_maxz = g_maxy = -1e9f;
    for (int i = 0; i < n; i++) {
        nav_pos(i, nd + 3 * i); ni[i] = !nav_ink(i);
        float x = nd[3 * i], y = nd[3 * i + 1], z = nd[3 * i + 2];
        if (x < g_minx) g_minx = x; if (x > g_maxx) g_maxx = x; if (z < g_minz) g_minz = z; if (z > g_maxz) g_maxz = z;
        if (y < g_miny) g_miny = y; if (y > g_maxy) g_maxy = y;
    }
    free(g_nodes); free(g_noink); g_nodes = nd; g_noink = ni; g_nn = n; g_nn_src = n;
    float sx = (MAP_W - 40) / (g_maxx - g_minx + 1), sz = (WIN_H - 80) / (g_maxz - g_minz + 1);
    g_scale = sx < sz ? sx : sz;
    g_ox = 20 + ((MAP_W - 40) - (g_maxx - g_minx) * g_scale) * 0.5f; g_oz = 30;
}
/* world -> window: x right, z down the window (one team's base at the top, the other at the bottom) */
static int wx(float x) { return (int)(g_ox + (x - g_minx) * g_scale); }
static int wz(float z) { return (int)(g_oz + (g_maxz - z) * g_scale); }

static COLORREF mix(COLORREF a, COLORREF b, float t) {
    if (t < 0) t = 0; if (t > 1) t = 1;
    return RGB((int)(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * t), (int)(GetGValue(a) + (GetGValue(b) - GetGValue(a)) * t),
               (int)(GetBValue(a) + (GetBValue(b) - GetBValue(a)) * t));
}
static int pm_cell(float v) { int i = (int)floorf(v / 32.0f) + 32; return i < 0 ? 0 : i > 63 ? 63 : i; }

static void line(HDC dc, int x0, int y0, int x1, int y1) { MoveToEx(dc, x0, y0, NULL); LineTo(dc, x1, y1); }
static void text(HDC dc, int x, int y, COLORREF c, const char *s) { SetTextColor(dc, c); TextOutA(dc, x, y, s, (int)strlen(s)); }

static int g_force_shot; static long long g_flag_frame; static ULONGLONG g_flag_shown;
static void draw(HDC dc, int w, int h) {
    HBRUSH bg = CreateSolidBrush(RGB(18, 18, 24)); RECT all = {0, 0, w, h}; FillRect(dc, &all, bg); DeleteObject(bg);
    SetBkMode(dc, TRANSPARENT);
    HFONT font = CreateFontA(14, 0, 0, 0, FW_NORMAL, 0, 0, 0, ANSI_CHARSET, 0, 0, 0, FIXED_PITCH, "Consolas"); HFONT of = SelectObject(dc, font);
    copy_nodes();
    if (!g_nn) { text(dc, 20, 20, RGB(200, 200, 200), "Waiting for a Turf War match (walk graph not loaded yet)..."); SelectObject(dc, of); DeleteObject(font); return; }
    /* ground: walk graph cells, tinted by the paint estimate */
    if (g_show_nodes) {
        int cs = (int)(g_scale * 16.0f); if (cs < 2) cs = 2;
        for (int i = 0; i < g_nn; i++) {
            const float *q = g_nodes + 3 * i;
            COLORREF c = g_noink[i] ? RGB(90, 35, 35) : RGB(70, 70, 78);
            if (g_show_height) { float t = (q[1] - g_miny) / (g_maxy - g_miny + 1); c = mix(RGB(40, 40, 60), RGB(170, 170, 190), t); }
            if (g_show_paint && !g_noink[i]) {
                int ci = pm_cell(q[0]), cj = pm_cell(q[2]); float a = offbat_pm_get(0, ci, cj), b = offbat_pm_get(1, ci, cj);
                if (a > b) c = mix(c, k_team[0], a * 0.85f); else c = mix(c, k_team[1], b * 0.85f);
            }
            RECT r = {wx(q[0]) - cs / 2, wz(q[2]) - cs / 2, wx(q[0]) - cs / 2 + cs, wz(q[2]) - cs / 2 + cs};
            HBRUSH br = CreateSolidBrush(c); FillRect(dc, &r, br); DeleteObject(br);
        }
    }
    /* players */
    char s[256];
    int n = g_obd_n < OBD_MAX ? g_obd_n : OBD_MAX;
    for (int k = 0; k < n; k++) {
        ObDbg d = g_obd[k]; if (!d.valid) continue;
        COLORREF tc = d.team >= 0 && d.team < 2 ? k_team[d.team] : RGB(200, 200, 200);
        int x = wx(d.p[0]), y = wz(d.p[2]);
        HPEN thin = CreatePen(PS_SOLID, 1, mix(tc, RGB(18, 18, 24), 0.45f)), op = SelectObject(dc, thin);
        if (g_show_trails) for (int t = 0; t < d.ntrail && t < 16; t++) SetPixel(dc, wx(d.trail[t][0]), wz(d.trail[t][2]), tc);
        if (!d.local) {
            if (g_show_cones) {      /* the radius it notices enemies in */
                HPEN dot = CreatePen(PS_DOT, 1, mix(tc, RGB(18, 18, 24), 0.6f)); SelectObject(dc, dot);
                HBRUSH nb = GetStockObject(NULL_BRUSH); HBRUSH ob = SelectObject(dc, nb);
                int r = (int)(200 * g_scale); Ellipse(dc, x - r, y - r, x + r, y + r); SelectObject(dc, ob);
                SelectObject(dc, thin); DeleteObject(dot);
            }
            if (d.npath > 0) {      /* planned path and goal */
                HPEN pp = CreatePen(PS_SOLID, 1, RGB(120, 220, 140)); SelectObject(dc, pp);
                MoveToEx(dc, x, y, NULL); for (int t = 0; t < d.npath && t < 8; t++) LineTo(dc, wx(d.path[t][0]), wz(d.path[t][2]));
                SelectObject(dc, thin); DeleteObject(pp);
            }
            int gx = wx(d.goal[0]), gy = wz(d.goal[2]);
            HPEN gp = CreatePen(PS_SOLID, 1, mix(tc, RGB(255, 255, 255), 0.4f)); SelectObject(dc, gp);
            line(dc, gx - 4, gy - 4, gx + 4, gy + 4); line(dc, gx - 4, gy + 4, gx + 4, gy - 4); SelectObject(dc, thin); DeleteObject(gp);
        }
        /* facing + aim cone (+-12 deg) */
        float fl = sqrtf(d.f[0] * d.f[0] + d.f[2] * d.f[2]); float fx = fl > 1e-3f ? d.f[0] / fl : 0, fz = fl > 1e-3f ? d.f[2] / fl : 1;
        HPEN ap = CreatePen(PS_SOLID, 2, (d.btn & 0x20) ? RGB(255, 255, 255) : mix(tc, RGB(255, 255, 255), 0.3f)); SelectObject(dc, ap);
        int L = (int)(60 * g_scale) + 8;
        line(dc, x, y, x + (int)(fx * L), y - (int)(fz * L));
        if (g_show_cones) for (int sgn = -1; sgn <= 1; sgn += 2) {
            float a = 0.21f * sgn, cx = fx * cosf(a) + fz * sinf(a), cz = fz * cosf(a) - fx * sinf(a);
            line(dc, x, y, x + (int)(cx * L * 0.8f), y - (int)(cz * L * 0.8f));
        }
        SelectObject(dc, op); DeleteObject(ap); DeleteObject(thin);
        /* body: filled = walking, ring = swimming (ZL), red ring = escaping / stuck */
        HBRUSH bb = CreateSolidBrush(tc); HPEN bp = CreatePen(PS_SOLID, 2, d.mode == 4 || d.stuck >= 2 ? RGB(255, 40, 40) : d.local ? RGB(255, 255, 255) : tc);
        HBRUSH obb = SelectObject(dc, (d.btn & 0x4) ? GetStockObject(NULL_BRUSH) : bb); HPEN opp = SelectObject(dc, bp);
        Ellipse(dc, x - 6, y - 6, x + 6, y + 6); SelectObject(dc, obb); SelectObject(dc, opp); DeleteObject(bb); DeleteObject(bp);
        if (d.blk_run > 0 && !d.local) {      /* blocked now: orange ring */
            HPEN kp = CreatePen(PS_SOLID, 2, RGB(255, 140, 0)); HPEN o3 = SelectObject(dc, kp); HBRUSH nb = SelectObject(dc, GetStockObject(NULL_BRUSH));
            Ellipse(dc, x - 9, y - 9, x + 9, y + 9); SelectObject(dc, nb); SelectObject(dc, o3); DeleteObject(kp);
        }
        if (k == g_obd_follow) { HPEN fp = CreatePen(PS_SOLID, 1, RGB(255, 255, 255)); SelectObject(dc, fp); HBRUSH nb = SelectObject(dc, GetStockObject(NULL_BRUSH)); Ellipse(dc, x - 11, y - 11, x + 11, y + 11); SelectObject(dc, nb); SelectObject(dc, opp); DeleteObject(fp); }
        float pitch = asinf(d.f[1] < -1 ? -1 : d.f[1] > 1 ? 1 : d.f[1]) * 57.3f;
        snprintf(s, sizeof s, "%d %s %+.0f", k + 1, d.local ? "YOU" : d.down ? "down" : d.fighting ? "FIGHT" : k_mode[d.mode < 9 && d.mode >= 0 ? d.mode : 0], pitch);
        text(dc, x + 9, y - 7, RGB(235, 235, 235), s);
    }
    /* panel */
    int px = MAP_W + 10, py = 10;
    snprintf(s, sizeof s, "frame %lld   following: %s", g_obd_frame, g_obd_follow >= 0 ? "bot" : "you"); text(dc, px, py, RGB(255, 255, 255), s); py += 18;
    text(dc, px, py, RGB(150, 150, 160), "click a bot / 1-8: camera follows it; 0/Esc: you"); py += 16;
    if (GetTickCount64() < g_flag_shown) { char fl[96]; snprintf(fl, sizeof fl, "F9: saved the last 10 s (botflag_%lld)", g_flag_frame); text(dc, px, py, RGB(120, 255, 120), fl); }
    else text(dc, px, py, RGB(255, 220, 120), "F9 (also while playing): something looks wrong? saves the last 10 s");
    py += 16;
    text(dc, px, py, RGB(150, 150, 160), "P paint  N ground  T trails  C cones  H heights"); py += 16;
    text(dc, px, py, RGB(150, 150, 160), "dot circle = enemy notice radius (200)"); py += 16;
    text(dc, px, py, RGB(150, 150, 160), "white aim line = firing; ring body = swimming"); py += 16;
    text(dc, px, py, RGB(150, 150, 160), "green line = planned path, x = goal; red = escaping"); py += 16;
    text(dc, px, py, RGB(150, 150, 160), "orange ring = blocked (pushes, does not move)"); py += 24;
    for (int k = 0; k < n; k++) {
        ObDbg d = g_obd[k]; if (!d.valid) continue;
        COLORREF tc = d.team >= 0 && d.team < 2 ? k_team[d.team] : RGB(200, 200, 200);
        float pitch = asinf(d.f[1] < -1 ? -1 : d.f[1] > 1 ? 1 : d.f[1]) * 57.3f;
        snprintf(s, sizeof s, "%d %s%-10s ink %3.0f%% pitch %+3.0f", k + 1, k == g_obd_follow ? ">" : " ",
                 d.local ? "you" : d.fighting ? "FIGHT" : k_mode[d.mode < 9 && d.mode >= 0 ? d.mode : 0], d.ink * 100, pitch);
        text(dc, px, py, tc, s); py += 16;
        if (d.local) { py += 6; continue; }
        long long alive = d.brain_frames > 0 ? d.brain_frames : 1;      /* counted only while up */
        snprintf(s, sizeof s, "   BLOCKED %2lld%%%s dead %lld subs %lld esc %lld new-goal %lld ret %lld clb %lld", d.blk_frames * 100 / alive,
                 d.down ? " (DOWN)" : d.blk_run ? " (now) " : "       ", d.deaths, d.subs, d.escapes, d.regoals, d.retreats, d.climbs);
        text(dc, px, py, RGB(190, 190, 190), s); py += 16;
        snprintf(s, sizeof s, "   wall-reroutes %lld (hard unstick %lld)  no clear shot %lld%%  in middle %lld%%  near mate %lld%%", d.reroutes, d.unstick, d.nolos * 100 / alive, d.mid * 100 / alive, d.nearm * 100 / alive);
        text(dc, px, py, RGB(190, 190, 190), s); py += 16;
        /* time per mode */
        long long tot = 0; for (int m = 0; m < OBD_MODES; m++) tot += d.mode_frames[m];
        int o = snprintf(s, sizeof s, "  ");
        for (int m = 0; m < OBD_MODES && tot > 0; m++) if (d.mode_frames[m] * 100 / tot >= 1)
            o += snprintf(s + o, sizeof s - (size_t)o, " %s %lld%%", k_mode[m], d.mode_frames[m] * 100 / tot);
        text(dc, px, py, RGB(150, 150, 160), s); py += 22;
    }
    SelectObject(dc, of); DeleteObject(font);
}

/* SPLAT_OFFBAT_DEBUG_SHOT=<seconds>: also save the window picture that often to logs\botdebug_<frame>.bmp (for Claude) */
static void save_bmp(HDC mem, HBITMAP bm, int w, int h) {
    static int every = -1; static ULONGLONG next;
    if (every < 0) { const char *e = getenv("SPLAT_OFFBAT_DEBUG_SHOT"); every = e ? atoi(e) : 0; }
    int force = g_force_shot; g_force_shot = 0;
    if (!force && (!every || !g_nn || GetTickCount64() < next)) return;
    if (!force) next = GetTickCount64() + (ULONGLONG)every * 1000;
    BITMAPINFO bi = {0}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = h;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 24; bi.bmiHeader.biCompression = BI_RGB;
    int stride = (w * 3 + 3) & ~3; unsigned char *px = malloc((size_t)stride * h); if (!px) return;
    GetDIBits(mem, bm, 0, (UINT)h, px, &bi, DIB_RGB_COLORS);
    char fn[128]; snprintf(fn, sizeof fn, force ? "logs\\botflag_%lld.bmp" : "logs\\botdebug_%lld.bmp", force ? g_flag_frame : g_obd_frame); FILE *f = fopen(fn, "wb");
    if (f) { BITMAPFILEHEADER fh = {0}; fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof bi.bmiHeader; fh.bfSize = fh.bfOffBits + (DWORD)(stride * h);
             fwrite(&fh, sizeof fh, 1, f); fwrite(&bi.bmiHeader, sizeof bi.bmiHeader, 1, f); fwrite(px, 1, (size_t)stride * h, f); fclose(f); }
    free(px);
}

/* F9 (anywhere, also while playing in the game window): save what every bot did over the last 10 s to
 * logs\botflag_<frame>.txt plus the map picture logs\botflag_<frame>.bmp, for Claude to look at */
#define RING 150
static ObDbg g_ring[RING][OBD_MAX]; static long long g_ring_fr[RING]; static int g_ring_n[RING], g_ring_at;
static const char *const k_mname[] = {"paint", "swim", "climb-ink", "climb-swim", "ESCAPE", "refill", "spin", "detail", "retreat"};
static void flag_write(void) {
    char fn[128]; snprintf(fn, sizeof fn, "logs\\botflag_%lld.txt", g_flag_frame); FILE *f = fopen(fn, "w"); if (!f) return;
    fprintf(f, "# F9 flag at frame %lld: every bot over the last 10 s (15 samples a second)\n"
               "# frame bot team mode fight enemy x y z | aim-yaw-deg pitch-deg | ZR ZL | ink | goal x z | path-len blocked down\n", g_flag_frame);
    for (int k = 0; k < RING; k++) {
        int s = (g_ring_at + k) % RING; if (!g_ring_fr[s]) continue;
        for (int b = 0; b < g_ring_n[s] && b < OBD_MAX; b++) {
            const ObDbg *d = &g_ring[s][b]; if (!d->valid) continue;
            float pitch = asinf(d->f[1] < -1 ? -1 : d->f[1] > 1 ? 1 : d->f[1]) * 57.3f, yaw = atan2f(d->f[0], d->f[2]) * 57.3f;
            fprintf(f, "%lld %d%s %d %s %d %d %.0f %.0f %.0f | %.0f %+.0f | %d %d | %.0f%% | %.0f %.0f | %d %d %d\n", g_ring_fr[s], b + 1, d->local ? "(you)" : "",
                    d->team, d->local ? "-" : k_mname[d->mode >= 0 && d->mode < 9 ? d->mode : 0], d->fighting, d->enemy + 1, d->p[0], d->p[1], d->p[2], yaw, pitch,
                    (d->btn & 0x20) != 0, (d->btn & 0x4) != 0, d->ink * 100, d->goal[0], d->goal[2], d->npath, d->blk_run, d->down);
        }
    }
    fclose(f);
}
static LRESULT CALLBACK wndproc(HWND hw, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_TIMER: {
        if (g_obd_frame != g_ring_fr[(g_ring_at + RING - 1) % RING]) {      /* keep the last 10 s */
            memcpy(g_ring[g_ring_at], g_obd, sizeof g_obd); g_ring_fr[g_ring_at] = g_obd_frame; g_ring_n[g_ring_at] = g_obd_n; g_ring_at = (g_ring_at + 1) % RING;
        }
        static int was; static long long fake = -1; if (fake < 0) { const char *e = getenv("SPLAT_OFFBAT_FLAG_AT"); fake = e ? atoll(e) : 0; }      /* test: F9 at that frame */
        int dn = (GetAsyncKeyState(VK_F9) & 0x8000) != 0; if (fake > 0 && g_obd_frame >= fake) { dn = 1; fake = 0; }
        if (dn && !was) { g_flag_frame = g_obd_frame; flag_write(); g_force_shot = 1; g_flag_shown = GetTickCount64() + 2500; MessageBeep(MB_OK); }
        was = dn;
        InvalidateRect(hw, NULL, FALSE); return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(hw, &ps); RECT r; GetClientRect(hw, &r);
        HDC mem = CreateCompatibleDC(dc); HBITMAP bm = CreateCompatibleBitmap(dc, r.right, r.bottom); HBITMAP ob = SelectObject(mem, bm);
        draw(mem, r.right, r.bottom);
        save_bmp(mem, bm, r.right, r.bottom);
        BitBlt(dc, 0, 0, r.right, r.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, ob); DeleteObject(bm); DeleteDC(mem); EndPaint(hw, &ps); return 0;
    }
    case WM_LBUTTONDOWN: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp), best = -1; float bd = 15 * 15;
        for (int k = 0; k < g_obd_n && k < OBD_MAX; k++) {
            if (!g_obd[k].valid) continue;
            float dx = (float)(wx(g_obd[k].p[0]) - x), dy = (float)(wz(g_obd[k].p[2]) - y);
            if (dx * dx + dy * dy < bd) { bd = dx * dx + dy * dy; best = k; }
        }
        g_obd_follow = (best >= 0 && !g_obd[best].local) ? best : -1; return 0;
    }
    case WM_KEYDOWN:
        if (wp >= '1' && wp <= '8') { int k = (int)(wp - '1'); g_obd_follow = (k < g_obd_n && !g_obd[k].local) ? k : -1; }
        else if (wp == '0' || wp == VK_ESCAPE) g_obd_follow = -1;
        else if (wp == 'P') g_show_paint ^= 1; else if (wp == 'N') g_show_nodes ^= 1; else if (wp == 'T') g_show_trails ^= 1;
        else if (wp == 'C') g_show_cones ^= 1; else if (wp == 'H') g_show_height ^= 1;
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(hw, m, wp, lp);
}

static DWORD WINAPI debug_thread(LPVOID u) {
    (void)u;
    WNDCLASSA wc = {0}; wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "Splat2nRecompBotDebug";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); RegisterClassA(&wc);
    RECT r = {0, 0, MAP_W + PANEL_W, WIN_H}; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hw = CreateWindowA(wc.lpszClassName, "Splat2nRecomp - bot debug (offline battle)", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40,
                            r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (!hw) return 0;
    SetTimer(hw, 1, 66, NULL);
    MSG msg; while (GetMessageA(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    return 0;
}
void offbat_debug_start(void) {
    static LONG started; if (InterlockedExchange(&started, 1)) return;
    HANDLE t = CreateThread(NULL, 0, debug_thread, NULL, 0, NULL); if (t) CloseHandle(t);
}
