/* Splat2nRecomp 2026-12-20: time played per day and mode, for the launcher's Details > TIME tab (save_picker.cpp).
 * <save dir>\playtime.txt, one line per day and mode: "yyyy-mm-dd <hero|octo|other> <seconds>" (local date; sorted).
 * The mode follows the scene the game reserves (scene_jump.c calls playtime_scene): Mission / World / TwoShot / StaffRoll
 * = hero, any scene with "Octa" in its name = octo, Boot = not counted, everything else (Plaza, lobby, matches,
 * Salmon Run, shooting range, tutorial, character creation) = other. A thread adds the time every second and rewrites
 * the file every 30 s and at exit, so a crash loses at most 30 s. tools/73_playtime_backfill.py fills in runs played
 * before this existed (from the per-save logs). Only runs with a named save slot count (Splat2nRecomp.exe / Play.bat -Save). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "hostrt.h"
#include "testing.h"

enum { PT_HERO, PT_OCTO, PT_OTHER, PT_N, PT_NONE = -1 };
static const char *const PT_KEY[PT_N] = {"hero", "octo", "other"};
#define PT_DAYS 1200
static struct { char date[11]; double s[PT_N]; } g_pt[PT_DAYS];
static int g_npt, g_mode = PT_NONE, g_started;
static SRWLOCK g_ptl = SRWLOCK_INIT;
static char g_path[300];

static int pt_mode(const char *scene) {
    if (!scene || !*scene || !_stricmp(scene, "Boot") || !strcmp(scene, "?")) return PT_NONE;
    if (strstr(scene, "Octa")) return PT_OCTO;
    if (!_stricmp(scene, "Mission") || !_stricmp(scene, "World") || !_stricmp(scene, "TwoShot") || !_stricmp(scene, "StaffRoll")) return PT_HERO;
    return PT_OTHER;
}
static int pt_day(const char *date) {                     /* index of that day, added (sorted) if new; -1 when full */
    int i = 0;
    for (; i < g_npt; i++) { int c = strcmp(g_pt[i].date, date); if (!c) return i; if (c > 0) break; }
    if (g_npt >= PT_DAYS) return -1;
    memmove(&g_pt[i + 1], &g_pt[i], (size_t)(g_npt - i) * sizeof g_pt[0]);
    memset(&g_pt[i], 0, sizeof g_pt[0]); memcpy(g_pt[i].date, date, 10); g_npt++;
    return i;
}
static void pt_load(void) {
    FILE *f = fopen(g_path, "r"); if (!f) return;
    char line[128], d[16], k[16]; double s;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || sscanf(line, "%15s %15s %lf", d, k, &s) != 3 || strlen(d) != 10) continue;
        for (int m = 0; m < PT_N; m++) if (!strcmp(k, PT_KEY[m])) { int i = pt_day(d); if (i >= 0) g_pt[i].s[m] += s; }
    }
    fclose(f);
}
static void pt_save(void) {                               /* caller holds the lock */
    char tmp[310]; snprintf(tmp, sizeof tmp, "%s.tmp", g_path);
    FILE *f = fopen(tmp, "w"); if (!f) return;
    fprintf(f, "# Splat2nRecomp time played: date (local) mode seconds. Written by the game; the launcher's Details > TIME tab reads it.\n");
    for (int i = 0; i < g_npt; i++) for (int m = 0; m < PT_N; m++) if (g_pt[i].s[m] >= 1) fprintf(f, "%s %s %.0f\n", g_pt[i].date, PT_KEY[m], g_pt[i].s[m]);
    fclose(f);
    MoveFileExA(tmp, g_path, MOVEFILE_REPLACE_EXISTING);
}
static void pt_add(double secs) {                         /* caller holds the lock: to the current mode, today */
    if (g_mode < 0 || secs <= 0) return;
    SYSTEMTIME t; GetLocalTime(&t); char d[16]; snprintf(d, sizeof d, "%04d-%02d-%02d", t.wYear, t.wMonth, t.wDay);
    int i = pt_day(d); if (i >= 0) g_pt[i].s[g_mode] += secs;
}
static ULONGLONG g_last;
static DWORD WINAPI pt_thread(LPVOID p) {
    (void)p; int n = 0;
    for (;;) {
        Sleep(1000);
        AcquireSRWLockExclusive(&g_ptl);
        ULONGLONG now = GetTickCount64(); double d = (double)(now - g_last) / 1000.0; g_last = now;
        if (d > 5) d = 1;                                 /* the PC slept / the process stood still: not play time */
        pt_add(d);
        if (++n % 30 == 0) pt_save();
        ReleaseSRWLockExclusive(&g_ptl);
    }
    return 0;
}
static void pt_exit(const char *log_dir) {
    (void)log_dir;
    AcquireSRWLockExclusive(&g_ptl);
    ULONGLONG now = GetTickCount64(); double d = (double)(now - g_last) / 1000.0; g_last = now;
    if (d <= 5) pt_add(d);
    pt_save();
    ReleaseSRWLockExclusive(&g_ptl);
}
/* scene_jump.c, at each scene the game reserves */
void playtime_scene(const char *scene) {
    if (!g_started) {
        g_started = 1;
        const char *slot = testing_save_slot(), *e = getenv("SPLAT_PLAYTIME");
        if (!slot[0] || (e && *e == '0') || !g_cfg.save_dir) { g_started = 2; return; }      /* only named saves; SPLAT_PLAYTIME=0 = off (test runs) */
        snprintf(g_path, sizeof g_path, "%s\\playtime.txt", g_cfg.save_dir);
        pt_load();
        g_last = GetTickCount64();
        rt_at_exit(pt_exit);
        CloseHandle(CreateThread(NULL, 0, pt_thread, NULL, 0, NULL));
    }
    if (g_started != 1) return;
    AcquireSRWLockExclusive(&g_ptl);
    ULONGLONG now = GetTickCount64(); double d = (double)(now - g_last) / 1000.0; g_last = now;
    if (d <= 5) pt_add(d);                                /* the time so far goes to the scene being left */
    int m = pt_mode(scene);
    if (m != g_mode) { g_mode = m; pt_save(); }
    ReleaseSRWLockExclusive(&g_ptl);
}
