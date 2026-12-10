/* SPDX-License-Identifier: GPL-3.0-or-later
 * Mod folders (F1, 2026-11-30; game-agnostic). See mods.h. Layout:
 *   mods\mods.ini                 order + on/off, "folder=1" per line, top wins
 *   mods\<folder>\mod.ini         optional: name= author= version= description=
 *   mods\<folder>\romfs\...       files laid over the game's romfs (same paths)
 *   mods\<folder>\dlc_romfs\...   files laid over the add-on content romfs
 * The active set (g_act) is built once, before the first lookup, and never changes during the run, so lookups from
 * any thread need no lock. The menu edits g_list (the saved setting) from one thread. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <windows.h>
#include "mods.h"
#include "hostrt.h"

#define MAX_MODS 128
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static char g_root[MAX_PATH];
static ModInfo g_list[MAX_MODS];
static struct { char **f; int n, cap; } g_files[MAX_MODS];       /* per g_list entry: "romfs/map/x.szs" lower-case, sorted */
static int g_n;
static char g_act[MAX_MODS][MAX_PATH];                           /* active mod folders, highest priority first */
static char g_act_name[MAX_MODS][64];
static int g_act_n;
static char g_seen[MAX_MODS][64];                                /* every folder there at the start (on or off) */
static int g_seen_n;

static void slashes(char *s) { for (; *s; s++) if (*s == '/') *s = '\\'; }
static void trim(char *s) {
    size_t L = strlen(s); while (L && (s[L - 1] == '\r' || s[L - 1] == '\n' || s[L - 1] == ' ' || s[L - 1] == '\t')) s[--L] = 0;
    size_t k = 0; while (s[k] == ' ' || s[k] == '\t') k++;
    if (k) memmove(s, s + k, L - k + 1);
}
static int dir_exists(const char *p) { DWORD a = GetFileAttributesA(p); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }

