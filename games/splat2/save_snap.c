/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp save snapshots (MODDED_FEATURES.md M005, step 2): plaintext copies of the save's main progress section, for
 * the save-slot screen's stats.
 *
 * save.dat (v8) = 0x10 header + AES-CBC body (0x88D50) + 0x30 footer (SciresM's splatsave.py covers this outer layer).
 * The decrypted body is a container of sections, each AES-CBC encrypted twice with fresh random keys per write; their
 * order is shuffled and their sizes change on every write. The game encrypts/decrypts them through nn::crypto
 * (hle_misc.c crypto_add_observer), where we see each section in plain form: ~11 per save or load.
 *   save writer 0x71003a500c, reader 0x71003a5168 (seen in the guest call chain)
 *   saves\<slot>\progress_<n>.bin / progress_load_<n>.bin = the n-th plain section of the latest save / load
 *   saves\<slot>\progress_hist\NNNN_hhmmss_<save|load><n>_<size>.bin = every one (test aid while the fields are mapped;
 *   SPLAT_SAVE_HISTORY=0 turns it off; SPLAT_SAVE_SNAP=0 turns all of this off)
 * Which section and bytes hold level, zapfish, scrolls, ... is the next step (diffs of the history).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hostrt.h"

void crypto_add_observer(void (*fn)(int enc, const void *plain, size_t n));      /* hle_misc.c */
int rt_guest_called_from(uint64_t ret, int depth);      /* hostrt.c */

static void slot_dir(char *out, size_t n) {
    const char *s = getenv("SPLAT_SAVE");
    snprintf(out, n, "saves\\%s", s && s[0] ? s : "splat2");
}
static int write_file(const char *path, const void *d, size_t n) {   /* via a temp file, so a crash never leaves half a file */
    char tmp[MAX_PATH]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb"); if (!f) return 0;
    int ok = fwrite(d, 1, n, f) == n; ok &= fclose(f) == 0;
    return ok && MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING);
}

/* one save write / read: the plain pieces, by their address (they are slices of one buffer) */
enum { BODY = 0x88d50, MAXP = 32 };
typedef struct { const unsigned char *at; unsigned char *copy; size_t n; } Piece;
typedef struct { Piece p[MAXP]; int n; ULONGLONG last; } Set;   /* [0] read, [1] write */
static Set g_set[2];
static SRWLOCK g_lock = SRWLOCK_INIT;

static void drop(Set *s) { for (int i = 0; i < s->n; i++) free(s->p[i].copy); s->n = 0; }
static void history(const char *dir, const char *kind, const void *d, size_t n) {
    const char *h = getenv("SPLAT_SAVE_HISTORY");
    if (h && !atoi(h)) return;
    static LONG seq = -1;
    char hd[MAX_PATH], path[MAX_PATH]; snprintf(hd, sizeof hd, "%s\\progress_hist", dir); CreateDirectoryA(hd, NULL);
    if (seq < 0) {                                               /* continue after the files already there */
        WIN32_FIND_DATAA fd; char pat[MAX_PATH]; snprintf(pat, sizeof pat, "%s\\*.bin", hd);
        HANDLE fh = FindFirstFileA(pat, &fd); LONG mx = 0;
        if (fh != INVALID_HANDLE_VALUE) { do { LONG v = atol(fd.cFileName); if (v > mx) mx = v; } while (FindNextFileA(fh, &fd)); FindClose(fh); }
        seq = mx;
    }
    SYSTEMTIME t; GetLocalTime(&t);
    snprintf(path, sizeof path, "%s\\%04ld_%02d%02d%02d_%s.bin", hd, InterlockedIncrement(&seq), t.wHour, t.wMinute, t.wSecond, kind);
    write_file(path, d, n);
}
/* the game's save data: the guest buffer the writer encrypts from and the reader decrypts into (one block, BODY bytes) */
static unsigned char *volatile g_live;
unsigned char *splat2_save_live(void) { return g_live; }
void splat2_campaign_saved(const unsigned char *d, size_t n);      /* campaign.c: level-clear detection */
static int by_addr(const void *a, const void *b) { const Piece *x = a, *y = b; return x->at < y->at ? -1 : x->at > y->at; }
/* put the pieces back in order: a run of pieces lying end to end over exactly one body length */
static int assemble(Set *s, int enc) {
    qsort(s->p, s->n, sizeof s->p[0], by_addr);
    for (int a = 0; a < s->n; a++) {
        size_t tot = s->p[a].n; int b = a;
        while (tot < BODY && b + 1 < s->n && s->p[b + 1].at == s->p[b].at + s->p[b].n) tot += s->p[++b].n;
        if (tot != BODY) continue;
        char dir[MAX_PATH], path[MAX_PATH]; slot_dir(dir, sizeof dir);
        unsigned char *d = malloc(BODY); size_t o = 0; int ok = 0;
        if ((unsigned char *)s->p[a].at != g_live) {
            g_live = (unsigned char *)s->p[a].at;
            printf("save snapshot: game save data at %p (%s)\n", (void *)g_live, enc ? "save" : "load");
        }
        if (d) {
            for (int i = a; i <= b; i++) { memcpy(d + o, s->p[i].copy, s->p[i].n); o += s->p[i].n; }
            if (enc) splat2_campaign_saved(d, BODY);
            snprintf(path, sizeof path, "%s\\%s", dir, enc ? "progress.bin" : "progress_load.bin");
            ok = write_file(path, d, BODY);
            if (ok) history(dir, enc ? "save" : "load", d, BODY);
            free(d);
        }
        printf("save snapshot: %s, %d pieces: %s\n", enc ? "save" : "load", b - a + 1, ok ? "progress written" : "NOT written");
        drop(s);
        return 1;
    }
    return 0;
}

static void observe(int enc, const void *plain, size_t n) {
    if (n < 16) return;                                            /* pieces can be small: the cuts are random */
    if (!rt_guest_called_from(enc ? 0x71003a500cull : 0x71003a5168ull, 16)) return;   /* the save writer / reader (cheap walk: E038 save freeze) */
    AcquireSRWLockExclusive(&g_lock);
    Set *s = &g_set[enc];
    ULONGLONG now = GetTickCount64();
    if (now - s->last > 3000) drop(s);                           /* a new write or read */
    s->last = now;
    /* write: the plain pieces, then the body (a container of the encrypted pieces), then a second layer over each.
     * read: the second layer comes off, then the body, then the plain pieces (into the same buffers: newest wins). */
    if (n == BODY) {
        if (enc && !assemble(s, 1)) { printf("save snapshot: save, %d pieces do not cover the body\n", s->n); drop(s); }
        if (!enc) drop(s);
    } else {
        int k = 0; while (k < s->n && s->p[k].at != (const unsigned char *)plain) k++;
        if (k < s->n && enc) k = -1;                             /* writing: keep the first (plain) copy */
        if (k >= 0 && k < MAXP) {
            unsigned char *c = malloc(n);
            if (c) {
                if (k < s->n) free(s->p[k].copy); else s->n++;
                s->p[k] = (Piece){(const unsigned char *)plain, c, n}; memcpy(c, plain, n);
                if (!enc) assemble(s, 0);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void splat2_save_snap_init(void) {
    const char *e = getenv("SPLAT_SAVE_SNAP");
    if (e && !atoi(e)) return;
    crypto_add_observer(observe);
}
