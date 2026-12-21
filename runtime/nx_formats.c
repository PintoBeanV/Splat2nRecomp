/* SPDX-License-Identifier: GPL-3.0-or-later
 * Small Nintendo Switch file format helpers. See nx_formats.h. */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "nx_formats.h"
#include "nvn/tex_decode.h"

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

uint8_t *yaz0_decode(const uint8_t *src, size_t n, size_t *out_n) {
    if (n < 16 || memcmp(src, "Yaz0", 4)) return NULL;
    size_t size = be32(src + 4), o = 0, i = 16;
    uint8_t *out = malloc(size ? size : 1);
    if (!out) return NULL;
    while (o < size) {
        if (i >= n) { free(out); return NULL; }
        uint8_t code = src[i++];
        for (int b = 0; b < 8 && o < size; b++) {
            if (code & (0x80 >> b)) { if (i >= n) { free(out); return NULL; } out[o++] = src[i++]; continue; }
            if (i + 1 >= n) { free(out); return NULL; }
            uint32_t b1 = src[i], b2 = src[i + 1], len;
            i += 2;
            size_t dist = ((b1 & 15) << 8 | b2) + 1;
            if (b1 >> 4) len = (b1 >> 4) + 2;
            else { if (i >= n) { free(out); return NULL; } len = src[i++] + 0x12u; }
            if (dist > o) { free(out); return NULL; }
            for (uint32_t k = 0; k < len && o < size; k++, o++) out[o] = out[o - dist];
        }
    }
    *out_n = size;
    return out;
}

uint8_t *yaz0_store(const uint8_t *src, size_t n, size_t *out_n) {
    size_t cap = 16 + n + (n + 7) / 8, o = 16;
    uint8_t *out = malloc(cap);
    if (!out) return NULL;
    memset(out, 0, 16); memcpy(out, "Yaz0", 4);
    out[4] = (uint8_t)(n >> 24); out[5] = (uint8_t)(n >> 16); out[6] = (uint8_t)(n >> 8); out[7] = (uint8_t)n;
    for (size_t i = 0; i < n; i += 8) {
        size_t k = n - i < 8 ? n - i : 8;
        out[o++] = (uint8_t)(0xff00 >> k);               /* k literal bytes follow */
        memcpy(out + o, src + i, k); o += k;
    }
    *out_n = o;
    return out;
}

int sarc_find(const uint8_t *d, size_t n, const char *name, size_t *off, size_t *len) {
    if (n < 0x14 || memcmp(d, "SARC", 4)) return 0;
    int le = d[6] == 0xff && d[7] == 0xfe;
#define U16(p) (le ? (uint32_t)(p)[0] | (uint32_t)(p)[1] << 8 : (uint32_t)(p)[0] << 8 | (p)[1])
#define U32(p) (le ? (uint32_t)(p)[0] | (uint32_t)(p)[1] << 8 | (uint32_t)(p)[2] << 16 | (uint32_t)(p)[3] << 24 : be32(p))
    size_t hdr = U16(d + 4), data = U32(d + 0xc), p = hdr;
    if (p + 12 > n || memcmp(d + p, "SFAT", 4)) return 0;
    uint32_t count = U16(d + p + 6);
    size_t nodes = p + 12, names = nodes + (size_t)count * 16;
    if (names + 8 > n || memcmp(d + names, "SFNT", 4)) return 0;
    names += 8;
    for (uint32_t k = 0; k < count; k++) {
        const uint8_t *e = d + nodes + (size_t)k * 16;
        uint32_t attr = U32(e + 4), s = U32(e + 8), t = U32(e + 12);
        if (!(attr >> 24)) continue;
        size_t at = names + (size_t)(attr & 0xffffff) * 4;
        if (at >= n || strncmp((const char *)d + at, name, n - at)) continue;
        if (data + t > n || s > t) return 0;
        *off = data + s; *len = t - s;
        return 1;
    }
#undef U16
#undef U32
    return 0;
}

size_t nx_blocklinear_offset(uint32_t x, uint32_t y, uint32_t row_bytes, uint32_t bpp, uint32_t bh) {
    size_t xb = (size_t)x * bpp, gobs_x = (row_bytes + 63) / 64;
    size_t block = (y / (8 * bh)) * gobs_x + xb / 64;
    return block * 512 * bh + ((y / 8) % bh) * 512 + ((xb % 64) / 32) * 256 + ((y % 8) / 2) * 64 + ((xb % 32) / 16) * 32 + (y % 2) * 16 + (xb % 16);
}

