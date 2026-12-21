/* SPDX-License-Identifier: GPL-3.0-or-later
 * Small readers / writers for common Nintendo Switch file formats (game-agnostic; MODDED_FEATURES.md F4).
 * Yaz0 (compression), SARC (archive), Tegra block-linear texel addressing. */
#ifndef NX_FORMATS_H
#define NX_FORMATS_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

uint8_t *yaz0_decode(const uint8_t *src, size_t n, size_t *out_n);     /* malloc'd; NULL if not Yaz0 or damaged */
uint8_t *yaz0_store(const uint8_t *src, size_t n, size_t *out_n);      /* Yaz0 with no back-references (valid, ~1/8 bigger) */
/* A file of a SARC archive by name: its offset and size in the archive. 1 = found. */
int sarc_find(const uint8_t *sarc, size_t n, const char *name, size_t *off, size_t *len);
/* Byte offset of texel (x, y) in a block-linear surface: row_bytes = width * bytes per texel, block height in GOBs (1..32). */
size_t nx_blocklinear_offset(uint32_t x, uint32_t y, uint32_t row_bytes, uint32_t bpp, uint32_t block_height);
/* A file inside an archive of the game's file system: "Layout/Cmn_BG_00.Nin_NX_NVN.szs" + "Cmn_BG_00.arc/timg/__Combined.bntx"
 * (each "x.arc/" or "x.szs/" step opens a nested SARC, Yaz0 or not). malloc'd copy, NULL if missing. */
uint8_t *nx_archive_file(const char *host_path, const char *inner, size_t *out_n);
/* A texture of a BNTX (Switch texture archive) by name, decoded to RGBA8 (level 0, layer 0; malloc'd w*h*4).
 * Formats: RGBA8, BC1-5, BC7, ASTC (runtime/nvn/tex_decode.c). NULL if missing or unsupported. */
uint8_t *nx_bntx_rgba(const uint8_t *bntx, size_t n, const char *name, int *w, int *h);
/* The names of a BNTX's textures (calls fn for each; for tools and listings) */
/* A texture's level-0 blocks, de-swizzled to linear (malloc'd, *out_n bytes) and its NVN format: for decoder checks */
uint8_t *nx_bntx_blocks(const uint8_t *bntx, size_t n, const char *name, int *w, int *h, int *nvn, size_t *out_n);
void nx_bntx_list(const uint8_t *bntx, size_t n, void (*fn)(const char *name, int w, int h, uint32_t fmt, void *u), void *u);
/* Nintendo's obfuscated font files (.bfttf / .bfotf, Switch) -> the plain TTF / OTF bytes (malloc'd). NULL if not one. */
uint8_t *nx_font_decode(const uint8_t *src, size_t n, size_t *out_n);

#ifdef __cplusplus
}
#endif
#endif
