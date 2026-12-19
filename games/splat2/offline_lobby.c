/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2PC: the Deca Tower's lobby offline (OFFLINE_BATTLES_PLAN.md Phase 5, user 2026-12-19: the REAL lobby menus
 * without connecting). Research stage: switches that make the game's network manager answer "connected" / "logged in",
 * and a log of the lobby's state machines, to see how far the real lobby gets with no server. Never online: the
 * runtime has no sockets (unimplemented imports do nothing), so nothing can leave the PC whatever the game tries.
 *
 * Found by reading the game (5.5.2):
 *  - The network manager [[0x7102cff338] + 0x458] is the current "network mode" object (+0x18 mode: 0 Internet,
 *    2 LAN, ...); its virtuals: +0x28 busy (0x71019f2850), +0x30 connected (0x71019f286c), +0x38 logged in to the
 *    game server (0x71019f2888).
 *  - The connect job (class built by 0x710036eb60, states 0x7102d02f20: Sleep, CheckNetworkMode, WaitTaskSleep,
 *    ResetNetwork, ChangeNetworkMode, ConnectNetworkReady, LogInReady, LocalInitReady, AcquireNexUniqueID,
 *    UpdateCurrentUser, NetworkReadySuccess (+0x68 = 1), SilentError, NetworkReadyFailed (+0x68 = 2)) shows
 *    "Msg_NetworkReady_Inet" = "To play this game mode, you need to connect to the Internet. Cool?".
 *  - State changes of every state machine go through 0x71019f8578(machine, state).
 * Switches (research): SPLAT_LOBBY_FAKE=1 connected + logged in say yes; SPLAT_LOBBY_LOG=1 logs state changes made
 * from the lobby / connect / schedule code. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <windows.h>
#include "../../runtime/hostrt.h"

#define NET_CONNECTED 0x71019f286cull
#define NET_LOGGEDIN  0x71019f2888ull
#define STATE_SET     0x71019f8578ull

static void (*g_state_set)(Ctx *c);
static volatile LONG g_nlog;
static const struct { uint64_t lo, hi; const char *who; } g_ranges[] = {
    {0x710036e000ull, 0x7100370000ull, "connect job"}, {0x7100328000ull, 0x710032b000ull, "schedule job"},
    {0x7101487000ull, 0x7101489000ull, "lobby seq"}, {0x710149c000ull, 0x710149e000ull, "offline machine"},
    {0x710142b000ull, 0x710142c000ull, "title seq"}, {0x710038e000ull, 0x710038f000ull, "nex id"} };
static void state_set_hook(Ctx *c) {
    uint64_t lr = c->x[30];
    for (unsigned i = 0; i < sizeof g_ranges / sizeof g_ranges[0]; i++)
        if (lr >= g_ranges[i].lo && lr < g_ranges[i].hi) {
            if (InterlockedIncrement(&g_nlog) <= 400) {
                printf("lobby_state: %s %llx -> state %d (from %llx)%c", g_ranges[i].who, (unsigned long long)c->x[0], (int)c->x[1], (unsigned long long)lr, 10);
                fflush(stdout);
            }
            break;
        }
    g_state_set(c);
}
static volatile LONG g_ncon, g_nlog_in;
static void fake_connected(Ctx *c) { if (InterlockedIncrement(&g_ncon) == 1) { printf("lobby_fake: 'connected?' asked: yes (offline)%c", 10); fflush(stdout); } c->x[0] = 1; }
static void fake_loggedin(Ctx *c) { if (InterlockedIncrement(&g_nlog_in) == 1) { printf("lobby_fake: 'logged in?' asked: yes (offline)%c", 10); fflush(stdout); } c->x[0] = 1; }

void splat2_offline_lobby_init(void) {
    const char *e;
    if ((e = getenv("SPLAT_LOBBY_LOG")) && atoi(e)) {
        g_state_set = rt_hook_direct(STATE_SET, state_set_hook);
        printf("lobby: state log %s%c", g_state_set ? "on" : "NOT available", 10);
    }
    if ((e = getenv("SPLAT_LOBBY_FAKE")) && atoi(e)) {
        int a = rt_replace_direct(NET_CONNECTED, fake_connected), b = rt_replace_direct(NET_LOGGEDIN, fake_loggedin);
        printf("lobby: fake online answers %s / %s%c", a ? "on" : "NOT available", b ? "on" : "NOT available", 10);
    }
    fflush(stdout);
}
