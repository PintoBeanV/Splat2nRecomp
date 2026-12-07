/* SPDX-License-Identifier: GPL-3.0-or-later
 * nn::fs (NintendoSDK 3.x; game-agnostic) on host folders. A mount name ("rom", "save", "aoc"...) maps to a host root
 * from RtConfig; "name:/a/b" -> <root>\a\b. ".." is refused so nothing outside a root can be touched. The ROM and
 * add-on content mounts are read-only; save data is writable (CommitSaveData is a no-op: writes go straight to disk).
 * Handles are indices into a host table. Result values (module 2): PathNotFound 0x202, PathAlreadyExists 0x402,
 * other failures use 0x7d402 (placeholder: "unsupported operation"); TODO check the exact values a caller tests. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "hostrt.h"
#include "mods.h"

#define A0 (c->x[0])
#define A1 (c->x[1])
#define A2 (c->x[2])
#define A3 (c->x[3])
#define A4 (c->x[4])
#define RET(v) (c->x[0] = (uint64_t)(v))
#define R_NOT_FOUND 0x202
#define R_EXISTS    0x402
#define R_FAIL      0x7d402

typedef struct { char name[32]; char root[MAX_PATH]; int writable; char ovl[16]; } Mount;   /* ovl: mods/<mod>/<ovl>/ subfolder (F1) */
static Mount g_mounts[16];
static SRWLOCK g_lock = SRWLOCK_INIT;

typedef struct { HANDLE h; int write; } FileSlot;
#define MAX_FILES 1024
static FileSlot g_files[MAX_FILES];
typedef struct { int used, n, pos; struct { char name[0x301]; int dir; int64_t size; } *e; } DirSlot;
#define MAX_DIRS 64
static DirSlot g_dirs[MAX_DIRS];

static void add_mount(const char *name, const char *root, int writable, const char *ovl) {
    AcquireSRWLockExclusive(&g_lock);
    int free_i = -1;
    for (int i = 0; i < 16; i++) {
        if (g_mounts[i].name[0] && !strcmp(g_mounts[i].name, name)) { free_i = i; break; }
        if (!g_mounts[i].name[0] && free_i < 0) free_i = i;
    }
    if (free_i >= 0) {
        snprintf(g_mounts[free_i].name, sizeof g_mounts[free_i].name, "%s", name);
        GetFullPathNameA(root, MAX_PATH, g_mounts[free_i].root, NULL);
        g_mounts[free_i].writable = writable;
        snprintf(g_mounts[free_i].ovl, sizeof g_mounts[free_i].ovl, "%s", ovl ? ovl : "");
    }
    ReleaseSRWLockExclusive(&g_lock);
    rt_log("fs", "mount %s: -> %s%s", name, root, writable ? " (writable)" : "");
    if (ovl) mods_log_summary();
}
/* guest path -> host path; 0 on success, else a Result. *writable says whether the mount allows writes */
/* 2026-11-26: CreateDirectoryA makes one level only; with "saves" missing, "saves\splat2" was never made and every
 * save write failed (the game started at character creation every run). Makes each missing parent. */
static void mkdir_all(const char *d) {
    char b[MAX_PATH]; snprintf(b, sizeof b, "%s", d);
    for (char *q = b + 1; *q; q++) if (*q == '\\' || *q == '/') { char k = *q; *q = 0; CreateDirectoryA(b, NULL); *q = k; }
    CreateDirectoryA(b, NULL);
}
/* 2026-11-28: a game may swap a guest path before it is resolved (games/splat2/scene_jump.c: the map of a jumped-to
 * scene). The hook returns NULL to leave the path alone, or the path to use (in its own storage). */
static const char *(*g_path_hook)(const char *);
void fs_set_path_hook(const char *(*fn)(const char *)) { g_path_hook = fn; }
/* 2026-11-29 (M003): read-only files a game builds itself (games/splat2/prompt_font.c: the button-icon font with other
 * icons). Each hook gets the path inside the mount ("Font/BmpFont_US.szs") and the host file it resolved to; it returns 1
 * with another host file in out (MAX_PATH) to read that one instead. The first hook that answers wins. */
