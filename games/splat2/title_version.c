/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splatoon 2: the title screen's version line reads "Splat2nRecomp Ver. <version>" (user 2026-12-19).
 *
 * The line is string T_Version_00 of Plz_Title_00.msbt / Plz_Title_01.msbt inside Message/LayoutMsg_<lang>.release.szs
 * (Yaz0 SARC): text, then tag group 3 type 1, where the game puts the display version (nn::oe::GetDisplayVersion, read by
 * 0x71000e53e8 into a 32-char string; the runtime answers rt_set_display_version). English: "ver.<tag>".
 * When the game opens one of those archives, a copy is built in cache\title from the player's own file with that string
 * changed and the read goes to it (hle_fs.c fs_add_rom_hook). Nothing of the game is shipped.
 * The new MSBT goes at the end of the SARC's data (the old bytes stay, unused); its TXT2 is rebuilt.
 * SPLAT_TITLE_VERSION=0: the game's own line. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nx_formats.h"
#include "splat2_version.h"

void fs_add_rom_hook(int (*fn)(const char *rest, const char *host, char *out));      /* hle_fs.c */

#define PATCH_REV 2          /* bump when the text or the method changes: cache files are rebuilt */

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static int read_file(const char *path, uint8_t **d, size_t *n) {
    FILE *f = fopen(path, "rb"); if (!f) return 0;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    *d = sz > 0 ? malloc((size_t)sz) : NULL;
    int ok = *d && fread(*d, 1, (size_t)sz, f) == (size_t)sz; fclose(f);
    if (!ok) { free(*d); *d = NULL; return 0; }
    *n = (size_t)sz; return 1;
}

/* the new version string (UTF-16LE, with the old terminator) for the old one: text before the version tag replaced, tag + rest kept.
 * 0 = the string has no version tag. */
static size_t new_string(const uint16_t *old, size_t n, int english, uint16_t *out, size_t cap) {
    size_t t = 0;
    while (t + 2 < n && !(old[t] == 0x0e && old[t + 1] == 3 && old[t + 2] == 1)) t++;
    if (t + 2 >= n) return 0;
    size_t k = 0;
    const char *pre = english ? "Splat2nRecomp Ver. " : "Splat2nRecomp ";
    for (const char *c = pre; *c && k < cap; c++) out[k++] = (uint16_t)(unsigned char)*c;
    if (!english) for (size_t i = 0; i < t && k < cap; i++) out[k++] = old[i];     /* the language's own "Ver." etc. */
    for (size_t i = t; i < n && k < cap; i++) out[k++] = old[i];
    return k;
}

/* MSBT with its version string changed: malloc'd, or NULL (not found / not as expected) */
static uint8_t *patch_msbt(const uint8_t *m, size_t n, int english, size_t *out_n) {
    if (n < 0x20 || memcmp(m, "MsgStdBn", 8) || m[8] != 0xff || m[9] != 0xfe) return NULL;       /* little-endian only */
    uint32_t nsec = rd16(m + 0xe);
    uint8_t *o = calloc(1, n + 0x400); if (!o) return NULL;
    memcpy(o, m, 0x20);
    size_t p = 0x20, q = 0x20; int done = 0;
    for (uint32_t s = 0; s < nsec && p + 0x10 <= n; s++) {
        uint32_t sz = rd32(m + p + 4);
        size_t total = 0x10 + ((sz + 15) & ~15u);
        if (p + 0x10 + sz > n) { free(o); return NULL; }
        if (!memcmp(m + p, "TXT2", 4) && !done) {
            const uint8_t *d = m + p + 0x10; uint32_t cnt = rd32(d);
            if (4 + 4 * (size_t)cnt > sz) { free(o); return NULL; }
            uint8_t *nd = o + q + 0x10; size_t w = 4 + 4 * (size_t)cnt;
            wr32(nd, cnt);
            for (uint32_t i = 0; i < cnt; i++) {
                uint32_t a = rd32(d + 4 + 4 * i), b = i + 1 < cnt ? rd32(d + 8 + 4 * i) : sz;
                if (a > sz || b > sz || b < a) { free(o); return NULL; }
                /* the whole entry (tags hold 0 u16s, e.g. a size field, so no u16len); it ends with its terminator */
                const uint16_t *old = (const uint16_t *)(d + a); size_t len = (b - a) / 2;
                static uint16_t ns[512]; size_t nl = done || len > 400 ? 0 : new_string(old, len, english, ns, 500);
                wr32(nd + 4 + 4 * i, (uint32_t)w);
                if (nl) { memcpy(nd + w, ns, 2 * nl); w += 2 * nl; done = 1; }
                else { memcpy(nd + w, d + a, b - a); w += b - a; }
            }
            memcpy(o + q, "TXT2", 4); wr32(o + q + 4, (uint32_t)w);
            size_t padded = (w + 15) & ~(size_t)15;
            memset(nd + w, 0xab, padded - w);
            q += 0x10 + padded;
        } else { size_t c = p + total <= n ? total : n - p; memcpy(o + q, m + p, c); memset(o + q + c, 0xab, total - c); q += total; }
        p += total;
    }
    if (!done) { free(o); return NULL; }
    wr32(o + 0x12, (uint32_t)q);
    *out_n = q; return o;
}

