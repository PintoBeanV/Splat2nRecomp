/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp.exe (user 2026-12-10): the double-click way in, instead of Play.bat. A Windows-subsystem program (no console)
 * that sits in the project folder and starts build\splat2\bin\splat2nrecomp.exe the way tools/20_playtest.ps1 does for a normal
 * run: the launcher's main menu (SPLAT_PICKER=1), logs to logs\play (stdout.txt / stderr.txt), English, the
 * diagnostic switches cleared. Extra command-line words are passed on to the game. Build: tools/59_make_launcher.ps1.
 * RecompLauncher (RELEASE_PLAN.md item 1, 2026-12-27): with --data=<folder> (or "--data <folder>", or RECOMPLAUNCHER_DATA)
 * the game runs in <folder>\game: everything it writes (saves, config, cache, logs, the game built by the prepare step)
 * goes there and the install folder stays read-only. RT_INSTALL_DIR tells the game where its own files are. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

static void fail(const wchar_t *msg) { MessageBoxW(NULL, msg, L"Splat2nRecomp", MB_OK | MB_ICONERROR); }

static void clear_dir_files(const wchar_t *dir) {        /* last run's logs and snapshots; sub-folders stay */
    wchar_t pat[MAX_PATH], f[MAX_PATH]; WIN32_FIND_DATAW d;
    swprintf(pat, MAX_PATH, L"%s\\*", dir);
    HANDLE h = FindFirstFileW(pat, &d);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        swprintf(f, MAX_PATH, L"%s\\%s", dir, d.cFileName); DeleteFileW(f);
    } while (FindNextFileW(h, &d));
    FindClose(h);
}

/* 2026-12-19: the last run played a named save (the game wrote save_slot.txt): its files move to
 * logs\saves\<slot>\<yyyy-mm-dd_hhmm of that start>\ before logs\play is cleared. Same drive = moves, no copying. */
static void keep_last_run(const wchar_t *root, const wchar_t *dir) {
    wchar_t p[MAX_PATH], slot[64] = {0}, dst[MAX_PATH], f[MAX_PATH], g[MAX_PATH];
    swprintf(p, MAX_PATH, L"%s\\save_slot.txt", dir);
    FILE *sf = NULL; if (_wfopen_s(&sf, p, L"r") || !sf) return;
    char s[64] = {0}; fgets(s, sizeof s, sf); fclose(sf);
    int n = 0;
    for (const char *c = s; *c && n < 60; c++)          /* plain folder-name characters only */
        if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '_' || *c == '-' || *c == ' ') slot[n++] = (wchar_t)*c;
    while (n && slot[n - 1] == L' ') slot[--n] = 0;
    if (!n) return;
    WIN32_FILE_ATTRIBUTE_DATA a; SYSTEMTIME t; GetLocalTime(&t);
    if (GetFileAttributesExW(p, GetFileExInfoStandard, &a)) {
        FILETIME lt; FileTimeToLocalFileTime(&a.ftLastWriteTime, &lt); FileTimeToSystemTime(&lt, &t);
    }
    swprintf(dst, MAX_PATH, L"%s\\logs\\saves", root); CreateDirectoryW(dst, NULL);
    swprintf(dst, MAX_PATH, L"%s\\logs\\saves\\%s", root, slot); CreateDirectoryW(dst, NULL);
    swprintf(dst, MAX_PATH, L"%s\\logs\\saves\\%s\\%04d-%02d-%02d_%02d%02d", root, slot, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
    for (int k = 2; GetFileAttributesW(dst) != INVALID_FILE_ATTRIBUTES && k < 100; k++)   /* two runs in one minute */
        swprintf(dst, MAX_PATH, L"%s\\logs\\saves\\%s\\%04d-%02d-%02d_%02d%02d_%d", root, slot, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, k);
    if (!CreateDirectoryW(dst, NULL)) return;
    swprintf(p, MAX_PATH, L"%s\\*", dir);
    WIN32_FIND_DATAW d; HANDLE h = FindFirstFileW(p, &d);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        swprintf(f, MAX_PATH, L"%s\\%s", dir, d.cFileName); swprintf(g, MAX_PATH, L"%s\\%s", dst, d.cFileName);
        MoveFileExW(f, g, MOVEFILE_COPY_ALLOWED);
    } while (FindNextFileW(h, &d));
    FindClose(h);
}

static HANDLE out_file(const wchar_t *path) {
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};       /* inheritable: the game writes its console output here */
    return CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

/* --data=<dir> / --data <dir> taken out of the command line (into data); the rest stays in args */
/* E093 (2026-12-28): a path with a space comes as one quoted word, "--data=C:\Recomp Library\...\recompdata"; that
 * word was left in args and the game stopped on it ("unknown argument"). Forms read: --data=X, --data X, --data="X",
 * --data "X" and "--data=X". */
