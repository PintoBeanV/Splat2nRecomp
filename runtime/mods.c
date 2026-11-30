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

static BOOL CALLBACK init_once(PINIT_ONCE o, PVOID a, PVOID *c) {
    (void)o; (void)a; (void)c;
    const char *env = getenv("SPLAT_MODS_DIR");            /* another mods folder (tests) */
    GetFullPathNameA(env && *env ? env : "mods", MAX_PATH, g_root, NULL);
    if (getenv("SPLAT_MODS") && !atoi(getenv("SPLAT_MODS"))) { rt_log("mods", "SPLAT_MODS=0: mods off for this run"); return TRUE; }
    if (!dir_exists(g_root)) CreateDirectoryA(g_root, NULL);     /* so the menu's "Open the mods folder" has a target */
    scan(1);
    for (int i = 0; i < g_n; i++)
        if (g_list[i].active) {
            snprintf(g_act[g_act_n], MAX_PATH, "%s\\%s", g_root, g_list[i].folder);
            snprintf(g_act_name[g_act_n], 64, "%s", g_list[i].folder);
            g_act_n++;
        }
    return TRUE;
}
static void init(void) { InitOnceExecuteOnce(&g_once, init_once, NULL, NULL); }

int mods_resolve(const char *sub, const char *rest, char *out, int out_n) {
    init();
    for (int i = 0; i < g_act_n; i++) {
        char p[MAX_PATH];
        if (snprintf(p, sizeof p, "%s\\%s\\%s", g_act[i], sub, rest) >= (int)sizeof p) continue;
        slashes(p);
        size_t L = strlen(p); while (L > 3 && p[L - 1] == '\\') p[--L] = 0;
        if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) { snprintf(out, (size_t)out_n, "%s", p); return 1; }
    }
    return 0;
}
void mods_each_dir(const char *sub, const char *rest, void (*fn)(const char *, void *), void *ctx) {
    init();
    for (int i = 0; i < g_act_n; i++) {
        char p[MAX_PATH];
        if (snprintf(p, sizeof p, "%s\\%s\\%s", g_act[i], sub, rest) >= (int)sizeof p) continue;
        slashes(p);
        size_t L = strlen(p); while (L > 3 && p[L - 1] == '\\') p[--L] = 0;
        if (dir_exists(p)) fn(p, ctx);
    }
}
void mods_log_summary(void) {
    init();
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
    int a = 0;
    for (int i = 0; i < g_n; i++) {
        if (!g_list[i].enabled) continue;
        if (a >= g_act_n || _stricmp(g_act_name[a], g_list[i].folder)) return 1;
        a++;
    }
    return a != g_act_n;
}
void mods_rescan(void) { init(); if (dir_exists(g_root)) scan(0); }
const char *mods_root(void) { init(); return g_root; }
