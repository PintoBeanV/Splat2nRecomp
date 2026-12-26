/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host input -> nn::hid Pro Controller (hid_set_pad in hle_hid.c). Game-agnostic.
 * One thread polls at ~250 Hz: the first SDL3 gamepad (SDL3.dll loaded at run time, gamepad subsystem only, no window),
 * the keyboard and the mouse (GetAsyncKeyState, only while a window of this process has the focus).
 *
 * What drives which Switch control is a profile (input_map.h): up to IM_NBIND bindings per control, each a key, a mouse
 * button / wheel direction, a gamepad button or a gamepad axis direction; the gamepad's sticks as analog sticks; the mouse
 * as the motion sensor (gyro aiming, hle_hid.c six_states) or as the right stick. Profiles are files in
 * <exe folder>\..\config\input\ (<name>.ini; active.txt names the one in use), edited in the options menu (Esc / F1,
 * menu.cpp Input page). F2 turns mouse look off / on (to get the cursor back). Hold G: fast-forward dialogue (A pressed repeatedly). While the menu is open the game gets a
 * neutral controller (menu_input_blocked), the live state is still read for the menu's highlights. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <windows.h>
#include "hostrt.h"
#include "input_map.h"
#include "menu.h"

void hid_set_pad(uint64_t buttons, int lx, int ly, int rx, int ry);
void hid_add_gyro(double dyaw, double dpitch);

enum { B_A = 0, B_B, B_X, B_Y, B_LS, B_RS, B_L, B_R, B_ZL, B_ZR, B_PLUS, B_MINUS, B_LEFT, B_UP, B_RIGHT, B_DOWN,
       B_LSL, B_LSU, B_LSR, B_LSD, B_RSL, B_RSU, B_RSR, B_RSD };      /* nn::hid::NpadButton bits */
static const int k_target_bit[16] = {B_A, B_B, B_X, B_Y, B_L, B_R, B_ZL, B_ZR, B_PLUS, B_MINUS, B_UP, B_DOWN, B_LEFT, B_RIGHT, B_LS, B_RS};

/* ------------------------------------------------------------------ SDL3 gamepad (loaded at run time) */
typedef void *(*PFN_GetGamepads)(int *);
typedef void *(*PFN_OpenGamepad)(uint32_t);
typedef int (*PFN_GamepadConnected)(void *);
typedef void (*PFN_Void)(void);
typedef int16_t (*PFN_GetAxis)(void *, int);
typedef int (*PFN_GetButton)(void *, int);
typedef void (*PFN_Free)(void *);
typedef int (*PFN_Init)(uint32_t);
typedef int (*PFN_SetHint)(const char *, const char *);
typedef void (*PFN_Flush)(uint32_t, uint32_t);
typedef const char *(*PFN_Name)(void *);
static struct { PFN_GetGamepads get; PFN_OpenGamepad open; PFN_GamepadConnected conn; PFN_Void update, pump; PFN_GetAxis axis;
                PFN_GetButton button; PFN_Free free; PFN_Init init; PFN_SetHint hint; PFN_Flush flush; PFN_Name name; int (*type)(void *); } S;

static int sdl_load(void) {
    HMODULE m = LoadLibraryA("SDL3.dll");
    if (!m) return 0;
#define GP(f, n) (*(FARPROC *)&S.f = GetProcAddress(m, n))
    GP(get, "SDL_GetGamepads"); GP(open, "SDL_OpenGamepad"); GP(conn, "SDL_GamepadConnected"); GP(update, "SDL_UpdateGamepads");
    GP(pump, "SDL_PumpEvents"); GP(axis, "SDL_GetGamepadAxis"); GP(button, "SDL_GetGamepadButton"); GP(free, "SDL_free");
    GP(init, "SDL_Init"); GP(hint, "SDL_SetHint"); GP(flush, "SDL_FlushEvents"); GP(name, "SDL_GetGamepadName");
    GP(type, "SDL_GetGamepadType");      /* input_glyph.c: which button glyphs (M003) */
#undef GP
    if (!S.get || !S.open || !S.conn || !S.update || !S.pump || !S.axis || !S.button || !S.free || !S.init || !S.flush) return 0;
    if (S.hint) { S.hint("SDL_NO_SIGNAL_HANDLERS", "1"); S.hint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1"); }
    return S.init(0x2000u /* SDL_INIT_GAMEPAD */) != 0;
}
enum { PAD_NBTN = 27, PAD_NAXIS = 6, PAD_GUIDE = 5 };
static volatile LONG g_pad_btn[PAD_NBTN];                /* the input thread's last reading (the menu's highlights) */
static volatile LONG g_pad_axis[PAD_NAXIS];
static volatile LONG g_pad_on;
static char g_pad_name[128];
static volatile LONG g_pad_type;                        /* SDL_GamepadType of the open pad (input_pad_type) */
int input_pad_type(void) { return g_pad_on ? (int)g_pad_type : 0; }

/* ------------------------------------------------------------------ profiles */
static SRWLOCK g_lock = SRWLOCK_INIT;
static InputProfile g_prof;
static char g_names[32][48];
static int g_nnames = 0, g_active = 0, g_loaded = 0;
static char g_dir[MAX_PATH];

const char *input_target_name(int t) {
    static const char *const n[IM_NTARGET] = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", "+ (Plus)", "- (Minus)", "D-pad Up", "D-pad Down",
        "D-pad Left", "D-pad Right", "Left stick click", "Right stick click", "Left stick Up", "Left stick Down", "Left stick Left",
        "Left stick Right", "Right stick Up", "Right stick Down", "Right stick Left", "Right stick Right"};
    return t >= 0 && t < IM_NTARGET ? n[t] : "?";
}
static const char *hint_none(int t) { (void)t; return NULL; }
#pragma comment(linker, "/alternatename:input_game_hint=input_game_hint_default")
const char *input_game_hint_default(int t) { return hint_none(t); }