typedef int (*FsRomHook)(const char *rest, const char *host, char *out);
static FsRomHook g_rom_hooks[8];
static int g_nrom_hooks;
void fs_add_rom_hook(FsRomHook fn) { if (fn && g_nrom_hooks < 8) g_rom_hooks[g_nrom_hooks++] = fn; }
/* ovl / base (optional): a read-only mount's mod subfolder ("" if none) and the path inside the mount, plus the unmodded
 * host path (for merged folder listings) */
typedef struct { char ovl[16]; char rest[MAX_PATH]; char base[MAX_PATH]; } PathInfo;
static uint32_t host_path_(const char *p, char *out, int *writable, PathInfo *pi);
static uint32_t host_path2(const char *p, char *out, int *writable, PathInfo *pi) {
    const char *q = g_path_hook ? g_path_hook(p) : NULL;
    if (q) { static int n; if (n++ < 8) rt_log("fs", "path %s -> %s (game hook)", p, q); p = q; }
    return host_path_(p, out, writable, pi);
}
static uint32_t host_path(const char *p, char *out, int *writable) { return host_path2(p, out, writable, NULL); }
static uint32_t host_path_(const char *p, char *out, int *writable, PathInfo *pi) {
    const char *colon = strchr(p, ':');
    if (!colon || colon - p >= 32) return R_NOT_FOUND;
    char name[32];
    memcpy(name, p, (size_t)(colon - p)); name[colon - p] = 0;
    const char *rest = colon + 1;
    while (*rest == '/' || *rest == '\\') rest++;
    if (strstr(rest, "..")) { rt_warn("fs", "path with '..' refused: %s", p); return R_NOT_FOUND; }
    for (int i = 0; i < 16; i++)
        if (g_mounts[i].name[0] && !strcmp(g_mounts[i].name, name)) {
            snprintf(out, MAX_PATH, "%s\\%s", g_mounts[i].root, rest);
            for (char *q = out; *q; q++) if (*q == '/') *q = '\\';
            size_t L = strlen(out); while (L > 3 && out[L - 1] == '\\') out[--L] = 0;
            if (writable) *writable = g_mounts[i].writable;
            if (pi) {
                snprintf(pi->ovl, sizeof pi->ovl, "%s", g_mounts[i].writable ? "" : g_mounts[i].ovl);
                snprintf(pi->rest, sizeof pi->rest, "%s", rest); snprintf(pi->base, sizeof pi->base, "%s", out);
            }
            if (!g_mounts[i].writable) {      /* SPLAT_ROM_OVERLAY=<dir>: a file there replaces the read-only one at the same path */
                static const char *ov = (const char *)1;
                if (ov == (const char *)1) ov = getenv("SPLAT_ROM_OVERLAY");
                char o[MAX_PATH];
                if (ov && *ov && snprintf(o, sizeof o, "%s\\%s", ov, rest) < (int)sizeof o) {
                    for (char *q = o; *q; q++) if (*q == '/') *q = '\\';
                    DWORD at = GetFileAttributesA(o);
                    /* A new file (one this mount does not have) is only added to the base rom mount: else a probe like
                     * "does the DLC have its own Message/CommonMsg_EUen?" says yes, and the game loads the base
                     * file as a DLC pack (editor test: hint boxes stopped showing, E048, 2026-12-01). */
                    if (at != INVALID_FILE_ATTRIBUTES && !(at & FILE_ATTRIBUTE_DIRECTORY) && strcmp(g_mounts[i].ovl, "romfs")) {
                        DWORD bt = GetFileAttributesA(out);
                        if (bt == INVALID_FILE_ATTRIBUTES || (bt & FILE_ATTRIBUTE_DIRECTORY)) at = INVALID_FILE_ATTRIBUTES;
                    }
                    if (at != INVALID_FILE_ATTRIBUTES && !(at & FILE_ATTRIBUTE_DIRECTORY)) { rt_log("fs", "overlay: %s", o); strcpy(out, o); goto hooks; }
                }
                if (g_mounts[i].ovl[0]) {     /* F1 mod folders: a mod file wins; a folder only a mod has is used (game folders stay) */
                    DWORD at = GetFileAttributesA(out);
                    char o[MAX_PATH];
                    if (!(at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) && mods_resolve(g_mounts[i].ovl, rest, o, sizeof o)) {
                        static LONG nlog; if (InterlockedIncrement(&nlog) <= 200) rt_log("fs", "mod file: %s", o);
                        snprintf(out, MAX_PATH, "%s", o);
                    }
                }
            hooks:
                for (int k = 0; k < g_nrom_hooks; k++) {
                    char o2[MAX_PATH];
                    if (g_rom_hooks[k](rest, out, o2)) { rt_log("fs", "rom hook: %s -> %s", rest, o2); snprintf(out, MAX_PATH, "%s", o2); break; }
                }
            }
            return 0;
        }
    rt_warn("fs", "path on an unknown mount: %s", p);
    return R_NOT_FOUND;
}

