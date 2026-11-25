/* SPDX-License-Identifier: GPL-3.0-or-later
 * NVN textures: builder state, storage size / alignment, textures, window images (game-agnostic).
 * Storage size is computed with the Tegra X1 block-linear layout (as documented by yuzu / Ryujinx / nouveau), not by the
 * SDK's own code (ssbu-recomp lifts the SDK for this; our SDK is 3.4.1, whose internals differ). What matters is that
 * the size is never smaller than the layout our backend will read and that the alignment covers one block:
 *   GOB = 64 bytes x 8 rows (512 bytes); a block is 1 << bh GOBs high (bh = smallest with 8 << bh >= rows, at most 4)
 *   and 1 << bd deep. Each mip level re-picks bh/bd (never above level 0's). Array layers are aligned to one block.
 * Linear textures (NVN_TEXTURE_FLAGS_LINEAR 0x10): stride * rows per level. Enum values: open-ead nnheaders nvn.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "hostrt.h"
#include "vk_display.h"

#define A0 (c->x[0])
#define A1 (c->x[1])
#define A2 (c->x[2])
#define A3 (c->x[3])
#define RET(v) (c->x[0] = (uint64_t)(v))

/* ---------------------------------------------------------------- formats: bytes per block, block width / height */
typedef struct { uint8_t bpb, bw, bh; } Fmt;
static Fmt fmt_info(uint32_t f) {
    static const uint8_t astc[14][2] = {{4,4},{5,4},{5,5},{6,5},{6,6},{8,5},{8,6},{8,8},{10,5},{10,6},{10,8},{10,10},{12,10},{12,12}};
    Fmt r = {4, 1, 1};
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

/* ---------------------------------------------------------------- builders and textures (side table) */
typedef struct Tex {
    uint64_t key; struct Tex *next;
    uint32_t flags, target, width, height, depth, levels, format, samples;
    uint64_t stride, pool, offset;
    uint64_t size, align;                                        /* textures: computed at Initialize */
} Tex;
static Tex *g_tex[4096];
static SRWLOCK g_tex_lock = SRWLOCK_INIT;
static Tex *tobj(uint64_t key) {
    unsigned h = (unsigned)((key >> 3) * 2654435761u) & 4095;
    AcquireSRWLockExclusive(&g_tex_lock);
    Tex *t = g_tex[h];
    while (t && t->key != key) t = t->next;
    if (!t) { t = calloc(1, sizeof *t); t->key = key; t->next = g_tex[h]; g_tex[h] = t; }
    ReleaseSRWLockExclusive(&g_tex_lock);
    return t;
}
static int pick_bh(uint64_t rows, int cap) { int b = 0; while (b < cap && (8ULL << b) < rows) b++; return b; }
static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

static void layout(const Tex *b, uint64_t *size, uint64_t *align) {
    Fmt f = fmt_info(b->format);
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

static void tb_defaults(Ctx *c) { Tex *t = tobj(A0); uint64_t k = t->key; Tex *n = t->next; memset(t, 0, sizeof *t); t->key = k; t->next = n; t->target = 1; t->levels = 1; t->depth = 1; t->width = t->height = 1; }
static void tb_nop(Ctx *c) { (void)c; }
static void tb_flags(Ctx *c) { tobj(A0)->flags = (uint32_t)A1; }
static void tb_target(Ctx *c) { tobj(A0)->target = (uint32_t)A1; }
static void tb_width(Ctx *c) { tobj(A0)->width = (uint32_t)A1; }
static void tb_height(Ctx *c) { tobj(A0)->height = (uint32_t)A1; }
static void tb_depth(Ctx *c) { tobj(A0)->depth = (uint32_t)A1; }
static void tb_size1d(Ctx *c) { Tex *t = tobj(A0); t->width = (uint32_t)A1; t->height = t->depth = 1; }
static void tb_size2d(Ctx *c) { Tex *t = tobj(A0); t->width = (uint32_t)A1; t->height = (uint32_t)A2; t->depth = 1; }
static void tb_size3d(Ctx *c) { Tex *t = tobj(A0); t->width = (uint32_t)A1; t->height = (uint32_t)A2; t->depth = (uint32_t)A3; }
static void tb_levels(Ctx *c) { tobj(A0)->levels = (uint32_t)A1; }
static void tb_format(Ctx *c) { tobj(A0)->format = (uint32_t)A1; }
static void tb_samples(Ctx *c) { tobj(A0)->samples = (uint32_t)A1; }
static void tb_stride(Ctx *c) { tobj(A0)->stride = A1; }
static void tb_storage(Ctx *c) { Tex *t = tobj(A0); t->pool = A1; t->offset = A2; }       /* (builder, pool, offset) */
static void tb_size(Ctx *c) {
    uint64_t s, a; Tex *t = tobj(A0); layout(t, &s, &a);
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 8) rt_log("gfx", "texture %ux%ux%u fmt 0x%x levels %u target %u flags %x -> size %#llx align %#llx",
                                             t->width, t->height, t->depth, t->format, t->levels, t->target, t->flags, (unsigned long long)s, (unsigned long long)a);
    RET(s);
}
static void tb_align(Ctx *c) { uint64_t s, a; layout(tobj(A0), &s, &a); RET(a); }
static void tb_storage_class(Ctx *c) { RET(0x100 | ((tobj(A0)->flags & 0x10) ? 0x00 : 0xfe)); }   /* 0x100 | memory kind: 0xfe generic block-linear, 0 pitch */
static void tex_init(Ctx *c) {                              /* (texture, builder) */
    Tex *t = tobj(A0), *b = tobj(A1);
    uint64_t k = t->key; Tex *n = t->next;
    *t = *b; t->key = k; t->next = n;
    layout(t, &t->size, &t->align);
    RET(1);
}
static void tex_finalize(Ctx *c) { (void)c; }
static void tex_get_width(Ctx *c) { RET(tobj(A0)->width); }
static void tex_get_height(Ctx *c) { RET(tobj(A0)->height); }
static void tex_get_depth(Ctx *c) { RET(tobj(A0)->depth); }
static void tex_get_levels(Ctx *c) { RET(tobj(A0)->levels); }
static void tex_get_format(Ctx *c) { RET(tobj(A0)->format); }
static void tex_get_target(Ctx *c) { RET(tobj(A0)->target); }
static void tex_get_flags(Ctx *c) { RET(tobj(A0)->flags); }
static void tex_get_size(Ctx *c) { RET(tobj(A0)->size); }
static void tex_get_pool(Ctx *c) { RET(tobj(A0)->pool); }
static void tex_get_offset(Ctx *c) { RET(tobj(A0)->offset); }

/* ---------------------------------------------------------------- handles, queues, windows */
static void dev_texture_handle(Ctx *c) { RET(((A2 & 0xfffff) << 20) | (A1 & 0xfffff)); }        /* (device, textureID, samplerID) */
static void dev_image_handle(Ctx *c) { RET(A1 & 0xfffff); }
static void qb_memory_size(Ctx *c) { RET(0x40000); }                                               /* queue's internal memory: generous */
static void ret_true(Ctx *c) { RET(1); }
typedef struct { uint64_t key; int count, next; } Win;
static Win g_win[16];
static Win *win(uint64_t key) { for (int i = 0; i < 16; i++) if (g_win[i].key == key || !g_win[i].key) { g_win[i].key = key; return &g_win[i]; } return &g_win[15]; }
static void wb_textures(Ctx *c) { win(A0)->count = (int)A1; }          /* (builder, count, textures): kept on the builder key */
static void win_init(Ctx *c) { Win *b = win(A1), *w = win(A0); w->count = b->count ? b->count : 2; w->next = 0; rt_log("gfx", "window %llx: %d textures", (unsigned long long)A0, w->count); RET(1); }
static void queue_acquire(Ctx *c) {                                    /* nvnQueueAcquireTexture(queue, window, int *index) -> 0 success */
    Win *w = win(A1);
    if (A2) wr32(A2, (uint32_t)w->next);
    w->next = (w->next + 1) % (w->count ? w->count : 2);
    RET(0);
}
static void window_acquire(Ctx *c) {                                   /* nvnWindowAcquireTexture(window, sync, int *index) -> 0 success */
    Win *w = win(A0);
    if (A2) wr32(A2, (uint32_t)w->next);
    w->next = (w->next + 1) % (w->count ? w->count : 2);
    RET(0);
}

/* nvnQueuePresentTexture(queue, window, int index): no display yet, but frames are paced as the console's vsync paces
 * them (present interval 1 = 60 Hz; nvnWindowBuilderSetPresentInterval / nvnWindowSetPresentInterval), so the
 * game's frame-counted timers run at real speed. SPLAT_NOPACE=1 turns it off. */
static int g_present_interval = 1;
static void present_interval(Ctx *c) { g_present_interval = (int)c->x[1]; }
static void queue_present(Ctx *c) {
    static LARGE_INTEGER freq, next;
    static int off = -1;
    static long frames;
    if (++frames % 600 == 0) rt_log("gfx", "present: frame %ld", frames);
    if (off < 0) off = getenv("SPLAT_NOPACE") != NULL;
    if (off || g_present_interval <= 0) return;
    LARGE_INTEGER now;
    if (!freq.QuadPart) { QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&next); }
    next.QuadPart += freq.QuadPart * g_present_interval / 60;
    QueryPerformanceCounter(&now);
    if (now.QuadPart > next.QuadPart + freq.QuadPart / 10) next = now;        /* fell far behind: don't rush to catch up */
    while (now.QuadPart < next.QuadPart) {
        LONGLONG ms = (next.QuadPart - now.QuadPart) * 1000 / freq.QuadPart;
        if (ms > 1) Sleep((DWORD)(ms - 1)); else SwitchToThread();
        QueryPerformanceCounter(&now);
    }
    (void)c;
    float clr[4] = {0.05f, 0.05f, 0.08f + 0.1f * (float)((frames / 30) & 1), 1.0f};   /* G1: no draw back end yet */
    vkdisp_present(clr);
}
ImportFn nvn_tex_pick(const char *name) {
    static const struct { const char *name; ImportFn fn; } t[] = {
        {"nvnTextureBuilderSetDefaults", tb_defaults}, {"nvnTextureBuilderSetDevice", tb_nop}, {"nvnTextureBuilderSetFlags", tb_flags},
        {"nvnTextureBuilderSetTarget", tb_target}, {"nvnTextureBuilderSetWidth", tb_width}, {"nvnTextureBuilderSetHeight", tb_height},
        {"nvnTextureBuilderSetDepth", tb_depth}, {"nvnTextureBuilderSetSize1D", tb_size1d}, {"nvnTextureBuilderSetSize2D", tb_size2d},
        {"nvnTextureBuilderSetSize3D", tb_size3d}, {"nvnTextureBuilderSetLevels", tb_levels}, {"nvnTextureBuilderSetFormat", tb_format},
        {"nvnTextureBuilderSetSamples", tb_samples}, {"nvnTextureBuilderSetStride", tb_stride}, {"nvnTextureBuilderSetStorage", tb_storage},
        {"nvnTextureBuilderSetSwizzle", tb_nop}, {"nvnTextureBuilderSetDepthStencilMode", tb_nop},
        {"nvnTextureBuilderSetPackagedTextureData", tb_nop}, {"nvnTextureBuilderSetPackagedTextureLayout", tb_nop},
        {"nvnTextureBuilderGetStorageSize", tb_size}, {"nvnTextureBuilderGetStorageAlignment", tb_align},
        {"nvnTextureBuilderGetStorageClass", tb_storage_class},
        {"nvnTextureInitialize", tex_init}, {"nvnTextureFinalize", tex_finalize},
        {"nvnTextureGetWidth", tex_get_width}, {"nvnTextureGetHeight", tex_get_height}, {"nvnTextureGetDepth", tex_get_depth},
        {"nvnTextureGetLevels", tex_get_levels}, {"nvnTextureGetFormat", tex_get_format}, {"nvnTextureGetTarget", tex_get_target},
        {"nvnTextureGetFlags", tex_get_flags}, {"nvnTextureGetStorageSize", tex_get_size},
        {"nvnTextureGetMemoryPool", tex_get_pool}, {"nvnTextureGetMemoryOffset", tex_get_offset},
        {"nvnDeviceGetTextureHandle", dev_texture_handle}, {"nvnDeviceGetImageHandle", dev_image_handle},
        {"nvnQueueBuilderGetQueueMemorySize", qb_memory_size},
        {"nvnProgramSetShaders", ret_true}, {"nvnMemoryPoolMapVirtual", ret_true},
        {"nvnWindowBuilderSetTextures", wb_textures}, {"nvnWindowInitialize", win_init},
        {"nvnQueuePresentTexture", queue_present}, {"nvnWindowBuilderSetPresentInterval", present_interval},
        {"nvnWindowSetPresentInterval", present_interval},
        {"nvnQueueAcquireTexture", queue_acquire}, {"nvnWindowAcquireTexture", window_acquire},
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) if (!strcmp(name, t[i].name)) return t[i].fn;
    return NULL;
}