static ImSrc K(int vk) { ImSrc s = {SRC_KEY, 0, (int16_t)vk}; return s; }
static ImSrc M(int b) { ImSrc s = {SRC_MOUSE, 0, (int16_t)b}; return s; }
static ImSrc PB(int b) { ImSrc s = {SRC_PADBTN, 0, (int16_t)b}; return s; }
static ImSrc PA(int axis, int neg) { ImSrc s = {SRC_PADAXIS, 0, (int16_t)(axis * 2 + neg)}; return s; }
void input_profile_defaults(InputProfile *p) {
    memset(p, 0, sizeof *p);
    /* gamepad: by position, like a Switch pad (the right face button is A); SDL: 0 south 1 east 2 west 3 north */
    ImSrc d[IM_NTARGET][IM_NBIND] = {
        [IM_A] = {K(VK_RETURN), PB(1)}, [IM_B] = {K(VK_SPACE), PB(0)}, [IM_X] = {K(VK_TAB), PB(3)}, [IM_Y] = {K('F'), PB(2)},
        [IM_L] = {K('Q'), PB(9)}, [IM_R] = {K('E'), PB(10)}, [IM_ZL] = {M(MS_RIGHT), K(VK_SHIFT), PA(4, 0)}, [IM_ZR] = {M(MS_LEFT), K('K'), PA(5, 0)},
        [IM_PLUS] = {K('P'), PB(6)}, [IM_MINUS] = {K(VK_BACK), PB(4)},
        [IM_DUP] = {K('1'), PB(11)}, [IM_DRIGHT] = {K('2'), PB(14)}, [IM_DDOWN] = {K('3'), PB(12)}, [IM_DLEFT] = {K('4'), PB(13)},
        [IM_LS] = {K('C'), PB(7)}, [IM_RS] = {K('V'), PB(8)},
        [IM_LUP] = {K('W')}, [IM_LDOWN] = {K('S')}, [IM_LLEFT] = {K('A')}, [IM_LRIGHT] = {K('D')},
        [IM_RUP] = {K(VK_UP)}, [IM_RDOWN] = {K(VK_DOWN)}, [IM_RLEFT] = {K(VK_LEFT)}, [IM_RRIGHT] = {K(VK_RIGHT)},
    };
    memcpy(p->bind, d, sizeof d);
    p->mouse_mode = MOUSE_MOTION; p->sens_x = p->sens_y = 1.0f;
    p->pad_sticks = 1; p->deadzone = 0.12f;
}
static void dir_init(void) {
    if (g_dir[0]) return;
    char exe[MAX_PATH]; DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
    char *s = n ? strrchr(exe, '\\') : NULL;
    if (s) { *s = 0; snprintf(g_dir, sizeof g_dir, "%s\\..\\config\\input", exe); } else snprintf(g_dir, sizeof g_dir, "config\\input");
    char up[MAX_PATH]; snprintf(up, sizeof up, "%s\\..", g_dir); CreateDirectoryA(up, NULL); CreateDirectoryA(g_dir, NULL);
}
const char *input_profile_dir(void) { dir_init(); return g_dir; }
static int name_ok(const char *n) {
    if (!n || !n[0] || strlen(n) > 40) return 0;
    for (const char *c = n; *c; c++) if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == ' ' || *c == '_' || *c == '-')) return 0;
    return n[0] != ' ';
}
static void src_token(ImSrc s, char *b, int n) {
    switch (s.kind) {
    case SRC_KEY: snprintf(b, n, "key:%d", s.code); break;
    case SRC_MOUSE: snprintf(b, n, "mouse:%d", s.code); break;
    case SRC_PADBTN: snprintf(b, n, "padbtn:%d", s.code); break;
    case SRC_PADAXIS: snprintf(b, n, "padaxis:%d%c", s.code / 2, s.code & 1 ? '-' : '+'); break;
    default: snprintf(b, n, "none");
    }
}
static ImSrc src_parse(const char *t) {
    ImSrc s = {SRC_NONE, 0, 0}; int v; char c;
    if (sscanf(t, "key:%d", &v) == 1) { s.kind = SRC_KEY; s.code = (int16_t)v; }
    else if (sscanf(t, "mouse:%d", &v) == 1 && v >= 0 && v < MS_N) { s.kind = SRC_MOUSE; s.code = (int16_t)v; }
    else if (sscanf(t, "padbtn:%d", &v) == 1 && v >= 0 && v < PAD_NBTN) { s.kind = SRC_PADBTN; s.code = (int16_t)v; }
    else if (sscanf(t, "padaxis:%d%c", &v, &c) == 2 && v >= 0 && v < PAD_NAXIS) { s.kind = SRC_PADAXIS; s.code = (int16_t)(v * 2 + (c == '-')); }
    return s;
}
static const char *const k_keys[IM_NTARGET] = {"a", "b", "x", "y", "l", "r", "zl", "zr", "plus", "minus", "dpad_up", "dpad_down", "dpad_left",
    "dpad_right", "lstick_click", "rstick_click", "lstick_up", "lstick_down", "lstick_left", "lstick_right", "rstick_up", "rstick_down",
    "rstick_left", "rstick_right"};
