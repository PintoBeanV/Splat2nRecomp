/* SPDX-License-Identifier: GPL-3.0-or-later
 * nn::time (NintendoSDK 3.x; game-agnostic), on the host clock and the host's local time zone. Offline only: the
 * network clock answers from the host clock too. Layouts (switchbrew / libnx time.h):
 *   PosixTime { s64 value }                CalendarTime { s16 year; s8 month(1-12); s8 day; s8 hour; s8 minute; s8 second; }
 *   CalendarAdditionalInfo { s32 dayOfWeek; s32 dayOfYear(0-365); char tzName[8]; bool isDst; s32 utcOffsetSeconds } (24 bytes)
 *   SteadyClockTimePoint { s64 seconds; u8 sourceId[16] } (24 bytes)          LocationName { char name[36] } */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <windows.h>
#include "hostrt.h"

static int64_t posix_now(void) { return (int64_t)_time64(NULL); }

static void put_calendar(uint64_t out, const struct tm *t) {
    wr16(out, (uint16_t)(t->tm_year + 1900)); wr8(out + 2, (uint8_t)(t->tm_mon + 1)); wr8(out + 3, (uint8_t)t->tm_mday);
    wr8(out + 4, (uint8_t)t->tm_hour); wr8(out + 5, (uint8_t)t->tm_min); wr8(out + 6, (uint8_t)t->tm_sec); wr8(out + 7, 0);
}
static void get_calendar(uint64_t in, struct tm *t) {
    memset(t, 0, sizeof *t);
    t->tm_year = (int16_t)rd16(in) - 1900; t->tm_mon = (int8_t)rd8(in + 2) - 1; t->tm_mday = (int8_t)rd8(in + 3);
    t->tm_hour = (int8_t)rd8(in + 4); t->tm_min = (int8_t)rd8(in + 5); t->tm_sec = (int8_t)rd8(in + 6);
}
/* local calendar time of posix time p; info may be 0 */
static void to_local(int64_t p, uint64_t cal, uint64_t info) {
    __time64_t tt = p;
    struct tm l, u;
    if (_localtime64_s(&l, &tt) || _gmtime64_s(&u, &tt)) { memset(&l, 0, sizeof l); l.tm_year = 100; l.tm_mday = 1; u = l; }
    put_calendar(cal, &l);
    if (info) {
        int32_t off = (int32_t)(_mkgmtime64(&l) - tt);
        wr32(info, (uint32_t)l.tm_wday); wr32(info + 4, (uint32_t)l.tm_yday);
        memset((void *)(uintptr_t)(info + 8), 0, 8); memcpy((void *)(uintptr_t)(info + 8), "LOCAL", 5);
        wr8(info + 16, l.tm_isdst > 0); wr32(info + 20, (uint32_t)off);
    }
}

static void t_ret0(Ctx *c) { c->x[0] = 0; }
static void t_ret1(Ctx *c) { c->x[0] = 1; }
static void t_nop(Ctx *c) { (void)c; }
static void t_now(Ctx *c) { wr64(c->x[0], (uint64_t)posix_now()); c->x[0] = 0; }
static void t_to_cal(Ctx *c) { to_local((int64_t)rd64(c->x[2]), c->x[0], c->x[1]); c->x[0] = 0; }      /* (cal*, info*, const PosixTime&[, rule]) */
static void t_to_cal_utc(Ctx *c) {                                                                      /* returns CalendarTime in x0 */
    __time64_t tt = (__time64_t)rd64(c->x[0]);
    struct tm u;
    uint64_t r = 0;
    if (!_gmtime64_s(&u, &tt)) put_calendar((uint64_t)(uintptr_t)&r, &u);
    c->x[0] = r;
}
static void t_posix_from_utc(Ctx *c) { struct tm t; get_calendar(c->x[0], &t); c->x[0] = (uint64_t)_mkgmtime64(&t); }
static void t_to_posix(Ctx *c) {                                                                        /* (int* count, PosixTime* out, int n, const CalendarTime&) */
    struct tm t; get_calendar(c->x[3], &t); t.tm_isdst = -1;
    __time64_t p = _mktime64(&t);
    if (c->x[0]) wr32(c->x[0], (int32_t)c->x[2] > 0 ? 1 : 0);
    if ((int32_t)c->x[2] > 0) wr64(c->x[1], (uint64_t)p);
    c->x[0] = 0;
}
static void t_steady_now(Ctx *c) {
    uint64_t out = c->x[0];
    wr64(out, GetTickCount64() / 1000);
    memset((void *)(uintptr_t)(out + 8), 0, 16); wr8(out + 8, 0x5a);    /* one fixed clock source id for the whole run */
    c->x[0] = 0;
}
static void t_span_between(Ctx *c) { wr64(c->x[0], rd64(c->x[2]) - rd64(c->x[1])); c->x[0] = 0; }  /* (s64* seconds, from, to) */
static void t_location(Ctx *c) { memset((void *)(uintptr_t)c->x[0], 0, 36); memcpy((void *)(uintptr_t)c->x[0], "LOCAL", 5); }

