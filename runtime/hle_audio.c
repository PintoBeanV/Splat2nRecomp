/* SPDX-License-Identifier: GPL-3.0-or-later
 * nn::audio AudioRenderer (game-agnostic, NintendoSDK 3.x API, HLE at the SDK level). 2026-12-09: a real mixer (was a
 * null renderer). The game builds its graph with the SDK calls below; every RequestUpdateAudioRenderer renders whole
 * frames (240 samples at 48 kHz) and hands them to audio_out.c (SDL3):
 *   voices (PCM8/16/32/float or DSP-ADPCM, any channel count) -> resampled by rate x pitch (linear) -> two biquad filters
 *   -> voice volume x mix volume[src][dst] (ramped over the frame) -> their destination mix (SubMix or FinalMix)
 *   SubMix: aux effects (the game reads the send ring, runs its effect, writes the return ring) -> mix volume -> destination
 *   FinalMix -> DeviceSink (its input map; 6 -> 2 down-mix) -> output.
 * Frames rendered per update follow the wall clock (as before: streams keep their real speed), nudged by how much sound
 * the device still has queued (target 40-100 ms); with input replays they follow the game clock and nothing is nudged.
 * Voices advance by what is decoded: GetVoicePlayedSampleCount / GetReleasedWaveBuffer report real playback.
 * Contract kept from the null renderer: the SystemEvent every frame, memory pools attach at once, generous buffer sizes.
 * Layouts (SDK 3.x): AudioRendererParameter +0 rate, +4 sampleCount (+0..+0x24 only, see p_init). WaveBuffer {+0 buffer,
 * +8 size, +16 s32 start, +20 s32 end, +24 bool loop, +25 bool eos, +32 context, +40 contextSize}. SampleFormat: 1 PcmInt8,
 * 2 PcmInt16, 3 PcmInt24, 4 PcmInt32, 5 PcmFloat, 6 Adpcm. AdpcmParameter {u16 coef[16]; u16 header; s16 yn1, yn2}.
 * BiquadFilterParameter {bool enable; s16 b[3]; s16 a[2]} (Q14). AudioIn (microphone): not used by the game: not found.
 * SPLAT_AUDIOLOG=1: graph + long voices in audio.log. Splatoon 2's graph (2026-12-09): FinalMix 6 buffers (FL FR RL RR C LFE),
 * DeviceSink inputs 0 1 4 5 2 3; one SubMix of 24 buffers = 4 x 6 (dry 0-5, two aux effects in place on 6-11 and 12-17, 18-23). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <windows.h>
#include "hostrt.h"
#include "audio_out.h"

#define A0 (c->x[0])
#define A1 (c->x[1])
#define A2 (c->x[2])
#define A3 (c->x[3])
#define A4 (c->x[4])
#define A5 (c->x[5])
#define A6 (c->x[6])
#define A7 (c->x[7])
#define RET(v) (c->x[0] = (uint64_t)(v))
#define P(i) ((void *)(uintptr_t)c->x[i])
#define G8(a) (*(const uint8_t *)(uintptr_t)(a))
#define G16(a) (*(const int16_t *)(uintptr_t)(a))
#define G32(a) (*(const int32_t *)(uintptr_t)(a))
#define G64(a) (*(const uint64_t *)(uintptr_t)(a))
#define R_AUDIO_NOT_FOUND 0x2a6ULL                    /* placeholder failure Result (module 153) for AudioIn */

void os_event_init(uint64_t key, int autoclear);     /* os_threads.c */
void os_event_signal(uint64_t key);

static SRWLOCK g_lock = SRWLOCK_INIT;
static uint32_t g_rate = 48000, g_frame = 240;
static int g_next_node = 1;
#define FR_MAX 480                                    /* samples per frame we handle (240 at 48 kHz) */
#define MCH 24                                        /* mix buffers */
#define VCH 6                                         /* voice channels */

typedef struct { uint64_t wb, addr, size, ctx; int32_t start, end; uint8_t loop, eos; } QBuf;
typedef struct { int on; float b0, b1, b2, a1, a2; float s0[VCH], s1[VCH]; } Biquad;
typedef struct Voice {
    uint64_t key; struct Voice *next;
    int valid, state, node;                           /* PlayState: 0 started, 1 stopped, 2 paused */
    uint32_t rate; float pitch, vol, vol_prev; int ch, fmt;
    uint64_t played;
    QBuf q[64]; int qh, qn; int32_t off;              /* appended buffers (COPIED at append: the game reuses the struct); off = samples into the head one */
    uint64_t rel[64]; int rh, rn;                     /* released, not yet fetched */
    uint64_t pool_addr, pool_size; int pool_state;    /* memory pools use the same record */
    int starved; uint64_t appended, released_n;
    uint64_t fed;                                     /* E078 trace: samples appended (end - start) since the voice was acquired */
    int eos_seen, loop_seen;
    uint64_t dest;                                    /* SubMix / FinalMix (guest address) */
    float mixv[VCH][MCH], mixv_prev[VCH][MCH];
    int16_t coef[16]; int16_t h1, h2;                 /* ADPCM */
    double frac; float s0[VCH], s1[VCH]; int primed;  /* resampler */
    Biquad bq[2];
    float last[MCH];                                  /* its last output sample per destination buffer (depop when it stops) */
    int listed;                                       /* in g_voices (once: a released and re-acquired voice was added again and rendered 2-4 times a frame = the garbled sound, 2026-12-09) */
} Voice;
static int g_alog = -1;
static int alog_on(void) { if (g_alog < 0) g_alog = getenv("SPLAT_AUDIOLOG") && atoi(getenv("SPLAT_AUDIOLOG")); return g_alog; }
#define VSEC(v) ((double)(v)->played / (double)((v)->rate ? (v)->rate : 48000))

static Voice *g_tab[1024];
static Voice *rec(uint64_t key) {
    unsigned h = (unsigned)((key >> 3) * 2654435761u) & 1023;
    Voice *v = g_tab[h];
    while (v && v->key != key) v = v->next;
    if (!v) { v = calloc(1, sizeof *v); v->key = key; v->next = g_tab[h]; g_tab[h] = v; v->pitch = 1.0f; v->state = 1; v->vol = v->vol_prev = 1.0f; }
    return v;
}
static Voice *g_voices[2048];
static int g_nvoices;

