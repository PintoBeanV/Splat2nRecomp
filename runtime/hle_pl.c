/* SPDX-License-Identifier: GPL-3.0-or-later
 * nn::pl: the system's shared fonts as plain TrueType files on the host (game-agnostic; ported from ssbu-recomp nnpl.c).
 * Each file is looked for in %SPLAT_FONTS% (else sysdata\fonts: the user's own firmware fonts), then in
 * runtime\fonts_open (open-source replacements from the yuzu project; see its README.md for sources and licences).
 * A font found in neither place stops the run (code 7), as a console always has its fonts.
 * RtConfig.pl_font_header: the font is laid out as console shared memory holds it (as yuzu builds it): 8-byte header
 * {magic 7f 9a 02 18, big-endian size} + TTF, every byte XORed with 49 62 18 06 (the BFTTF key); GetSharedFontAddress
 * returns the header. SDK 3.x font code decodes in place and loads from +8 (Splatoon 2). Off: the plain TTF (newer SDKs,
 * ssbu). pl_shared_font_contains still covers the TTF bytes.
 * SharedFontType: 0 Standard, 1 ChineseSimple, 2 ChineseSimpleExtension, 3 ChineseTraditional, 4 Korean,
 * 5 NintendoExtension, 6 (newer firmware) extension 2. SharedFontLoadState: 0 Loading, 1 Loaded. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "hostrt.h"

#define RET(v) (c->x[0] = (uint64_t)(v))
#define FONT_TYPES 7

static const char *const font_files[FONT_TYPES] = {
    "nintendo_udsg-r_std_003.ttf", "nintendo_udsg-r_org_zh-cn_003.ttf", "nintendo_udsg-r_ext_zh-cn_003.ttf",
    "nintendo_udjxh-db_zh-tw_003.ttf", "nintendo_udsg-r_ko_003.ttf", "nintendo_ext_003.ttf", "nintendo_ext2_003.ttf",
};
static struct { void *data, *base; size_t size; int tried; } g_fonts[FONT_TYPES];   /* data: the TTF; base: header or TTF */
static SRWLOCK g_lock = SRWLOCK_INIT;

static void load_font(unsigned type) {
    if (type >= FONT_TYPES) return;
    AcquireSRWLockExclusive(&g_lock);
    if (!g_fonts[type].tried) {
        g_fonts[type].tried = 1;
        const char *env = getenv("SPLAT_FONTS");
        /* RT_INSTALL_DIR: the install folder when the game runs in another one (RecompLauncher's data folder) */
        const char *inst = getenv("RT_INSTALL_DIR"); char open_inst[MAX_PATH] = "";
        if (inst && inst[0]) snprintf(open_inst, sizeof open_inst, "%s\\runtime\\fonts_open", inst);
        const char *dirs[3] = {env ? env : "sysdata\\fonts", "runtime\\fonts_open", open_inst};
        char path[MAX_PATH];
        FILE *f = NULL;
        for (int i = 0; i < 3 && !f; i++) { if (!dirs[i][0]) continue; snprintf(path, sizeof path, "%s\\%s", dirs[i], font_files[type]); f = fopen(path, "rb"); }
        if (f) {
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            fseek(f, 0, SEEK_SET);
            uint8_t *buf = _aligned_malloc((size_t)size + 16, 4096), *data = buf ? buf + (g_cfg.pl_font_header ? 8 : 0) : NULL;
            if (data && fread(data, 1, (size_t)size, f) == (size_t)size) {
                if (g_cfg.pl_font_header) {               /* console shared memory (as yuzu builds it): the whole blob is obfuscated */
                    static const uint8_t key[4] = {0x49, 0x62, 0x18, 0x06};
                    uint32_t be = _byteswap_ulong((uint32_t)size);
                    static const uint8_t magic[4] = {0x7f, 0x9a, 0x02, 0x18};
                    memcpy(buf, magic, 4); memcpy(buf + 4, &be, 4);   /* decoded: magic, big-endian size */
                    size_t n = ((size_t)size + 8 + 3) & ~(size_t)3;
                    for (size_t i = 0; i < n; i++) buf[i] ^= key[i & 3];
                }
                g_fonts[type].data = data; g_fonts[type].base = buf; g_fonts[type].size = (size_t)size;
            }
            fclose(f);
        }
        rt_log("fs", "shared font %u %s (%s, %zu bytes)", type, g_fonts[type].data ? "loaded" : "NOT FOUND", path, g_fonts[type].size);
        if (!g_fonts[type].data) {
            printf("nn::pl: %s is neither in %s nor in runtime\\fonts_open: stopping\n", font_files[type], dirs[0]);
            ReleaseSRWLockExclusive(&g_lock);
            report_and_exit(7);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

/* Whether p points into one of the shared font files (hle_fontll.c tells the system's fonts from the game's own). */
int pl_shared_font_contains(const void *p) {
    for (int i = 0; i < FONT_TYPES; i++)
        if (g_fonts[i].data && (const char *)p >= (const char *)g_fonts[i].data && (const char *)p < (const char *)g_fonts[i].data + g_fonts[i].size) return 1;
    return 0;
}
static void pl_request(Ctx *c) { load_font((unsigned)c->x[0]); }
static void pl_state(Ctx *c) { load_font((unsigned)c->x[0]); RET(1); }
static void pl_address(Ctx *c) { unsigned t = (unsigned)c->x[0]; load_font(t); RET(t < FONT_TYPES ? (uint64_t)(uintptr_t)g_fonts[t].base : 0); }
static void pl_size(Ctx *c) { unsigned t = (unsigned)c->x[0]; load_font(t); RET(t < FONT_TYPES ? g_fonts[t].size : 0); }

static const ImportDef defs[] = {
    {"_ZN2nn2pl21RequestSharedFontLoadENS0_14SharedFontTypeE", pl_request},
    {"_ZN2nn2pl22GetSharedFontLoadStateENS0_14SharedFontTypeE", pl_state},
    {"_ZN2nn2pl20GetSharedFontAddressENS0_14SharedFontTypeE", pl_address},
    {"_ZN2nn2pl17GetSharedFontSizeENS0_14SharedFontTypeE", pl_size},
};
void hle_pl_register(void) { register_imports(defs, (int)(sizeof defs / sizeof defs[0])); }
