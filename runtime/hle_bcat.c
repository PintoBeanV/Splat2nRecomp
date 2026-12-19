/* SPDX-License-Identifier: GPL-3.0-or-later
 * nn::bcat (game-agnostic): the "delivery cache" (files a console downloads in the background for a game, like event
 * schedules). There is no network here: nothing is downloaded. A game may give a local folder instead
 * (rt_bcat_set_root): <root>/<directory>/<file> are then served as the delivery cache, and a "sync" finishes at
 * once. Without a folder every call fails as before (the game sees no delivery cache).
 * Layouts (SDK): DirectoryName / FileName = char[32]; DeliveryCacheDirectoryEntry = FileName + int64 size + Digest
 * (16 bytes) = 0x38; DeliveryCacheDirectory / DeliveryCacheFile = 8 bytes (we keep a slot number + 1 there);
 * DeliveryCacheProgress: status 9 = Done. */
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
#define R_FAIL 0x7c7cu       /* a failure Result (NOT 0x67a in the low 22 bits: games retry that one, "busy")  */

static char g_root[MAX_PATH];
static int g_log;
void rt_bcat_set_root(const char *dir) {
    snprintf(g_root, sizeof g_root, "%s", dir ? dir : "");
    const char *e = getenv("SPLAT_BCAT_LOG"); g_log = e && atoi(e);
    printf("bcat: local delivery cache %s%c", g_root[0] ? g_root : "(none)", 10); fflush(stdout);
}

/* a name from the guest: up to 31 chars, only [A-Za-z0-9_.-] (no path tricks) */
static int safe_name(const void *p, char *out) {
    const char *s = (const char *)p; int n = 0;
    if (!s) return 0;
    for (; n < 31 && s[n]; n++) {
        char ch = s[n];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == '-')) return 0;
        out[n] = ch;
    }
    out[n] = 0;
    return n > 0 && strcmp(out, ".") && strcmp(out, "..");
}

typedef struct { int used; char path[MAX_PATH]; char dir[32]; } Slot;
static Slot g_slot[64];
static CRITICAL_SECTION g_cs; static LONG g_cs_init;
static void lock(void) {
    if (InterlockedCompareExchange(&g_cs_init, 1, 0) == 0) { InitializeCriticalSection(&g_cs); InterlockedExchange(&g_cs_init, 2); }
    while (g_cs_init != 2) Sleep(0);
    EnterCriticalSection(&g_cs);
}
static void unlock(void) { LeaveCriticalSection(&g_cs); }
static int slot_new(const char *path, const char *dir) {
    lock();
    for (int i = 0; i < 64; i++) if (!g_slot[i].used) {
        g_slot[i].used = 1; snprintf(g_slot[i].path, MAX_PATH, "%s", path); snprintf(g_slot[i].dir, 32, "%s", dir ? dir : "");
        unlock(); return i + 1;
    }
    unlock(); return 0;
}
static Slot *slot_of(uint64_t obj) {
    if (!obj) return NULL;
    uint64_t v = *(uint64_t *)(uintptr_t)obj;
    return (v >= 1 && v <= 64 && g_slot[v - 1].used) ? &g_slot[v - 1] : NULL;
}
static void slot_free(uint64_t obj) {
    Slot *s = slot_of(obj);
    if (s) { lock(); s->used = 0; unlock(); }
    if (obj) *(uint64_t *)(uintptr_t)obj = 0;
}
static int is_dir(const char *p) { DWORD a = GetFileAttributesA(p); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }

static void b_mount(Ctx *c) { RET(g_root[0] && is_dir(g_root) ? 0 : R_FAIL); if (g_log) printf("bcat: mount -> %llx%c", (unsigned long long)c->x[0], 10); }
static void b_nop(Ctx *c) { (void)c; }
static void b_obj_ctor(Ctx *c) { if (A0) *(uint64_t *)(uintptr_t)A0 = 0; }
static void b_obj_dtor(Ctx *c) { slot_free(A0); }

/* sync: finished at once (nothing to download) */
static void b_sync(Ctx *c) { RET(g_root[0] ? 0 : R_FAIL); }
static void b_prog_status(Ctx *c) { RET(9); }
static void b_prog_result(Ctx *c) { RET(0); }

