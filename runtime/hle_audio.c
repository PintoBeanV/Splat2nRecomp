/* SPDX-License-Identifier: GPL-3.0-or-later
 * nn::audio, NULL renderer (game-agnostic, NintendoSDK 3.x AudioRenderer API). No sound yet: what it keeps is the
 * renderer's contract with the game, so audio threads and streams never wait forever:
 *   - the renderer's SystemEvent (OpenAudioRenderer) is signalled every frame (sampleCount / sampleRate, 5 ms at 240/48k);
 *   - each RequestUpdateAudioRenderer advances every Started voice by one frame (scaled by pitch and its sample rate),
 *     consumes appended WaveBuffers in order and releases them (GetReleasedWaveBuffer); looping buffers never release;
 *   - memory pools attach / detach at once; work-buffer sizes are generous (we never use the buffers).
 * Guest objects (VoiceType, MemoryPoolType, ...) are opaque: state lives in host tables keyed by their address.
 * Layouts (open-ead nnheaders audio.h, a newer SDK): AudioRendererParameter: only +0..+0x20 are used (see p_init); WaveBuffer {+0 buffer, +8 size,
 * +16 s32 start, +20 s32 end, +24 bool loop, +25 bool eos, +32 context, +40 contextSize}.
 * AudioIn (microphone): not available. TODO(audio): mix voices (PCM16 / ADPCM) to a host device (WASAPI or SDL3). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "hostrt.h"

#define A0 (c->x[0])
#define A1 (c->x[1])
#define A2 (c->x[2])
#define A3 (c->x[3])
#define A4 (c->x[4])
#define RET(v) (c->x[0] = (uint64_t)(v))
#define P(i) ((void *)(uintptr_t)c->x[i])
#define R_AUDIO_NOT_FOUND 0x2a6ULL                    /* placeholder failure Result (module 153) for AudioIn */

void os_event_init(uint64_t key, int autoclear);     /* os_threads.c */
void os_event_signal(uint64_t key);

static SRWLOCK g_lock = SRWLOCK_INIT;
static uint32_t g_rate = 48000, g_frame = 240;
static int g_next_node = 1;

typedef struct Voice {
    uint64_t key; struct Voice *next;
    int valid, state, node;                           /* PlayState: 0 started, 1 stopped, 2 paused */
    uint32_t rate; float pitch; double pos;           /* position inside the head buffer, in samples */
    uint64_t played;
    uint64_t q[64]; int qh, qn;                       /* appended WaveBuffer pointers (ring) */
    int32_t qlen[64]; uint8_t qloop[64];              /* E034: their sample count and loop flag, COPIED at append (the game reuses the struct) */
    uint64_t rel[64]; int rh, rn;                     /* released, not yet fetched */
    uint64_t pool_addr, pool_size; int pool_state;    /* memory pools use the same record */
    int starved; uint64_t appended, released_n;       /* SPLAT_AUDIOLOG */
} Voice;
/* SPLAT_AUDIOLOG=1 (2026-11-28, E034 news never ends): long voices (streams) in audio.log: stops, running dry, a summary
 * every 5 s. Only voices that have played 1 s or more, so sound effects do not flood the log. */
static int g_alog = -1;
static int alog_on(void) { if (g_alog < 0) g_alog = getenv("SPLAT_AUDIOLOG") && atoi(getenv("SPLAT_AUDIOLOG")); return g_alog; }
#define VSEC(v) ((double)(v)->played / (double)((v)->rate ? (v)->rate : 48000))

static Voice *g_tab[1024];
static Voice *rec(uint64_t key) {
    unsigned h = (unsigned)((key >> 3) * 2654435761u) & 1023;
    Voice *v = g_tab[h];
    while (v && v->key != key) v = v->next;
    if (!v) { v = calloc(1, sizeof *v); v->key = key; v->next = g_tab[h]; g_tab[h] = v; v->pitch = 1.0f; v->state = 1; }
    return v;
}
static Voice *g_voices[2048];
static int g_nvoices;

