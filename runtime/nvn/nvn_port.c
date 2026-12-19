/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp glue for the graphics files ported from ssbu-recomp (runtime/nvn/): what they expect from SSBU's runtime and
 * this runtime names differently or does not have.
 *  - nvn_sdk_*: ssbu answers texture storage size / alignment / class with the lifted NVN code of its sdk.elf
 *    (nvn_sdk.c). Our sdk module is not lifted yet, so they come from our own Tegra block-linear layout below
 *    (formerly runtime/nvn_tex.c): GOB 64 B x 8 rows, block height <= 16 GOBs (bh <= 4) chosen per level,
 *    array layers aligned to one block, MSAA as 2x1 / 2x2 / 4x2 / 4x4 samples per pixel, linear = stride x rows.
 *    TODO(sdk): replace with the game's own NVN code once sdklift runs on Splatoon 2's sdk module.
 *  - Features of ssbu that have no counterpart here (rollback/run-ahead "r1", on-screen keyboard, hitch statistics,
 *    minidumps, the debug mode, album movies) answer "off". */
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <windows.h>
#include "runtime.h"
#include "hostrt.h"
#include "nvn_sdk.h"

/* SSBU 13.0.4 addresses (its shader-container store and prewarm): not used for other games; 0 keeps those paths off. */
uint64_t ga(uint64_t addr_13_0_4) { (void)addr_13_0_4; return 0; }

/* ---------------------------------------------------------------- texture storage (block-linear layout) */
typedef struct { uint8_t bpb, bw, bh; } SFmt;
static SFmt fmt_info(uint32_t f) {
    static const uint8_t astc[14][2] = {{4,4},{5,4},{5,5},{6,5},{6,6},{8,5},{8,6},{8,8},{10,5},{10,6},{10,8},{10,10},{12,10},{12,12}};
    SFmt r = {4, 1, 1};
    if (f >= 0x01 && f <= 0x04) r.bpb = 1;                       /* R8 */
    else if (f <= 0x09) r.bpb = 2;                               /* R16 */
    else if (f <= 0x0C) r.bpb = 4;                               /* R32 */
    else if (f <= 0x10) r.bpb = 2;                               /* RG8 */
    else if (f <= 0x15) r.bpb = 4;                               /* RG16 */
    else if (f <= 0x18) r.bpb = 8;                               /* RG32 */
    else if (f <= 0x1C) r.bpb = 4;                               /* RGB8 (rounded up to 4: never smaller than the real layout) */
    else if (f <= 0x21) r.bpb = 8;                               /* RGB16 (6 -> 8) */
    else if (f <= 0x24) r.bpb = 12;                              /* RGB32 */
    else if (f <= 0x28) r.bpb = 4;                               /* RGBA8 */
    else if (f <= 0x2D) r.bpb = 8;                               /* RGBA16 */
    else if (f <= 0x30) r.bpb = 16;                              /* RGBA32 */
    else if (f == 0x31) r.bpb = 1;                               /* STENCIL8 */
    else if (f == 0x32) r.bpb = 2;                               /* DEPTH16 */
    else if (f <= 0x35) r.bpb = 4;                               /* DEPTH24, DEPTH32F, DEPTH24_STENCIL8 */
    else if (f == 0x36) r.bpb = 8;                               /* DEPTH32F_STENCIL8 */
    else if (f <= 0x38) r.bpb = 4;                               /* RGBX8_SRGB, RGBA8_SRGB */
    else if (f <= 0x3C) r.bpb = 2;                               /* RGBA4, RGB5, RGB5A1, RGB565 */
    else if (f <= 0x40) r.bpb = 4;                               /* RGB10A2(UI), R11G11B10F, RGB9E5F */
    else if (f <= 0x50) {                                        /* DXT1/3/5, RGTC1/2, BPTC: 4x4 blocks */
        r.bw = r.bh = 4;
        r.bpb = (f == 0x41 || f == 0x42 || f == 0x45 || f == 0x46 || f == 0x49 || f == 0x4A) ? 8 : 16;
    } else if (f <= 0x68) {                                      /* *_UI2F / *_I2F: pairs in the order R8 R16 R32 RG8 RG16 RG32 RGB8 RGB16 RGB32 RGBA8 RGBA16 RGBA32 */
        static const uint8_t b[12] = {1, 2, 4, 2, 4, 8, 4, 8, 12, 4, 8, 16};
        r.bpb = b[(f - 0x51) / 2];
    } else if (f <= 0x70) r.bpb = 4;                             /* RGB10A2 variants, RGBX8 */
    else if (f <= 0x75) r.bpb = 8;                               /* RGBX16 */
    else if (f <= 0x78) r.bpb = 16;                              /* RGBX32 */
    else if (f <= 0x94) { int i = (int)((f - 0x79) % 14); r.bpb = 16; r.bw = astc[i][0]; r.bh = astc[i][1]; }   /* ASTC (+ SRGB) */
    else if (f <= 0x98) r.bpb = 2;                               /* BGR565, BGR5, BGR5A1, A1BGR5 */
    else if (f <= 0x9C) r.bpb = 4;                               /* BGRX8, BGRA8 (+ SRGB) */
    return r;
}