/* mounts */
static void fs_rom_cache(Ctx *c) { wr64(A0, 0); RET(0); }                       /* QueryMountRomCacheSize(size_t *) */
static void fs_mount_rom(Ctx *c) { add_mount((const char *)(uintptr_t)A0, g_cfg.romfs, 0, "romfs"); RET(0); }
static void fs_aoc_cache(Ctx *c) { wr64(A0, 0); RET(0); }
static void fs_mount_aoc(Ctx *c) {                                              /* (name, int index, cache, size) */
    if (!g_cfg.dlc_romfs) { RET(R_NOT_FOUND); return; }
    add_mount((const char *)(uintptr_t)A0, g_cfg.dlc_romfs, 0, "dlc_romfs"); RET(0);
}
static void fs_mount_save(Ctx *c) {                                             /* (name, const Uid &) */
    mkdir_all(g_cfg.save_dir);
    add_mount((const char *)(uintptr_t)A0, g_cfg.save_dir, 1, NULL); RET(0);
}
static void fs_mount_save_ro(Ctx *c) { mkdir_all(g_cfg.save_dir); add_mount((const char *)(uintptr_t)A0, g_cfg.save_dir, 0, NULL); RET(0); }
static void fs_save_exists(Ctx *c) { RET(1); }        /* (ApplicationId, const Uid &) -> bool: the save folder is created on mount */
static void fs_unmount(Ctx *c) {
    AcquireSRWLockExclusive(&g_lock);
    for (int i = 0; i < 16; i++) if (!strcmp(g_mounts[i].name, (const char *)(uintptr_t)A0)) g_mounts[i].name[0] = 0;
    ReleaseSRWLockExclusive(&g_lock);
}
static void fs_commit(Ctx *c) { rt_log("fs", "CommitSaveData(%s)", (const char *)(uintptr_t)A0); RET(0); }

/* files */
static FileSlot *file(uint64_t h) { return h && h < MAX_FILES && g_files[h].h ? &g_files[h] : NULL; }
/* A listener told of every file the game opens for reading (its guest path, e.g. "content:/Model/X.szs"), on the game's
 * thread, after the open: the renderer's shader preparation uses it (nvn_vk_m4.c area mode). Must return quickly. */