/* ---------------------------------------------------------------- mixes, aux, sink */
typedef struct {
    uint64_t key; int used, final, ch, depth; uint64_t dest; float vol[MCH][MCH];      /* vol[src][dst] into dest */
    float buf[MCH][FR_MAX];
    float depop[MCH];                                 /* stopped voices' last samples, fading out (the hardware's depop) */
} Mix;
static Mix g_mix[16]; static int g_nmix;
static Mix *mix_get(uint64_t key, int create) {
    for (int i = 0; i < g_nmix; i++) if (g_mix[i].key == key) return &g_mix[i];
    if (!create || g_nmix >= 16) return NULL;
    Mix *m = &g_mix[g_nmix++]; memset(m, 0, sizeof *m); m->key = key; return m;
}
typedef struct { uint64_t key, mix; int used, on, n, primed; int8_t in[MCH], out[MCH]; int32_t *send, *ret; int cap, sh, sn, rh, rn;     int size;                                         /* the ring size the game gave, in samples */
} Aux;      /* primed: the return ring held 2 frames once (the game's effect answers a frame or two late) */
static Aux g_aux[8]; static int g_naux;
static Aux *aux_get(uint64_t key, int create) {
    for (int i = 0; i < g_naux; i++) if (g_aux[i].key == key) return &g_aux[i];
    if (!create || g_naux >= 8) return NULL;
    Aux *a = &g_aux[g_naux++]; memset(a, 0, sizeof *a); a->key = key; return a;
}
static struct { uint64_t key, mix; int n; int8_t in[MCH]; int downmix; } g_sink;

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
    uint32_t rate = (uint32_t)G32(A0), count = (uint32_t)G32(A0 + 4);
    RET((rate == 48000 || rate == 32000) && count > 0 && count <= 1024);
}
static void sz_work(Ctx *c) { RET(0x200000); }
static void sz_config(Ctx *c) { RET(0x80000); }
static void sz_perf(Ctx *c) { RET(0x1000 * (uint64_t)((uint32_t)G32(A0 + 0x1c) + 1)); }
static void sz_circ(Ctx *c) { RET(((uint64_t)(uint32_t)G32(A0 + 4) * (uint32_t)A1 * (uint32_t)A2 * 4 + 0xfff) & ~0xfffULL); }      /* (param*, frames, channels, format) */
static void sz_aux(Ctx *c) { RET(((uint64_t)(uint32_t)G32(A0 + 4) * (uint32_t)A1 * (uint32_t)A2 * 4 + 0xfff) & ~0xfffULL); }
static void sample_bytes(Ctx *c) { static const int s[] = {0, 1, 2, 3, 4, 4, 0}; RET(A0 < 7 ? s[A0] : 0); }

/* ---------------------------------------------------------------- decoding one source sample frame */
static void release_head(Voice *v) {
    uint64_t wb = v->q[v->qh].wb;
    if (v->q[v->qh].eos) v->played = 0;               /* E078: nn::audio resets the played sample count when an end-of-stream buffer finishes (Ryujinx VoiceState.cs);
                                                         * nn::atk times its streams with it, so STRM_News never ended and the first news froze */
    v->qh = (v->qh + 1) & 63; v->qn--; v->off = 0;
    if (v->rn < 64) { v->rel[(v->rh + v->rn) & 63] = wb; v->rn++; }
    v->released_n++;
}
static void load_ctx(Voice *v, uint64_t ctx) { if (ctx) { v->h1 = G16(ctx + 2); v->h2 = G16(ctx + 4); } }
/* the next sample frame of the voice into out[ch]; 0 = nothing queued (silence) */
static int fetch(Voice *v, float *out) {
    for (int guard = 0; guard < 70; guard++) {
        if (!v->qn) { for (int k = 0; k < v->ch; k++) out[k] = 0; return 0; }
        QBuf *b = &v->q[v->qh];
        int32_t idx = b->start + v->off;
        if (b->end <= b->start || idx >= b->end) {
            if (b->loop && b->end > b->start) { v->off = 0; if (v->fmt == 6) load_ctx(v, b->ctx); continue; }
            release_head(v); continue;
        }
        if (v->off == 0 && b->start && v->fmt == 6 && b->ctx) load_ctx(v, b->ctx);
        int ch = v->ch;
        switch (v->fmt) {
        case 2: { uint64_t o = ((uint64_t)idx * ch) * 2; if (o + ch * 2 > b->size) goto bad; for (int k = 0; k < ch; k++) out[k] = (float)G16(b->addr + o + 2 * k); break; }
        case 1: { uint64_t o = (uint64_t)idx * ch; if (o + ch > b->size) goto bad; for (int k = 0; k < ch; k++) out[k] = (float)(int8_t)G8(b->addr + o + k) * 256.0f; break; }
        case 4: { uint64_t o = ((uint64_t)idx * ch) * 4; if (o + ch * 4 > b->size) goto bad; for (int k = 0; k < ch; k++) out[k] = (float)G32(b->addr + o + 4 * k) / 65536.0f; break; }
        case 5: { uint64_t o = ((uint64_t)idx * ch) * 4; if (o + ch * 4 > b->size) goto bad; for (int k = 0; k < ch; k++) { float f; memcpy(&f, (const void *)(uintptr_t)(b->addr + o + 4 * k), 4); out[k] = f * 32768.0f; } break; }
        case 6: {                                     /* DSP-ADPCM: 8-byte frames of 14 samples, mono */
            uint64_t fo = (uint64_t)(idx / 14) * 8; int n = idx % 14;
            if (fo + 8 > b->size) goto bad;
            uint8_t hd = G8(b->addr + fo), by = G8(b->addr + fo + 1 + n / 2);
            int nib = (n & 1) ? (by & 15) : (by >> 4); if (nib >= 8) nib -= 16;
            int pr = (hd >> 4) & 7, sc = hd & 15;
            int32_t s = ((nib * (1 << sc)) << 11) + 1024 + (int32_t)v->coef[pr * 2] * v->h1 + (int32_t)v->coef[pr * 2 + 1] * v->h2;
            s >>= 11; if (s > 32767) s = 32767; if (s < -32768) s = -32768;
            v->h2 = v->h1; v->h1 = (int16_t)s;
            out[0] = (float)s; for (int k = 1; k < ch; k++) out[k] = (float)s;
            break; }
        default: goto bad;
        }
        v->off++; v->played++;
        return 1;
    bad:
        release_head(v);                              /* a buffer we cannot read (format / size): skip it */
    }
    for (int k = 0; k < v->ch; k++) out[k] = 0;
    return 0;
}