static int pick_bh(uint64_t rows, int cap) { int b = 0; while (b < cap && (8ULL << b) < rows) b++; return b; }
static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

static void layout(const NvnSdkTexBuilder *b, uint64_t *size, uint64_t *align) {
    SFmt f = fmt_info(b->format);
    uint32_t w = b->width ? b->width : 1, h = b->height ? b->height : 1, d = b->depth ? b->depth : 1, layers = 1;
    uint32_t levels = b->levels ? b->levels : 1;
    switch (b->target) {
    case 0: case 0xA: h = 1; d = 1; break;                       /* 1D, buffer */
    case 3: layers = h; h = 1; d = 1; break;                     /* 1D array: height = layers */
    case 4: case 6: layers = d; d = 1; break;                    /* 2D (multisample) array */
    case 8: layers = 6; d = 1; break;                            /* cubemap */
    case 9: layers = d; d = 1; break;                            /* cubemap array: depth = 6 * n */
    case 2: break;                                               /* 3D */
    default: d = 1; break;                                       /* 2D, 2D MS, rectangle */
    }
    if (b->samples > 1) {                                        /* MSAA: 2x -> 2x1, 4x -> 2x2, 8x -> 4x2, 16x -> 4x4 samples per pixel */
        w *= b->samples >= 8 ? 4 : 2;
        h *= b->samples >= 16 ? 4 : b->samples >= 4 ? 2 : 1;
    }
    if (b->flags & 0x10) {                                       /* linear */
        uint64_t stride = b->stride ? b->stride : align_up((uint64_t)((w + f.bw - 1) / f.bw) * f.bpb, 32);
        *size = stride * ((h + f.bh - 1) / f.bh) * d * layers;
        *align = 512;
        return;
    }
    uint64_t rows0 = (h + f.bh - 1) / f.bh;
    int bh0 = pick_bh(rows0, 4), bd0 = 0;
    while (bd0 < 5 && (1u << bd0) < d) bd0++;
    uint64_t layer = 0;
    for (uint32_t l = 0; l < levels; l++) {
        uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1, ld = d >> l ? d >> l : 1;
        uint64_t bx = (lw + f.bw - 1) / f.bw, by = (lh + f.bh - 1) / f.bh;
        int bh = pick_bh(by, bh0), bd = 0;
        while (bd < bd0 && (1u << bd) < ld) bd++;
        layer += align_up(bx * f.bpb, 64) * align_up(by, 8ULL << bh) * align_up(ld, 1ULL << bd);
    }
    uint64_t block = 512ULL << (bh0 + bd0);
    if (layers > 1) layer = align_up(layer, block);
    *size = align_up(layer * layers, 512);
    *align = block;
}


uint64_t nvn_sdk_texture_storage_size(Ctx *c, const NvnSdkTexBuilder *b) { (void)c; uint64_t s, a; layout(b, &s, &a); return s; }
uint64_t nvn_sdk_texture_storage_alignment(Ctx *c, const NvnSdkTexBuilder *b) { (void)c; uint64_t s, a; layout(b, &s, &a); return a; }
/* storage class = 0x100 | GPU memory kind: block linear -> 0xfe (generic_16Bx2), pitch -> 0 */
uint32_t nvn_sdk_texture_storage_class(Ctx *c, const NvnSdkTexBuilder *b) { (void)c; return b->flags & 0x10 ? 0x100 : 0x1fe; }
uint32_t nvn_sdk_texture_raw_storage_class(Ctx *c, const NvnSdkTexBuilder *b) { return nvn_sdk_texture_storage_class(c, b); }
void nvn_sdk_texture_sparse_layout(Ctx *c, const NvnSdkTexBuilder *b, uint32_t out[4]) { (void)c; (void)b; out[0] = out[1] = out[2] = out[3] = 0; }
int nvn_sdk_tex_storage_class(Ctx *c, const NvnSdkTexBuilder *b, uint32_t *out) { *out = nvn_sdk_texture_storage_class(c, b); return 1; }
int nvn_sdk_tex_raw_storage_class(Ctx *c, const NvnSdkTexBuilder *b, uint32_t *out) { *out = nvn_sdk_texture_raw_storage_class(c, b); return 1; }
int nvn_sdk_tex_sparse_layout(Ctx *c, const NvnSdkTexBuilder *b, uint32_t out[4]) { nvn_sdk_texture_sparse_layout(c, b, out); return 1; }
int nvn_sdk_tex_storage_size(Ctx *c, const NvnSdkTexBuilder *b, uint32_t *out) { *out = (uint32_t)nvn_sdk_texture_storage_size(c, b); return 1; }
int nvn_sdk_format_known(uint32_t format) { return format >= 1 && format <= 0x9c; }
int nvn_sdk_selftest(Ctx *c) { (void)c; return 0; }

