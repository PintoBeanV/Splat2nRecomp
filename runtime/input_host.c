/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host input -> nn::hid Pro Controller (hid_set_pad in hle_hid.c). Game-agnostic.
 * One thread polls at ~250 Hz: the first SDL3 gamepad (SDL3.dll loaded at run time, gamepad subsystem only, no window)
 * plus keyboard and mouse buttons (GetAsyncKeyState, only while a window of this process has the focus). Both are ORed.
 *
 * Gamepad: positional, like a Switch pad (right face button = A, bottom = B, top = X, left = Y);
 *          SPLAT_PAD_LABELS=1 maps by Xbox labels instead (Xbox A = A, Xbox B = B, X = X, Y = Y).
 *          LB/RB = L/R, LT/RT = ZL/ZR, Start = Plus, Back = Minus, sticks + clicks, d-pad.
 * Keyboard: WASD left stick, arrow keys right stick, Space = B, Enter = A, Shift = ZL, mouse left or K = ZR,
 *          mouse right or J = ZL, E = R, Q = L, F = Y, Tab = X, Esc = Plus, Backspace = Minus, 1-4 = d-pad up/right/down/left,
 *          C = left stick click, V = right stick click.
 * Mouse movement = gyro (motion controls) while the window has the focus; F2 toggles it; SPLAT_MOUSE_SENS (1.0 = 4000 px
 * per turn), SPLAT_MOUSE_INVERT_Y=1, SPLAT_MOUSE_GYRO=0 = off. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "hostrt.h"

void hid_set_pad(uint64_t buttons, int lx, int ly, int rx, int ry);
void hid_add_gyro_px(int dx, int dy);

enum { B_A = 0, B_B, B_X, B_Y, B_LS, B_RS, B_L, B_R, B_ZL, B_ZR, B_PLUS, B_MINUS, B_LEFT, B_UP, B_RIGHT, B_DOWN,
       B_LSL, B_LSU, B_LSR, B_LSD, B_RSL, B_RSU, B_RSR, B_RSD };      /* nn::hid::NpadButton bits */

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
                PFN_GetButton button; PFN_Free free; PFN_Init init; PFN_SetHint hint; PFN_Flush flush; PFN_Name name; PFN_Void close_unused; } S;