/* ---------------------------------------------------------------- parameters and sizes */
static void p_init(Ctx *c) {
    uint8_t *p = P(0);
    /* SDK 3.x: the struct is shorter than nnheaders' 0x3C (newer SDK). Splatoon 2 keeps its own data at +0x2C, so only
     * the first 0x24 bytes (8 x u32 + isVoiceDropEnabled) are certain; the revision word is never written. */
    memset(p, 0, 0x24);
    uint32_t v[] = {48000, 240, 1, 0, 24, 1, 0, 0};
    memcpy(p, v, sizeof v);
}
static void p_valid(Ctx *c) {
    uint32_t rate = rd32(A0), count = rd32(A0 + 4);
    RET((rate == 48000 || rate == 32000) && count > 0 && count <= 1024);
}
static void sz_work(Ctx *c) { RET(0x200000); }
static void sz_config(Ctx *c) { RET(0x80000); }
static void sz_perf(Ctx *c) { RET(0x1000 * (uint64_t)(rd32(A0 + 0x1c) + 1)); }
static void sz_circ(Ctx *c) { RET(((uint64_t)rd32(A0 + 4) * (uint32_t)A1 * (uint32_t)A2 * 4 + 0xfff) & ~0xfffULL); }      /* (param*, frames, channels, format) */
static void sz_aux(Ctx *c) { RET(((uint64_t)rd32(A0 + 4) * (uint32_t)A1 * (uint32_t)A2 * 4 + 0xfff) & ~0xfffULL); }
static void sample_bytes(Ctx *c) { static const int s[] = {0, 1, 2, 3, 4, 4, 0}; RET(A0 < 7 ? s[A0] : 0); }