/* EnumerateDeliveryCacheDirectory(int *count, DirectoryName *out, int max) */
static void b_enum_dirs(Ctx *c) {
    int n = 0, max = (int)A2; char pat[MAX_PATH]; WIN32_FIND_DATAA fd; HANDLE h;
    if (!g_root[0]) { if (A0) *(int *)P(0) = 0; RET(R_FAIL); return; }
    snprintf(pat, sizeof pat, "%s\\*", g_root);
    if ((h = FindFirstFileA(pat, &fd)) != INVALID_HANDLE_VALUE) {
        do {
            char nm[32];
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && safe_name(fd.cFileName, nm) && n < max) { memset((char *)P(1) + n * 32, 0, 32); memcpy((char *)P(1) + n * 32, nm, strlen(nm)); n++; }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (A0) *(int *)P(0) = n;
    if (g_log) printf("bcat: %d directories%c", n, 10);
    RET(0);
}

/* DeliveryCacheDirectory::Open(this, const DirectoryName &) */
static void b_dir_open(Ctx *c) {
    char nm[32], p[MAX_PATH];
    if (!g_root[0] || !safe_name(P(1), nm)) { RET(R_FAIL); return; }
    snprintf(p, sizeof p, "%s\\%s", g_root, nm);
    if (!is_dir(p)) { if (g_log) printf("bcat: no directory %s%c", nm, 10); RET(R_FAIL); return; }
    slot_free(A0);
    int s = slot_new(p, nm);
    if (!s) { RET(R_FAIL); return; }
    *(uint64_t *)P(0) = (uint64_t)s;
    if (g_log) printf("bcat: open directory %s%c", nm, 10);
    RET(0);
}
static uint64_t fnv(const unsigned char *d, size_t n, uint64_t h) { for (size_t i = 0; i < n; i++) { h ^= d[i]; h *= 0x100000001b3ull; } return h; }
static void file_digest(const char *path, unsigned char out[16]) {
    uint64_t a = 0xcbf29ce484222325ull, b = 0x84222325cbf29ce4ull; unsigned char buf[4096]; size_t k;
    FILE *f = fopen(path, "rb");
    if (f) { while ((k = fread(buf, 1, sizeof buf, f)) > 0) { a = fnv(buf, k, a); b = fnv(buf, k, b ^ 0x5bd1e995); } fclose(f); }
    memcpy(out, &a, 8); memcpy(out + 8, &b, 8);
}
/* DeliveryCacheDirectory::Read(this, int *count, DeliveryCacheDirectoryEntry *out, int max) */
static void b_dir_read(Ctx *c) {
    Slot *s = slot_of(A0); int n = 0, max = (int)A3; char pat[MAX_PATH]; WIN32_FIND_DATAA fd; HANDLE h;
    if (!s) { RET(R_FAIL); return; }
    snprintf(pat, sizeof pat, "%s\\*", s->path);
    if ((h = FindFirstFileA(pat, &fd)) != INVALID_HANDLE_VALUE) {
        do {
            char nm[32], fp[MAX_PATH];
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && safe_name(fd.cFileName, nm) && n < max) {
                unsigned char *e = (unsigned char *)P(2) + n * 0x38;
                memset(e, 0, 0x38); memcpy(e, nm, strlen(nm));
                int64_t sz = ((int64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow; memcpy(e + 32, &sz, 8);
                snprintf(fp, sizeof fp, "%s\\%s", s->path, nm); file_digest(fp, e + 40);
                n++;
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (A1) *(int *)P(1) = n;
    if (g_log) printf("bcat: directory %s: %d files%c", s->dir, n, 10);
    RET(0);
}
/* DeliveryCacheFile::Open(this, const DirectoryName &, const FileName &) */
static void b_file_open(Ctx *c) {
    char d[32], f[32], p[MAX_PATH];
    if (!g_root[0] || !safe_name(P(1), d) || !safe_name(P(2), f)) { RET(R_FAIL); return; }
    snprintf(p, sizeof p, "%s\\%s\\%s", g_root, d, f);
    DWORD a = GetFileAttributesA(p);
    if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY)) { if (g_log) printf("bcat: no file %s/%s%c", d, f, 10); RET(R_FAIL); return; }
    slot_free(A0);
    int s = slot_new(p, d);
    if (!s) { RET(R_FAIL); return; }
    *(uint64_t *)P(0) = (uint64_t)s;
    if (g_log) printf("bcat: open file %s/%s%c", d, f, 10);
    RET(0);
}
/* DeliveryCacheFile::Read(this, size_t *outRead, int64 offset, void *buf, size_t size) */
static void b_file_read(Ctx *c) {
    Slot *s = slot_of(A0); size_t got = 0;
    if (!s) { RET(R_FAIL); return; }
    FILE *f = fopen(s->path, "rb");
    if (f) { if (_fseeki64(f, (int64_t)A2, SEEK_SET) == 0) got = fread(P(3), 1, (size_t)c->x[4], f); fclose(f); }
    if (A1) *(uint64_t *)P(1) = got;
    RET(f ? 0 : (R_FAIL));
}
static void b_file_size(Ctx *c) {
    Slot *s = slot_of(A0); WIN32_FILE_ATTRIBUTE_DATA fa;
    RET(s && GetFileAttributesExA(s->path, GetFileExInfoStandard, &fa) ? (((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow) : 0);
}
/* Digest GetDigest() const: 16 bytes, returned in x0:x1 */
static void b_file_digest(Ctx *c) {
    Slot *s = slot_of(A0); unsigned char d[16] = {0};
    if (s) file_digest(s->path, d);
    memcpy(&c->x[0], d, 8); memcpy(&c->x[1], d + 8, 8);
}
static void b_file_close(Ctx *c) { slot_free(A0); }

static const ImportDef defs[] = {
    {"_ZN2nn4bcat25MountDeliveryCacheStorageEv", b_mount},
    {"_ZN2nn4bcat27UnmountDeliveryCacheStorageEv", b_nop},
    {"_ZN2nn4bcat21DeliveryCacheProgressC1Ev", b_nop},
    {"_ZN2nn4bcat21DeliveryCacheProgressD1Ev", b_nop},
    {"_ZN2nn4bcat21DeliveryCacheProgress6UpdateEv", b_nop},
    {"_ZNK2nn4bcat21DeliveryCacheProgress9GetStatusEv", b_prog_status},
    {"_ZNK2nn4bcat21DeliveryCacheProgress9GetResultEv", b_prog_result},
    {"_ZNK2nn4bcat21DeliveryCacheProgress18GetWholeDownloadedEv", b_prog_result},
    {"_ZN2nn4bcat24RequestSyncDeliveryCacheEPNS0_21DeliveryCacheProgressE", b_sync},
    {"_ZN2nn4bcat31EnumerateDeliveryCacheDirectoryEPiPNS0_13DirectoryNameEi", b_enum_dirs},
    {"_ZN2nn4bcat22DeliveryCacheDirectoryC1Ev", b_obj_ctor},
    {"_ZN2nn4bcat22DeliveryCacheDirectoryD1Ev", b_obj_dtor},
    {"_ZN2nn4bcat22DeliveryCacheDirectory4OpenERKNS0_13DirectoryNameE", b_dir_open},
    {"_ZN2nn4bcat22DeliveryCacheDirectory4ReadEPiPNS0_27DeliveryCacheDirectoryEntryEi", b_dir_read},
    {"_ZN2nn4bcat22DeliveryCacheDirectory5CloseEv", b_file_close},
    {"_ZN2nn4bcat17DeliveryCacheFileC1Ev", b_obj_ctor},
    {"_ZN2nn4bcat17DeliveryCacheFileD1Ev", b_obj_dtor},
    {"_ZN2nn4bcat17DeliveryCacheFile4OpenERKNS0_13DirectoryNameERKNS0_8FileNameE", b_file_open},
    {"_ZN2nn4bcat17DeliveryCacheFile4ReadEPmlPvm", b_file_read},
    {"_ZNK2nn4bcat17DeliveryCacheFile7GetSizeEv", b_file_size},
    {"_ZN2nn4bcat17DeliveryCacheFile9GetDigestEv", b_file_digest},
    {"_ZNK2nn4bcat17DeliveryCacheFile9GetDigestEv", b_file_digest},
    {"_ZN2nn4bcat17DeliveryCacheFile5CloseEv", b_file_close},
};
void hle_bcat_register(void) { register_imports(defs, (int)(sizeof defs / sizeof defs[0])); }
