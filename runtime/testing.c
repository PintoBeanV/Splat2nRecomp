/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp testing aids (game-agnostic): start scenes and "restart into scene". See testing.h. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "testing.h"

void report_and_exit(int code);

#define MAXS 128
static SRWLOCK g_lock = SRWLOCK_INIT;
static char g_names[MAXS][40];
static int g_n, g_main;
static char g_saved[64] = "", g_file[MAX_PATH];
static int g_saved_read;

void testing_set_scenes(const char *const *names, int n, int n_main) {
    AcquireSRWLockExclusive(&g_lock);
    g_n = n < MAXS ? n : MAXS; g_main = n_main < g_n ? n_main : g_n;
    for (int i = 0; i < g_n; i++) snprintf(g_names[i], sizeof g_names[i], "%s", names[i] ? names[i] : "?");
    ReleaseSRWLockExclusive(&g_lock);
}
int testing_scene_count(int *n_main) { if (n_main) *n_main = g_main; return g_n; }
const char *testing_scene(int i) { return i >= 0 && i < g_n ? g_names[i] : ""; }

static void file_path(void) {
    if (g_file[0]) return;
    char exe[MAX_PATH]; DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH); char *s = n ? strrchr(exe, '\\') : NULL;
    if (s) { *s = 0; snprintf(g_file, sizeof g_file, "%s\\..\\config\\start_scene.txt", exe); } else snprintf(g_file, sizeof g_file, "config\\start_scene.txt");
}
const char *testing_saved_scene(void) {
    if (!g_saved_read) {
        g_saved_read = 1; file_path();
        FILE *f = fopen(g_file, "r");
        if (f) { if (fgets(g_saved, sizeof g_saved, f)) g_saved[strcspn(g_saved, "\r\n")] = 0; fclose(f); }
    }
    return g_saved;
}
void testing_save_scene(const char *name) {
    file_path();
    snprintf(g_saved, sizeof g_saved, "%s", name ? name : ""); g_saved_read = 1;
    if (!g_saved[0]) { DeleteFileA(g_file); return; }
    char dir[MAX_PATH]; snprintf(dir, sizeof dir, "%s", g_file); char *s = strrchr(dir, '\\'); if (s) { *s = 0; CreateDirectoryA(dir, NULL); }
    FILE *f = fopen(g_file, "w"); if (f) { fprintf(f, "%s\n", g_saved); fclose(f); }
}
const char *testing_start_scene(void) {
    const char *e = getenv("SPLAT_SCENE");
    if (e) return e[0] ? e : NULL;
    const char *s = testing_saved_scene();
    return s[0] ? s : NULL;
}
const char *testing_save_slot(void) {
    static char slot[48]; static int done;
    if (!done) {
        done = 1;
        const char *e = getenv("SPLAT_SAVE");
        int ok = e && e[0] && strlen(e) < sizeof slot;
        for (const char *q = e; ok && *q; q++) if (!(isalnum((unsigned char)*q) || *q == '_' || *q == '-')) ok = 0;
        if (ok) snprintf(slot, sizeof slot, "%s", e);
        else if (e && e[0]) { printf("testing: SPLAT_SAVE='%s' ignored (letters, digits, _ and - only)\n", e); fflush(stdout); }
    }
    return slot;
}
static DWORD WINAPI exit_thread(LPVOID p) { (void)p; report_and_exit(0); return 0; }
int testing_restart(const char *scene) {
    /* SPLAT_SCENE is set in this process's environment and inherited; "" = the game's own start (also over a saved one) */
    SetEnvironmentVariableA("SPLAT_SCENE", scene ? scene : "");
    { char pid[16]; snprintf(pid, sizeof pid, "%lu", GetCurrentProcessId()); SetEnvironmentVariableA("SPLAT_WAIT_PID", pid); }
    char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH);
    char *cmd = _strdup(GetCommandLineA());
    STARTUPINFOA si = {sizeof si}; PROCESS_INFORMATION pi;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE); si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE); si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    char cwd[MAX_PATH]; GetCurrentDirectoryA(MAX_PATH, cwd);
    printf("testing: restarting into scene '%s'\n", scene && scene[0] ? scene : "(normal start)"); fflush(stdout);
    BOOL ok = CreateProcessA(exe, cmd, NULL, NULL, TRUE, 0, NULL, cwd, &si, &pi);
    free(cmd);
    if (!ok) { printf("testing: restart failed (%lu)\n", GetLastError()); fflush(stdout); return 0; }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    CloseHandle(CreateThread(NULL, 0, exit_thread, NULL, 0, NULL));      /* off the render thread: the exit shuts the renderer down */
    return 1;
}
void testing_wait_parent(void) {      /* start of a restarted run: the old process must be gone (save, shader cache files) */
    const char *e = getenv("SPLAT_WAIT_PID");
    if (!e || !*e) return;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)strtoul(e, NULL, 10));
    if (h) { DWORD r = WaitForSingleObject(h, 20000); CloseHandle(h); printf("testing: the previous run %s\n", r == WAIT_OBJECT_0 ? "has ended" : "did not end in 20 s; starting anyway"); fflush(stdout); }
    SetEnvironmentVariableA("SPLAT_WAIT_PID", NULL); _putenv("SPLAT_WAIT_PID=");
}

/* ---- test toggles a game module registers (testing.h) */
static struct { const char *label, *tip; volatile int *flag; } g_tg[16];
static int g_ntg;
void testing_add_toggle(const char *label, const char *tip, volatile int *flag) { if (g_ntg < 16 && label && flag) { g_tg[g_ntg].label = label; g_tg[g_ntg].tip = tip; g_tg[g_ntg].flag = flag; g_ntg++; } }
int testing_toggle_count(void) { return g_ntg; }
const char *testing_toggle(int i, const char **tip, volatile int **flag) {
    if (i < 0 || i >= g_ntg) return NULL;
    if (tip) *tip = g_tg[i].tip;
    if (flag) *flag = g_tg[i].flag;
    return g_tg[i].label;
}