/* one frame of the voice, resampled to 48 kHz, filtered, mixed into its destination */
static float g_tmp[VCH][FR_MAX]; static float g_raw0, g_raw1, g_g0[VCH];
static struct Voice *g_ed_v[256]; static float g_ed_d[256], g_ed_s[256]; static int g_ed_n;      /* jump log: each voice's change across this frame edge (buffer 0) */      /* jump log: channel 0 before the filters */
static void voice_render(Voice *v, int n) {
    Mix *d = v->dest ? mix_get(v->dest, 0) : NULL;
    int ch = v->ch;
    double step = (double)(v->rate ? v->rate : g_rate) * (double)v->pitch / (double)g_rate;
    if (step > 8.0) step = 8.0; if (step <= 0) step = 1.0;
    float f[VCH];
    if (!v->primed) { fetch(v, f); for (int k = 0; k < ch; k++) { v->s0[k] = 0; v->s1[k] = f[k]; } v->frac = 0; v->primed = 1; }
    for (int i = 0; i < n; i++) {
        while (v->frac >= 1.0) { v->frac -= 1.0; fetch(v, f); for (int k = 0; k < ch; k++) { v->s0[k] = v->s1[k]; v->s1[k] = f[k]; } }
        float t = (float)v->frac;
        for (int k = 0; k < ch; k++) g_tmp[k][i] = v->s0[k] + (v->s1[k] - v->s0[k]) * t;
        v->frac += step;
    }
    static int nobq = -1; if (nobq < 0) nobq = getenv("SPLAT_AUDIO_NOBIQUAD") && atoi(getenv("SPLAT_AUDIO_NOBIQUAD"));      /* test aid: filters off */
    g_raw0 = g_tmp[0][0]; g_raw1 = g_tmp[0][1];
    for (int q = 0; q < 2 && !nobq; q++) {           /* biquad filters (Q14 coefficients) */
        Biquad *b = &v->bq[q]; if (!b->on) continue;
        for (int k = 0; k < ch; k++) {
            float s0 = b->s0[k], s1 = b->s1[k];
            for (int i = 0; i < n; i++) { float x = g_tmp[k][i], y = x * b->b0 + s0; s0 = x * b->b1 + y * b->a1 + s1; s1 = x * b->b2 + y * b->a2; g_tmp[k][i] = y; }      /* + : the SDK stores the denominator negated (as Ryujinx BiquadFilterHelper applies it); '-' made the game's low-passes resonate (heavy distortion, user 2026-12-09) */
            if (!(fabsf(s0) < 1e7f) || !(fabsf(s1) < 1e7f)) s0 = s1 = 0;      /* unstable: reset */
            b->s0[k] = s0; b->s1[k] = s1;
        }
    }
    if (!d) return;
    memset(g_g0, 0, sizeof g_g0);
    for (int k = 0; k < ch; k++)
        for (int j = 0; j < d->ch; j++) {
            float g1 = v->vol * v->mixv[k][j], g0 = v->vol_prev * v->mixv_prev[k][j];
            if (j == 0) g_g0[k] = g0;
            v->mixv_prev[k][j] = v->mixv[k][j];
            if (g0 == 0 && g1 == 0) continue;
            float *o = d->buf[j], dg = (g1 - g0) / (float)n;
            for (int i = 0; i < n; i++) o[i] += g_tmp[k][i] * (g0 + dg * (float)i);
        }
    {   /* SPLAT_AUDIO_JUMPLOG=1: a voice whose first sample of this frame does not continue its last of the frame before */
        static int jl = -1; if (jl < 0) jl = getenv("SPLAT_AUDIO_JUMPLOG") && atoi(getenv("SPLAT_AUDIO_JUMPLOG"));
        if (jl && d->ch > 0) {
            int jj = 0; float f0 = 0, f1 = 0;      /* buffer 0 (where the edge breaks are); the gains of THIS frame's first sample */
            for (int k = 0; k < ch; k++) { f0 += g_tmp[k][0] * g_g0[k]; f1 += g_tmp[k][1] * g_g0[k]; }
            float step_in = fabsf(f1 - f0), jump = fabsf(f0 - v->last[jj]);
            if (g_ed_n < 256) { g_ed_v[g_ed_n] = v; g_ed_d[g_ed_n] = f0 - v->last[jj]; g_ed_s[g_ed_n] = step_in; g_ed_n++; }
            static int nj; if (jump > 300.0f && jump > 4 * step_in + 50 && nj < 300) { nj++;
                QBuf *b = v->qn ? &v->q[v->qh] : NULL;
                rt_log("audio", "JUMP voice %llx buffer %d: %.0f -> %.0f (in-frame step %.0f) fmt %d ch %d rate %u pitch %.3f vol %.3f->%.3f mix %.3f->%.3f frac %.3f queued %d off %d buf %d..%d loop %d played %llu | bq0 %d %.3f/%.3f bq1 %d %.3f/%.3f | raw %.0f %.0f",
                       (unsigned long long)v->key, jj, v->last[jj], f0, step_in, v->fmt, ch, v->rate, v->pitch, v->vol_prev, v->vol, v->mixv_prev[0][0], v->mixv[0][0], v->frac, v->qn, v->off,
                       b ? b->start : -1, b ? b->end : -1, b ? b->loop : -1, (unsigned long long)v->played, v->bq[0].on, v->bq[0].b0, v->bq[0].a1, v->bq[1].on, v->bq[1].b0, v->bq[1].a1, g_raw0, g_raw1); }
        }
    }
    for (int j = 0; j < d->ch; j++) { float l = 0; for (int k = 0; k < ch; k++) l += g_tmp[k][n - 1] * v->vol * v->mixv[k][j]; v->last[j] = l; }
    v->vol_prev = v->vol;
}

/* aux: the input buffers go to the send ring; the output buffers are replaced by the return ring (zeros until the game
 * writes). Ring layout per frame: one block of n samples per channel, channel after channel. */
static void aux_run(Aux *a, Mix *m, int n) {
    static int noaux = -1; if (noaux < 0) noaux = getenv("SPLAT_AUDIO_NOAUX") && atoi(getenv("SPLAT_AUDIO_NOAUX"));      /* test aid: effect buses muted */
    if (noaux) { for (int k = 0; k < a->n; k++) { int co = a->out[k]; if (co >= 0 && co < m->ch) memset(m->buf[co], 0, sizeof(float) * (size_t)n); } return; }
    if (!a->on || !a->send || a->n <= 0) return;
    int blk = a->n * n;                               /* one frame = a block of n samples per channel */
    if (blk <= a->cap) while (a->sn + blk > a->cap) { a->sh = (a->sh + blk) % a->cap; a->sn -= blk; }      /* full: the oldest WHOLE frame goes (never single samples: that shifted every channel block) */
    for (int k = 0; k < a->n; k++) {
        int ci = a->in[k];
        for (int i = 0; i < n; i++) {
            if (a->sn >= a->cap) break;
            if (ci < 0 || ci >= m->ch) { a->send[(a->sh + a->sn) % a->cap] = 0; a->sn++; continue; }
            float s = m->buf[ci][i]; a->send[(a->sh + a->sn) % a->cap] = (int32_t)(s > 2e9f ? 2e9f : s < -2e9f ? -2e9f : s); a->sn++;
        }
    }
    if (!a->primed && a->rn >= 2 * a->n * n) a->primed = 1;
    int have = a->primed && a->rn >= a->n * n;
    if (a->primed && !have) a->primed = 0;      /* ran out: wait for 2 frames again (a short gap, not a stutter every frame) */
    for (int k = 0; k < a->n; k++) {
        int co = a->out[k];
        for (int i = 0; i < n; i++) {
            float s = 0;
            if (have) { s = (float)a->ret[a->rh]; a->rh = (a->rh + 1) % a->cap; a->rn--; }
            if (co >= 0 && co < m->ch) m->buf[co][i] = s;
        }
    }
}

/* stage 0: after the voices, stage 1: after aux + submix -> final. A break = |first - last of the frame before| much larger
 * than the steps inside the frame. Counted per mix and buffer, printed every 10 s. */
