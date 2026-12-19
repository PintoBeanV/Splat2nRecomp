/* SPDX-License-Identifier: GPL-3.0-or-later
 * nn::oe (application applet) and nn::nifm (network) for an offline PC build (game-agnostic).
 * The PC is a docked console that always has focus; no notifications arrive; the network is never available.
 * nifm Result for "no network": placeholder 0x10c6e (module 110); TODO confirm what the game tests. */
#include <stdio.h>
#include <string.h>
#include "hostrt.h"

#define A0 (c->x[0])
#define A1 (c->x[1])
#define RET(v) (c->x[0] = (uint64_t)(v))
#define R_NIFM_NO_NETWORK 0x10c6eULL

static void ret0(Ctx *c) { RET(0); }
static void nop(Ctx *c) { (void)c; }
static void oe_operation_mode(Ctx *c) { RET(1); }                 /* OperationMode: 0 handheld, 1 console (docked) */
static void oe_perf_config(Ctx *c) { RET(0x00020003); }           /* docked default configuration */
static void oe_focus(Ctx *c) { RET(1); }                          /* FocusState_InFocus */
static void oe_pop_notification(Ctx *c) { RET(0); }               /* (u32 *) -> false: none */
static void oe_pop_launch_param(Ctx *c) { RET(0); }               /* (size_t *, buf, size) -> false: none */
/* The language the title runs in: the system language if the title supports it, else one of the same language (en-US <->
 * en-GB, fr-CA -> fr, es-419 -> es, zh-* by script), else the title's first language. Splat2nRecomp (2026-11-27): the dump is the
 * EUROPEAN Splatoon 2 (0100F8F0000A2000); handing it en-US made it run as a US copy -> US message files, whose untranslated
 * placeholders it then showed (Japanese "product placement" notice, missing button labels). Ryujinx gives it en-GB. */
static const char *desired_language(void) {
    const char *sys = g_cfg.language ? g_cfg.language : "en-US";
    const char *const *sup = g_cfg.supported_languages;
    if (!sup || !sup[0]) return sys;
    for (int i = 0; sup[i]; i++) if (!strcmp(sup[i], sys)) return sup[i];
    static const char *const fam[][4] = {{"en-US", "en-GB", 0}, {"fr", "fr-CA", 0}, {"es", "es-419", 0}, {"zh-CN", "zh-Hans", 0}, {"zh-TW", "zh-Hant", 0}};
    for (int f = 0; f < 5; f++) {
        int in = 0; for (int k = 0; fam[f][k]; k++) if (!strcmp(fam[f][k], sys)) in = 1;
        if (in) for (int i = 0; sup[i]; i++) for (int k = 0; fam[f][k]; k++) if (!strcmp(sup[i], fam[f][k])) return sup[i];
    }
    return sup[0];
}
static void oe_language(Ctx *c) {                                 /* returns settings::LanguageCode (char[8]) in x0 */
    uint64_t v = 0;
    const char *l = desired_language();
    { static int said; if (!said++) rt_log("applet", "GetDesiredLanguage: system %s -> %s\n", g_cfg.language ? g_cfg.language : "en-US", l); }
    memcpy(&v, l, strlen(l) < 8 ? strlen(l) : 8);
    RET(v);
}
static char g_display_version[16];                  /* nn::oe::DisplayVersion is char[16]; set by the game layer, else empty */
void rt_set_display_version(const char *v) { snprintf(g_display_version, sizeof g_display_version, "%s", v ? v : ""); }
static void oe_display_version(Ctx *c) { char *o = (char *)(uintptr_t)A0; memset(o, 0, 16); memcpy(o, g_display_version, strlen(g_display_version)); }     /* (DisplayVersion *) */
static void oe_device_id(Ctx *c) { static const uint8_t id[16] = "Splat2nRecomp-device"; memcpy((void *)(uintptr_t)A0, id, 16); }
static void oe_get_volume(Ctx *c) { float one = 1.0f; memcpy((void *)(uintptr_t)A0, &one, 4); memcpy((void *)(uintptr_t)A1, &one, 4); }
static void nifm_available(Ctx *c) { RET(0); }
static void nifm_no_network(Ctx *c) { RET(R_NIFM_NO_NETWORK); }
/* A game can be told when it asks for the network (2026-12-19: Splat2's Deca Tower turns that into an offline match).
 * The request itself is never passed on: there is no network here, and HandleNetworkRequestResult still says so. */