static void prof_path(const char *name, char *out, int n) { dir_init(); snprintf(out, n, "%s\\%s.ini", g_dir, name); }
static int prof_write(const char *name, const InputProfile *p) {
    char path[MAX_PATH]; prof_path(name, path, sizeof path);
    FILE *f = fopen(path, "w");
    if (!f) return 0;
    fprintf(f, "; Splat2nRecomp input profile (written by the options menu: Esc > Input). One line per Switch control: up to %d bindings,\n"
               "; key:<Windows virtual key> mouse:<0 left 1 right 2 middle 3 X1 4 X2 5 wheel up 6 wheel down> padbtn:<SDL button>\n"
               "; padaxis:<SDL axis><+|->.\n", IM_NBIND);
    fprintf(f, "mouse_mode = %s\nmouse_feel = %s\nmouse_sens_x = %.3f\nmouse_sens_y = %.3f\nmouse_invert_x = %d\nmouse_invert_y = %d\n",
            p->mouse_mode == MOUSE_OFF ? "off" : p->mouse_mode == MOUSE_RSTICK ? "right_stick" : "motion", p->mouse_feel == MOUSE_FEEL_CLASSIC ? "classic" : "direct",
            p->sens_x, p->sens_y, p->invert_x, p->invert_y);
    fprintf(f, "pad_sticks = %d\nswap_sticks = %d\ndeadzone = %.3f\ninvert_left_y = %d\ninvert_right_y = %d\n", p->pad_sticks, p->swap_sticks, p->deadzone, p->invert_ly, p->invert_ry);
    for (int t = 0; t < IM_NTARGET; t++) {
        fprintf(f, "%s =", k_keys[t]);
        for (int i = 0; i < IM_NBIND; i++) if (p->bind[t][i].kind) { char tok[32]; src_token(p->bind[t][i], tok, sizeof tok); fprintf(f, " %s", tok); }
        fprintf(f, "\n");
    }
    return fclose(f) == 0;
}
static int prof_read(const char *name, InputProfile *p) {
    char path[MAX_PATH]; prof_path(name, path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    input_profile_defaults(p);
    char line[512];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == ';' || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = line, *v = eq + 1;
        while (*k == ' ') k++;
        for (char *e = k + strlen(k); e > k && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
        while (*v == ' ') v++;
        for (char *e = v + strlen(v); e > v && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' '); ) *--e = 0;
        if (!strcmp(k, "mouse_mode")) p->mouse_mode = !strcmp(v, "off") ? MOUSE_OFF : !strcmp(v, "right_stick") ? MOUSE_RSTICK : MOUSE_MOTION;
        else if (!strcmp(k, "mouse_feel")) p->mouse_feel = !strcmp(v, "classic") ? MOUSE_FEEL_CLASSIC : MOUSE_FEEL_DIRECT;
        else if (!strcmp(k, "mouse_sens_x")) p->sens_x = (float)atof(v);
        else if (!strcmp(k, "mouse_sens_y")) p->sens_y = (float)atof(v);
        else if (!strcmp(k, "mouse_invert_x")) p->invert_x = atoi(v);
        else if (!strcmp(k, "mouse_invert_y")) p->invert_y = atoi(v);
        else if (!strcmp(k, "pad_sticks")) p->pad_sticks = atoi(v);
        else if (!strcmp(k, "swap_sticks")) p->swap_sticks = atoi(v);
        else if (!strcmp(k, "deadzone")) p->deadzone = (float)atof(v);
        else if (!strcmp(k, "invert_left_y")) p->invert_ly = atoi(v);
        else if (!strcmp(k, "invert_right_y")) p->invert_ry = atoi(v);
        else for (int t = 0; t < IM_NTARGET; t++) if (!strcmp(k, k_keys[t])) {
            memset(p->bind[t], 0, sizeof p->bind[t]);
            int i = 0;
            for (char *tok = strtok(v, " "); tok && i < IM_NBIND; tok = strtok(NULL, " ")) { ImSrc s = src_parse(tok); if (s.kind) p->bind[t][i++] = s; }
        }
    }
    fclose(f);
    if (p->sens_x <= 0.01f || p->sens_x > 20) p->sens_x = 1; if (p->sens_y <= 0.01f || p->sens_y > 20) p->sens_y = 1;
    if (p->deadzone < 0 || p->deadzone > 0.5f) p->deadzone = 0.12f;
    return 1;
}
static void list_scan(void) {                            /* under the exclusive lock */
    dir_init();
    g_nnames = 0;
    char pat[MAX_PATH]; snprintf(pat, sizeof pat, "%s\\*.ini", g_dir);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            char nm[64]; snprintf(nm, sizeof nm, "%s", fd.cFileName);
            char *dot = strrchr(nm, '.'); if (dot) *dot = 0;
            if (name_ok(nm) && g_nnames < 32) snprintf(g_names[g_nnames++], sizeof g_names[0], "%s", nm);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    for (int i = 1; i < g_nnames; i++) for (int j = i; j > 0 && _stricmp(g_names[j - 1], g_names[j]) > 0; j--) {      /* sorted */
        char t[48]; memcpy(t, g_names[j], 48); memcpy(g_names[j], g_names[j - 1], 48); memcpy(g_names[j - 1], t, 48);
    }
}
static void active_write(void) { char p[MAX_PATH]; dir_init(); snprintf(p, sizeof p, "%s\\active.txt", g_dir); FILE *f = fopen(p, "w"); if (f) { fprintf(f, "%s\n", g_names[g_active]); fclose(f); } }
static int find_name(const char *n) { for (int i = 0; i < g_nnames; i++) if (!_stricmp(g_names[i], n)) return i; return -1; }
static void load_all(void) {                             /* under the exclusive lock */
    if (g_loaded) return;
    g_loaded = 1;
    list_scan();
    if (!g_nnames) { InputProfile d; input_profile_defaults(&d); prof_write("Default", &d); list_scan(); }
    char want[64] = "Default", p[MAX_PATH];
    snprintf(p, sizeof p, "%s\\active.txt", g_dir);
    FILE *f = fopen(p, "r");
    if (f) { if (fgets(want, sizeof want, f)) want[strcspn(want, "\r\n")] = 0; fclose(f); }
    g_active = find_name(want); if (g_active < 0) g_active = 0;
    if (!g_nnames || !prof_read(g_names[g_active], &g_prof)) input_profile_defaults(&g_prof);
    printf("input: profile \"%s\" (%d profiles in %s)\n", g_nnames ? g_names[g_active] : "built-in", g_nnames, g_dir);
}
void input_profile_get(InputProfile *out) { AcquireSRWLockExclusive(&g_lock); load_all(); *out = g_prof; ReleaseSRWLockExclusive(&g_lock); }
void input_profile_set(const InputProfile *p) {
    AcquireSRWLockExclusive(&g_lock); load_all();
    g_prof = *p;
    if (g_nnames) prof_write(g_names[g_active], &g_prof);
    ReleaseSRWLockExclusive(&g_lock);
}
int input_profile_count(void) { AcquireSRWLockExclusive(&g_lock); load_all(); int n = g_nnames; ReleaseSRWLockExclusive(&g_lock); return n; }
const char *input_profile_name(int i) { return i >= 0 && i < g_nnames ? g_names[i] : ""; }
int input_profile_active(void) { return g_active; }
int input_profile_select(int i) {
    AcquireSRWLockExclusive(&g_lock); load_all();
    int ok = i >= 0 && i < g_nnames && prof_read(g_names[i], &g_prof);
    if (ok) { g_active = i; active_write(); printf("input: profile \"%s\" selected\n", g_names[i]); fflush(stdout); }
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}
int input_profile_create(const char *name, int copy_current) {
    AcquireSRWLockExclusive(&g_lock); load_all();
    int ok = name_ok(name) && find_name(name) < 0 && g_nnames < 32;
    if (ok) {
        InputProfile p; if (copy_current) p = g_prof; else input_profile_defaults(&p);
        ok = prof_write(name, &p);
        if (ok) { list_scan(); g_active = find_name(name); g_prof = p; active_write(); }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}
int input_profile_rename(const char *name) {
    AcquireSRWLockExclusive(&g_lock); load_all();
    int ok = name_ok(name) && find_name(name) < 0;
    if (ok) {
        char a[MAX_PATH], b[MAX_PATH]; prof_path(g_names[g_active], a, sizeof a); prof_path(name, b, sizeof b);
        ok = MoveFileA(a, b) != 0;
        if (ok) { list_scan(); g_active = find_name(name); active_write(); }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}
int input_profile_delete(void) {
    AcquireSRWLockExclusive(&g_lock); load_all();
    int ok = g_nnames > 1;
    if (ok) {
        char a[MAX_PATH]; prof_path(g_names[g_active], a, sizeof a);
        ok = DeleteFileA(a) != 0;
        if (ok) { list_scan(); g_active = 0; if (!prof_read(g_names[0], &g_prof)) input_profile_defaults(&g_prof); active_write(); }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}

/* ------------------------------------------------------------------ reading the devices */
static int focused(void) {
    HWND w = GetForegroundWindow(); DWORD pid = 0;
    if (w) GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}
static int key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
static int clampi(int v) { return v < -32767 ? -32767 : v > 32767 ? 32767 : v; }
static volatile LONG64 g_wheel_until[2];                 /* a wheel notch holds its "button" for 60 ms */
/* M004 (2026-11-29), the Direct mouse feel: WM_INPUT counts straight from the mouse (no Windows pointer acceleration),
 * passed on the moment they arrive. Motion sensor: to hid_add_gyro at once; right stick: summed for the input thread.
 * The input thread publishes what is needed here (the profile and whether the mouse is held). */
static volatile LONG g_raw_on;                          /* Direct feel, mouse held, menu closed: raw counts are used */
static volatile LONG g_raw_mode;                        /* MOUSE_MOTION / MOUSE_RSTICK */
static volatile float g_raw_kx, g_raw_ky;               /* revolutions per count (motion) or counts scale (stick), sign = invert */
static volatile LONG64 g_raw_acc[2];                    /* right stick: counts not yet taken by the input thread */
static volatile LONG64 g_raw_total;                     /* counts seen, for the exit report */
void input_mouse_raw(long dx, long dy) {
    InterlockedExchangeAdd64(&g_raw_total, (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy));
    if (!g_raw_on) return;
    if (g_raw_mode == MOUSE_MOTION) hid_add_gyro(-dx * (double)g_raw_kx, -dy * (double)g_raw_ky);
    else { InterlockedExchangeAdd64(&g_raw_acc[0], dx); InterlockedExchangeAdd64(&g_raw_acc[1], dy); }
}
void input_mouse_wheel(int delta) { InterlockedExchange64(&g_wheel_until[delta > 0 ? 0 : 1], (LONG64)GetTickCount64() + 60); }
static const int k_mouse_vk[5] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2};
static int src_value(ImSrc s) {                          /* 0 .. 32767 */
    switch (s.kind) {
    case SRC_KEY: return focused() && key(s.code) ? 32767 : 0;
    case SRC_MOUSE:
        if (s.code < 5) return focused() && key(k_mouse_vk[s.code]) ? 32767 : 0;
        if (s.code <= MS_WHEEL_DOWN) return (ULONGLONG)g_wheel_until[s.code - MS_WHEEL_UP] > GetTickCount64() ? 32767 : 0;
        return 0;
    case SRC_PADBTN: return s.code >= 0 && s.code < PAD_NBTN && g_pad_btn[s.code] ? 32767 : 0;
    case SRC_PADAXIS: {
        int a = s.code / 2; if (a < 0 || a >= PAD_NAXIS) return 0;
        int v = (int)g_pad_axis[a] * ((s.code & 1) ? -1 : 1);
        return v > 0 ? v : 0;
    }
    }
    return 0;
}
int input_src_down(ImSrc s) { return src_value(s) > 16000; }

/* capture: the first input that goes down after everything was released */
static volatile LONG g_cap_state;                        /* 0 off, 1 waiting for all released, 2 armed, 3 got one */
static ImSrc g_cap_src;
static int any_raw_down(void) {
    for (int vk = 1; vk < 255; vk++) if (key(vk)) return 1;
    for (int i = 0; i < PAD_NBTN; i++) if (g_pad_btn[i]) return 1;
    for (int a = 0; a < PAD_NAXIS; a++) if (abs((int)g_pad_axis[a]) > 16000) return 1;
    return 0;
}
static int cap_find(ImSrc *out) {
    for (int i = 0; i < 5; i++) if (key(k_mouse_vk[i])) { *out = M(i); return 1; }
    for (int w = 0; w < 2; w++) if ((ULONGLONG)g_wheel_until[w] > GetTickCount64()) { *out = M(MS_WHEEL_UP + w); return 1; }
    for (int vk = 8; vk < 255; vk++) {
        if (vk == VK_ESCAPE || vk == VK_F1 || (vk >= VK_LSHIFT && vk <= VK_RMENU) || vk == VK_LWIN || vk == VK_RWIN) continue;
        if (key(vk)) { *out = K(vk); return 1; }
    }
    for (int i = 0; i < PAD_NBTN; i++) if (i != PAD_GUIDE && g_pad_btn[i]) { *out = PB(i); return 1; }
    for (int a = 0; a < PAD_NAXIS; a++) { int v = (int)g_pad_axis[a]; if (abs(v) > 22000) { *out = PA(a, v < 0); return 1; } }
    return 0;
}
static void cap_tick(void) {
    LONG st = g_cap_state;
    if (st == 1 && !any_raw_down() && (ULONGLONG)g_wheel_until[0] <= GetTickCount64() && (ULONGLONG)g_wheel_until[1] <= GetTickCount64()) InterlockedExchange(&g_cap_state, 2);
    else if (st == 2 && focused()) { ImSrc s; if (cap_find(&s)) { g_cap_src = s; InterlockedExchange(&g_cap_state, 3); } }
}
void input_capture_begin(void) { InterlockedExchange(&g_cap_state, 1); }
int input_capture_poll(ImSrc *out) { if (g_cap_state != 3) return 0; *out = g_cap_src; InterlockedExchange(&g_cap_state, 0); return 1; }
void input_capture_cancel(void) { InterlockedExchange(&g_cap_state, 0); }
int input_capture_active(void) { return g_cap_state != 0; }

static volatile LONG64 g_live_buttons;
static volatile LONG g_live_sticks[4], g_any_down, g_mouse_captured;
uint64_t input_live_buttons(void) { return (uint64_t)g_live_buttons; }
void input_live_sticks(int out[4]) { for (int i = 0; i < 4; i++) out[i] = (int)g_live_sticks[i]; }
int input_any_down(void) { return g_any_down; }
int input_mouse_captured(void) { return g_mouse_captured; }
int input_gamepad_name(char *buf, int n) { if (!g_pad_on) return 0; snprintf(buf, n, "%s", g_pad_name); return 1; }

void input_src_name(ImSrc s, char *buf, int n) {
    static const char *const mn[MS_N] = {"Mouse Left", "Mouse Right", "Mouse Middle", "Mouse X1", "Mouse X2", "Wheel Up", "Wheel Down"};
    static const char *const pb[PAD_NBTN] = {"Pad South (A/Cross)", "Pad East (B/Circle)", "Pad West (X/Square)", "Pad North (Y/Triangle)", "Pad Back",
        "Pad Guide", "Pad Start", "Pad L-Stick Click", "Pad R-Stick Click", "Pad LB", "Pad RB", "Pad D-Up", "Pad D-Down", "Pad D-Left", "Pad D-Right",
        "Pad Misc", "Pad Paddle R1", "Pad Paddle L1", "Pad Paddle R2", "Pad Paddle L2", "Pad Touchpad", "Pad Misc 2", "Pad Misc 3", "Pad Misc 4",
        "Pad Misc 5", "Pad Misc 6", "Pad 26"};
    static const char *const pa[PAD_NAXIS * 2] = {"Pad L-Stick Right", "Pad L-Stick Left", "Pad L-Stick Down", "Pad L-Stick Up", "Pad R-Stick Right",
        "Pad R-Stick Left", "Pad R-Stick Down", "Pad R-Stick Up", "Pad LT", "Pad LT (-)", "Pad RT", "Pad RT (-)"};
    switch (s.kind) {
    case SRC_KEY: {
        switch (s.code) {
        case VK_UP: snprintf(buf, n, "Up Arrow"); return; case VK_DOWN: snprintf(buf, n, "Down Arrow"); return;
        case VK_LEFT: snprintf(buf, n, "Left Arrow"); return; case VK_RIGHT: snprintf(buf, n, "Right Arrow"); return;
        case VK_SHIFT: snprintf(buf, n, "Shift"); return; case VK_CONTROL: snprintf(buf, n, "Ctrl"); return; case VK_MENU: snprintf(buf, n, "Alt"); return;
        case VK_PRIOR: snprintf(buf, n, "Page Up"); return; case VK_NEXT: snprintf(buf, n, "Page Down"); return;
        case VK_HOME: snprintf(buf, n, "Home"); return; case VK_END: snprintf(buf, n, "End"); return;
        case VK_INSERT: snprintf(buf, n, "Insert"); return; case VK_DELETE: snprintf(buf, n, "Delete"); return;
        }
        UINT sc = MapVirtualKeyA((UINT)s.code, 0 /* MAPVK_VK_TO_VSC */);
        if (sc && GetKeyNameTextA((LONG)(sc << 16), buf, n) > 0) return;
        snprintf(buf, n, "Key %d", s.code); return;
    }
    case SRC_MOUSE: snprintf(buf, n, "%s", s.code >= 0 && s.code < MS_N ? mn[s.code] : "Mouse ?"); return;
    case SRC_PADBTN: snprintf(buf, n, "%s", s.code >= 0 && s.code < PAD_NBTN ? pb[s.code] : "Pad ?"); return;
    case SRC_PADAXIS: snprintf(buf, n, "%s", s.code >= 0 && s.code < PAD_NAXIS * 2 ? pa[s.code] : "Pad axis ?"); return;
    }
    snprintf(buf, n, "-");
}

static int stick_dz(int v, float dz) {                   /* a radial-ish dead zone per axis, rescaled so the edge is still full tilt */
    int d = (int)(dz * 32767.0f);
    if (abs(v) <= d) return 0;
    double t = (double)(abs(v) - d) / (double)(32767 - d);
    return (int)(t * 32767.0) * (v < 0 ? -1 : 1);
}

static int getenv_classic(void) {                       /* SPLAT_MOUSE_FEEL=classic|direct overrides the profile (A/B tests) */
    static int v = -1;
    if (v < 0) { const char *e = getenv("SPLAT_MOUSE_FEEL"); v = e && !_stricmp(e, "classic") ? 1 : 0; }
    return v;
}
static DWORD WINAPI input_thread(void *arg) {
    (void)arg;
    int sdl = sdl_load();
    void *pad = NULL; int tick = 0;
    InputProfile P; input_profile_get(&P);
    rt_log("hid", "input: SDL3 gamepads %s; keyboard + mouse while focused", sdl ? "on" : "unavailable (SDL3.dll missing)");
    printf("input: SDL3 gamepads %s, keyboard + mouse; bindings: Esc > Input (profiles in %s)\n", sdl ? "on" : "off", input_profile_dir());
    LARGE_INTEGER fq, last; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&last);
    double rs_x = 0, rs_y = 0;                           /* mouse as right stick: smoothed tilt */
    int guide_prev = 0, f2_prev = 0, look = 1, was_in = 0;
    for (;; Sleep(4), tick++) {
        if (tick % 25 == 0) input_profile_get(&P);       /* ~10 times a second: the menu's edits */
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        double dt = (double)(now.QuadPart - last.QuadPart) / (double)fq.QuadPart; last = now;
        if (dt <= 0 || dt > 0.1) dt = 0.004;
        int lx = 0, ly = 0, rx = 0, ry = 0;
        if (sdl) {
            S.pump(); S.flush(0, 0xFFFFFFFFu); S.update();
            if (pad && !S.conn(pad)) { pad = NULL; InterlockedExchange(&g_pad_on, 0); }
            if (!pad && tick % 250 == 0) {                 /* look for a pad once a second */
                int n = 0; uint32_t *ids = S.get(&n);
                if (ids && n > 0) {
                    pad = S.open(ids[0]);
                    if (pad) { InterlockedExchange(&g_pad_type, S.type ? S.type(pad) : 0); const char *nm = S.name ? S.name(pad) : NULL; snprintf(g_pad_name, sizeof g_pad_name, "%s", nm ? nm : "Gamepad");
                               InterlockedExchange(&g_pad_on, 1); printf("input: gamepad \"%s\"\n", g_pad_name); rt_log("hid", "gamepad \"%s\"", g_pad_name); }
                }
                if (ids) S.free(ids);
            }
        }
        for (int i = 0; i < PAD_NBTN; i++) InterlockedExchange(&g_pad_btn[i], pad ? S.button(pad, i) != 0 : 0);
        for (int a = 0; a < PAD_NAXIS; a++) InterlockedExchange(&g_pad_axis[a], pad ? (LONG)S.axis(pad, a) : 0);
        {   int g = g_pad_btn[PAD_GUIDE];                  /* the pad's Guide / Home button opens and closes the options menu */
            if (g && !guide_prev) menu_request_toggle();
            guide_prev = g; }
        if (pad && P.pad_sticks) {
            int a[4] = {(int)g_pad_axis[0], -(int)g_pad_axis[1], (int)g_pad_axis[2], -(int)g_pad_axis[3]};      /* SDL y grows down */
            if (P.invert_ly) a[1] = -a[1];
            if (P.invert_ry) a[3] = -a[3];
            for (int i = 0; i < 4; i++) a[i] = stick_dz(a[i] == -32768 ? -32767 : a[i], P.deadzone);
            if (P.swap_sticks) { lx = a[2]; ly = a[3]; rx = a[0]; ry = a[1]; } else { lx = a[0]; ly = a[1]; rx = a[2]; ry = a[3]; }
        }
        cap_tick();
        uint64_t b = 0; int any = 0;
        int dirv[8] = {0};
        for (int t = 0; t < IM_NTARGET; t++) {
            int v = 0;
            for (int i = 0; i < IM_NBIND; i++) { int x = src_value(P.bind[t][i]); if (x > v) v = x; }
            if (v > 16000) any = 1;
            if (t < 16) { if (v > 16000) b |= 1ull << k_target_bit[t]; }
            else dirv[t - 16] = v;
        }
        lx += dirv[IM_LRIGHT - 16] - dirv[IM_LLEFT - 16]; ly += dirv[IM_LUP - 16] - dirv[IM_LDOWN - 16];
        rx += dirv[IM_RRIGHT - 16] - dirv[IM_RLEFT - 16]; ry += dirv[IM_RUP - 16] - dirv[IM_RDOWN - 16];
        /* the mouse: held at the window's centre while mouse look is on, the window has the focus and the menu is closed */
        int f2 = focused() && key(VK_F2);
        if (f2 && !f2_prev) { look = !look; printf("input: mouse look %s (F2)\n", look ? "on" : "off"); fflush(stdout); was_in = 0; }
        f2_prev = f2;
        {   static int f3;                                  /* F3: pass log + window/offscreen shot of the frame after next (nvn_vk_draw.c, SPLAT_PASSLOG) */
#ifdef RECOMP_RELEASE
            int f3now = 0;                                  /* release build: no debug keys (RELEASE_PLAN.md) */
#else
            int f3now = focused() && key(VK_F3);
#endif
            if (f3now && !f3) { void splat_passlog_request(void); splat_passlog_request(); }
            f3 = f3now; }
        double mdx = 0, mdy = 0;
        HWND w = GetForegroundWindow(); RECT rc; POINT cp, ctr;
        int captured = look && P.mouse_mode != MOUSE_OFF && !menu_is_open() && focused() && w && !IsIconic(w) && GetClientRect(w, &rc) && rc.right > 0 && GetCursorPos(&cp);
        if (captured) {
            ctr.x = rc.right / 2; ctr.y = rc.bottom / 2; ClientToScreen(w, &ctr);
            if (was_in) { mdx = cp.x - ctr.x; mdy = cp.y - ctr.y; }
            SetCursorPos(ctr.x, ctr.y);
            was_in = 1;
        } else was_in = 0;
        InterlockedExchange(&g_mouse_captured, captured);
        {   int direct = P.mouse_feel == MOUSE_FEEL_DIRECT && !getenv_classic();
            float sx = P.invert_x ? -1.0f : 1.0f, sy = P.invert_y ? -1.0f : 1.0f;
            if (P.mouse_mode == MOUSE_MOTION) { g_raw_kx = sx * P.sens_x / 4000.0f; g_raw_ky = sy * P.sens_y / 4000.0f; }
            else { g_raw_kx = sx; g_raw_ky = sy; }
            InterlockedExchange(&g_raw_mode, P.mouse_mode);
            InterlockedExchange(&g_raw_on, direct && captured && !menu_input_blocked() && P.mouse_mode != MOUSE_OFF);
            if (direct) {                               /* the cursor only stays held at the centre; motion comes from WM_INPUT */
                double ax = (double)InterlockedExchange64(&g_raw_acc[0], 0), ay = (double)InterlockedExchange64(&g_raw_acc[1], 0);
                mdx = P.mouse_mode == MOUSE_RSTICK ? ax * g_raw_kx : 0; mdy = P.mouse_mode == MOUSE_RSTICK ? ay * g_raw_ky : 0;
                if (P.mouse_mode == MOUSE_RSTICK) { if (P.invert_x) mdx = -mdx; if (P.invert_y) mdy = -mdy; }      /* undone below */
            } }
        if (P.invert_x) mdx = -mdx;
        if (P.invert_y) mdy = -mdy;
        if (P.mouse_mode == MOUSE_MOTION && (mdx || mdy) && !menu_input_blocked() && (P.mouse_feel == MOUSE_FEEL_CLASSIC || getenv_classic()))
            hid_add_gyro(-mdx * P.sens_x / 4000.0, -mdy * P.sens_y / 4000.0);      /* revolutions: yaw, pitch */
        if (P.mouse_mode == MOUSE_RSTICK) {
            double tx = mdx / dt * P.sens_x / 1500.0, ty = -mdy / dt * P.sens_y / 1500.0;      /* px/s -> tilt (1 = full) */
            double k = dt / (dt + 0.03);                     /* ~30 ms smoothing */
            rs_x += (tx - rs_x) * k; rs_y += (ty - rs_y) * k;
            rx += (int)(rs_x * 32767.0); ry += (int)(rs_y * 32767.0);
        } else rs_x = rs_y = 0;
        {   static int rst = -99999; if (rst == -99999) rst = getenv("SPLAT_RSTICK_TEST") ? atoi(getenv("SPLAT_RSTICK_TEST")) : 0;
            rx += rst; }                                 /* TEST: hold the right stick (-32767..32767), a positive control for camera tests */
        lx = clampi(lx); ly = clampi(ly); rx = clampi(rx); ry = clampi(ry);
        /* stick direction bits, as the console sets them (half deflection) */
        if (lx < -16384) b |= 1ull << B_LSL; if (lx > 16384) b |= 1ull << B_LSR; if (ly > 16384) b |= 1ull << B_LSU; if (ly < -16384) b |= 1ull << B_LSD;
        if (rx < -16384) b |= 1ull << B_RSL; if (rx > 16384) b |= 1ull << B_RSR; if (ry > 16384) b |= 1ull << B_RSU; if (ry < -16384) b |= 1ull << B_RSD;
        {   /* 2026-12-05, hold G = fast-forward dialogue (user: replaying a long talk to re-test was a hassle): A pressed and released
             * in turn, 32 ms each (~15 presses a second; each state lasts at least one frame even at 30 fps). Not a real skip: the
             * game's event flow runs as normal, so story flags and saves stay as they would be. Choices get their default (A). */
            static int ff_said;
            if (focused() && key('G') && !menu_is_open()) {
                if (!ff_said) { ff_said = 1; printf("input: fast-forward (G held): A pressed repeatedly\n"); fflush(stdout); }
                if ((tick / 8) & 1) b |= 1ull << k_target_bit[IM_A]; else b &= ~(1ull << k_target_bit[IM_A]);
                any = 1;
            } }
        InterlockedExchange64(&g_live_buttons, (LONG64)b);
        InterlockedExchange(&g_live_sticks[0], lx); InterlockedExchange(&g_live_sticks[1], ly);
        InterlockedExchange(&g_live_sticks[2], rx); InterlockedExchange(&g_live_sticks[3], ry);
        InterlockedExchange(&g_any_down, any || abs(lx) > 16000 || abs(ly) > 16000 || abs(rx) > 16000 || abs(ry) > 16000);
        if (menu_input_blocked()) hid_set_pad(0, 0, 0, 0, 0);
        else hid_set_pad(b, lx, ly, rx, ry);
    }
    return 0;
}

void input_host_start(void) {
    static LONG started;
    if (InterlockedExchange(&started, 1)) return;
    HANDLE h = CreateThread(NULL, 0, input_thread, NULL, 0, NULL);
    if (h) CloseHandle(h);
}