static int g_ev[8];      /* voice events since the last frame: 0 start (from stopped), 1 resume (from paused), 2 stop, 3 pause, 4 release while playing, 5 acquire while playing, 6 ran dry, 7 destination changed while playing */
static long long g_ev_at_break[8], g_ev_all[8], g_breaks;
static long long g_jl_n[2][16][MCH]; static float g_jl_last[2][16][MCH];
static void jl_check(int st, int n) {
    static int jl = -1; if (jl < 0) jl = getenv("SPLAT_AUDIO_JUMPLOG") && atoi(getenv("SPLAT_AUDIO_JUMPLOG"));
    if (!jl) return;
    for (int i = 0; i < g_nmix; i++) { Mix *m = &g_mix[i]; if (!m->used) continue;
        for (int k = 0; k < m->ch; k++) {
            float *b = m->buf[k], mx = 0; for (int s = 1; s < n; s++) { float d = fabsf(b[s] - b[s - 1]); if (d > mx) mx = d; }
            float j = fabsf(b[0] - g_jl_last[st][i][k]);
            if (j > 300.0f && j > 4 * mx) { g_jl_n[st][i][k]++; if (st == 0 && k == 0 && !m->final) { g_breaks++;
                static int nl; if (nl < 40) { nl++; char line[700]; int o = snprintf(line, sizeof line, "break %.0f -> %.0f (max in-frame step %.0f), %d voices; biggest changes:", g_jl_last[st][i][k], b[0], mx, g_ed_n);
                    for (int r = 0; r < 4; r++) { int bi = -1; for (int q = 0; q < g_ed_n; q++) if (g_ed_v[q] && (bi < 0 || fabsf(g_ed_d[q]) > fabsf(g_ed_d[bi]))) bi = q; if (bi < 0) break;
                        Voice *vv = g_ed_v[bi]; o += snprintf(line + o, sizeof line - o, " [%llx fmt %d rate %u pitch %.2f delta %.0f step %.0f q %d off %d]", (unsigned long long)vv->key, vv->fmt, vv->rate, vv->pitch, g_ed_d[bi], g_ed_s[bi], vv->qn, vv->off); g_ed_v[bi] = NULL; }
                    rt_log("audio", "%s", line); } for (int e = 0; e < 8; e++) g_ev_at_break[e] += g_ev[e] != 0; } }
            g_jl_last[st][i][k] = b[n - 1];
        } }
    static LARGE_INTEGER t0, fq; LARGE_INTEGER now; QueryPerformanceCounter(&now); if (!t0.QuadPart) { QueryPerformanceFrequency(&fq); t0 = now; }
    if (st == 1 && now.QuadPart - t0.QuadPart > 10 * fq.QuadPart) { t0 = now;
        for (int s2 = 0; s2 < 2; s2++) for (int i = 0; i < g_nmix; i++) { char line[600]; int o = 0;
            for (int k = 0; k < g_mix[i].ch; k++) if (g_jl_n[s2][i][k]) o += snprintf(line + o, sizeof line - o, " %d:%lld", k, g_jl_n[s2][i][k]);
            if (o) rt_log("audio", "edge breaks %s, %s %llx (buffer:count):%s", s2 ? "after effects + submix" : "after the voices", g_mix[i].final ? "FinalMix" : "SubMix", (unsigned long long)g_mix[i].key, line); }
        rt_log("audio", "edge breaks in SubMix buffer 0: %lld; frames with each event among them: start %lld resume %lld stop %lld pause %lld release %lld re-acquire %lld dry %lld dest %lld (all frames: %lld %lld %lld %lld %lld %lld %lld %lld)", g_breaks, g_ev_at_break[0], g_ev_at_break[1], g_ev_at_break[2], g_ev_at_break[3], g_ev_at_break[4], g_ev_at_break[5], g_ev_at_break[6], g_ev_at_break[7], g_ev_all[0], g_ev_all[1], g_ev_all[2], g_ev_all[3], g_ev_all[4], g_ev_all[5], g_ev_all[6], g_ev_all[7]);
        memset(g_ev_at_break, 0, sizeof g_ev_at_break); memset(g_ev_all, 0, sizeof g_ev_all); g_breaks = 0;
        memset(g_jl_n, 0, sizeof g_jl_n); }
}
static int depth_of(Mix *m) { int d = 0; for (Mix *p = m; p && !p->final && d < 8; p = mix_get(p->dest, 0)) d++; return d; }
static float g_out[2 * FR_MAX];
static void render_frame(void) {
    int n = (int)g_frame; if (n > FR_MAX) n = FR_MAX;
    for (int i = 0; i < g_nmix; i++) if (g_mix[i].used) for (int k = 0; k < g_mix[i].ch; k++) memset(g_mix[i].buf[k], 0, sizeof(float) * (size_t)n);
    for (int i = 0; i < g_nmix; i++) if (g_mix[i].used) for (int k = 0; k < g_mix[i].ch; k++) {      /* depop: a stopped voice's last value decays instead of stepping to 0 (a click at the frame edge) */
        float dv = g_mix[i].depop[k]; if (dv == 0) continue;
        for (int s = 0; s < n; s++) { g_mix[i].buf[k][s] += dv; dv *= 0.962189f; }
        g_mix[i].depop[k] = fabsf(dv) < 0.5f ? 0 : dv;
    }
    for (int i = 0; i < g_nvoices; i++) { Voice *v = g_voices[i]; if (v->valid && v->state == 0) voice_render(v, n); }
    jl_check(0, n); g_ed_n = 0;                                   /* SPLAT_AUDIO_JUMPLOG: breaks at the frame edge, per stage and buffer */
    int maxd = 0; for (int i = 0; i < g_nmix; i++) if (g_mix[i].used) { g_mix[i].depth = depth_of(&g_mix[i]); if (g_mix[i].depth > maxd) maxd = g_mix[i].depth; }
    for (int dp = maxd; dp >= 0; dp--)                /* deepest SubMix first; the FinalMix (depth 0) last */
        for (int i = 0; i < g_nmix; i++) {
            Mix *m = &g_mix[i]; if (!m->used || m->depth != dp) continue;
            for (int a = 0; a < g_naux; a++) if (g_aux[a].used && g_aux[a].mix == m->key) aux_run(&g_aux[a], m, n);
            Mix *d = m->final ? NULL : mix_get(m->dest, 0);
            if (d) for (int s = 0; s < m->ch; s++) for (int t = 0; t < d->ch; t++) { float g = m->vol[s][t]; if (g != 0) for (int k = 0; k < n; k++) d->buf[t][k] += m->buf[s][k] * g; }
        }
    jl_check(1, n);
    for (int e = 0; e < 8; e++) { g_ev_all[e] += g_ev[e] != 0; g_ev[e] = 0; }
    Mix *f = g_sink.mix ? mix_get(g_sink.mix, 0) : NULL;
    for (int i = 0; i < n; i++) {
        float l = 0, r = 0;
        if (f && g_sink.n >= 2) {
            #define FB(k) ((g_sink.in[k] >= 0 && g_sink.in[k] < f->ch) ? f->buf[g_sink.in[k]][i] : 0.0f)
            l = FB(0); r = FB(1);
            if (g_sink.n >= 6) { float cc = FB(2) * 0.707f, sl = FB(4) * 0.707f, sr = FB(5) * 0.707f; l += cc + sl; r += cc + sr; }
            #undef FB
        } else if (f && f->ch >= 2) { l = f->buf[0][i]; r = f->buf[1][i]; }
        else if (f && f->ch == 1) l = r = f->buf[0][i];
        g_out[2 * i] = l; g_out[2 * i + 1] = r;
    }
    audio_out_push(g_out, n);
}

/* ---------------------------------------------------------------- renderer */
static uint64_t g_event;
static volatile LONG g_running;
/* 2026-12-09 (choppy, gargling sound): the event on an ABSOLUTE schedule, one per frame (200 a second at 240/48k), like the
 * hardware. The old relative 5 ms timer drifted to ~187 a second, the renderer then made up with extra frames per update,
 * and the game's aux effects (one frame per update) lost their block alignment. The period is trimmed by 2 % either way
 * to keep the device queue at 30-80 ms (its clock wins in the long run). */
