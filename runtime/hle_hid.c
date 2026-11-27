/* SPDX-License-Identifier: GPL-3.0-or-later
 * nn::hid state (game-agnostic): one Pro Controller (NpadStyleFullKey) connected as Npad No.1 (id 0), at rest.
 * Struct layouts: open-ead nnheaders hid.h. NpadBaseState (0x28): +0 u64 samplingNumber, +8 u64 buttons,
 * +0x10 stick L {s32 x, y}, +0x18 stick R, +0x20 u32 attributes (bit 0 IsConnected, 1 IsWired).
 * DebugPadState 0x20, MouseState 0x28, KeyboardState 0x30 (u64, u32 modifiers, u32 pad, 256-bit keys).
 * ControllerSupportResultInfo: +0 s8 playerCount, +4 s32 selectedId, +8 s32 result.
 * Buttons and sticks come from input_host.c (SDL3 gamepad + keyboard/mouse) through hid_set_pad(). Motion: at rest. */
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <windows.h>
#include "hostrt.h"

#define A0 (c->x[0])
#define A1 (c->x[1])
#define A2 (c->x[2])
#define A3 (c->x[3])
#define RET(v) (c->x[0] = (uint64_t)(v))

#define NPAD_NO1 0u
#define STYLE_FULLKEY 1u
#define ATTR_CONNECTED_WIRED 3u

static volatile LONG64 g_sampling;
static volatile uint64_t g_buttons;              /* set by the input layer (input_host.c) */
static volatile int32_t g_stick[4];
void hid_set_pad(uint64_t buttons, int lx, int ly, int rx, int ry) {
    g_buttons = buttons; g_stick[0] = lx; g_stick[1] = ly; g_stick[2] = rx; g_stick[3] = ry;
}

static void nop(Ctx *c) { (void)c; }
static void style_set(Ctx *c) { RET(rd32(A0) == NPAD_NO1 ? STYLE_FULLKEY : 0); }      /* GetNpadStyleSet(const NpadIdType &) */
static void npad_states(Ctx *c, int fullkey) {   /* GetNpadStates(State *out, int count, const NpadIdType &id), newest first */
    int n = (int)A1;
    int on = fullkey && rd32(A2) == NPAD_NO1;
    int64_t s = InterlockedIncrement64(&g_sampling);
    for (int i = 0; i < n; i++) {
        uint64_t p = A0 + (uint64_t)i * 0x28;
        memset((void *)(uintptr_t)p, 0, 0x28);
        wr64(p, (uint64_t)(s - i > 0 ? s - i : 0));
        if (on) {
            uint64_t btn = g_buttons;
            static int autopress = -1;                    /* SPLAT_AUTOPRESS=1: test aid, A held 0.2 s every 2 s; =<ms>: that period */
            if (autopress < 0) { const char *e = getenv("SPLAT_AUTOPRESS"); autopress = e ? atoi(e) : 0; if (autopress == 1) autopress = 2000; if (autopress && autopress < 400) autopress = 400; }
            /* SPLAT_AUTOPRESS_SEQ=Right,A (2026-11-26): each period presses the next button of the list, round and round
             * (default A only). Right then A says "yes" to "Are you totally cool with this?" (A alone answers no = loop).
             * Names: A B X Y L R ZL ZR Plus Minus Left Up Right Down (nn::hid bits) */
            static uint64_t seq[16]; static int nseq = -1;
            if (nseq < 0) {
                static const char *nm[16] = {"A", "B", "X", "Y", "LS", "RS", "L", "R", "ZL", "ZR", "Plus", "Minus", "Left", "Up", "Right", "Down"};
                const char *e = getenv("SPLAT_AUTOPRESS_SEQ"); nseq = 0;
                while (e && *e && nseq < 16) {
                    char w[16]; int k = 0; while (*e && *e != ',' && k < 15) w[k++] = *e++; w[k] = 0; if (*e == ',') e++;
                    for (int b = 0; b < 16; b++) if (!_stricmp(w, nm[b])) { seq[nseq++] = 1ull << b; break; }
                }
                if (!nseq) seq[nseq++] = 1;
            }
            /* 2026-11-26: counted in the game's reads, not only in time: a press is held for at least 3 reads and 200 ms,
             * then released for at least 3 reads and the rest of the period (at ~1 fps during a shader rebuild, a 200 ms
             * time window was missed by most reads: the run stuck at skin colour) */
            if (autopress) {      /* the state advances once per GetNpadStates call (i == 0); every history entry gets it */
                static uint64_t next_t, press_t, cur; static int held, rel = 3, idx;
                if (i == 0) {
                    uint64_t t = GetTickCount64();
                    if (!held && rel >= 3 && t >= next_t) { held = 1; press_t = t; }
                    if (held) {
                        cur = seq[idx % nseq];
                        if (++held > 3 && t - press_t >= 200) { held = 0; rel = 0; idx++; next_t = press_t + (uint64_t)autopress; }
                    } else { cur = 0; rel++; }
                }
                btn |= cur;
            }
            wr64(p + 8, btn);
            for (int k = 0; k < 4; k++) wr32(p + 0x10 + 4 * k, (uint32_t)g_stick[k]);
            wr32(p + 0x20, ATTR_CONNECTED_WIRED);
        }
    }
}
static void st_fullkey(Ctx *c) { npad_states(c, 1); }
static void st_other(Ctx *c) { npad_states(c, 0); }
static void debugpad(Ctx *c) { memset((void *)(uintptr_t)A0, 0, 0x20); wr64(A0, (uint64_t)g_sampling); }   /* not connected */
static void mouse(Ctx *c) {                      /* GetMouseStates(MouseState *out, int count) -> int written */
    int n = (int)A1 > 0 ? 1 : 0;
    if (n) { memset((void *)(uintptr_t)A0, 0, 0x28); wr64(A0, (uint64_t)g_sampling); }
    RET(n);
}
static void keyboard(Ctx *c) { memset((void *)(uintptr_t)A0, 0, 0x30); wr64(A0, (uint64_t)g_sampling); }
static void controller_support(Ctx *c) {         /* the applet: player 1 is already there */
    wr8(A0, 1); wr32(A0 + 4, NPAD_NO1); wr32(A0 + 8, 0);
    RET(0);
}
/* Get{Vibration,SixAxisSensor}DeviceHandles(Handle *out, int count, const NpadIdType &id, NpadStyleSet style) -> int:
 * 4-byte handles {u8 typeValue (style), u8 playerNumber, u8 deviceIdx, u8 pad}; Pro Controller: 2 vibration (L/R), 1 six-axis */