static int sdl_load(void) {
    HMODULE m = LoadLibraryA("SDL3.dll");
    if (!m) return 0;
#define GP(f, n) (*(FARPROC *)&S.f = GetProcAddress(m, n))
    GP(get, "SDL_GetGamepads"); GP(open, "SDL_OpenGamepad"); GP(conn, "SDL_GamepadConnected"); GP(update, "SDL_UpdateGamepads");
    GP(pump, "SDL_PumpEvents"); GP(axis, "SDL_GetGamepadAxis"); GP(button, "SDL_GetGamepadButton"); GP(free, "SDL_free");
    GP(init, "SDL_Init"); GP(hint, "SDL_SetHint"); GP(flush, "SDL_FlushEvents"); GP(name, "SDL_GetGamepadName");
#undef GP
    if (!S.get || !S.open || !S.conn || !S.update || !S.pump || !S.axis || !S.button || !S.free || !S.init || !S.flush) return 0;
    if (S.hint) { S.hint("SDL_NO_SIGNAL_HANDLERS", "1"); S.hint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1"); }
    return S.init(0x2000u /* SDL_INIT_GAMEPAD */) != 0;
}

static int focused(void) {
    HWND w = GetForegroundWindow(); DWORD pid = 0;
    if (w) GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}
static int key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
static int clampi(int v) { return v < -32767 ? -32767 : v > 32767 ? 32767 : v; }
static int dz(int v) { return abs(v) < 4000 ? 0 : v; }      /* small dead zone; the game has its own */

static DWORD WINAPI input_thread(void *arg) {
    (void)arg;
    int sdl = sdl_load(), labels = getenv("SPLAT_PAD_LABELS") && atoi(getenv("SPLAT_PAD_LABELS"));
    void *pad = NULL; int tick = 0;
    rt_log("hid", "input: SDL3 gamepads %s; keyboard + mouse while focused", sdl ? "on" : "unavailable (SDL3.dll missing)");
    printf("input: SDL3 gamepads %s, keyboard + mouse (see runtime/input_host.c for the keys)\n", sdl ? "on" : "off");
    for (;; Sleep(4), tick++) {
        uint64_t b = 0; int lx = 0, ly = 0, rx = 0, ry = 0;
        if (sdl) {
            S.pump(); S.flush(0, 0xFFFFFFFFu); S.update();
            if (pad && !S.conn(pad)) pad = NULL;
            if (!pad && tick % 250 == 0) {      /* look for a pad once a second */
                int n = 0; uint32_t *ids = S.get(&n);
                if (ids && n > 0) { pad = S.open(ids[0]); if (pad) { const char *nm = S.name ? S.name(pad) : NULL; printf("input: gamepad \"%s\"\n", nm ? nm : "?"); rt_log("hid", "gamepad \"%s\"", nm ? nm : "?"); } }
                if (ids) S.free(ids);
            }
            if (pad) {
                static const int pos[4] = {B_B, B_A, B_Y, B_X}, lab[4] = {B_A, B_B, B_X, B_Y};      /* SDL south, east, west, north */
                for (int i = 0; i < 4; i++) if (S.button(pad, i)) b |= 1ull << (labels ? lab[i] : pos[i]);
                static const int rest[11][2] = {{4, B_MINUS}, {6, B_PLUS}, {7, B_LS}, {8, B_RS}, {9, B_L}, {10, B_R}, {11, B_UP}, {12, B_DOWN}, {13, B_LEFT}, {14, B_RIGHT}, {5, B_PLUS}};
                for (int i = 0; i < 11; i++) if (S.button(pad, rest[i][0])) b |= 1ull << rest[i][1];
                if (S.axis(pad, 4) > 12000) b |= 1ull << B_ZL;
                if (S.axis(pad, 5) > 12000) b |= 1ull << B_ZR;
                lx = dz(S.axis(pad, 0)); ly = -dz(S.axis(pad, 1)); rx = dz(S.axis(pad, 2)); ry = -dz(S.axis(pad, 3));   /* SDL y grows down */
            }
        }
        {   /* mouse as gyro while focused: the cursor is held at the window's centre and its movement turns the
             * controller (hle_hid.c six_states). F2 turns it off / on (to get the cursor back) */
            static int look = -1, f2, was_in;
            if (look < 0) look = !(getenv("SPLAT_MOUSE_GYRO") && !atoi(getenv("SPLAT_MOUSE_GYRO")));
            int f2now = focused() && key(VK_F2);
            if (f2now && !f2) { look = !look; printf("input: mouse look %s (F2)\n", look ? "on" : "off"); fflush(stdout); was_in = 0; }
            f2 = f2now;
            {   static int f3;      /* F3: pass log + window/offscreen shot of the frame after next (nvn_vk_draw.c, SPLAT_PASSLOG) */
                int f3now = focused() && key(VK_F3);
                if (f3now && !f3) { void splat_passlog_request(void); splat_passlog_request(); }
                f3 = f3now;
            }
            HWND w = GetForegroundWindow();
            RECT rc; POINT cp, ctr;
            if (look && focused() && w && !IsIconic(w) && GetClientRect(w, &rc) && rc.right > 0 && GetCursorPos(&cp)) {
                ctr.x = rc.right / 2; ctr.y = rc.bottom / 2; ClientToScreen(w, &ctr);
                if (was_in) hid_add_gyro_px(cp.x - ctr.x, cp.y - ctr.y);
                SetCursorPos(ctr.x, ctr.y);
                was_in = 1;
            } else was_in = 0;
        }
        if (focused()) {
            static const int km[][2] = {{VK_RETURN, B_A}, {VK_SPACE, B_B}, {VK_TAB, B_X}, {'F', B_Y}, {'Q', B_L}, {'E', B_R}, {VK_SHIFT, B_ZL},
                                        {'J', B_ZL}, {VK_RBUTTON, B_ZL}, {'K', B_ZR}, {VK_LBUTTON, B_ZR}, {VK_ESCAPE, B_PLUS}, {VK_BACK, B_MINUS},
                                        {'1', B_UP}, {'2', B_RIGHT}, {'3', B_DOWN}, {'4', B_LEFT}, {'C', B_LS}, {'V', B_RS}};
            for (size_t i = 0; i < sizeof km / sizeof km[0]; i++) if (key(km[i][0])) b |= 1ull << km[i][1];
            lx += (key('D') - key('A')) * 32767; ly += (key('W') - key('S')) * 32767;
            rx += (key(VK_RIGHT) - key(VK_LEFT)) * 32767; ry += (key(VK_UP) - key(VK_DOWN)) * 32767;
        }
        lx = clampi(lx); ly = clampi(ly); rx = clampi(rx); ry = clampi(ry);
        /* stick direction bits, as the console sets them (half deflection) */
        if (lx < -16384) b |= 1ull << B_LSL; if (lx > 16384) b |= 1ull << B_LSR; if (ly > 16384) b |= 1ull << B_LSU; if (ly < -16384) b |= 1ull << B_LSD;
        if (rx < -16384) b |= 1ull << B_RSL; if (rx > 16384) b |= 1ull << B_RSR; if (ry > 16384) b |= 1ull << B_RSU; if (ry < -16384) b |= 1ull << B_RSD;
        hid_set_pad(b, lx, ly, rx, ry);
    }
    return 0;
}

void input_host_start(void) {
    static LONG started;
    if (InterlockedExchange(&started, 1)) return;
    HANDLE h = CreateThread(NULL, 0, input_thread, NULL, 0, NULL);
    if (h) CloseHandle(h);
}