static void add_file(int m, const char *rel) {
    if (g_files[m].n == g_files[m].cap) {
        g_files[m].cap = g_files[m].cap ? g_files[m].cap * 2 : 64;
        g_files[m].f = (char **)realloc(g_files[m].f, (size_t)g_files[m].cap * sizeof(char *));
    }
    char *s = _strdup(rel);
    for (char *q = s; *q; q++) { *q = (char)tolower((unsigned char)*q); if (*q == '\\') *q = '/'; }
    g_files[m].f[g_files[m].n++] = s;
}
static void walk(int m, const char *host, const char *rel) {          /* every file under host, named rel/... */
    char pat[MAX_PATH]; WIN32_FIND_DATAA fd;
    snprintf(pat, sizeof pat, "%s\\*", host);
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        char hp[MAX_PATH], rp[MAX_PATH];
        snprintf(hp, sizeof hp, "%s\\%s", host, fd.cFileName);
        snprintf(rp, sizeof rp, "%s/%s", rel, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) walk(m, hp, rp); else add_file(m, rp);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void read_mod_ini(ModInfo *mi) {
    char p[MAX_PATH], line[600];
    snprintf(mi->name, sizeof mi->name, "%s", mi->folder);
    snprintf(p, sizeof p, "%s\\%s\\mod.ini", g_root, mi->folder);
    FILE *f = fopen(p, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (line[0] == ';' || line[0] == '#' || !eq) continue;
        *eq = 0; char *k = line, *v = eq + 1; trim(k); trim(v);
        if (!_stricmp(k, "name") && *v) snprintf(mi->name, sizeof mi->name, "%s", v);
        else if (!_stricmp(k, "author")) snprintf(mi->author, sizeof mi->author, "%s", v);
        else if (!_stricmp(k, "version")) snprintf(mi->version, sizeof mi->version, "%s", v);
        else if (!_stricmp(k, "description")) snprintf(mi->desc, sizeof mi->desc, "%s", v);
    }
    fclose(f);
}

static void save_ini(void) {
    char p[MAX_PATH]; snprintf(p, sizeof p, "%s\\mods.ini", g_root);
    FILE *f = fopen(p, "w");
    if (!f) { rt_warn("mods", "cannot write %s", p); return; }
    fprintf(f, "; Mod list: one line per folder in this mods folder. Top wins when two mods hold the same file.\n"
               "; 1 = on, 0 = off. Changes apply on the next start. The Mods tab of the in-game menu (F1) edits this.\n");
    for (int i = 0; i < g_n; i++) fprintf(f, "%s=%d\n", g_list[i].folder, g_list[i].enabled ? 1 : 0);
    fclose(f);
}

static void calc_hidden(void) {        /* files of each mod that a higher, enabled mod also holds (by the saved list) */
    for (int i = 0; i < g_n; i++) {
        ModInfo *mi = &g_list[i];
        mi->hidden = 0; mi->hidden_by[0] = mi->hidden_example[0] = 0;
        if (!mi->enabled) continue;
        for (int k = 0; k < g_files[i].n; k++)
            for (int j = 0; j < i; j++) {
                if (!g_list[j].enabled || !g_files[j].n) continue;
                if (bsearch(&g_files[i].f[k], g_files[j].f, (size_t)g_files[j].n, sizeof(char *), cmp_str)) {
                    if (!mi->hidden++) {
                        snprintf(mi->hidden_by, sizeof mi->hidden_by, "%s", g_list[j].name);
                        snprintf(mi->hidden_example, sizeof mi->hidden_example, "%s", g_files[i].f[k]);
                    }
                    break;
                }
            }
    }
}

/* build g_list from mods.ini + the folders on disk; new folders go to the end, switched on */
static void scan(int startup) {
    if (startup) g_seen_n = 0;
    for (int i = 0; i < g_n; i++) { for (int k = 0; k < g_files[i].n; k++) free(g_files[i].f[k]); free(g_files[i].f); }
    memset(g_files, 0, sizeof g_files);
    g_n = 0;
    int dirty = 0;
    char p[MAX_PATH], line[256];
    snprintf(p, sizeof p, "%s\\mods.ini", g_root);
    FILE *f = fopen(p, "r");
    if (f) {
        while (fgets(line, sizeof line, f) && g_n < MAX_MODS) {
            char *eq = strchr(line, '=');
            if (line[0] == ';' || line[0] == '#' || !eq) continue;
            *eq = 0; trim(line); trim(eq + 1);
            if (!line[0] || strlen(line) >= sizeof g_list[0].folder || strpbrk(line, "\\/:")) continue;
            char d[MAX_PATH]; snprintf(d, sizeof d, "%s\\%s", g_root, line);
            if (!dir_exists(d)) { dirty = 1; continue; }         /* folder removed: dropped from the list */
            int dup = 0; for (int i = 0; i < g_n; i++) if (!_stricmp(g_list[i].folder, line)) dup = 1;
            if (dup) continue;
            memset(&g_list[g_n], 0, sizeof g_list[0]);
            snprintf(g_list[g_n].folder, sizeof g_list[0].folder, "%s", line);
            g_list[g_n++].enabled = atoi(eq + 1) != 0;
        }
        fclose(f);
    }
    WIN32_FIND_DATAA fd; snprintf(p, sizeof p, "%s\\*", g_root);
    HANDLE h = FindFirstFileA(p, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.' || g_n >= MAX_MODS) continue;
            if (strlen(fd.cFileName) >= sizeof g_list[0].folder) continue;
            int known = 0; for (int i = 0; i < g_n; i++) if (!_stricmp(g_list[i].folder, fd.cFileName)) known = 1;
            if (known) continue;
            memset(&g_list[g_n], 0, sizeof g_list[0]);
            snprintf(g_list[g_n].folder, sizeof g_list[0].folder, "%s", fd.cFileName);
            g_list[g_n++].enabled = 1; dirty = 1;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    for (int i = 0; i < g_n; i++) {
        ModInfo *mi = &g_list[i];
        read_mod_ini(mi);
        static const char *const subs[] = {"romfs", "dlc_romfs"};
        for (int s = 0; s < 2; s++) { snprintf(p, sizeof p, "%s\\%s\\%s", g_root, mi->folder, subs[s]); walk(i, p, subs[s]); }
        mi->files = g_files[i].n;
        if (g_files[i].n) qsort(g_files[i].f, (size_t)g_files[i].n, sizeof(char *), cmp_str);
        if (startup) {
            mi->active = mi->enabled;
            if (g_seen_n < MAX_MODS) snprintf(g_seen[g_seen_n++], 64, "%s", mi->folder);
        } else {
            for (int a = 0; a < g_act_n; a++) if (!_stricmp(g_act_name[a], mi->folder)) mi->active = 1;
            mi->added = 1; for (int a = 0; a < g_seen_n; a++) if (!_stricmp(g_seen[a], mi->folder)) mi->added = 0;
        }
    }
    calc_hidden();
    if (dirty && dir_exists(g_root)) save_ini();
}

static void build_packs(void);
/* Two steps (2026-12-10, the launcher's Mods panel): the LIST is read when a menu first asks (init); the ACTIVE set is
 * fixed at the game's first file lookup (init_act). A menu that runs before the game (the launcher) edits the saved
 * list and its changes apply to this run; a menu inside the game (F1) edits it for the next start. */
static int g_mods_off;
static volatile LONG g_activated;
static INIT_ONCE g_once_act = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK init_once(PINIT_ONCE o, PVOID a, PVOID *c) {
    (void)o; (void)a; (void)c;
    const char *env = getenv("SPLAT_MODS_DIR");            /* another mods folder (tests) */
    GetFullPathNameA(env && *env ? env : "mods", MAX_PATH, g_root, NULL);
    if (getenv("SPLAT_MODS") && !atoi(getenv("SPLAT_MODS"))) { g_mods_off = 1; rt_log("mods", "SPLAT_MODS=0: mods off for this run"); return TRUE; }
    if (!dir_exists(g_root)) CreateDirectoryA(g_root, NULL);     /* so the menu's "Open the mods folder" has a target */
    scan(1);
    return TRUE;
}
static void init(void) { InitOnceExecuteOnce(&g_once, init_once, NULL, NULL); }
static BOOL CALLBACK init_act_once(PINIT_ONCE o, PVOID a, PVOID *c) {
    (void)o; (void)a; (void)c;
    init();
    if (g_mods_off) { g_activated = 1; return TRUE; }
    for (int i = 0; i < g_n; i++) {
        g_list[i].active = g_list[i].enabled;                  /* the saved list as it is now (a launcher may have changed it) */
        if (g_list[i].active) {
            snprintf(g_act[g_act_n], MAX_PATH, "%s\\%s", g_root, g_list[i].folder);
            snprintf(g_act_name[g_act_n], 64, "%s", g_list[i].folder);
            g_act_n++;
        }
    }
    g_seen_n = 0; for (int i = 0; i < g_n && g_seen_n < MAX_MODS; i++) snprintf(g_seen[g_seen_n++], 64, "%s", g_list[i].folder);
    build_packs();
    g_activated = 1;
    return TRUE;
}
static void init_act(void) { InitOnceExecuteOnce(&g_once_act, init_act_once, NULL, NULL); }

/* ---------------------------------------------------------------- packs (2026-11-30)
 * Many games load whole folders from one archive read at start (Splatoon 2: all 275 maps are in Pack/Map.pack; a loose
 * Map/x.szs is only read for names the pack lacks). So a mod file whose path is an entry of a pack under <root>\Pack\
 * (a SARC) goes INTO a merged copy of that pack: cache\mods\<sub>\Pack\<name>, rebuilt when the inputs change (a .sig
 * file beside it). Entries keep their names, order and alignment; only their data changes. Packs are matched by entry
 * path, so new files (not in any pack) stay loose files. */
typedef struct { char sub[16]; char rest[MAX_PATH]; char host[MAX_PATH]; } MergedPack;
static MergedPack g_packs[16];
static int g_npacks;

static uint8_t *read_all(const char *p, size_t *n) {
    HANDLE h = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER s; GetFileSizeEx(h, &s);
    uint8_t *b = (uint8_t *)malloc((size_t)s.QuadPart + 1); DWORD got = 0; size_t tot = 0;
    while (b && tot < (size_t)s.QuadPart && ReadFile(h, b + tot, (DWORD)min((size_t)s.QuadPart - tot, (size_t)0x40000000), &got, NULL) && got) tot += got;
    CloseHandle(h);
    if (!b || tot != (size_t)s.QuadPart) { free(b); return NULL; }
    *n = tot; return b;
}
static int64_t file_stamp(const char *p, int64_t *size) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExA(p, GetFileExInfoStandard, &a)) { *size = -1; return 0; }
    *size = ((int64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    return ((int64_t)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
}
static uint32_t rd32le(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr32le(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* one game pack: which entries an active mod replaces; builds the merged copy if needed */
static void merge_pack(const char *sub, const char *root, const char *pack_name) {
    char pack_rest[MAX_PATH], pack_host[MAX_PATH];
    snprintf(pack_rest, sizeof pack_rest, "Pack/%s", pack_name);
    snprintf(pack_host, sizeof pack_host, "%s\\Pack\\%s", root, pack_name);
    /* the header part only (up to the data offset) to learn the entry names */
    HANDLE h = CreateFileA(pack_host, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    uint8_t hd[0x14]; DWORD got = 0;
    if (!ReadFile(h, hd, sizeof hd, &got, NULL) || got != sizeof hd || memcmp(hd, "SARC", 4) || hd[6] != 0xff || hd[7] != 0xfe) { CloseHandle(h); return; }   /* little-endian SARC only */
    uint32_t doff = rd32le(hd + 0xc);
    uint8_t *meta = (uint8_t *)malloc(doff); SetFilePointer(h, 0, NULL, FILE_BEGIN);
    int ok = meta && ReadFile(h, meta, doff, &got, NULL) && got == doff;
    CloseHandle(h);
    if (!ok) { free(meta); return; }
    uint32_t hl = meta[4] | meta[5] << 8, nodes = hl + 0xc;
    if (memcmp(meta + hl, "SFAT", 4)) { free(meta); return; }
    int n = meta[hl + 6] | meta[hl + 7] << 8;
    uint32_t sfnt = nodes + (uint32_t)n * 16;
    if (sfnt + 8 > doff || memcmp(meta + sfnt, "SFNT", 4)) { free(meta); return; }
    /* each entry: the mod file that replaces it (highest priority), if any; plus the build signature */
    char **repl = (char **)calloc((size_t)n, sizeof(char *));
    int nrepl = 0;
    char sig[8192]; int sl = 0; int64_t sz, st = file_stamp(pack_host, &sz);
    sl += snprintf(sig + sl, sizeof sig - sl, "v1 %s %lld %lld\n", pack_host, (long long)sz, (long long)st);
    for (int i = 0; i < n; i++) {
        uint32_t attr = rd32le(meta + nodes + i * 16 + 4);
        if (!(attr >> 24)) continue;                       /* unnamed entry */
        uint32_t no = sfnt + 8 + (attr & 0xffff) * 4;
        if (no >= doff) continue;
        const char *nm = (const char *)meta + no;
        for (int a = 0; a < g_act_n; a++) {
            char p[MAX_PATH];
            if (snprintf(p, sizeof p, "%s\\%s\\%s", g_act[a], sub, nm) >= (int)sizeof p) continue;
            slashes(p);
            DWORD at = GetFileAttributesA(p);
            if (at == INVALID_FILE_ATTRIBUTES || (at & FILE_ATTRIBUTE_DIRECTORY)) continue;
            repl[i] = _strdup(p); nrepl++;
            st = file_stamp(p, &sz);
            if (sl < (int)sizeof sig - 400) sl += snprintf(sig + sl, sizeof sig - sl, "%s %lld %lld\n", p, (long long)sz, (long long)st);
            break;
        }
    }
    if (nrepl) {
        char out[MAX_PATH], sigp[MAX_PATH];
        snprintf(out, sizeof out, "cache\\mods\\%s\\Pack\\%s", sub, pack_name);
        GetFullPathNameA(out, MAX_PATH, out, NULL);
        snprintf(sigp, sizeof sigp, "%s.sig", out);
        size_t oldn = 0; uint8_t *old = read_all(sigp, &oldn);
        int fresh = old && oldn == (size_t)sl && !memcmp(old, sig, (size_t)sl) && GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES;
        free(old);
        if (!fresh) {
            DWORD t0 = GetTickCount();
            size_t pn = 0; uint8_t *src = read_all(pack_host, &pn);
            uint8_t **data = (uint8_t **)calloc((size_t)n, sizeof(uint8_t *)); size_t *dlen = (size_t *)calloc((size_t)n, sizeof(size_t));
            int *ord = (int *)malloc((size_t)n * sizeof(int));
            size_t total = doff;
            ok = src != NULL;
            for (int i = 0; ok && i < n; i++) {
                uint32_t s = rd32le(meta + nodes + i * 16 + 8), e = rd32le(meta + nodes + i * 16 + 12);
                if (repl[i]) { data[i] = read_all(repl[i], &dlen[i]); if (!data[i]) ok = 0; }
                else if ((size_t)doff + e <= pn && s <= e) { dlen[i] = e - s; }
                else ok = 0;
                ord[i] = i;
            }
            /* keep the original data order (by start offset) and each entry's alignment */
            for (int i = 1; ok && i < n; i++) { int k = ord[i], j = i;
                while (j > 0 && rd32le(meta + nodes + ord[j - 1] * 16 + 8) > rd32le(meta + nodes + k * 16 + 8)) { ord[j] = ord[j - 1]; j--; }
                ord[j] = k; }
            uint32_t *ns = (uint32_t *)malloc((size_t)n * 4);
            for (int q = 0; ok && q < n; q++) {
                int i = ord[q]; uint32_t s = rd32le(meta + nodes + i * 16 + 8);
                uint32_t al = 4; while (al < 0x2000 && !(((size_t)doff + s) & al)) al <<= 1;   /* largest power of two dividing the old place */
                total = (total + al - 1) & ~(size_t)(al - 1);
                ns[i] = (uint32_t)(total - doff); total += dlen[i];
            }
            uint8_t *dst = ok ? (uint8_t *)calloc(1, total) : NULL;
            if (dst) {
                memcpy(dst, meta, doff);
                wr32le(dst + 8, (uint32_t)total);
                for (int i = 0; i < n; i++) {
                    uint32_t s = rd32le(meta + nodes + i * 16 + 8);
                    memcpy(dst + doff + ns[i], repl[i] ? data[i] : src + doff + s, dlen[i]);
                    wr32le(dst + nodes + i * 16 + 8, ns[i]); wr32le(dst + nodes + i * 16 + 12, ns[i] + (uint32_t)dlen[i]);
                }
                char dir[MAX_PATH]; snprintf(dir, sizeof dir, "%s", out); *strrchr(dir, '\\') = 0;
                for (char *q = dir + 3; *q; q++) if (*q == '\\') { *q = 0; CreateDirectoryA(dir, NULL); *q = '\\'; }
                CreateDirectoryA(dir, NULL);
                FILE *f = fopen(out, "wb"); size_t w = f ? fwrite(dst, 1, total, f) : 0; if (f) fclose(f);
                if (w == total) { f = fopen(sigp, "wb"); if (f) { fwrite(sig, 1, (size_t)sl, f); fclose(f); } }
                else { ok = 0; DeleteFileA(out); }
            } else ok = 0;
            free(dst); free(ns); free(ord); free(src);
            for (int i = 0; i < n; i++) free(data[i]);
            free(data); free(dlen);
            rt_log("mods", "%s: %s merged pack (%d entr%s from mods) in %lu ms", pack_rest, ok ? "built" : "FAILED to build", nrepl, nrepl == 1 ? "y" : "ies", GetTickCount() - t0);
            if (ok) { printf("mods: %s rebuilt with %d mod file%s\n", pack_rest, nrepl, nrepl == 1 ? "" : "s"); fflush(stdout); }
        } else { rt_log("mods", "%s: merged pack up to date (%d entr%s from mods)", pack_rest, nrepl, nrepl == 1 ? "y" : "ies"); ok = 1; }
        if (ok && g_npacks < 16) {
            MergedPack *m = &g_packs[g_npacks++];
            snprintf(m->sub, sizeof m->sub, "%s", sub); snprintf(m->rest, sizeof m->rest, "%s", pack_rest); snprintf(m->host, sizeof m->host, "%s", out);
        }
    }
    for (int i = 0; i < n; i++) free(repl[i]);
    free(repl); free(meta);
}
static void build_packs(void) {
    if (!g_act_n) return;
    const char *roots[2] = {g_cfg.romfs, g_cfg.dlc_romfs}, *subs[2] = {"romfs", "dlc_romfs"};
    for (int r = 0; r < 2; r++) {
        if (!roots[r]) continue;
        char pat[MAX_PATH]; WIN32_FIND_DATAA fd;
        snprintf(pat, sizeof pat, "%s\\Pack\\*.pack", roots[r]);
        HANDLE h = FindFirstFileA(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do merge_pack(subs[r], roots[r], fd.cFileName); while (FindNextFileA(h, &fd));
        FindClose(h);
    }
}

int mods_resolve(const char *sub, const char *rest, char *out, int out_n) {
    init_act();
    for (int i = 0; i < g_act_n; i++) {
        char p[MAX_PATH];
        if (snprintf(p, sizeof p, "%s\\%s\\%s", g_act[i], sub, rest) >= (int)sizeof p) continue;
        slashes(p);
        size_t L = strlen(p); while (L > 3 && p[L - 1] == '\\') p[--L] = 0;
        if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) { snprintf(out, (size_t)out_n, "%s", p); return 1; }
    }
    for (int i = 0; i < g_npacks; i++)
        if (!strcmp(g_packs[i].sub, sub) && !_stricmp(g_packs[i].rest, rest)) { snprintf(out, (size_t)out_n, "%s", g_packs[i].host); return 1; }
    return 0;
}
void mods_each_dir(const char *sub, const char *rest, void (*fn)(const char *, void *), void *ctx) {
    init_act();
    for (int i = 0; i < g_act_n; i++) {
        char p[MAX_PATH];
        if (snprintf(p, sizeof p, "%s\\%s\\%s", g_act[i], sub, rest) >= (int)sizeof p) continue;
        slashes(p);
        size_t L = strlen(p); while (L > 3 && p[L - 1] == '\\') p[--L] = 0;
        if (dir_exists(p)) fn(p, ctx);
    }
}
void mods_log_summary(void) {
    init_act();
    static LONG once; if (InterlockedExchange(&once, 1)) return;
    if (!g_act_n) { rt_log("mods", "no mods active (%s)", g_root); return; }
    for (int i = 0; i < g_n; i++)
        if (g_list[i].active) {
            rt_log("mods", "active: %s (%s, %d files)%s", g_list[i].name, g_list[i].folder, g_list[i].files, g_list[i].hidden ? " - some files hidden by a higher mod" : "");
            printf("mods: %s (%d files)\n", g_list[i].name, g_list[i].files);
        }
    fflush(stdout);
}

int mods_count(void) { init(); return g_n; }
const ModInfo *mods_get(int i) { init(); return i >= 0 && i < g_n ? &g_list[i] : NULL; }
void mods_set_enabled(int i, int on) {
    init();
    if (i < 0 || i >= g_n) return;
    g_list[i].enabled = on != 0;
    calc_hidden(); save_ini();
}
void mods_move(int i, int delta) {
    init();
    int j = i + delta;
    if (i < 0 || i >= g_n || j < 0 || j >= g_n) return;
    ModInfo t = g_list[i]; g_list[i] = g_list[j]; g_list[j] = t;
    char **tf = g_files[i].f; int tn = g_files[i].n, tc = g_files[i].cap;
    g_files[i] = g_files[j]; g_files[j].f = tf; g_files[j].n = tn; g_files[j].cap = tc;
    calc_hidden(); save_ini();
}
int mods_pending(void) {        /* does the saved list (enabled, in order) differ from the active one? */
    init();
    if (!g_activated) return 0;     /* before the game's first lookup the saved list IS what this run will use */
    int a = 0;
    for (int i = 0; i < g_n; i++) {
        if (!g_list[i].enabled) continue;
        if (a >= g_act_n || _stricmp(g_act_name[a], g_list[i].folder)) return 1;
        a++;
    }
    return a != g_act_n;
}
void mods_rescan(void) { init(); if (!g_mods_off && dir_exists(g_root)) scan(g_activated ? 0 : 1); }
int mods_applies_now(void) { init(); return !g_activated; }
const char *mods_root(void) { init(); return g_root; }