/* ---------------------------------------------------------------- renderer */
static uint64_t g_event;
static volatile LONG g_running;
static DWORD WINAPI frame_thread(LPVOID arg) {
    (void)arg;
    HANDLE t = CreateWaitableTimerExW(NULL, NULL, 0x00000002, TIMER_ALL_ACCESS);
    for (;;) {
        LARGE_INTEGER due; due.QuadPart = -(LONGLONG)((uint64_t)g_frame * 10000000ULL / g_rate);
        if (t) { SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE); WaitForSingleObject(t, INFINITE); } else Sleep(5);
        if (g_running && g_event) os_event_signal(g_event);
    }
    return 0;
}
static void r_config_init(Ctx *c) { g_rate = rd32(A1) ? rd32(A1) : 48000; g_frame = rd32(A1 + 4) ? rd32(A1 + 4) : 240; }
static void r_open(Ctx *c) {                          /* (AudioRendererHandle *, SystemEvent *, const Param &, void *, size_t) */
    g_rate = rd32(A2) ? rd32(A2) : 48000; g_frame = rd32(A2 + 4) ? rd32(A2 + 4) : 240;
    wr64(A0, 0x415544494f52ULL);                      /* non-null handle */
    if (A1 && !g_event) { g_event = A1; os_event_init(A1, 1); CreateThread(NULL, 0, frame_thread, NULL, 0, NULL); }
    rt_log("audio", "OpenAudioRenderer: %u Hz, %u samples per frame, %u voices (null renderer: no sound)", g_rate, g_frame, rd32(A2 + 16));
    RET(0);
}
static void r_start(Ctx *c) { g_running = 1; RET(0); }
static void r_stop(Ctx *c) { g_running = 0; }
static void r_update(Ctx *c) {                        /* one frame of playback for every Started voice */
    AcquireSRWLockExclusive(&g_lock);
    {   /* 2026-11-28 (news segment never ends): updates per second vs the 200 the hardware does (240 samples at 48 kHz) */
        static LARGE_INTEGER t0, fq; static long long n0, n;
        LARGE_INTEGER now; QueryPerformanceCounter(&now); n++;
        if (!t0.QuadPart) { QueryPerformanceFrequency(&fq); t0 = now; n0 = n; }
        double dt = (double)(now.QuadPart - t0.QuadPart) / (double)fq.QuadPart;
        if (dt >= 10.0) { rt_log("audio", "renderer updates: %.1f per second (hardware: %.1f)", (double)(n - n0) / dt, (double)g_rate / (double)g_frame); t0 = now; n0 = n; }
    }
    /* 2026-11-28: advance by the real time since the last update, not one frame per update: the game's audio thread got
     * only ~187 of the 200 updates a second, so streams (the news segment is timed by STRM_News) ran 6.5 % slow.
     * Capped at 4 frames so a stall (debugger, load) does not skip a stream ahead. SPLAT_AUDIO_PERUPDATE=1: old way. */
    static LARGE_INTEGER last, qf; static int perupd = -1;
    if (perupd < 0) { perupd = getenv("SPLAT_AUDIO_PERUPDATE") && atoi(getenv("SPLAT_AUDIO_PERUPDATE")); QueryPerformanceFrequency(&qf); }
    LARGE_INTEGER tnow; QueryPerformanceCounter(&tnow);
    double frames = 1.0;
    static int lock = -1; static double gt_last = -1;      /* input replay: audio follows the game's frame clock, not the wall clock */
    if (lock < 0) lock = getenv("SPLAT_INPUT_REPLAY") || getenv("SPLAT_INPUT_RECORD") || getenv("SPLAT_AUDIO_GAMECLOCK");
    if (lock) { double nvn_front_game_time(void); double gt = nvn_front_game_time();
        frames = gt_last < 0 ? 1.0 : (gt - gt_last) * (double)g_rate / (double)g_frame; if (frames > 16.0) frames = 16.0; if (frames < 0) frames = 0; gt_last = gt; }
    else if (!perupd && last.QuadPart) { frames = (double)(tnow.QuadPart - last.QuadPart) / (double)qf.QuadPart * (double)g_rate / (double)g_frame; if (frames > 4.0) frames = 4.0; }
    last = tnow;
    for (int i = 0; i < g_nvoices; i++) {
        Voice *v = g_voices[i];
        if (!v->valid || v->state != 0) continue;
        double adv = frames * (double)g_frame * v->pitch * (double)(v->rate ? v->rate : g_rate) / (double)g_rate;
        v->played += (uint64_t)(adv + 0.5);
        while (adv > 0 && v->qn) {
            uint64_t wb = v->q[v->qh];
            int32_t len = v->qlen[v->qh];
            if (v->qloop[v->qh]) { v->pos = 0; break; }  /* loop: plays forever, never released */
            if (len <= 0 || v->pos + adv >= len) {
                adv -= len > 0 ? len - v->pos : 0;
                v->pos = 0;
                v->qh = (v->qh + 1) & 63; v->qn--;
                if (v->rn < 64) { v->rel[(v->rh + v->rn) & 63] = wb; v->rn++; }
                v->released_n++;
            } else { v->pos += adv; adv = 0; }
        }
        if (!v->qn && !v->starved) { v->starved = 1;
            if (alog_on() && VSEC(v) >= 1.0) rt_log("audio", "voice %llx: ran dry (no buffers queued) after %.2f s played, %llu appended", (unsigned long long)v->key, VSEC(v), (unsigned long long)v->appended); }
    }
    if (alog_on()) {
        static LARGE_INTEGER ts; LARGE_INTEGER tn; QueryPerformanceCounter(&tn);
        if (!ts.QuadPart) ts = tn;
        if ((double)(tn.QuadPart - ts.QuadPart) / (double)qf.QuadPart >= 5.0) {
            ts = tn; int started = 0, dry = 0;
            for (int i = 0; i < g_nvoices; i++) { Voice *v = g_voices[i]; if (v->valid && v->state == 0) { started++; dry += v->starved; } }
            rt_log("audio", "summary: %d voices started, %d of them dry; long ones:", started, dry);
            for (int i = 0; i < g_nvoices; i++) { Voice *v = g_voices[i];
                if (v->valid && v->state == 0 && VSEC(v) >= 5.0)
                {   uint64_t hb = v->qn ? v->q[v->qh] : 0;
                    rt_log("audio", "  voice %llx: %.1f s played, rate %u, pitch %.3f, queued %d, appended %llu, released %llu, fetched-pending %d%s; head buffer: samples %d..%d loop %d end-of-stream %d, at %.0f",
                           (unsigned long long)v->key, VSEC(v), v->rate, v->pitch, v->qn, (unsigned long long)v->appended, (unsigned long long)v->released_n, v->rn, v->starved ? " DRY" : "",
                           0, hb ? v->qlen[v->qh] : 0, hb ? v->qloop[v->qh] : 0, hb ? rd8(hb + 25) : 0, v->pos); } }
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    RET(0);
}
static void ret0(Ctx *c) { RET(0); }
static void ret1(Ctx *c) { RET(1); }
static void nop(Ctx *c) { (void)c; }
static void time_limit(Ctx *c) { RET(100); }
static void node_id(Ctx *c) { AcquireSRWLockExclusive(&g_lock); Voice *v = rec(A0); if (!v->node) v->node = g_next_node++; int n = v->node; ReleaseSRWLockExclusive(&g_lock); RET(n); }

/* ---------------------------------------------------------------- memory pools
 * State values of this SDK differ from nnheaders (newer). Proven: Splatoon 2 at 0x71016dcb20 does RequestAttach, then
 * sleeps while GetMemoryPoolState != 1, so Attached = 1. Detached = 2 is an assumption (not yet seen tested). Requests
 * complete at once, so the Request* states are never reported. */
enum { MP_INVALID = 0, MP_ATTACHED = 1, MP_DETACHED = 2 };
static void mp_acquire(Ctx *c) {                      /* (config, pool, void *addr, size_t size) -> bool */
    AcquireSRWLockExclusive(&g_lock);
    Voice *p = rec(A1); p->pool_addr = A2; p->pool_size = A3; p->pool_state = MP_DETACHED;   /* freshly acquired: not attached yet */
    ReleaseSRWLockExclusive(&g_lock);
    RET(1);
}
static void mp_release(Ctx *c) { AcquireSRWLockExclusive(&g_lock); Voice *p = rec(A1); p->pool_state = MP_INVALID; ReleaseSRWLockExclusive(&g_lock); }
static void mp_attach(Ctx *c) { AcquireSRWLockExclusive(&g_lock); rec(A0)->pool_state = MP_ATTACHED; ReleaseSRWLockExclusive(&g_lock); RET(1); }
static void mp_detach(Ctx *c) { AcquireSRWLockExclusive(&g_lock); rec(A0)->pool_state = MP_DETACHED; ReleaseSRWLockExclusive(&g_lock); RET(1); }
static void mp_state(Ctx *c) { AcquireSRWLockExclusive(&g_lock); int s = rec(A0)->pool_state; ReleaseSRWLockExclusive(&g_lock); RET(s); }
static void mp_attached(Ctx *c) { AcquireSRWLockExclusive(&g_lock); int s = rec(A0)->pool_state; ReleaseSRWLockExclusive(&g_lock); RET(s == MP_ATTACHED); }
static void mp_addr(Ctx *c) { AcquireSRWLockExclusive(&g_lock); uint64_t a = rec(A0)->pool_addr; ReleaseSRWLockExclusive(&g_lock); RET(a); }
static void mp_size(Ctx *c) { AcquireSRWLockExclusive(&g_lock); uint64_t s = rec(A0)->pool_size; ReleaseSRWLockExclusive(&g_lock); RET(s); }

/* ---------------------------------------------------------------- voices */
static void v_acquire(Ctx *c) {                       /* (config, voice, int rate, int channels, format, int prio, const void *param, size_t) -> bool */
    AcquireSRWLockExclusive(&g_lock);
    Voice *v = rec(A1);
    int fresh = !v->valid;
    v->valid = 1; v->state = 1; v->rate = (uint32_t)A2; v->pitch = 1.0f; v->pos = 0; v->played = 0; v->qn = v->rn = 0;
    if (fresh && g_nvoices < 2048) g_voices[g_nvoices++] = v;
    ReleaseSRWLockExclusive(&g_lock);
    RET(1);
}
static void v_release(Ctx *c) { AcquireSRWLockExclusive(&g_lock); Voice *v = rec(A1); v->valid = 0; v->qn = v->rn = 0; ReleaseSRWLockExclusive(&g_lock); }
static void v_valid(Ctx *c) { AcquireSRWLockExclusive(&g_lock); int ok = rec(A0)->valid; ReleaseSRWLockExclusive(&g_lock); RET(ok); }
static void v_set_state(Ctx *c) {
    AcquireSRWLockExclusive(&g_lock);
    Voice *v = rec(A0);
    if (alog_on() && v->state != (int)A1 && VSEC(v) >= 1.0)
        rt_log("audio", "voice %llx: state %d -> %d after %.2f s played (rate %u, pitch %.3f, %d buffers queued, %llu appended, %llu released)",
               (unsigned long long)v->key, v->state, (int)A1, VSEC(v), v->rate, v->pitch, v->qn, (unsigned long long)v->appended, (unsigned long long)v->released_n);
    v->state = (int)A1;
    if (v->state == 1) {                              /* stopped: every queued buffer is released */
        while (v->qn) { if (v->rn < 64) { v->rel[(v->rh + v->rn) & 63] = v->q[v->qh]; v->rn++; } v->qh = (v->qh + 1) & 63; v->qn--; }
        v->pos = 0; v->played = 0;
    }
    ReleaseSRWLockExclusive(&g_lock);
}
static void v_get_state(Ctx *c) { AcquireSRWLockExclusive(&g_lock); int s = rec(A0)->state; ReleaseSRWLockExclusive(&g_lock); RET(s); }
static void v_pitch(Ctx *c) { AcquireSRWLockExclusive(&g_lock); rec(A0)->pitch = c->v[0].f[0] > 0 ? c->v[0].f[0] : 1.0f; ReleaseSRWLockExclusive(&g_lock); }
static void v_append(Ctx *c) {                        /* (voice, const WaveBuffer *) -> bool */
    AcquireSRWLockExclusive(&g_lock);
    Voice *v = rec(A0);
    int ok = v->qn < 64;
    if (alog_on()) { static int nd; if (nd++ < 12) { char hx[200]; int o = 0; for (int k = 0; k < 48; k += 4) o += snprintf(hx + o, sizeof hx - o, "%08x ", rd32(A1 + k));
        rt_log("audio", "WaveBuffer %llx (voice %llx rate %u): %s", (unsigned long long)A1, (unsigned long long)A0, v->rate, hx); } }
    if (ok) { int qi = (v->qh + v->qn) & 63; v->q[qi] = A1; v->qlen[qi] = (int32_t)rd32(A1 + 20) - (int32_t)rd32(A1 + 16); v->qloop[qi] = rd8(A1 + 24); v->qn++; v->appended++;
        if (v->starved && alog_on()) rt_log("audio", "voice %llx: buffers again after running dry (%.2f s played)", (unsigned long long)v->key, VSEC(v));
        v->starved = 0; }
    ReleaseSRWLockExclusive(&g_lock);
    RET(ok);
}
static void v_released(Ctx *c) {
    AcquireSRWLockExclusive(&g_lock);
    Voice *v = rec(A0);
    uint64_t r = 0;
    if (v->rn) { r = v->rel[v->rh]; v->rh = (v->rh + 1) & 63; v->rn--; }
    ReleaseSRWLockExclusive(&g_lock);
    RET(r);
}
static void v_played(Ctx *c) { AcquireSRWLockExclusive(&g_lock); uint64_t n = rec(A0)->played; ReleaseSRWLockExclusive(&g_lock); RET(n); }

/* ---------------------------------------------------------------- aux, sinks, devices, performance */
static void aux_read(Ctx *c) { RET(0); }              /* ReadAuxSendBuffer(aux, int32 *out, int count) -> samples read: none */
static void aux_rate(Ctx *c) { RET(g_rate); }
static void aux_count(Ctx *c) { RET(g_frame); }
static void circ_read(Ctx *c) { RET(0); }
static void dev_channels(Ctx *c) { RET(2); }
static void dev_name(Ctx *c) { memset(P(0), 0, 0x100); strcpy(P(0), "AudioTvOutput"); }
static void dev_list(Ctx *c) { if ((int)A1 > 0) { memset(P(0), 0, 0x100); strcpy(P(0), "AudioTvOutput"); RET(1); } else RET(0); }
static void dev_notify(Ctx *c) { os_event_init(A0, 1); }   /* never signalled: the device never changes */
static void in_open(Ctx *c) { RET(R_AUDIO_NOT_FOUND); }
static void perf_entries(Ctx *c) { if (A1) wr32(A1, 0); RET(0); }

#define N(s) "_ZN2nn5audio" s
static const ImportDef defs[] = {
    {N("32InitializeAudioRendererParameterEPNS0_22AudioRendererParameterE"), p_init},
    {N("29IsValidAudioRendererParameterERKNS0_22AudioRendererParameterE"), p_valid},
    {N("30GetAudioRendererWorkBufferSizeERKNS0_22AudioRendererParameterE"), sz_work},
    {N("36GetAudioRendererConfigWorkBufferSizeERKNS0_22AudioRendererParameterE"), sz_config},
    {N("41GetRequiredBufferSizeForPerformanceFramesERKNS0_22AudioRendererParameterE"), sz_perf},
    {N("42GetRequiredBufferSizeForCircularBufferSinkEPKNS0_22AudioRendererParameterEiiNS0_12SampleFormatE"), sz_circ},
    {N("43GetRequiredBufferSizeForAuxSendReturnBufferEPKNS0_22AudioRendererParameterEii"), sz_aux},
    {N("17GetSampleByteSizeENS0_12SampleFormatE"), sample_bytes},
    {N("29InitializeAudioRendererConfigEPNS0_19AudioRendererConfigERKNS0_22AudioRendererParameterEPvm"), r_config_init},
    {N("17OpenAudioRendererEPNS0_19AudioRendererHandleEPNS_2os11SystemEventERKNS0_22AudioRendererParameterEPvm"), r_open},
    {N("18StartAudioRendererENS0_19AudioRendererHandleE"), r_start}, {N("17StopAudioRendererENS0_19AudioRendererHandleE"), r_stop},
    {N("18CloseAudioRendererENS0_19AudioRendererHandleE"), r_stop},
    {N("26RequestUpdateAudioRendererENS0_19AudioRendererHandleEPKNS0_19AudioRendererConfigE"), r_update},
    {N("29ExecuteAudioRendererRenderingENS0_19AudioRendererHandleE"), nop},
    {N("34GetAudioRendererRenderingTimeLimitENS0_19AudioRendererHandleE"), time_limit},
    {N("34SetAudioRendererRenderingTimeLimitENS0_19AudioRendererHandleEi"), nop},
    {N("25SetPerformanceFrameBufferEPNS0_19AudioRendererConfigEPvm"), nop},
    {N("15AcquireFinalMixEPNS0_19AudioRendererConfigEPNS0_12FinalMixTypeEi"), ret1},
    {N("13AcquireSubMixEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeEii"), ret1},
    {N("18SetSubMixMixVolumeEPNS0_10SubMixTypeEPNS0_12FinalMixTypeEfii"), nop}, {N("18SetSubMixMixVolumeEPNS0_10SubMixTypeES2_fii"), nop},
    {N("20SetSubMixDestinationEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeEPNS0_12FinalMixTypeE"), nop},
    {N("20SetSubMixDestinationEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeES4_"), nop},
    {N("15GetSubMixNodeIdEPKNS0_10SubMixTypeE"), node_id},
    {N("13AddDeviceSinkEPNS0_19AudioRendererConfigEPNS0_14DeviceSinkTypeEPNS0_12FinalMixTypeEPKaiPKc"), ret0},
    {N("19SetDownMixParameterEPNS0_14DeviceSinkTypeEPKNS1_16DownMixParameterE"), nop},
    {N("26SetDownMixParameterEnabledEPNS0_14DeviceSinkTypeEb"), nop},
    {N("13GetSinkNodeIdEPKNS0_14DeviceSinkTypeE"), node_id}, {N("13GetSinkNodeIdEPKNS0_22CircularBufferSinkTypeE"), node_id},
    {N("21AddCircularBufferSinkEPNS0_19AudioRendererConfigEPNS0_22CircularBufferSinkTypeEPNS0_12FinalMixTypeEPKaiPvmNS0_12SampleFormatE"), ret0},
    {N("24RemoveCircularBufferSinkEPNS0_19AudioRendererConfigEPNS0_22CircularBufferSinkTypeEPNS0_12FinalMixTypeE"), nop},
    {N("22ReadCircularBufferSinkEPNS0_22CircularBufferSinkTypeEPvm"), circ_read},
    {N("17AcquireMemoryPoolEPNS0_19AudioRendererConfigEPNS0_14MemoryPoolTypeEPvm"), mp_acquire},
    {N("17ReleaseMemoryPoolEPNS0_19AudioRendererConfigEPNS0_14MemoryPoolTypeE"), mp_release},
    {N("23RequestAttachMemoryPoolEPNS0_14MemoryPoolTypeE"), mp_attach}, {N("23RequestDetachMemoryPoolEPNS0_14MemoryPoolTypeE"), mp_detach},
    {N("18GetMemoryPoolStateEPKNS0_14MemoryPoolTypeE"), mp_state}, {N("20IsMemoryPoolAttachedEPKNS0_14MemoryPoolTypeE"), mp_attached},
    {N("20GetMemoryPoolAddressEPKNS0_14MemoryPoolTypeE"), mp_addr}, {N("17GetMemoryPoolSizeEPKNS0_14MemoryPoolTypeE"), mp_size},
    {N("16AcquireVoiceSlotEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEiiNS0_12SampleFormatEiPKvm"), v_acquire},
    {N("16ReleaseVoiceSlotEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeE"), v_release},
    {N("12IsVoiceValidEPKNS0_9VoiceTypeE"), v_valid}, {N("20IsVoiceDroppedFlagOnEPKNS0_9VoiceTypeE"), ret0},
    {N("17SetVoicePlayStateEPNS0_9VoiceTypeENS1_9PlayStateE"), v_set_state}, {N("17GetVoicePlayStateEPKNS0_9VoiceTypeE"), v_get_state},
    {N("13SetVoicePitchEPNS0_9VoiceTypeEf"), v_pitch}, {N("14SetVoiceVolumeEPNS0_9VoiceTypeEf"), nop},
    {N("16SetVoicePriorityEPNS0_9VoiceTypeEi"), nop}, {N("14GetVoiceNodeIdEPKNS0_9VoiceTypeE"), node_id},
    {N("17SetVoiceMixVolumeEPNS0_9VoiceTypeEPNS0_10SubMixTypeEfii"), nop}, {N("17SetVoiceMixVolumeEPNS0_9VoiceTypeEPNS0_12FinalMixTypeEfii"), nop},
    {N("19SetVoiceDestinationEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEPNS0_10SubMixTypeE"), nop},
    {N("19SetVoiceDestinationEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEPNS0_12FinalMixTypeE"), nop},
    {N("29SetVoiceBiquadFilterParameterEPNS0_9VoiceTypeEiRKNS0_21BiquadFilterParameterE"), nop},
    {N("16AppendWaveBufferEPNS0_9VoiceTypeEPKNS0_10WaveBufferE"), v_append},
    {N("21GetReleasedWaveBufferEPNS0_9VoiceTypeE"), v_released},
    {N("25GetVoicePlayedSampleCountEPKNS0_9VoiceTypeE"), v_played},
    {N("6AddAuxEPNS0_19AudioRendererConfigEPNS0_7AuxTypeEPNS0_10SubMixTypeEPvS7_m"), ret0},
    {N("6AddAuxEPNS0_19AudioRendererConfigEPNS0_7AuxTypeEPNS0_12FinalMixTypeEPvS7_m"), ret0},
    {N("9RemoveAuxEPNS0_19AudioRendererConfigEPNS0_7AuxTypeEPNS0_10SubMixTypeE"), nop},
    {N("9RemoveAuxEPNS0_19AudioRendererConfigEPNS0_7AuxTypeEPNS0_12FinalMixTypeE"), nop},
    {N("13SetAuxEnabledEPNS0_7AuxTypeEb"), nop}, {N("14IsAuxRemovableEPKNS0_7AuxTypeE"), ret1},
    {N("16GetAuxSampleRateEPKNS0_7AuxTypeE"), aux_rate}, {N("17GetAuxSampleCountEPKNS0_7AuxTypeE"), aux_count},
    {N("17ReadAuxSendBufferEPNS0_7AuxTypeEPii"), aux_read}, {N("20WriteAuxReturnBufferEPNS0_7AuxTypeEPKii"), nop},
    {N("17SetAuxInputOutputEPNS0_7AuxTypeEPKaS4_i"), nop},
    {N("21GetActiveChannelCountEv"), dev_channels}, {N("24GetActiveAudioDeviceNameEPNS0_15AudioDeviceNameE"), dev_name},
    {N("19ListAudioDeviceNameEPNS0_15AudioDeviceNameEi"), dev_list},
    {N("36AcquireAudioDeviceSwitchNotificationEPNS_2os11SystemEventE"), dev_notify},
    {N("26SetAudioDeviceOutputVolumeEPKNS0_15AudioDeviceNameEf"), nop},
    {N("15PerformanceInfoC1Ev"), nop}, {N("15PerformanceInfoD1Ev"), nop}, {N("15PerformanceInfo9SetBufferEPKvm"), ret1},
    {N("15PerformanceInfo15MoveToNextFrameEv"), ret0}, {N("15PerformanceInfo10GetEntriesEPi"), perf_entries},
    {N("15PerformanceInfo22GetTotalProcessingTimeEv"), ret0},
    {N("26InitializeAudioInParameterEPNS0_16AudioInParameterE"), nop},
    {N("11OpenAudioInEPNS0_7AudioInEPNS_2os11SystemEventEPKcRKNS0_16AudioInParameterE"), in_open},
    {N("12StartAudioInEPNS0_7AudioInE"), ret0}, {N("11StopAudioInEPNS0_7AudioInE"), nop}, {N("12CloseAudioInEPNS0_7AudioInE"), nop},
    {N("19AppendAudioInBufferEPNS0_7AudioInEPNS0_13AudioInBufferE"), ret0}, {N("24GetReleasedAudioInBufferEPNS0_7AudioInE"), ret0},
    {N("20SetAudioInBufferInfoEPNS0_13AudioInBufferEPvmm"), nop}, {N("27GetAudioInBufferDataPointerEPKNS0_13AudioInBufferE"), ret0},
    {N("20GetAudioInSampleRateEPKNS0_7AudioInE"), aux_rate}, {N("22GetAudioInChannelCountEPKNS0_7AudioInE"), ret1},
    {N("22GetAudioInSampleFormatEPKNS0_7AudioInE"), ret0},
};
void hle_audio_register(void) { register_imports(defs, (int)(sizeof defs / sizeof defs[0])); }