static void take_data_arg(PWSTR args, wchar_t *data) {
    if (!args) return;
    for (wchar_t *a = wcsstr(args, L"--data"); a; a = wcsstr(a + 1, L"--data")) {
        int q = a > args && a[-1] == L'"';                  /* the whole word quoted */
        wchar_t *start = q ? a - 1 : a, *v = a + 6, *end;
        if (start != args && start[-1] != L' ') continue;
        if (*v != L'=' && *v != L' ') continue;
        v++; while (*v == L' ') v++;
        if (q) { end = wcschr(v, L'"'); if (!end) end = v + wcslen(v); }
        else if (*v == L'"') { v++; end = wcschr(v, L'"'); if (!end) end = v + wcslen(v); }
        else { end = wcschr(v, L' '); if (!end) end = v + wcslen(v); }
        size_t L = (size_t)(end - v); if (L >= MAX_PATH) L = MAX_PATH - 1;
        wmemcpy(data, v, L); data[L] = 0;
        while (L && (data[L - 1] == L'\\' || data[L - 1] == L'/')) data[--L] = 0;
        if (*end == L'"') end++;
        while (*end == L' ') end++;
        wmemmove(start, end, wcslen(end) + 1);
        return;
    }
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR args, int show) {
    (void)inst; (void)prev; (void)show;
    wchar_t root[MAX_PATH], game[MAX_PATH], logs[MAX_PATH], p[MAX_PATH], data[MAX_PATH] = {0}, work[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, root, MAX_PATH);
    if (!n || n >= MAX_PATH) { fail(L"Could not find the program's own folder."); return 1; }
    wchar_t *slash = wcsrchr(root, L'\\'); if (slash) *slash = 0;
    take_data_arg(args, data);
    if (!data[0]) GetEnvironmentVariableW(L"RECOMPLAUNCHER_DATA", data, MAX_PATH);
    if (data[0]) {                                       /* RecompLauncher's data folder: the game works in <data>\game */
        CreateDirectoryW(data, NULL);
        swprintf(work, MAX_PATH, L"%s\\game", data); CreateDirectoryW(work, NULL);
        if (GetFileAttributesW(work) == INVALID_FILE_ATTRIBUTES) { fail(L"Could not make the game's data folder (RecompLauncher's --data)."); return 1; }
        /* 2026-12-27: the options file lives in the data folder too, where RecompLauncher's Game Settings
         * (recomplauncher.json "config" + "settings") read and write it: <data>\game\config\graphics.ini */
        swprintf(p, MAX_PATH, L"%s\\config", work); CreateDirectoryW(p, NULL);
        swprintf(p, MAX_PATH, L"%s\\config\\graphics.ini", work); SetEnvironmentVariableW(L"SSBU_GRAPHICS_CONFIG", p);
    } else swprintf(work, MAX_PATH, L"%s", root);
    SetEnvironmentVariableW(L"RT_INSTALL_DIR", root);
    swprintf(game, MAX_PATH, L"%s\\build\\splat2\\bin\\splat2nrecomp.exe", root);
    if (GetFileAttributesW(game) == INVALID_FILE_ATTRIBUTES) {
        fail(L"The game is not built yet:\nbuild\\splat2\\bin\\splat2nrecomp.exe is missing.\n\nRun tools\\11_link_boot.ps1 first.");
        return 1;
    }
    swprintf(logs, MAX_PATH, L"%s\\logs", work); CreateDirectoryW(logs, NULL);
    swprintf(logs, MAX_PATH, L"%s\\logs\\play", work); CreateDirectoryW(logs, NULL);
    keep_last_run(work, logs);
    clear_dir_files(logs);

    /* a normal run: the launcher's main menu, no test or diagnostic switches left over from the shell */
    static const wchar_t *const off[] = {L"SPLAT_WATCHDOG", L"SPLAT_AUTOPRESS", L"SPLAT_PASSLOG", L"SSBU_SHOT", L"SPLAT_STAGELOG",
        L"SPLAT_TEXLOG", L"SPLAT_HIDE", L"SSBU_SHOW", L"SPLAT_SAVE", L"SPLAT_SCENE", L"SPLAT_INPUT_RECORD", L"SPLAT_INPUT_REPLAY",
        L"SPLAT_AUDIOLOG", L"SPLAT_CPUPROF", L"SPLAT_AREALOG", L"SPLAT_SCENELOG", L"SPLAT_AUTOPRESS_SEQ", L"SPLAT_AUTOPRESS_UNTIL",
        L"SPLAT_PASSLOG_FULL", L"SPLAT_PASSLOG_FRAMES", L"SSBU_VK_CACHE", L"SPLAT_GLSL_DUMP", L"SPLAT_CPUTEX_LOG",
        L"SPLAT_CPUTEX_FMT", L"SPLAT_CPUTEX_WATCH", L"SPLAT_WATCH_NZ", L"SPLAT_SPIKELOG", L"SPLAT_SECLOG", L"SSBU_VK_GPUTIME",
        L"SPLAT_NAN_PROBE", L"SSBU_VK_PREWARM", L"SPLAT_PAD_LABELS", L"SPLAT_DRAWTIME", L"SSBU_VK_CAPKEY", L"SPLAT_PICKER_SHOT"};
    for (size_t i = 0; i < sizeof off / sizeof off[0]; i++) SetEnvironmentVariableW(off[i], NULL);
    SetEnvironmentVariableW(L"SPLAT_PICKER", L"1");
    SetEnvironmentVariableW(L"SSBU_SHOT_DIR", logs);

    swprintf(p, MAX_PATH, L"%s\\stdout.txt", logs); HANDLE so = out_file(p);
    swprintf(p, MAX_PATH, L"%s\\stderr.txt", logs); HANDLE se = out_file(p);
    static wchar_t cmd[4096];
    swprintf(cmd, 4096, L"\"%s\" --logs logs\\play --lang en-US%s%s", game, args && args[0] ? L" " : L"", args ? args : L"");
    STARTUPINFOW si = {sizeof si}; PROCESS_INFORMATION pi = {0};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE); si.hStdOutput = so; si.hStdError = se;
    BOOL ok = CreateProcessW(game, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, work, &si, &pi);
    if (so != INVALID_HANDLE_VALUE) CloseHandle(so);
    if (se != INVALID_HANDLE_VALUE) CloseHandle(se);
    if (!ok) { fail(L"Could not start build\\splat2\\bin\\splat2nrecomp.exe."); return 1; }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return 0;
}
