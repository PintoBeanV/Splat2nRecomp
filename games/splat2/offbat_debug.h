/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp offline battles: bot debug window (offbat_debug.c). The game thread copies what each bot knows and does into
 * g_obd every frame (offline_battle.c); the window thread only draws that copy, never the game's own objects. */
#pragma once
#include <stdint.h>

#define OBD_MAX 8
#define OBD_MODES 10      /* the brain's modes (M_PAINT .. M_RETREAT) + "fighting" */
typedef struct {
    int valid, local, team, mode, fighting, enemy, stuck, no_prog, npath, ntrail;
    float p[3], f[3], goal[3], path[8][3], trail[16][3], ink;
    uint32_t btn;
    long long frames, mode_frames[OBD_MODES], escapes, retreats, climbs;
    int blk_run; long long blk_frames, brain_frames;
    long long reroutes, nolos, nearm, mid, unstick, subs;      /* near: a teammate within 60; mid: in the middle third of the map */
    int down; long long deaths, down_frames, regoals;      /* down = splatted (or intro / end) */      /* blocked: pushes the stick, hardly moves */
} ObDbg;

extern ObDbg g_obd[OBD_MAX];
extern int g_obd_n;
extern long long g_obd_frame;
extern volatile int g_obd_follow;      /* the bot the game camera follows (index into g_obd), -1 = none */

float offbat_pm_get(int team, int i, int j);      /* paint map cell 0..1 (64 x 64 cells of 32 units, centred) */
void offbat_debug_start(void);                    /* opens the window (its own thread); once */