/* ---------------------------------------------------------------- ssbu runtime services, answered "off" */
void trace_printf(const char *fmt, ...) {
    char buf[1024]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    size_t n = strlen(buf); if (n && buf[n - 1] == '\n') buf[n - 1] = 0;
    rt_log("gfx", "%s", buf);
}
uint64_t album_movie_native_window(void) { return 0; }
void debug_mode_frame(long long frame) { (void)frame; }
int diag_minidump(EXCEPTION_POINTERS *ep, const char *why) { (void)ep; (void)why; return 0; }
int diag_report_path(char *out, size_t size, const char *suffix) { (void)out; (void)size; (void)suffix; return 0; }
const char *os_thread_name_of(DWORD tid);               /* os_threads.c */
const char *guest_thread_name_of(DWORD tid) { return os_thread_name_of(tid); }
void hitch_frame(long long frame, double ms, int battle) { (void)frame; (void)ms; (void)battle; }
void hitch_init(void) {}
void hitch_pacing(int on) { (void)on; }
void hitch_wait_render(int on) { (void)on; }
void hitch_report(FILE *out) { (void)out; }
int oe_exit_request(void) { return 0; }                  /* 0: the close button ends the game now, through report_and_exit (logs + caches written) */
void os_event_init(uint64_t key, int autoclear);          /* os_threads.c */
void os_event_signal(uint64_t key);
void os_init_event(uint64_t key, int autoclear) { os_event_init(key, autoclear); }
void os_signal_event(uint64_t key) { os_event_signal(key); }
int osk_active(void) { return 0; }
int osk_key(UINT msg, WPARAM w) { (void)msg; (void)w; return 0; }
void osk_size(int *w, int *h) { *w = *h = 0; }
int osk_take(uint32_t *dst, LONG *seen) { (void)dst; (void)seen; return 0; }
int r1_on(void) { return 0; }
int r1_ra_phase(void) { return 0; }
int r1_ra_present_mode(void) { return 0; }
int r1_ra_quiet(void) { return 0; }
int g_hitch_ms;
volatile const char *g_hitch_rt;
volatile uint64_t g_hitch_rt_arg;
void hitch_set_render(void) {}
void input_frame_draws(int draws) { (void)draws; }          /* ssbu nnhid.c: scripted input waits for a draw count */
int album_movie_push_frame(const uint8_t *rgba, int w, int h, int stride, int bottom_up) { (void)rgba; (void)w; (void)h; (void)stride; (void)bottom_up; return 0; }
void album_movie_frame_source_attach(void) {}

/* ---------------------------------------------------------------- imports the ported files do not register */
static void port_ret0(Ctx *c) { c->x[0] = 0; }
static const ImportDef port_defs[] = {
    {"_ZN2nn2vi19SetLayerScalingModeEPNS0_5LayerENS0_11ScalingModeE", port_ret0},
};
/* the graphics report (frames, draws, render targets, Vulkan back end) into <log dir>/gfx_report.txt when the run ends */
void nvn_gl_report(FILE *out);
void rt_at_exit(void (*fn)(const char *));
static void port_exit(const char *dir) {
    char path[512]; snprintf(path, sizeof path, "%s/gfx_report.txt", dir ? dir : ".");
    FILE *f = fopen(path, "w"); if (!f) return;
    FILE *old = stdout; (void)old;
    nvn_gl_report(f); fclose(f);
}
void nvn_port_register(void) { register_imports(port_defs, (int)(sizeof port_defs / sizeof port_defs[0])); rt_at_exit(port_exit); }