static DWORD WINAPI frame_thread(LPVOID arg) {
    (void)arg;
    HANDLE t = CreateWaitableTimerExW(NULL, NULL, 0x00000002, TIMER_ALL_ACCESS);
    LARGE_INTEGER fq, next; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&next);
    for (;;) {
        double per = (double)g_frame / (double)g_rate;
        int q = audio_out_queued_ms();
        if (q >= 0 && q < 30) per *= 0.98; else if (q > 80) per *= 1.02;
        next.QuadPart += (LONGLONG)(per * (double)fq.QuadPart);
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        if (next.QuadPart < now.QuadPart - fq.QuadPart / 10) next = now;      /* 100 ms behind (a stall): do not burst to catch up */
        LONGLONG left = next.QuadPart - now.QuadPart;
        if (left > 0) {
            LARGE_INTEGER due; due.QuadPart = -(left * 10000000LL / fq.QuadPart);
            if (t && due.QuadPart < 0) { SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE); WaitForSingleObject(t, INFINITE); } else Sleep(1);
        }
        if (g_running && g_event) os_event_signal(g_event);
    }
    return 0;
}
static void r_config_init(Ctx *c) { g_rate = G32(A1) ? (uint32_t)G32(A1) : 48000; g_frame = G32(A1 + 4) ? (uint32_t)G32(A1 + 4) : 240; }
static void r_open(Ctx *c) {                          /* (AudioRendererHandle *, SystemEvent *, const Param &, void *, size_t) */
    g_rate = G32(A2) ? (uint32_t)G32(A2) : 48000; g_frame = G32(A2 + 4) ? (uint32_t)G32(A2 + 4) : 240;
    *(uint64_t *)(uintptr_t)A0 = 0x415544494f52ULL;  /* non-null handle */
    if (A1 && !g_event) { g_event = A1; os_event_init(A1, 1); CreateThread(NULL, 0, frame_thread, NULL, 0, NULL); }
    int out = audio_out_init();
    rt_log("audio", "OpenAudioRenderer: %u Hz, %u samples per frame, %u voices (mixer; output %s)", g_rate, g_frame, (uint32_t)G32(A2 + 16), out ? "on" : "NONE");
    RET(0);
}
static void r_start(Ctx *c) { g_running = 1; RET(0); }
static void r_stop(Ctx *c) { g_running = 0; }
static double g_acc;
static int g_multi = -1;                             /* SPLAT_AUDIO_MULTI=1: the old way (frames by wall clock per update) */
static void r_update(Ctx *c) {
    AcquireSRWLockExclusive(&g_lock);
    {   /* updates per second vs the 200 the hardware does (240 samples at 48 kHz) */
        static LARGE_INTEGER t0, fq; static long long n0, n;
        LARGE_INTEGER now; QueryPerformanceCounter(&now); n++;
        if (!t0.QuadPart) { QueryPerformanceFrequency(&fq); t0 = now; n0 = n; }
        double dt = (double)(now.QuadPart - t0.QuadPart) / (double)fq.QuadPart;
        if (dt >= 10.0) { rt_log("audio", "renderer updates: %.1f per second (hardware: %.1f); sound queued %d ms", (double)(n - n0) / dt, (double)g_rate / (double)g_frame, audio_out_queued_ms()); t0 = now; n0 = n; }
    }
    /* frames to render: the real time since the last update (the game's audio thread gets only ~190 of the 200 updates a
     * second; streams such as the news segment are timed by what is played), capped at 4 so a stall does not skip ahead.
     * Input replays: the game clock. SPLAT_AUDIO_PERUPDATE=1: one frame per update. */
    static LARGE_INTEGER last, qf; static int perupd = -1;
    if (perupd < 0) { perupd = getenv("SPLAT_AUDIO_PERUPDATE") && atoi(getenv("SPLAT_AUDIO_PERUPDATE")); QueryPerformanceFrequency(&qf); }
    if (g_multi < 0) g_multi = getenv("SPLAT_AUDIO_MULTI") && atoi(getenv("SPLAT_AUDIO_MULTI"));
    LARGE_INTEGER tnow; QueryPerformanceCounter(&tnow);
    double frames = 1.0;
    static int lock = -1; static double gt_last = -1;
    if (lock < 0) lock = getenv("SPLAT_INPUT_REPLAY") || getenv("SPLAT_INPUT_RECORD") || getenv("SPLAT_AUDIO_GAMECLOCK");
    if (lock) { double nvn_front_game_time(void); double gt = nvn_front_game_time();
        frames = gt_last < 0 ? 1.0 : (gt - gt_last) * (double)g_rate / (double)g_frame; if (frames > 16.0) frames = 16.0; if (frames < 0) frames = 0; gt_last = gt; }
    else if (!perupd && last.QuadPart) { frames = (double)(tnow.QuadPart - last.QuadPart) / (double)qf.QuadPart * (double)g_rate / (double)g_frame; if (frames > 4.0) frames = 4.0; }
    last = tnow;
    int nf;
    if (lock || perupd < 0 || g_multi) { g_acc += frames; nf = (int)g_acc; g_acc -= nf; }      /* replays: the game clock */
    else nf = 1;                                      /* the hardware's rule: one frame per update (the event keeps the pace) */
    for (int f = 0; f < nf; f++) render_frame();
    for (int i = 0; i < g_nvoices; i++) {
        Voice *v = g_voices[i];
        if (!v->valid || v->state != 0) continue;
        if (!v->qn && !v->starved) { v->starved = 1; g_ev[6]++;
            if (alog_on() && VSEC(v) >= 1.0) rt_log("audio", "voice %llx: ran dry (no buffers queued) after %.2f s played, %llu appended", (unsigned long long)v->key, VSEC(v), (unsigned long long)v->appended); }
    }
    if (alog_on()) {
        static LARGE_INTEGER ts; LARGE_INTEGER tn; QueryPerformanceCounter(&tn);
        if (!ts.QuadPart) ts = tn;
        if ((double)(tn.QuadPart - ts.QuadPart) / (double)qf.QuadPart >= 5.0) {
            ts = tn; int started = 0, dry = 0;
            for (int i = 0; i < g_nvoices; i++) { Voice *v = g_voices[i]; if (v->valid && v->state == 0) { started++; dry += v->starved; } }
            rt_log("audio", "summary: %d voices started, %d of them dry; output peak %.3f / %.3f", started, dry, audio_out_peak(0), audio_out_peak(1));
            for (int i = 0; i < g_nvoices; i++) { Voice *v = g_voices[i];      /* E078: long voices, fed vs played (a stream that never ends) */
                if (!v->valid || v->state != 0 || VSEC(v) < 10.0) continue;
                rt_log("audio", "  long voice %llx: played %.2f s, fed %.2f s, rate %u, queued %d, appended %llu, released %llu, end-of-stream buffers %d, loop buffers %d",
                       (unsigned long long)v->key, VSEC(v), (double)v->fed / (double)(v->rate ? v->rate : 48000), v->rate, v->qn, (unsigned long long)v->appended, (unsigned long long)v->released_n, v->eos_seen, v->loop_seen); }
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
 * State values of this SDK differ from nnheaders (newer): Splatoon 2 at 0x71016dcb20 does RequestAttach, then sleeps while
 * GetMemoryPoolState != 1, so Attached = 1. Detached = 2 is an assumption. Requests complete at once. */
enum { MP_INVALID = 0, MP_ATTACHED = 1, MP_DETACHED = 2 };
static void mp_acquire(Ctx *c) {
    AcquireSRWLockExclusive(&g_lock);
    Voice *p = rec(A1); p->pool_addr = A2; p->pool_size = A3; p->pool_state = MP_DETACHED;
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
static void depop(Voice *v) {                       /* the voice stops sounding now: its last output fades in its mix */
    Mix *d = v->dest ? mix_get(v->dest, 0) : NULL;
    if (d && v->state == 0) for (int j = 0; j < d->ch; j++) d->depop[j] += v->last[j];
    memset(v->last, 0, sizeof v->last);
}
static void v_acquire(Ctx *c) {                       /* (config, voice, int rate, int channels, format, int prio, const void *param, size_t) -> bool */
    AcquireSRWLockExclusive(&g_lock);
    Voice *v = rec(A1);
    int fresh = !v->valid;
    if (v->valid && v->state == 0) { g_ev[5]++; depop(v); }
    v->valid = 1; v->state = 1; v->rate = (uint32_t)A2; v->pitch = 1.0f; v->played = 0; v->qn = v->rn = 0; v->off = 0; v->fed = 0; v->eos_seen = v->loop_seen = 0;
    v->ch = (int)(uint32_t)A3; if (v->ch < 1) v->ch = 1; if (v->ch > VCH) v->ch = VCH;
    v->fmt = (int)(uint32_t)A4; v->vol = v->vol_prev = 1.0f; v->dest = 0; v->primed = 0; v->frac = 0; v->starved = 0;
    memset(v->mixv, 0, sizeof v->mixv); memset(v->mixv_prev, 0, sizeof v->mixv_prev); memset(v->bq, 0, sizeof v->bq); memset(v->last, 0, sizeof v->last);
    memset(v->coef, 0, sizeof v->coef); v->h1 = v->h2 = 0;
    if (v->fmt == 6 && A6 && A7 >= 32) { for (int k = 0; k < 16; k++) v->coef[k] = G16(A6 + 2 * k); if (A7 >= 38) { v->h1 = G16(A6 + 34); v->h2 = G16(A6 + 36); } }
    (void)fresh; if (!v->listed && g_nvoices < 2048) { g_voices[g_nvoices++] = v; v->listed = 1; }
    ReleaseSRWLockExclusive(&g_lock);
    RET(1);
}
static void v_release(Ctx *c) { AcquireSRWLockExclusive(&g_lock); Voice *v = rec(A1); if (v->valid) { if (v->state == 0) g_ev[4]++; depop(v); } v->valid = 0; v->qn = v->rn = 0; ReleaseSRWLockExclusive(&g_lock); }
static void v_valid(Ctx *c) { AcquireSRWLockExclusive(&g_lock); int ok = rec(A0)->valid; ReleaseSRWLockExclusive(&g_lock); RET(ok); }
static void v_set_state(Ctx *c) {
    AcquireSRWLockExclusive(&g_lock);
    Voice *v = rec(A0);
    if (alog_on() && v->state != (int)A1 && VSEC(v) >= 1.0)
        rt_log("audio", "voice %llx: state %d -> %d after %.2f s played (rate %u, pitch %.3f, %d buffers queued, %llu appended, %llu released)",
               (unsigned long long)v->key, v->state, (int)A1, VSEC(v), v->rate, v->pitch, v->qn, (unsigned long long)v->appended, (unsigned long long)v->released_n);
    int was = v->state;
    if (was == 0 && (int)A1 != 0) depop(v);
    if (was != (int)A1) g_ev[(int)A1 == 0 ? (was == 2 ? 1 : 0) : (int)A1 == 2 ? 3 : 2]++;
    v->state = (int)A1;
    if (v->state == 1) {                              /* stopped: every queued buffer is released */
        while (v->qn) release_head(v);
        v->off = 0; v->played = 0; v->primed = 0; v->frac = 0;
    } else if (v->state == 0 && was == 1) { v->primed = 0; v->frac = 0; memset(v->mixv_prev, 0, sizeof v->mixv_prev); }      /* start: fade in from silence */
    ReleaseSRWLockExclusive(&g_lock);
}
static void v_get_state(Ctx *c) { AcquireSRWLockExclusive(&g_lock); int s = rec(A0)->state; ReleaseSRWLockExclusive(&g_lock); RET(s); }
static void v_pitch(Ctx *c) { AcquireSRWLockExclusive(&g_lock); rec(A0)->pitch = c->v[0].f[0] > 0 ? c->v[0].f[0] : 1.0f; ReleaseSRWLockExclusive(&g_lock); }
static void v_volume(Ctx *c) { AcquireSRWLockExclusive(&g_lock); float f = c->v[0].f[0]; rec(A0)->vol = f >= 0 && f < 128.0f ? f : 0.0f; ReleaseSRWLockExclusive(&g_lock); }
static void v_mixvol(Ctx *c) {                        /* (voice, mix, float volume, int src, int dst) */
    AcquireSRWLockExclusive(&g_lock);
    Voice *v = rec(A0); int s = (int)(uint32_t)A2, d = (int)(uint32_t)A3; float f = c->v[0].f[0];
    if (s >= 0 && s < VCH && d >= 0 && d < MCH) v->mixv[s][d] = f >= -128.0f && f < 128.0f ? f : 0.0f;
    ReleaseSRWLockExclusive(&g_lock);
}
static void v_dest(Ctx *c) { AcquireSRWLockExclusive(&g_lock); { Voice *v = rec(A1); if (v->valid && v->state == 0 && v->dest != A2) { g_ev[7]++; depop(v); } } rec(A1)->dest = A2; ReleaseSRWLockExclusive(&g_lock); }
static void v_biquad(Ctx *c) {                        /* (voice, int index, const BiquadFilterParameter &) */
    AcquireSRWLockExclusive(&g_lock);
    Voice *v = rec(A0); int i = (int)(uint32_t)A1;
    if (i >= 0 && i < 2 && A2) {
        Biquad *b = &v->bq[i]; int on = G8(A2) != 0;
        if (on && !b->on) { memset(b->s0, 0, sizeof b->s0); memset(b->s1, 0, sizeof b->s1); }
        b->on = on;
        b->b0 = (float)G16(A2 + 2) / 16384.0f; b->b1 = (float)G16(A2 + 4) / 16384.0f; b->b2 = (float)G16(A2 + 6) / 16384.0f;
        b->a1 = (float)G16(A2 + 8) / 16384.0f; b->a2 = (float)G16(A2 + 10) / 16384.0f;
        if (alog_on() && (on || G32(A2 + 2) || G32(A2 + 6) || G16(A2 + 10))) { static int nb; if (nb++ < 40) { char hx[80]; int o = 0; for (int k = 0; k < 12; k++) o += snprintf(hx + o, sizeof hx - o, "%02x ", G8(A2 + k)); rt_log("audio", "biquad %d voice %llx raw %s-> on %d b %.3f %.3f %.3f a %.3f %.3f", i, (unsigned long long)A0, hx, on, b->b0, b->b1, b->b2, b->a1, b->a2); } }
    }
    ReleaseSRWLockExclusive(&g_lock);
}
static void v_append(Ctx *c) {                        /* (voice, const WaveBuffer *) -> bool */
    AcquireSRWLockExclusive(&g_lock);
    Voice *v = rec(A0);
    int ok = v->qn < 64;
    if (ok) {
        QBuf *b = &v->q[(v->qh + v->qn) & 63];
        b->wb = A1; b->addr = G64(A1); b->size = G64(A1 + 8); b->start = G32(A1 + 16); b->end = G32(A1 + 20); b->loop = G8(A1 + 24); b->eos = G8(A1 + 25); b->ctx = G64(A1 + 32);
        v->qn++; v->appended++;
        if (b->end > b->start) v->fed += (uint64_t)(b->end - b->start);
        v->eos_seen += b->eos; v->loop_seen += b->loop;
        if (alog_on() && (b->eos || b->loop) && (v->eos_seen + v->loop_seen) <= 6) {      /* E078: how a stream says it ends */
            rt_log("audio", "voice %llx: buffer with%s%s appended: samples %d..%d, fed %.2f s, played %.2f s, rate %u", (unsigned long long)v->key, b->eos ? " END-OF-STREAM" : "", b->loop ? " LOOP" : "", b->start, b->end, (double)v->fed / (double)(v->rate ? v->rate : 48000), VSEC(v), v->rate);
        }
        if (v->starved && alog_on()) rt_log("audio", "voice %llx: buffers again after running dry (%.2f s played)", (unsigned long long)v->key, VSEC(v));
        v->starved = 0;
    }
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

/* ---------------------------------------------------------------- mixes */
static void sub_acquire(Ctx *c) {                     /* (config, SubMix *, int rate, int bufferCount) -> bool */
    AcquireSRWLockExclusive(&g_lock);
    Mix *m = mix_get(A1, 1); int ok = m != NULL;
    if (m) { m->used = 1; m->final = 0; m->ch = (int)(uint32_t)A3; if (m->ch < 1) m->ch = 1; if (m->ch > MCH) m->ch = MCH; }
    rt_log("audio", "SubMix %llx: %d buffers, rate %d", (unsigned long long)A1, (int)(uint32_t)A3, (int)(uint32_t)A2);
    ReleaseSRWLockExclusive(&g_lock);
    RET(ok);
}
static void final_acquire(Ctx *c) {                   /* (config, FinalMix *, int bufferCount) -> bool */
    AcquireSRWLockExclusive(&g_lock);
    Mix *m = mix_get(A1, 1); int ok = m != NULL;
    if (m) { m->used = 1; m->final = 1; m->ch = (int)(uint32_t)A2; if (m->ch < 1) m->ch = 1; if (m->ch > MCH) m->ch = MCH; }
    rt_log("audio", "FinalMix %llx: %d buffers", (unsigned long long)A1, (int)(uint32_t)A2);
    ReleaseSRWLockExclusive(&g_lock);
    RET(ok);
}
static void sub_mixvol(Ctx *c) {                      /* (SubMix *, dest mix, float, int src, int dst) */
    AcquireSRWLockExclusive(&g_lock);
    Mix *m = mix_get(A0, 1); int s = (int)(uint32_t)A2, d = (int)(uint32_t)A3; float f = c->v[0].f[0];
    if (m && s >= 0 && s < MCH && d >= 0 && d < MCH) { m->vol[s][d] = f; if (!m->dest) m->dest = A1; }
    if (alog_on()) { static int n; if (n++ < 64) rt_log("audio", "SubMix %llx -> %llx: volume[%d][%d] = %.3f", (unsigned long long)A0, (unsigned long long)A1, s, d, f); }
    ReleaseSRWLockExclusive(&g_lock);
}
static void sub_dest(Ctx *c) {                        /* (config, SubMix *, dest) */
    AcquireSRWLockExclusive(&g_lock);
    Mix *m = mix_get(A1, 1); if (m) m->dest = A2;
    rt_log("audio", "SubMix %llx: destination %llx", (unsigned long long)A1, (unsigned long long)A2);
    ReleaseSRWLockExclusive(&g_lock);
}
static void sink_add(Ctx *c) {                        /* (config, DeviceSink *, FinalMix *, const int8 *input, int count, const char *name) -> Result */
    AcquireSRWLockExclusive(&g_lock);
    g_sink.key = A1; g_sink.mix = A2; g_sink.n = (int)(uint32_t)A4; if (g_sink.n > MCH) g_sink.n = MCH; if (g_sink.n < 0) g_sink.n = 0;
    char m[96]; int o = 0;
    for (int i = 0; i < g_sink.n; i++) { g_sink.in[i] = (int8_t)G8(A3 + i); o += snprintf(m + o, sizeof m - o, " %d", g_sink.in[i]); }
    rt_log("audio", "DeviceSink on FinalMix %llx: %d channels, inputs%s (%s)", (unsigned long long)A2, g_sink.n, m, A5 ? (const char *)(uintptr_t)A5 : "?");
    ReleaseSRWLockExclusive(&g_lock);
    RET(0);
}
static void sink_downmix(Ctx *c) { g_sink.downmix = (int)(A1 & 1); }

/* ---------------------------------------------------------------- aux */
static void aux_add(Ctx *c) {                         /* (config, Aux *, mix, void *send, void *ret, size_t) -> Result */
    AcquireSRWLockExclusive(&g_lock);
    Aux *a = aux_get(A1, 1);
    if (a) {
        a->used = 1; a->mix = A2; a->on = 0;
        a->size = (int)(A5 / 4);                      /* the game's ring size in samples (GetAuxSampleCount) */
        int cap = (int)(A5 / 4); if (cap < 4096) cap = 4096; if (cap > 1 << 20) cap = 1 << 20;
        if (cap != a->cap) { free(a->send); free(a->ret); a->send = calloc((size_t)cap, 4); a->ret = calloc((size_t)cap, 4); a->cap = cap; }
        a->sh = a->sn = a->rh = a->rn = 0;
    }
    rt_log("audio", "Aux %llx on mix %llx: ring %llu bytes", (unsigned long long)A1, (unsigned long long)A2, (unsigned long long)A5);
    ReleaseSRWLockExclusive(&g_lock);
    RET(0);
}
static void aux_remove(Ctx *c) { AcquireSRWLockExclusive(&g_lock); Aux *a = aux_get(A1, 0); if (a) { a->used = 0; a->on = 0; } rt_log("audio", "Aux %llx removed", (unsigned long long)A1); ReleaseSRWLockExclusive(&g_lock); }
static void aux_enable(Ctx *c) {
    AcquireSRWLockExclusive(&g_lock);
    Aux *a = aux_get(A0, 1); if (a) { a->on = (int)(A1 & 1); a->sh = a->sn = a->rh = a->rn = 0; a->primed = 0; }
    rt_log("audio", "Aux %llx %s", (unsigned long long)A0, (A1 & 1) ? "enabled" : "disabled");
    ReleaseSRWLockExclusive(&g_lock);
}
static void aux_io(Ctx *c) {                          /* (Aux *, const int8 *in, const int8 *out, int count) */
    AcquireSRWLockExclusive(&g_lock);
    Aux *a = aux_get(A0, 1); int n = (int)(uint32_t)A3; if (n > MCH) n = MCH; if (n < 0) n = 0;
    char m[160]; int o = 0;
    if (a) { a->n = n; for (int i = 0; i < n; i++) { a->in[i] = (int8_t)G8(A1 + i); a->out[i] = (int8_t)G8(A2 + i); o += snprintf(m + o, sizeof m - o, " %d->%d", a->in[i], a->out[i]); } }
    rt_log("audio", "Aux %llx: %d channels:%s", (unsigned long long)A0, n, m);
    ReleaseSRWLockExclusive(&g_lock);
}
static void aux_read(Ctx *c) {                        /* ReadAuxSendBuffer(aux, int32 *out, int count) -> samples read */
    AcquireSRWLockExclusive(&g_lock);
    Aux *a = aux_get(A0, 0); int want = (int)(uint32_t)A2, got = 0;
    int32_t *o = (int32_t *)(uintptr_t)A1;
    if (a && a->send && o) { while (got < want && a->sn > 0) { o[got++] = a->send[a->sh]; a->sh = (a->sh + 1) % a->cap; a->sn--; } }
    ReleaseSRWLockExclusive(&g_lock);
    if (alog_on()) {      /* 2026-12-09 (CPU check): the game's aux reads per second */
        static LONG64 calls, zero, wsum, gsum, t0; static LARGE_INTEGER fq; LARGE_INTEGER now; QueryPerformanceCounter(&now); if (!fq.QuadPart) { QueryPerformanceFrequency(&fq); t0 = now.QuadPart; }
        calls++; zero += got == 0; wsum += want; gsum += got;
        { static int nl; if (nl++ < 3) rt_log("audio", "aux read from %llx (caller lr): want %d got %d", (unsigned long long)c->x[30], want, got); }
        if (now.QuadPart - t0 > 5 * fq.QuadPart) { rt_log("audio", "aux reads in 5 s: %lld calls (%lld got nothing), asked %lld samples, got %lld; thread %lu", calls, zero, wsum, gsum, GetCurrentThreadId()); calls = zero = wsum = gsum = 0; t0 = now.QuadPart; }
    }
    RET(got);
}
static void aux_write(Ctx *c) {                       /* WriteAuxReturnBuffer(aux, const int32 *, int count) -> samples written */
    AcquireSRWLockExclusive(&g_lock);
    Aux *a = aux_get(A0, 0); int n = (int)(uint32_t)A2, put = 0;
    const int32_t *s = (const int32_t *)(uintptr_t)A1;
    if (a && a->ret && s) { while (put < n && a->rn < a->cap) { a->ret[(a->rh + a->rn) % a->cap] = s[put++]; a->rn++; } }
    ReleaseSRWLockExclusive(&g_lock);
    RET(put);
}
static void aux_rate(Ctx *c) { RET(g_rate); }
/* GetAuxSampleCount(aux): what its ring buffer holds, in WHOLE frames of all its channels (buffer / (channels x frame)
 * frames x channels x frame). The game reads with that count (ReadAuxSendBuffer returns what is there) and divides it by its
 * own "frames in the buffer" x channels to get its processing chunk (Splatoon 2: 32 KB ring, 6 channels -> 5 frames, 7200
 * samples -> chunks of 240). 2026-12-09: it returned 240 (then 1440): the game's output tap (nn::atk) got 24 / 48-sample
 * chunks, its ring writer and reader disagreed on the ring size, and the reader (f_71018847cc) looped around the ring
 * forever: one core busy all the time (aal::LowPrioWorkerThread), effects fed in wrong pieces. 0 before its channels are
 * set (SetAuxInputOutput comes after the enable). */
static void aux_count(Ctx *c) {
    AcquireSRWLockShared(&g_lock); Aux *a = aux_get(A0, 0); int ch = a && a->n > 0 ? a->n : 0, cap = a ? a->size : 0; ReleaseSRWLockShared(&g_lock);
    int per = ch * g_frame, frames = per > 0 ? cap / per : 0; if (per > 0 && frames < 1) frames = 1;
    if (alog_on()) { static int nl; if (nl++ < 3) rt_log("audio", "GetAuxSampleCount(%llx): %d channels, buffer %d samples -> %d frames, %d", (unsigned long long)A0, ch, cap, frames, frames * per); }
    RET(frames * per);
}

/* ---------------------------------------------------------------- sinks, devices, performance */
static void circ_read(Ctx *c) { RET(0); }
static void dev_channels(Ctx *c) { RET(2); }
static void dev_name(Ctx *c) { memset(P(0), 0, 0x100); strcpy(P(0), "AudioTvOutput"); }
static void dev_list(Ctx *c) { if ((int)A1 > 0) { memset(P(0), 0, 0x100); strcpy(P(0), "AudioTvOutput"); RET(1); } else RET(0); }
static void dev_notify(Ctx *c) { os_event_init(A0, 1); }   /* never signalled: the device never changes */
static void dev_volume(Ctx *c) { audio_out_set_game_volume(c->v[0].f[0]); }
static void in_open(Ctx *c) { RET(R_AUDIO_NOT_FOUND); }
static void perf_entries(Ctx *c) { if (A1) *(int32_t *)(uintptr_t)A1 = 0; RET(0); }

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
    {N("15AcquireFinalMixEPNS0_19AudioRendererConfigEPNS0_12FinalMixTypeEi"), final_acquire},
    {N("13AcquireSubMixEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeEii"), sub_acquire},
    {N("18SetSubMixMixVolumeEPNS0_10SubMixTypeEPNS0_12FinalMixTypeEfii"), sub_mixvol}, {N("18SetSubMixMixVolumeEPNS0_10SubMixTypeES2_fii"), sub_mixvol},
    {N("20SetSubMixDestinationEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeEPNS0_12FinalMixTypeE"), sub_dest},
    {N("20SetSubMixDestinationEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeES4_"), sub_dest},
    {N("15GetSubMixNodeIdEPKNS0_10SubMixTypeE"), node_id},
    {N("13AddDeviceSinkEPNS0_19AudioRendererConfigEPNS0_14DeviceSinkTypeEPNS0_12FinalMixTypeEPKaiPKc"), sink_add},
    {N("19SetDownMixParameterEPNS0_14DeviceSinkTypeEPKNS1_16DownMixParameterE"), nop},
    {N("26SetDownMixParameterEnabledEPNS0_14DeviceSinkTypeEb"), sink_downmix},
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
    {N("13SetVoicePitchEPNS0_9VoiceTypeEf"), v_pitch}, {N("14SetVoiceVolumeEPNS0_9VoiceTypeEf"), v_volume},
    {N("16SetVoicePriorityEPNS0_9VoiceTypeEi"), nop}, {N("14GetVoiceNodeIdEPKNS0_9VoiceTypeE"), node_id},
    {N("17SetVoiceMixVolumeEPNS0_9VoiceTypeEPNS0_10SubMixTypeEfii"), v_mixvol}, {N("17SetVoiceMixVolumeEPNS0_9VoiceTypeEPNS0_12FinalMixTypeEfii"), v_mixvol},
    {N("19SetVoiceDestinationEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEPNS0_10SubMixTypeE"), v_dest},
    {N("19SetVoiceDestinationEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEPNS0_12FinalMixTypeE"), v_dest},
    {N("29SetVoiceBiquadFilterParameterEPNS0_9VoiceTypeEiRKNS0_21BiquadFilterParameterE"), v_biquad},
    {N("16AppendWaveBufferEPNS0_9VoiceTypeEPKNS0_10WaveBufferE"), v_append},
    {N("21GetReleasedWaveBufferEPNS0_9VoiceTypeE"), v_released},
    {N("25GetVoicePlayedSampleCountEPKNS0_9VoiceTypeE"), v_played},
    {N("6AddAuxEPNS0_19AudioRendererConfigEPNS0_7AuxTypeEPNS0_10SubMixTypeEPvS7_m"), aux_add},
    {N("6AddAuxEPNS0_19AudioRendererConfigEPNS0_7AuxTypeEPNS0_12FinalMixTypeEPvS7_m"), aux_add},
    {N("9RemoveAuxEPNS0_19AudioRendererConfigEPNS0_7AuxTypeEPNS0_10SubMixTypeE"), aux_remove},
    {N("9RemoveAuxEPNS0_19AudioRendererConfigEPNS0_7AuxTypeEPNS0_12FinalMixTypeE"), aux_remove},
    {N("13SetAuxEnabledEPNS0_7AuxTypeEb"), aux_enable}, {N("14IsAuxRemovableEPKNS0_7AuxTypeE"), ret1},
    {N("16GetAuxSampleRateEPKNS0_7AuxTypeE"), aux_rate}, {N("17GetAuxSampleCountEPKNS0_7AuxTypeE"), aux_count},
    {N("17ReadAuxSendBufferEPNS0_7AuxTypeEPii"), aux_read}, {N("20WriteAuxReturnBufferEPNS0_7AuxTypeEPKii"), aux_write},
    {N("17SetAuxInputOutputEPNS0_7AuxTypeEPKaS4_i"), aux_io},
    {N("21GetActiveChannelCountEv"), dev_channels}, {N("24GetActiveAudioDeviceNameEPNS0_15AudioDeviceNameE"), dev_name},
    {N("19ListAudioDeviceNameEPNS0_15AudioDeviceNameEi"), dev_list},
    {N("36AcquireAudioDeviceSwitchNotificationEPNS_2os11SystemEventE"), dev_notify},
    {N("26SetAudioDeviceOutputVolumeEPKNS0_15AudioDeviceNameEf"), dev_volume},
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