void (*volatile rt_fs_open_hook)(const char *guest_path);
static void fs_open(Ctx *c) {                                                   /* (FileHandle *out, path, int mode: 1 read, 2 write, 4 append) */
    char p[MAX_PATH]; int w = 0;
    const char *gp = (const char *)(uintptr_t)A1;
    uint32_t r = host_path(gp, p, &w);
    int mode = (int)A2;
    if (r) { RET(r); return; }
    if ((mode & 2) && !w) { rt_warn("fs", "write open on a read-only mount: %s", gp); RET(R_FAIL); return; }
    HANDLE h = CreateFileA(p, GENERIC_READ | ((mode & 2) ? GENERIC_WRITE : 0), FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { rt_log("fs", "open %s: not found", gp); RET(R_NOT_FOUND); return; }
    AcquireSRWLockExclusive(&g_lock);
    int i;
    for (i = 1; i < MAX_FILES && g_files[i].h; i++) {}
    if (i < MAX_FILES) { g_files[i].h = h; g_files[i].write = (mode & 2) != 0; }
    ReleaseSRWLockExclusive(&g_lock);
    if (i == MAX_FILES) { CloseHandle(h); rt_warn("fs", "too many open files"); RET(R_FAIL); return; }
    rt_log("fs", "open %s -> %d", gp, i);
    if (rt_fs_open_hook && !(mode & 2)) rt_fs_open_hook(gp);
    {   /* SPLAT_AUTOPRESS_UNTIL=<text>: the auto-press test aid stops once a file whose path holds <text> is opened
         * (e.g. Fld_Tutorial: Play.bat -ToTutorial presses through the start, then hands over) */
        static const char *until = (const char *)1;
        if (until == (const char *)1) until = getenv("SPLAT_AUTOPRESS_UNTIL");
        if (until && *until && !g_autopress_stop && strstr(gp, until)) {
            g_autopress_stop = 1; printf("autopress: %s opened, auto-press off (your turn)\n", gp); fflush(stdout);
        }
    }
    wr64(A0, (uint64_t)i);
    RET(0);
}
static void fs_close(Ctx *c) {
    FileSlot *f = file(A0);
    if (f) { CloseHandle(f->h); AcquireSRWLockExclusive(&g_lock); f->h = NULL; ReleaseSRWLockExclusive(&g_lock); }
}
static void fs_read(Ctx *c) {                                                   /* (size_t *outRead, FileHandle, s64 offset, void *buf, size_t size[, option]) */
    FileSlot *f = file(A1);
    if (!f) { RET(R_FAIL); return; }
    OVERLAPPED ov; memset(&ov, 0, sizeof ov);
    ov.Offset = (DWORD)A2; ov.OffsetHigh = (DWORD)(A2 >> 32);
    uint64_t total = 0, want = A4;
    uint8_t *buf = (uint8_t *)(uintptr_t)A3;
    { void nvn_front_unprotect(const void *p, size_t n); nvn_front_unprotect(buf, (size_t)want); }      /* SPLAT_TEXPROT: ReadFile cannot write a protected page */
    while (want) {
        DWORD n = 0, chunk = want > 0x40000000 ? 0x40000000 : (DWORD)want;
        uint64_t off = A2 + total;
        ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)(off >> 32);
        if (!ReadFile(f->h, buf + total, chunk, &n, &ov) || !n) break;
        total += n; want -= n;
    }
    if (A0) wr64(A0, total);
    RET(0);
}
static void fs_write(Ctx *c) {                                                  /* (FileHandle, s64 offset, const void *buf, size_t size, const WriteOption &) */
    FileSlot *f = file(A0);
    if (!f || !f->write) { RET(R_FAIL); return; }
    OVERLAPPED ov; memset(&ov, 0, sizeof ov);
    ov.Offset = (DWORD)A1; ov.OffsetHigh = (DWORD)(A1 >> 32);
    DWORD n = 0;
    RET(WriteFile(f->h, (const void *)(uintptr_t)A2, (DWORD)A3, &n, &ov) && n == (DWORD)A3 ? 0 : R_FAIL);
}
static void fs_flush(Ctx *c) { FileSlot *f = file(A0); if (f && f->write) FlushFileBuffers(f->h); RET(0); }
static void fs_size(Ctx *c) {                                                   /* (s64 *out, FileHandle) */
    FileSlot *f = file(A1);
    LARGE_INTEGER s;
    if (!f || !GetFileSizeEx(f->h, &s)) { RET(R_FAIL); return; }
    wr64(A0, (uint64_t)s.QuadPart);
    RET(0);
}
static void fs_set_size(Ctx *c) {                                               /* (FileHandle, s64 size) */
    FileSlot *f = file(A0);
    FILE_END_OF_FILE_INFO e; e.EndOfFile.QuadPart = (LONGLONG)A1;
    RET(f && f->write && SetFileInformationByHandle(f->h, FileEndOfFileInfo, &e, sizeof e) ? 0 : R_FAIL);
}
static void fs_create(Ctx *c) {                                                 /* (path, s64 size) */
    char p[MAX_PATH]; int w = 0;
    uint32_t r = host_path((const char *)(uintptr_t)A0, p, &w);
    if (r || !w) { RET(r ? r : R_FAIL); return; }
    HANDLE h = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { RET(GetLastError() == ERROR_FILE_EXISTS ? R_EXISTS : R_NOT_FOUND); return; }
    FILE_END_OF_FILE_INFO e; e.EndOfFile.QuadPart = (LONGLONG)A1;
    SetFileInformationByHandle(h, FileEndOfFileInfo, &e, sizeof e);
    CloseHandle(h);
    rt_log("fs", "create %s (%lld bytes)", (const char *)(uintptr_t)A0, (long long)A1);
    RET(0);
}
static void fs_delete(Ctx *c) {
    char p[MAX_PATH]; int w = 0;
    uint32_t r = host_path((const char *)(uintptr_t)A0, p, &w);
    if (r || !w) { RET(r ? r : R_FAIL); return; }
    RET(DeleteFileA(p) ? 0 : R_NOT_FOUND);
}
static void fs_entry_type(Ctx *c) {                                             /* (DirectoryEntryType *out: 0 dir, 1 file, path) */
    char p[MAX_PATH];
    uint32_t r = host_path((const char *)(uintptr_t)A1, p, NULL);
    DWORD a = r ? INVALID_FILE_ATTRIBUTES : GetFileAttributesA(p);
    if (a == INVALID_FILE_ATTRIBUTES) { RET(R_NOT_FOUND); return; }
    wr32(A0, (a & FILE_ATTRIBUTE_DIRECTORY) ? 0 : 1);
    RET(0);
}
static void fs_mkdir(Ctx *c) {
    char p[MAX_PATH]; int w = 0;
    uint32_t r = host_path((const char *)(uintptr_t)A0, p, &w);
    if (r || !w) { RET(r ? r : R_FAIL); return; }
    RET(CreateDirectoryA(p, NULL) ? 0 : GetLastError() == ERROR_ALREADY_EXISTS ? R_EXISTS : R_NOT_FOUND);
}

