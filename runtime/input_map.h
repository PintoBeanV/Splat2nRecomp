/* SPDX-License-Identifier: GPL-3.0-or-later
 * Input bindings and profiles (input_host.c), read by the input thread and edited by the options menu (menu.cpp, Input
 * page). Game-agnostic: the targets are the controls of a Switch Pro Controller; the game may name what each does
 * (input_game_hint, games/<game>/). Profiles: <exe folder>\..\config\input\<name>.ini, the active one in active.txt. */
#ifndef INPUT_MAP_H
#define INPUT_MAP_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { IM_A, IM_B, IM_X, IM_Y, IM_L, IM_R, IM_ZL, IM_ZR, IM_PLUS, IM_MINUS, IM_DUP, IM_DDOWN, IM_DLEFT, IM_DRIGHT, IM_LS, IM_RS,
       IM_LUP, IM_LDOWN, IM_LLEFT, IM_LRIGHT, IM_RUP, IM_RDOWN, IM_RLEFT, IM_RRIGHT, IM_NTARGET };
#define IM_NBIND 3                       /* bindings per control */

enum { SRC_NONE, SRC_KEY, SRC_MOUSE, SRC_PADBTN, SRC_PADAXIS };
enum { MS_LEFT, MS_RIGHT, MS_MIDDLE, MS_X1, MS_X2, MS_WHEEL_UP, MS_WHEEL_DOWN, MS_N };
typedef struct { uint8_t kind; uint8_t pad_; int16_t code; } ImSrc;      /* KEY: virtual key; MOUSE: MS_*; PADBTN: SDL button;
                                                                          * PADAXIS: SDL axis * 2 + (1 = negative direction) */
enum { MOUSE_OFF, MOUSE_MOTION, MOUSE_RSTICK };
enum { MOUSE_FEEL_DIRECT, MOUSE_FEEL_CLASSIC };     /* M004: raw mouse counts at once / the Windows cursor polled (until 2026-11-29) */
typedef struct {
    ImSrc bind[IM_NTARGET][IM_NBIND];
    int mouse_mode;                      /* MOUSE_MOTION: the controller's motion sensor (gyro aiming); MOUSE_RSTICK: the right stick */
    float sens_x, sens_y;                /* 1.0: motion 4000 px per turn; right stick: 1500 px/s = full tilt */
    int invert_x, invert_y;
    int pad_sticks;                      /* a gamepad's sticks drive the Switch sticks (analog) */
    int swap_sticks;
    float deadzone;                      /* gamepad sticks, 0 .. 0.5 of full tilt */
    int invert_ly, invert_ry;            /* gamepad stick Y */
    int mouse_feel;                      /* MOUSE_FEEL_*: how mouse motion is read (Controls page) */
} InputProfile;

/* any thread */
void input_profile_get(InputProfile *out);
void input_profile_set(const InputProfile *p);          /* applied at once and saved to the active profile's file */
void input_profile_defaults(InputProfile *out);
int  input_profile_count(void);
const char *input_profile_name(int i);                  /* valid until the list changes */
int  input_profile_active(void);                        /* index */
int  input_profile_select(int i);
int  input_profile_create(const char *name, int copy_current);      /* 1 = made and selected; 0 = bad or taken name */
int  input_profile_rename(const char *name);
int  input_profile_delete(void);                        /* the active one; the last profile is never deleted */
const char *input_profile_dir(void);

/* "press the key / button for ..." (the input thread watches every device; Esc and F1 are never taken) */
void input_capture_begin(void);
int  input_capture_poll(ImSrc *out);                    /* 1 = got one (capture ends), 0 = still waiting */
void input_capture_cancel(void);
int  input_capture_active(void);

/* live state for the menu (highlights) */
int  input_src_down(ImSrc s);
uint64_t input_live_buttons(void);                      /* Switch buttons as sent (nn::hid bits) before the menu holds them */
void input_live_sticks(int out[4]);                     /* lx ly rx ry, -32767 .. 32767 */
int  input_any_down(void);                              /* anything bound is held (the menu keeps the game's input held until all are released) */
void input_mouse_raw(long dx, long dy);                 /* window thread: WM_INPUT relative mouse counts (Direct feel) */
void input_mouse_wheel(int delta);                      /* window thread: WM_MOUSEWHEEL */
int  input_mouse_captured(void);                        /* the cursor is held by mouse look (display.c hides it) */
void input_src_name(ImSrc s, char *buf, int n);
const char *input_target_name(int t);
const char *input_game_hint(int t);                     /* games/<game>/: what the control does in the game, or NULL */
int  input_gamepad_name(char *buf, int n);              /* 1 = a gamepad is connected */

#ifdef __cplusplus
}
#endif
#endif