/* ---------------------------------------------------------------- archives in the game's file system */
static uint8_t *read_all(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = sz > 0 ? malloc((size_t)sz) : NULL;
    if (d && fread(d, 1, (size_t)sz, f) != (size_t)sz) { free(d); d = NULL; }
    fclose(f);
    *n = d ? (size_t)sz : 0;
    return d;
}
static uint8_t *unyaz(uint8_t *d, size_t *n) {           /* takes d; returns it plain */
    if (d && *n >= 16 && !memcmp(d, "Yaz0", 4)) { size_t m; uint8_t *p = yaz0_decode(d, *n, &m); free(d); *n = p ? m : 0; return p; }
    return d;
}
uint8_t *nx_archive_file(const char *host_path, const char *inner, size_t *out_n) {
    size_t n; uint8_t *d = unyaz(read_all(host_path, &n), &n);
    char part[256];
    while (d && inner && *inner) {
        const char *slash = strchr(inner, '/');
        size_t len = strlen(inner);
        /* the longest name that is a file of this archive: SARC names hold slashes ("timg/__Combined.bntx") */
        size_t off = 0, flen = 0; int found = 0; const char *next = NULL;
        for (const char *cut = inner + len; cut && cut > inner; ) {
            size_t k = (size_t)(cut - inner);
            if (k < sizeof part) {
                memcpy(part, inner, k); part[k] = 0;
                if (sarc_find(d, n, part, &off, &flen)) { found = 1; next = *cut ? cut + 1 : cut; break; }
            }
            const char *prev = NULL;                     /* the previous slash before cut */
            for (const char *q = inner; q < cut; q++) if (*q == '/') prev = q;
            cut = prev;
        }
        (void)slash;
        if (!found) { free(d); return NULL; }
        uint8_t *sub = malloc(flen ? flen : 1);
        if (!sub) { free(d); return NULL; }
        memcpy(sub, d + off, flen); free(d);
        n = flen; d = unyaz(sub, &n);
        inner = next;
    }
    if (d) *out_n = n;
    return d;
}