/* misc small SDK functions */
static void l_ipv4(Ctx *c) { c->x[0] = ((c->x[0] & 0xff) << 24) | ((c->x[1] & 0xff) << 16) | ((c->x[2] & 0xff) << 8) | (c->x[3] & 0xff); }
static void e_show(Ctx *c) { rt_warn("game", "nn::err::Show* called (x0=%llx); the console would show an error dialog here", (unsigned long long)c->x[0]); c->x[0] = 0; }

static const ImportDef defs[] = {
    {"_ZN2nn4time10InitializeEv", t_ret0}, {"_ZN2nn4time8FinalizeEv", t_ret0}, {"_ZN2nn4time13IsInitializedEv", t_ret1},
    {"_ZN2nn4time23StandardUserSystemClock14GetCurrentTimeEPNS0_9PosixTimeE", t_now},
    {"_ZN2nn4time26StandardNetworkSystemClock14GetCurrentTimeEPNS0_9PosixTimeE", t_now},
    {"_ZN2nn4time14ToCalendarTimeEPNS0_12CalendarTimeEPNS0_22CalendarAdditionalInfoERKNS0_9PosixTimeE", t_to_cal},
    {"_ZN2nn4time14ToCalendarTimeEPNS0_12CalendarTimeEPNS0_22CalendarAdditionalInfoERKNS0_9PosixTimeERKNS0_12TimeZoneRuleE", t_to_cal},
    {"_ZN2nn4time19ToCalendarTimeInUtcERKNS0_9PosixTimeE", t_to_cal_utc},
    {"_ZN2nn4time18ToPosixTimeFromUtcERKNS0_12CalendarTimeE", t_posix_from_utc},
    {"_ZN2nn4time11ToPosixTimeEPiPNS0_9PosixTimeEiRKNS0_12CalendarTimeE", t_to_posix},
    {"_ZN2nn4time19StandardSteadyClock19GetCurrentTimePointEPNS0_20SteadyClockTimePointE", t_steady_now},
    {"_ZN2nn4time14GetSpanBetweenEPlRKNS0_20SteadyClockTimePointES4_", t_span_between},
    {"_ZN2nn4time21GetDeviceLocationNameEPNS0_12LocationNameE", t_location},
    {"_ZN2nn4time16LoadTimeZoneRuleEPNS0_12TimeZoneRuleERKNS0_12LocationNameE", t_ret0},
    {"_ZN2nn3ldn15MakeIpv4AddressEhhhh", l_ipv4},
    /* ErrorResultVariant / ApplicationErrorArg: assumed to be only built to be handed to Show* (no-op ctors; revisit if a Show* path reads them) */
    {"_ZN2nn3err18ErrorResultVariantC1Ev", t_nop}, {"_ZN2nn3err18ErrorResultVariantC1ERKNS_6ResultE", t_nop},
    {"_ZN2nn3err18ErrorResultVariantC1ERKNS0_9ErrorCodeE", t_nop},
    {"_ZN2nn3err9ShowErrorENS_6ResultE", e_show}, {"_ZN2nn3err9ShowErrorENS0_9ErrorCodeE", e_show},
    {"_ZN2nn3err9ShowErrorERKNS0_18ErrorResultVariantE", e_show}, {"_ZN2nn3err20ShowApplicationErrorERKNS0_19ApplicationErrorArgE", e_show},
};
void hle_time_register(void) { register_imports(defs, (int)(sizeof defs / sizeof defs[0])); }