static void (*g_net_request_cb)(void);
void rt_set_net_request_callback(void (*cb)(void)) { g_net_request_cb = cb; }
static void nifm_submit(Ctx *c) {
    (void)c; static int n; if (n++ < 20) rt_log("applet", "nifm SubmitNetworkRequest%s (offline: refused)\n", n == 20 ? " (no more of these)" : "");
    if (g_net_request_cb) g_net_request_cb();
}

static const ImportDef defs[] = {
    {"_ZN2nn2oe10InitializeEv", nop}, {"_ZN2nn2oe17FinishStartupLogoEv", nop},
    {"_ZN2nn2oe16GetOperationModeEv", oe_operation_mode},
    {"_ZN2nn2oe27GetPerformanceConfigurationENS0_15PerformanceModeE", oe_perf_config},
    {"_ZN2nn2oe27SetPerformanceConfigurationENS0_15PerformanceModeEi", nop},
    {"_ZN2nn2oe20GetCurrentFocusStateEv", oe_focus}, {"_ZN2nn2oe20SetFocusHandlingModeENS0_17FocusHandlingModeE", nop},
    {"_ZN2nn2oe25TryPopNotificationMessageEPj", oe_pop_notification},
    {"_ZN2nn2oe21TryPopLaunchParameterEPmPvm", oe_pop_launch_param},
    {"_ZN2nn2oe18GetDesiredLanguageEv", oe_language}, {"_ZN2nn2oe17GetDisplayVersionEPNS0_14DisplayVersionE", oe_display_version},
    {"_ZN2nn2oe17GetPseudoDeviceIdEPNS_4util4UuidE", oe_device_id},
    {"_ZN2nn2oe24GetExpectedVolumeBalanceEPfS1_", oe_get_volume}, {"_ZN2nn2oe24SetExpectedVolumeBalanceEff", nop},
    {"_ZN2nn2oe23EnableGamePlayRecordingEPvm", nop}, {"_ZN2nn2oe28SetResumeNotificationEnabledEb", nop},
    {"_ZN2nn2oe31EnterExitRequestHandlingSectionEv", nop}, {"_ZN2nn2oe31LeaveExitRequestHandlingSectionEv", nop},
    {"_ZN2nn2oe42SetOperationModeChangedNotificationEnabledEb", nop},
    {"_ZN2nn2oe44SetPerformanceModeChangedNotificationEnabledEb", nop},
    {"_ZN2nn4nifm10InitializeEv", ret0}, {"_ZN2nn4nifm18IsNetworkAvailableEv", nifm_available},
    {"_ZN2nn4nifm19SetLocalNetworkModeEb", nop}, {"_ZN2nn4nifm27SubmitNetworkRequestAndWaitEv", nifm_submit}, {"_ZN2nn4nifm20SubmitNetworkRequestEv", nifm_submit},
    {"_ZN2nn4nifm26HandleNetworkRequestResultEv", nifm_no_network},
    {"_ZN2nn4nifm26GetCurrentPrimaryIpAddressEP7in_addr", nifm_no_network},
    {"_ZN2nn4nifm22GetCurrentProxySettingEPNS0_12ProxySettingE", nifm_no_network},
    {"_ZN2nn4nifm22GetCurrentIpConfigInfoEP7in_addrS2_S2_S2_S2_", nifm_no_network},
};
void hle_applet_register(void) { register_imports(defs, (int)(sizeof defs / sizeof defs[0])); }