/* ---------------------------------------------------------------- BNTX textures */
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static int bntx_nvn_format(uint32_t f) {                 /* BNTX format (type << 8 | kind; kind 6 = sRGB) -> NVN format */
    uint32_t t = f >> 8, srgb = (f & 0xff) == 6;
    switch (t) {
    case 0x0b: return srgb ? 0x38 : 0x25;
    case 0x1a: return srgb ? 0x46 : 0x42;
    case 0x1b: return srgb ? 0x47 : 0x43;
    case 0x1c: return srgb ? 0x48 : 0x44;
    case 0x1d: return (f & 0xff) == 2 ? 0x4A : 0x49;
    case 0x1e: return (f & 0xff) == 2 ? 0x4C : 0x4B;
    case 0x20: return srgb ? 0x4E : 0x4D;
    }
    if (t >= 0x2d && t <= 0x3a) return (srgb ? 0x87 : 0x79) + (int)(t - 0x2d);
    return 0;
}
typedef struct { const char *name; size_t nlen; int w, h, bhl, tile, nvn; uint32_t fmt; uint64_t data, size; } Brti;
static int brti_at(const uint8_t *d, size_t n, size_t p, Brti *t) {
    if (p + 0x78 > n || memcmp(d + p, "BRTI", 4)) return 0;
    const uint8_t *b = d + p;
    t->tile = b[0x12] | b[0x13] << 8;
    t->fmt = le32(b + 0x1c); t->w = (int)le32(b + 0x24); t->h = (int)le32(b + 0x28); t->bhl = (int)le32(b + 0x34);
    t->size = le32(b + 0x50);
    uint64_t na = le64(b + 0x60), ptrs = le64(b + 0x70);
    if (na + 2 > n || ptrs + 8 > n || t->w <= 0 || t->h <= 0 || t->w > 16384 || t->h > 16384) return 0;
    t->nlen = (size_t)(d[na] | d[na + 1] << 8); t->name = (const char *)d + na + 2;
    if (na + 2 + t->nlen > n) return 0;
    t->data = le64(d + ptrs);
    if (t->data + t->size > n) return 0;
    t->nvn = bntx_nvn_format(t->fmt);
    return 1;
}
void nx_bntx_list(const uint8_t *d, size_t n, void (*fn)(const char *, int, int, uint32_t, void *), void *u) {
    if (n < 0x20 || memcmp(d, "BNTX", 4)) return;
    for (size_t p = 0; p + 4 <= n; p += 8) {             /* the headers are 8-byte aligned */
        Brti t; char name[256];
        if (d[p] != 'B' || !brti_at(d, n, p, &t)) continue;
        snprintf(name, sizeof name, "%.*s", (int)t.nlen, t.name);
        fn(name, t.w, t.h, t.fmt, u);
    }
}
uint8_t *nx_bntx_blocks(const uint8_t *d, size_t n, const char *name, int *w, int *h, int *nvn, size_t *out_n) {
    if (n < 0x20 || memcmp(d, "BNTX", 4)) return NULL;
    size_t want = strlen(name);
    for (size_t p = 0; p + 4 <= n; p += 8) {
        Brti t;
        if (d[p] != 'B' || !brti_at(d, n, p, &t) || t.nlen != want || memcmp(t.name, name, want)) continue;
        const TexFormat *f = t.nvn ? tex_format(t.nvn) : NULL;
        if (!f) return NULL;
        int ew = (t.w + f->bw - 1) / f->bw, eh = (t.h + f->bh - 1) / f->bh;
        size_t lin_n = (size_t)ew * eh * f->bpb;
        uint8_t *lin = malloc(lin_n);
        if (!lin) return NULL;
        if (t.tile == 0) {
            if (tex_bl_size(ew * f->bpb, eh, 1, t.bhl, 0) > t.size) { free(lin); return NULL; }
            tex_bl_to_linear(lin, d + t.data, ew * f->bpb, eh, 1, t.bhl, 0);
        } else memcpy(lin, d + t.data, lin_n < t.size ? lin_n : (size_t)t.size);
        *w = t.w; *h = t.h; *nvn = t.nvn; *out_n = lin_n;
        return lin;
    }
    return NULL;
}
uint8_t *nx_bntx_rgba(const uint8_t *d, size_t n, const char *name, int *w, int *h) {
    if (n < 0x20 || memcmp(d, "BNTX", 4)) return NULL;
    size_t want = strlen(name);
    for (size_t p = 0; p + 4 <= n; p += 8) {
        Brti t;
        if (d[p] != 'B' || !brti_at(d, n, p, &t) || t.nlen != want || memcmp(t.name, name, want)) continue;
        const TexFormat *f = t.nvn ? tex_format(t.nvn) : NULL;
        if (!f) return NULL;
        int ew = (t.w + f->bw - 1) / f->bw, eh = (t.h + f->bh - 1) / f->bh;
        size_t lin_n = (size_t)ew * eh * f->bpb;
        uint8_t *lin = malloc(lin_n), *out = malloc((size_t)t.w * t.h * 4);
        if (!lin || !out) { free(lin); free(out); return NULL; }
        if (t.tile == 0) {
            if (tex_bl_size(ew * f->bpb, eh, 1, t.bhl, 0) > t.size) { free(lin); free(out); return NULL; }
            tex_bl_to_linear(lin, d + t.data, ew * f->bpb, eh, 1, t.bhl, 0);
        } else memcpy(lin, d + t.data, lin_n < t.size ? lin_n : (size_t)t.size);
        int r = f->compressed ? tex_decode_rgba8(t.nvn, lin, t.w, t.h, out) : tex_convert_rgba8(t.nvn, lin, t.w, t.h, out);
        free(lin);
        if (r < 0) { free(out); return NULL; }
        *w = t.w; *h = t.h;
        return out;
    }
    return NULL;
}

/* ---------------------------------------------------------------- fonts */
uint8_t *nx_font_decode(const uint8_t *src, size_t n, size_t *out_n) {
    static const uint32_t keys[] = {0x49621806u};        /* Switch .bfttf / .bfotf (big-endian words XOR key) */
    if (n < 8) return NULL;
    for (size_t k = 0; k < sizeof keys / sizeof keys[0]; k++) {
        uint32_t w0 = be32(src) ^ keys[k], size = be32(src + 4) ^ keys[k];
        if (w0 != 0x7f9a0218u || size > n - 8) continue;
        uint8_t *o = malloc(size + 4);
        if (!o) return NULL;
        for (size_t i = 0; i < size; i += 4) {
            uint8_t b[4] = {0};
            memcpy(b, src + 8 + i, n - 8 - i < 4 ? n - 8 - i : 4);
            uint32_t v = ((uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]) ^ keys[k];
            o[i] = (uint8_t)(v >> 24); o[i + 1] = (uint8_t)(v >> 16); o[i + 2] = (uint8_t)(v >> 8); o[i + 3] = (uint8_t)v;
        }
        *out_n = size;
        return o;
    }
    return NULL;
}