static void dev_handles(Ctx *c, int have) {
    int n = (int)A1 < have ? (int)A1 : have;
    uint32_t id = rd32(A2);
    for (int i = 0; i < n; i++) { wr8(A0 + 4 * i, 3); wr8(A0 + 4 * i + 1, (uint8_t)id); wr8(A0 + 4 * i + 2, (uint8_t)i); wr8(A0 + 4 * i + 3, 0); }
    RET(n < 0 ? 0 : n);
}
/* GetSixAxisSensorStates(SixAxisSensorState *out, int count, const Handle &) -> int. State 0x60: +0 deltaTime, +8 sampling,
 * +0x10 acc[3], +0x1c angVel[3], +0x28 angle[3], +0x34 direction 3x3, +0x58 attributes. At rest, flat: gravity -1 g on z. */
/* Mouse as gyro (input_host.c adds pixels): yaw about the controller's z axis, pitch about x, in revolutions; the state
 * carries the angular velocity of the interval since the last call, the summed angle, the rotated axes and gravity. */
static volatile LONG g_gyro_px[2];
static SRWLOCK g_gyro_lock = SRWLOCK_INIT;
void hid_add_gyro_px(int dx, int dy) { InterlockedAdd(&g_gyro_px[0], dx); InterlockedAdd(&g_gyro_px[1], dy); }
static void wrf(uint64_t a, float f) { uint32_t u; memcpy(&u, &f, 4); wr32(a, u); }
static void six_states(Ctx *c) {
    static double yaw, pitch, sens = -1, inv = 1;      /* revolutions */
    static LARGE_INTEGER last, fq;
    int n = (int)A1 > 0 ? 1 : 0;
    if (n) {
        AcquireSRWLockExclusive(&g_gyro_lock);
        if (sens < 0) {
            const char *e = getenv("SPLAT_MOUSE_SENS"); sens = (e ? atof(e) : 1.0) / 4000.0;      /* 4000 px = one turn */
            inv = getenv("SPLAT_MOUSE_INVERT_Y") && atoi(getenv("SPLAT_MOUSE_INVERT_Y")) ? -1 : 1;
            QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&last);
        }
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        double dt = (double)(now.QuadPart - last.QuadPart) / (double)fq.QuadPart;
        last = now;
        if (dt < 0.001) dt = 0.001;
        if (dt > 0.1) dt = 0.1;
        LONG dx = InterlockedExchange(&g_gyro_px[0], 0), dy = InterlockedExchange(&g_gyro_px[1], 0);
        double dyaw = -dx * sens, dpitch = -dy * sens * inv;
        yaw += dyaw; pitch += dpitch;
        if (pitch > 0.24) pitch = 0.24; if (pitch < -0.24) pitch = -0.24;
        double ty = yaw * 6.283185307179586, tp = pitch * 6.283185307179586;
        double cy = cos(ty), sy = sin(ty), cp = cos(tp), sp = sin(tp);
        /* R = Rz(yaw) * Rx(pitch), rows = the controller's x, y, z axes in the world */
        double R[3][3] = {{cy, -sy * cp, sy * sp}, {sy, cy * cp, -cy * sp}, {0, sp, cp}};
        memset((void *)(uintptr_t)A0, 0, 0x60);
        wr64(A0, (uint64_t)(dt * 1e9)); wr64(A0 + 8, (uint64_t)InterlockedIncrement64(&g_sampling));
        for (int k = 0; k < 3; k++) wrf(A0 + 0x10 + 4 * k, (float)-R[2][k]);          /* gravity (0,0,-1) in controller axes */
        wrf(A0 + 0x1c, (float)(dpitch / dt)); wrf(A0 + 0x20, 0.0f); wrf(A0 + 0x24, (float)(dyaw / dt));
        wrf(A0 + 0x28, (float)pitch); wrf(A0 + 0x2c, 0.0f); wrf(A0 + 0x30, (float)yaw);
        for (int r = 0; r < 3; r++) for (int k = 0; k < 3; k++) wrf(A0 + 0x34 + 16 * r + 4 * k, (float)R[k][r]);
        wr32(A0 + 0x58, 1);
        ReleaseSRWLockExclusive(&g_gyro_lock);
    }
    RET(n);
}
static void vib_handles(Ctx *c) { dev_handles(c, 2); }
static void six_handles(Ctx *c) { dev_handles(c, 1); }
static void joy_assignment(Ctx *c) { RET(1); }   /* GetNpadJoyAssignment: Dual */