/* directories: the listing is taken at open. DirectoryEntry: char name[0x301]; +0x304 s8 type; +0x308 s64 size (0x310 bytes) */
/* adds the entries of one host folder; dedupe: skip names already listed (merged mod listings, F1) */
static void list_into(DirSlot *d, const char *host, int mode, int dedupe, int *cap) {
    char pat[MAX_PATH]; WIN32_FIND_DATAA fd;
    snprintf(pat, sizeof pat, "%s\\*", host);
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        int dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if ((dir && !(mode & 1)) || (!dir && !(mode & 2))) continue;
        if (dedupe) { int k; for (k = 0; k < d->n && _stricmp(d->e[k].name, fd.cFileName); k++) {} if (k < d->n) continue; }
        if (d->n == *cap) { *cap = *cap ? *cap * 2 : 64; d->e = realloc(d->e, (size_t)*cap * sizeof *d->e); }
        snprintf(d->e[d->n].name, sizeof d->e[d->n].name, "%s", fd.cFileName);
        d->e[d->n].dir = dir;
        d->e[d->n].size = dir ? 0 : (int64_t)(((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow);
        d->n++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}
typedef struct { DirSlot *d; int mode, *cap; } ListCtx;
static void list_mod_dir(const char *host, void *ctx) { ListCtx *l = (ListCtx *)ctx; list_into(l->d, host, l->mode, 1, l->cap); }
static void fs_opendir(Ctx *c) {                                                /* (DirectoryHandle *out, path, int mode: 1 dirs, 2 files) */
    char p[MAX_PATH]; PathInfo pi;
    uint32_t r = host_path2((const char *)(uintptr_t)A1, p, NULL, &pi);
    if (r) { RET(r); return; }
    DWORD at = GetFileAttributesA(p);
    if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) { RET(R_NOT_FOUND); return; }
    AcquireSRWLockExclusive(&g_lock);
    int i;
    for (i = 1; i < MAX_DIRS && g_dirs[i].used; i++) {}
    if (i < MAX_DIRS) g_dirs[i].used = 1;
    ReleaseSRWLockExclusive(&g_lock);
    if (i == MAX_DIRS) { RET(R_FAIL); return; }
    DirSlot *d = &g_dirs[i];
    d->n = d->pos = 0; d->e = NULL;
    int cap = 0, mode = (int)A2;
    if (pi.ovl[0]) {          /* the game's folder (if any) plus the same folder of every active mod, first name wins */
        list_into(d, pi.base, mode, 0, &cap);
        ListCtx l = {d, mode, &cap};
        mods_each_dir(pi.ovl, pi.rest, list_mod_dir, &l);
    } else list_into(d, p, mode, 0, &cap);
    wr64(A0, (uint64_t)i);
    RET(0);
}
static void fs_readdir(Ctx *c) {                                                /* (s64 *outCount, DirectoryEntry *entries, DirectoryHandle, s64 max) */
    uint64_t h = A2;
    if (!h || h >= MAX_DIRS || !g_dirs[h].used) { RET(R_FAIL); return; }
    DirSlot *d = &g_dirs[h];
    int64_t k = 0;
    for (; k < (int64_t)A3 && d->pos < d->n; k++, d->pos++) {
        uint64_t e = A1 + (uint64_t)k * 0x310;
        memset((void *)(uintptr_t)e, 0, 0x310);
        memcpy((void *)(uintptr_t)e, d->e[d->pos].name, strlen(d->e[d->pos].name));
        wr8(e + 0x304, d->e[d->pos].dir ? 0 : 1);
        wr64(e + 0x308, (uint64_t)d->e[d->pos].size);
    }
    wr64(A0, (uint64_t)k);
    RET(0);
}
static void fs_closedir(Ctx *c) {
    uint64_t h = A0;
    if (!h || h >= MAX_DIRS) return;
    free(g_dirs[h].e); g_dirs[h].e = NULL;
    AcquireSRWLockExclusive(&g_lock); g_dirs[h].used = 0; ReleaseSRWLockExclusive(&g_lock);
}

static const ImportDef defs[] = {
    {"_ZN2nn2fs22QueryMountRomCacheSizeEPm", fs_rom_cache}, {"_ZN2nn2fs8MountRomEPKcPvm", fs_mount_rom},
    {"_ZN2nn2fs31QueryMountAddOnContentCacheSizeEPmi", fs_aoc_cache}, {"_ZN2nn2fs17MountAddOnContentEPKciPvm", fs_mount_aoc},
    {"_ZN2nn2fs13MountSaveDataEPKcRKNS_7account3UidE", fs_mount_save},
    {"_ZN2nn2fs21MountSaveDataReadOnlyEPKcNS_13ApplicationIdERKNS_7account3UidE", fs_mount_save_ro},
    {"_ZN2nn2fs18IsSaveDataExistingENS_13ApplicationIdERKNS_7account3UidE", fs_save_exists},
    {"_ZN2nn2fs7UnmountEPKc", fs_unmount}, {"_ZN2nn2fs14CommitSaveDataEPKc", fs_commit},
    {"_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci", fs_open}, {"_ZN2nn2fs9CloseFileENS0_10FileHandleE", fs_close},
    {"_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm", fs_read}, {"_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvmRKNS0_10ReadOptionE", fs_read},
    {"_ZN2nn2fs9WriteFileENS0_10FileHandleElPKvmRKNS0_11WriteOptionE", fs_write}, {"_ZN2nn2fs9FlushFileENS0_10FileHandleE", fs_flush},
    {"_ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE", fs_size}, {"_ZN2nn2fs11SetFileSizeENS0_10FileHandleEl", fs_set_size},
    {"_ZN2nn2fs10CreateFileEPKcl", fs_create}, {"_ZN2nn2fs10DeleteFileEPKc", fs_delete},
    {"_ZN2nn2fs12GetEntryTypeEPNS0_18DirectoryEntryTypeEPKc", fs_entry_type}, {"_ZN2nn2fs15CreateDirectoryEPKc", fs_mkdir},
    {"_ZN2nn2fs13OpenDirectoryEPNS0_15DirectoryHandleEPKci", fs_opendir},
    {"_ZN2nn2fs13ReadDirectoryEPlPNS0_14DirectoryEntryENS0_15DirectoryHandleEl", fs_readdir},
    {"_ZN2nn2fs14CloseDirectoryENS0_15DirectoryHandleE", fs_closedir},
};
void hle_fs_register(void) { register_imports(defs, (int)(sizeof defs / sizeof defs[0])); }