/* the archive (decoded) with both title MSBTs patched, appended at the end of the data: malloc'd or NULL */
static uint8_t *patch_archive(uint8_t *d, size_t n, int english, size_t *out_n, int *patched) {
    static const char *const names[] = {"Plz_Title_00.msbt", "Plz_Title_01.msbt"};
    if (n < 0x20 || memcmp(d, "SARC", 4) || d[6] != 0xff || d[7] != 0xfe) return NULL;
    size_t cap = n + 0x10000; uint8_t *o = malloc(cap); if (!o) return NULL;
    memcpy(o, d, n); size_t on = n; *patched = 0;
    size_t hdr = rd16(o + 4), data = rd32(o + 0xc), nodes = hdr + 12; uint32_t count = rd16(o + hdr + 6);
    for (int f = 0; f < 2; f++) {
        size_t off, len, mn;
        if (!sarc_find(o, on, names[f], &off, &len)) continue;
        uint8_t *m = patch_msbt(o + off, len, english, &mn);
        if (!m) continue;
        size_t at = (on + 0xff) & ~(size_t)0xff;                  /* generous alignment for the new file */
        if (at + mn > cap) { free(m); continue; }
        memset(o + on, 0, at - on); memcpy(o + at, m, mn); free(m);
        for (uint32_t k = 0; k < count; k++) {                     /* the node that pointed at the old file */
            uint8_t *e = o + nodes + (size_t)k * 16;
            if (data + rd32(e + 8) == off && rd32(e + 12) - rd32(e + 8) == len) { wr32(e + 8, (uint32_t)(at - data)); wr32(e + 12, (uint32_t)(at + mn - data)); break; }
        }
        on = at + mn; (*patched)++;
    }
    wr32(o + 8, (uint32_t)on);
    *out_n = on; return o;
}

static int build(const char *src, const char *dst, int english) {
    uint8_t *z = NULL, *d, *p, *y; size_t zn, n, pn, yn; int k = 0, ok = 0;
    if (!read_file(src, &z, &zn)) return 0;
    d = yaz0_decode(z, zn, &n); free(z);
    if (!d) return 0;
    p = patch_archive(d, n, english, &pn, &k); free(d);
    if (!p || !k) { free(p); printf("title_version: %s: version line not found; the game's own stays\n", src); return 0; }
    y = yaz0_store(p, pn, &yn); free(p);
    FILE *f = y ? fopen(dst, "wb") : NULL;
    if (f) { ok = fwrite(y, 1, yn, f) == yn; fclose(f); if (!ok) DeleteFileA(dst); }
    free(y);
    printf("title_version: %s: %d title strings -> %s%s\n", src, k, dst, ok ? "" : " (NOT written)");
    return ok;
}

static int hook(const char *rest, const char *host, char *out) {
    if (_strnicmp(rest, "Message/LayoutMsg_", 18) || !strstr(rest, ".szs")) return 0;
    if (GetFileAttributesA(host) == INVALID_FILE_ATTRIBUTES) return 0;   /* not on this mount */
    const char *base = strrchr(rest, '/'); base = base ? base + 1 : rest;
    char dst[MAX_PATH];
    CreateDirectoryA("cache", NULL); CreateDirectoryA("cache\\title", NULL);
    snprintf(dst, sizeof dst, "cache\\title\\%.*s_r%d_%s.szs", (int)(strlen(base) - 4), base, PATCH_REV, SPLAT2NRECOMP_VERSION);
    int english = strstr(base, "en.release") != NULL;
    int used = GetFileAttributesA(dst) != INVALID_FILE_ATTRIBUTES || build(host, dst, english);
    if (used) GetFullPathNameA(dst, MAX_PATH, out, NULL);
    return used;
}

void splat2_title_version_init(void) {
    const char *e = getenv("SPLAT_TITLE_VERSION");
    void rt_set_display_version(const char *v); rt_set_display_version(SPLAT2NRECOMP_VERSION);      /* hle_applet.c */
    if (e && !atoi(e)) return;
    fs_add_rom_hook(hook);
}