#define H(s) "_ZN2nn3hid" s
static const ImportDef defs[] = {
    {H("15GetNpadStyleSetERKj"), style_set},
    {H("13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj"), st_fullkey},
    {H("13GetNpadStatesEPNS0_17NpadHandheldStateEiRKj"), st_other},
    {H("13GetNpadStatesEPNS0_16NpadJoyDualStateEiRKj"), st_other},
    {H("13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj"), st_other},
    {H("13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj"), st_other},
    {H("16GetDebugPadStateEPNS0_13DebugPadStateE"), debugpad},
    {H("14GetMouseStatesEPNS0_10MouseStateEi"), mouse},
    {H("16GetKeyboardStateEPNS0_13KeyboardStateE"), keyboard},
    {H("21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE"), controller_support},
    {H("20GetNpadJoyAssignmentERKj"), joy_assignment},
    {H("22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE"), six_states},
    {H("25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE"), nop}, {H("18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE"), nop},
    {H("17StopSixAxisSensorERKNS0_19SixAxisSensorHandleE"), nop},
    {H("25SetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleERKNS0_22GyroscopeZeroDriftModeE"), nop},
    {H("25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE"), vib_handles},
    {H("23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE"), six_handles},
    {H("14DisconnectNpadERKj"), nop}, {H("18SwapNpadAssignmentERKjS2_"), nop},
    {H("23MergeSingleJoyAsDualJoyERKjS2_"), nop}, {H("28SetNpadJoyAssignmentModeDualERKj"), nop},
    {H("30SetNpadJoyAssignmentModeSingleERKj"), nop}, {H("30SetNpadJoyAssignmentModeSingleERKjNS0_17NpadJoyDeviceTypeE"), nop},
    {H("26EnableUsbFullKeyControllerEb"), nop},
};
void input_host_start(void);
void hle_hid_register(void) { register_imports(defs, (int)(sizeof defs / sizeof defs[0])); input_host_start(); }
