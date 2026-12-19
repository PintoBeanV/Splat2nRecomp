/* nvn_vk_wd.c (session 12; included at the end of nvn_vk_draw.c: not a build unit of its own).
 *
 * THE FREEZE WATCHDOG. On by default in the Vulkan renderer (SSBU_VK_WATCHDOG=0 off, =<seconds> another limit; default 5).
 * A thread looks twice a second at the time of the last frame that reached the window. When no frame was presented for the
 * limit while the process is alive, a report is printed and appended to <exe name>_freeze.txt next to the exe:
 *   - what the renderer was doing (frames, present attempts, failures, queues of the workers, the preparation's state);
 *   - our locks (g_sh_lock, g_gpl_lock): the thread that owns each;
 *   - every wait of ours that was entered through WD_SLEEP (function, line, how long);
 *   - EVERY thread of the process: its name (guest thread name / render / main), whether it used CPU in the last 300 ms,
 *     and its call stack: host functions by name when <exe name>.map is next to the exe (build.py link writes it; without
 *     it: module + offset), functions of the lifted game as "guest f_<address>", system and driver DLLs by nearest export.
 * The report is repeated after 4x the time (5 s, 20 s, 80 s, ...), at most 6 times a run; a line says when frames come back.
 * With SSBU_MINIDUMP=freeze the first two reports of 5 s or more also write a minidump (<exe name>_freeze_last.dmp; hostrt.c
 * diag_minidump); the 1 s reports never do (a normal start has them). With SSBU_REPORT_DIR set, the report and the dump go
 * to that folder instead of next to the exe.
 * It only reads: nothing is unblocked or killed. Threads are suspended one at a time for the few microseconds of the unwind;
 * nothing is printed or allocated while one is suspended. */
#include <tlhelp32.h>
#ifndef _WIN32
#include <dirent.h>
#endif
const char *guest_thread_name_of(DWORD tid);       /* os_threads.c */
int diag_report_path(char *out, size_t size, const char *suffix);     /* hostrt.c */
int diag_minidump(EXCEPTION_POINTERS *ep, const char *why);
/* fn_table / fn_table_count (runtime.h; -Dfn_table=(*game_fn_table_p)): the lifted game's functions, by guest address */
static volatile LONG g_wd_quit;
static HANDLE g_wd_thread;
static FILE *g_wd_fp;
static DWORD g_wd_main_tid;
typedef struct { uint32_t rva; char name[68]; } WdSym;
static WdSym *g_wd_sym;
static int g_wd_nsym, g_wd_map_tried;
static void wdp(const char *fmt, ...) {
    char b[1400];
    va_list ap;
    va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    fputs(b, stdout);
    if (g_wd_fp) fputs(b, g_wd_fp);
}
static int wd_sym_cmp(const void *a, const void *b) { const WdSym *x = a, *y = b; return x->rva < y->rva ? -1 : x->rva > y->rva; }
#ifdef _WIN32
static void wd_map_load(void) {                    /* the linker's map of this exe, if it is there: "<exe without .exe>.map" */
    char path[MAX_PATH + 8], ln[1024], t1[64], t2[512], t3[64];
    unsigned long long base = 0x140000000ull;
    g_wd_map_tried = 1;
    DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
    if (n < 5) return;
    strcpy(path + n - 4, ".map");
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    int cap = 0;
    while (fgets(ln, sizeof ln, fp)) {
        const char *p = strstr(ln, "Preferred load address is ");
        if (p) { base = strtoull(p + 26, NULL, 16); continue; }
        if (sscanf(ln, " %63s %511s %63s", t1, t2, t3) != 3 || strlen(t1) != 13 || t1[4] != ':' || strlen(t3) != 16) continue;
        unsigned long long va = strtoull(t3, NULL, 16);
        if (va <= base || va - base > 0x7fffffffull) continue;
        if (g_wd_nsym == cap) { cap = cap ? cap * 2 : 8192; g_wd_sym = realloc(g_wd_sym, (size_t)cap * sizeof *g_wd_sym); if (!g_wd_sym) { g_wd_nsym = 0; break; } }
        g_wd_sym[g_wd_nsym].rva = (uint32_t)(va - base);
        snprintf(g_wd_sym[g_wd_nsym].name, sizeof g_wd_sym[0].name, "%s", t2);
        g_wd_nsym++;
    }
    fclose(fp);
    if (g_wd_nsym) qsort(g_wd_sym, (size_t)g_wd_nsym, sizeof *g_wd_sym, wd_sym_cmp);
}
static void wd_export(HMODULE m, uint32_t rva, char *out, size_t n) {      /* the nearest exported name at or below rva */
    const uint8_t *b = (const uint8_t *)m;
    const IMAGE_DOS_HEADER *dh = (const IMAGE_DOS_HEADER *)b;
    out[0] = 0;
    if (dh->e_magic != IMAGE_DOS_SIGNATURE) return;
    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(b + dh->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.NumberOfRvaAndSizes < 1) return;
    IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[0];
    if (!dd.VirtualAddress || !dd.Size) return;
    const IMAGE_EXPORT_DIRECTORY *ed = (const IMAGE_EXPORT_DIRECTORY *)(b + dd.VirtualAddress);
    const uint32_t *fn = (const uint32_t *)(b + ed->AddressOfFunctions), *nm = (const uint32_t *)(b + ed->AddressOfNames);
    const uint16_t *od = (const uint16_t *)(b + ed->AddressOfNameOrdinals);
    uint32_t best = 0;
    const char *bn = NULL;
    for (uint32_t i = 0; i < ed->NumberOfNames; i++) {
        uint32_t f = od[i] < ed->NumberOfFunctions ? fn[od[i]] : 0;
        if (!f || f > rva || f < best || (f >= dd.VirtualAddress && f < dd.VirtualAddress + dd.Size)) continue;
        best = f; bn = (const char *)(b + nm[i]);
    }
    if (bn) snprintf(out, n, "%.60s+0x%x", bn, (unsigned)(rva - best));
}
static void wd_addr(uint64_t pc, char *out, size_t n) {
    HMODULE m = NULL, exe = GetModuleHandleA(NULL), game = NULL;
    char mod[MAX_PATH] = "", sym[96] = "";
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)pc, &m) || !m) { snprintf(out, n, "%llx (in no module)", (unsigned long long)pc); return; }
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)&fn_table[0], &game);
    GetModuleFileNameA(m, mod, sizeof mod);
    const char *bn = strrchr(mod, '\\');
    bn = bn ? bn + 1 : mod;
    uint32_t rva = (uint32_t)(pc - (uint64_t)(uintptr_t)m);
    if (m == exe) {
        if (!g_wd_map_tried) wd_map_load();
        int lo = 0, hi = g_wd_nsym - 1, at = -1;
        while (lo <= hi) { int mid = (lo + hi) / 2; if (g_wd_sym[mid].rva <= rva) { at = mid; lo = mid + 1; } else hi = mid - 1; }
        if (at >= 0) snprintf(sym, sizeof sym, "%s+0x%x", g_wd_sym[at].name, (unsigned)(rva - g_wd_sym[at].rva));
    } else if (m == game) {
        uint64_t best = 0, guest = 0;
        for (int i = 0; i < fn_table_count; i++) { uint64_t f = (uint64_t)(uintptr_t)fn_table[i].fn; if (f <= pc && f > best) { best = f; guest = fn_table[i].addr; } }
        if (best && pc - best < 0x400000) snprintf(sym, sizeof sym, "guest f_%llx (host +0x%x)", (unsigned long long)guest, (unsigned)(pc - best));
    } else wd_export(m, rva, sym, sizeof sym);
    snprintf(out, n, "%s+0x%x%s%s%s", bn, (unsigned)rva, sym[0] ? " [" : "", sym, sym[0] ? "]" : "");
}
void nvn_vk_wd_addr(uint64_t pc, char *out, size_t n) { wd_addr(pc, out, n); }
/* The return addresses of another thread (suspended by the caller). Unwind data that cannot be read ends the walk. */
static int wd_walk(CONTEXT *ctx, uint64_t *pcs, int max) {
    int n = 0;
    __try {
        while (n < max && ctx->Rip) {
            DWORD64 base = 0, ef = 0;
            void *hd = NULL;
            pcs[n++] = ctx->Rip;
            PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ctx->Rip, &base, NULL);
            if (!rf) { ctx->Rip = *(const DWORD64 *)(uintptr_t)ctx->Rsp; ctx->Rsp += 8; }      /* a leaf function: the return address is at the stack pointer */
            else RtlVirtualUnwind(0 /* UNW_FLAG_NHANDLER */, base, ctx->Rip, rf, ctx, &hd, &ef, NULL);
        }
    } __except (1) { }
    return n;
}
#endif
static const char *wd_tname(DWORD tid, char *buf, size_t n) {
    const char *g = tid == g_render_tid ? "render (host)" : tid == g_wd_main_tid ? "the process's first thread (boot.c main: waits for the game)" : guest_thread_name_of(tid);
    if (g) return g;
    for (int i = 0; i < g_pw_nthread; i++) if (g_pw_thread[i] && GetThreadId(g_pw_thread[i]) == tid) { snprintf(buf, n, "shader worker %d (host)", i); return buf; }
    if (g_prep_thread && GetThreadId(g_prep_thread) == tid) return "preparation (host)";
    return "host thread";
}
static void wd_owner(const char *name, CRITICAL_SECTION *cs) {
    char tb[48];
#ifdef _WIN32
    DWORD o = (DWORD)(uintptr_t)cs->OwningThread;
    if (o) wdp("  lock %s: OWNED by thread %lu (%s), recursion %ld, lock count %ld\n", name, (unsigned long)o, wd_tname(o, tb, sizeof tb), (long)cs->RecursionCount, (long)cs->LockCount);
#elif defined(__APPLE__)
    DWORD o = 0;                                                           /* macOS: a pthread mutex does not show its owner */
    (void)cs; (void)tb;
    if (o) wdp("  lock %s: owned\n", name);
#else
    DWORD o = (DWORD)cs->__data.__owner;                                   /* glibc: the owner's tid */
    if (o) wdp("  lock %s: OWNED by thread %lu (%s), recursion %ld\n", name, (unsigned long)o, wd_tname(o, tb, sizeof tb), (long)cs->__data.__count);
#endif
    else wdp("  lock %s: free\n", name);
}
unsigned long nvn_front_present_tid(void);         /* nvn_gl.c */
static void wd_dump(double stall_s, LONG64 tries_since) {
    static struct { DWORD tid; ULONGLONG cpu0, cpu1, born; int prio, nfr; uint64_t pc[28]; } th[400];
    char path[2 * MAX_PATH], tb[48], ab[400];
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    SYSTEMTIME st; GetLocalTime(&st);
    DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    int nt = 0;
    if (diag_report_path(path, sizeof path, "_freeze.txt")) g_wd_fp = fopen(path, "ab");
    wdp("\nnvn_vk_watchdog: ======== NO FRAME PRESENTED FOR %.1f s ======== %04d-%02d-%02d %02d:%02d:%02d, process %lu, game frame %lld\n", stall_s, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, (unsigned long)pid, (long long)nvn_front_frame_next());
    wdp("  presents: %lld frames reached the window so far; present attempts since the last one that did: %lld (%s); frames not presented %lld, failed Vulkan calls %lld, swapchain made again %lld times; window %s\n",
        (long long)g_vk_frames, (long long)tries_since, tries_since ? "the game still presents but nothing reaches the window: see the failures" : "none: the game's present never came, or the render thread is held",
        (long long)g_vk_skipped, (long long)g_vk_errors, (long long)g_vk_recreated, IsIconic((HWND)nvn_front_hwnd()) ? "MINIMISED" : "not minimised");
    wdp("  render thread %lu, place in its present: %s; %s; fight near: %s\n", (unsigned long)g_render_tid, g_wd_where == 1 ? "the loading barrier (waits for the workers, at most 20 s)" : g_wd_where == 2 ? "vkAcquireNextImageKHR" : g_wd_where == 3 ? "blit and submit" : g_wd_where == 4 ? "vkQueuePresentKHR" : "not in a present",
        g_in_fight ? "the last frame was a FIGHT frame" : "the last frame was not a fight frame", fight_recent() ? "yes" : "no");
    wdp("  workers: %d threads; foreground jobs %lld queued / %lld done, background %lld / %lld, preparation %lld / %lld (%lld running); preparation state %d (0 not started, 1 running, 2 finished, 3 no containers, 5 store being built)%s, %d of %d containers read; loading-barrier holds %lld (time-outs %lld)\n",
        g_pw_nthread, (long long)g_jq_queued, (long long)g_jq_done, (long long)g_bq_queued, (long long)g_bq_done, (long long)g_pq_queued, (long long)g_pq_done, (long long)g_pq_running, g_prep_state, g_prep_marked ? ", marked start" : "", g_prep_read, g_prep_nfiles,
        (long long)g_bar_n, (long long)g_bar_timeout);
    wd_owner("g_sh_lock (stage, pipeline and job tables)", &g_sh_lock);
    wd_owner("g_gpl_lock (vertex-input / fragment-output libraries, universal layout)", &g_gpl_lock);
    {   int any = 0;
        for (int i = 0; i < 64; i++) {
            WdWait w = g_wd_wait[i];
            if (!w.tid) continue;
            wdp("  wait of ours: thread %lu (%s) in %s, line %d of nvn_vk_m4.c / nvn_vk_draw.c, for %.1f s\n", (unsigned long)w.tid, wd_tname((DWORD)w.tid, tb, sizeof tb), w.fn ? w.fn : "?", w.line, (double)(tk() - w.since) / (double)fq.QuadPart);
            any = 1;
        }
        if (!any) wdp("  waits of ours (stage / library / pipeline being made by another thread, queues): none entered\n");
    }
#ifdef _WIN32
    for (int pass = 0; pass < 2; pass++) {         /* CPU time of every thread, twice, 300 ms apart: who is running and who is blocked */
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 te;
        te.dwSize = sizeof te;
        if (snap == INVALID_HANDLE_VALUE) break;
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
            int i;
            for (i = 0; i < nt && th[i].tid != te.th32ThreadID; i++) {}
            if (i == nt) { if (pass || nt == 400) continue; th[nt].tid = te.th32ThreadID; th[nt].cpu0 = th[nt].cpu1 = 0; th[nt].nfr = 0; th[nt].prio = 0; th[nt].born = ~0ull; nt++; }
            HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
            FILETIME c, e, k, u;
            if (!h) continue;
            if (GetThreadTimes(h, &c, &e, &k, &u)) { ULONGLONG cpu = (((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime); if (pass) th[i].cpu1 = cpu; else th[i].cpu0 = th[i].cpu1 = cpu; th[i].born = ((ULONGLONG)c.dwHighDateTime << 32) | c.dwLowDateTime; }
            th[i].prio = GetThreadPriority(h);
            CloseHandle(h);
        }
        CloseHandle(snap);
        if (!pass) Sleep(300);
    }
    for (int i = 0; i < nt; i++) {                 /* the stacks: one thread suspended at a time, nothing else done meanwhile */
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, th[i].tid);
        static CONTEXT ctx;
        if (!h) continue;
        if (SuspendThread(h) != (DWORD)-1) {
            memset(&ctx, 0, sizeof ctx);
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(h, &ctx)) th[i].nfr = wd_walk(&ctx, th[i].pc, 28);
            ResumeThread(h);
        }
        CloseHandle(h);
    }
    { ULONGLONG first = ~0ull; for (int i = 0; i < nt; i++) if (th[i].born < first) { first = th[i].born; g_wd_main_tid = th[i].tid; } }      /* the process's first thread runs the guest's main thread (boot.c) */
    wdp("  threads: %d (the watchdog's own not listed); \"cpu\" = CPU time used in 300 ms: 0.0 means blocked or idle\n", nt);
    for (int i = 0; i < nt; i++) {
        wdp("  thread %lu  %s  priority %d  cpu %.1f ms of 300\n", (unsigned long)th[i].tid, wd_tname(th[i].tid, tb, sizeof tb), th[i].prio, (double)(th[i].cpu1 - th[i].cpu0) / 10000.0);
        for (int f = 0; f < th[i].nfr; f++) { wd_addr(th[i].pc[f], ab, sizeof ab); wdp("      %2d  %s\n", f, ab); }
    }
    {   /* session 14: the game's thread again, 12 samples 50 ms apart (8 frames each): a thread that is in the SAME innermost
         * frames every time is stuck in one loop; one whose frames change below a common caller is running a longer piece
         * of work (the owner's 5 s report of 2026-10-13 was one sample of the game's menu script interpreter: not enough to tell) */
        DWORD gt = (DWORD)nvn_front_present_tid();
        HANDLE h = gt ? OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, gt) : NULL;
        if (h) {
            wdp("  the game's thread %lu, 12 more samples 50 ms apart:\n", (unsigned long)gt);
            for (int s = 0; s < 12; s++) {
                static CONTEXT cx2;
                uint64_t pc[8]; int nf = 0;
                if (SuspendThread(h) != (DWORD)-1) {
                    memset(&cx2, 0, sizeof cx2);
                    cx2.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                    if (GetThreadContext(h, &cx2)) nf = wd_walk(&cx2, pc, 8);
                    ResumeThread(h);
                }
                wdp("      sample %2d:", s);
                for (int f = 0; f < nf; f++) { wd_addr(pc[f], ab, sizeof ab); wdp(" | %s", ab); }
                wdp("\n");
                Sleep(50);
            }
            CloseHandle(h);
        }
    }
#else
    /* Linux build: every thread from /proc/self/task, its name, state and CPU time used in 300 ms (no call stacks) */
    {
        long hz = sysconf(_SC_CLK_TCK);
        for (int pass = 0; pass < 2; pass++) {
            DIR *d = opendir("/proc/self/task");
            struct dirent *de;
            if (!d) break;
            while ((de = readdir(d))) {
                DWORD tid = (DWORD)strtoul(de->d_name, NULL, 10);
                if (!tid || tid == me) continue;
                char sp[96], buf[512];
                snprintf(sp, sizeof sp, "/proc/self/task/%lu/stat", (unsigned long)tid);
                FILE *f = fopen(sp, "r");
                if (!f) continue;
                size_t k = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[k] = 0;
                const char *rp = strrchr(buf, ')');
                unsigned long long ut = 0, st2 = 0; char state = '?'; int prio = 0;
                if (rp) sscanf(rp + 2, "%c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu %*d %*d %d", &state, &ut, &st2, &prio);
                ULONGLONG cpu = (ut + st2) * 10000000ull / (ULONGLONG)(hz > 0 ? hz : 100);
                int i;
                for (i = 0; i < nt && th[i].tid != tid; i++) {}
                if (i == nt) { if (pass || nt == 400) continue; th[nt].tid = tid; th[nt].nfr = 0; nt++; th[i].cpu0 = th[i].cpu1 = cpu; }
                else th[i].cpu1 = cpu;
                th[i].prio = state;
            }
            closedir(d);
            if (!pass) Sleep(300);
        }
        wdp("  threads: %d (the watchdog's own not listed); \"cpu\" = CPU time used in 300 ms: 0.0 means blocked or idle; no call stacks in the Linux build\n", nt);
        for (int i = 0; i < nt; i++) wdp("  thread %lu  %s  state %c  cpu %.1f ms of 300\n", (unsigned long)th[i].tid, wd_tname(th[i].tid, tb, sizeof tb), (char)th[i].prio, (double)(th[i].cpu1 - th[i].cpu0) / 10000.0);
        (void)ab;
        {   void os_wait_report(FILE *out);           /* os_threads.c: what each game thread waits on (no call stacks here) */
            os_wait_report(stdout);
            if (g_wd_fp) os_wait_report(g_wd_fp);
        }
    }
#endif
    wdp("nvn_vk_watchdog: ======== end of the report%s%s ========\n\n", g_wd_fp ? "; also appended to " : "", g_wd_fp ? path : "");
    fflush(stdout);
    if (g_wd_fp) { fclose(g_wd_fp); g_wd_fp = NULL; }
}
/* Session 13, THE STALL LOG: every gap of more than 250 ms between two frames that reached the window is appended to
 * <exe>_stalls.txt next to the exe (at most 300 lines a run; nothing is written once the file is over 2 MB), so that a
 * freeze shorter than the watchdog's first report still leaves evidence. When a gap passes 150 ms the two threads that
 * matter are sampled ONCE (suspended one at a time for the walk, as in the big report): the game thread that queues the
 * presents and the render thread, 10 return addresses each; the line is written when the next frame arrives, with the
 * length, where the render thread was in its present, whether a fight was near, the workers' queues, the page faults
 * and the CPU time of the process during the gap. Gaps while the window is minimised are not written. */
unsigned long nvn_front_present_tid(void);         /* nvn_gl.c */
#ifndef _WIN32
static void wd_stall_sample(char *out, size_t cap) { snprintf(out, cap, "    (no call stacks in the Linux build)\n"); }
#else
static void wd_stall_sample(char *out, size_t cap) {
    DWORD tids[2] = {(DWORD)nvn_front_present_tid(), g_render_tid};
    size_t at = 0;
    out[0] = 0;
    for (int i = 0; i < 2; i++) {
        static CONTEXT ctx;
        uint64_t pc[10]; int nf = 0; char ab[400];
        HANDLE h = tids[i] ? OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tids[i]) : NULL;
        if (!h) continue;
        if (SuspendThread(h) != (DWORD)-1) {
            memset(&ctx, 0, sizeof ctx);
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(h, &ctx)) nf = wd_walk(&ctx, pc, 10);
            ResumeThread(h);
        }
        CloseHandle(h);
        at += (size_t)snprintf(out + at, cap - at, "    %s thread %lu:", i ? "render" : "game (queues the presents)", (unsigned long)tids[i]);
        for (int f = 0; f < nf && at + 420 < cap; f++) { wd_addr(pc[f], ab, sizeof ab); at += (size_t)snprintf(out + at, cap - at, " | %s", ab); }
        if (at + 2 < cap) { out[at++] = '\n'; out[at] = 0; }
    }
}
#endif
static void wd_stall_write(double ms, LONG64 frame, const char *sample, int where, int fight, DWORD faults, double cpu_ms, LONG64 holds) {
    static int lines;
    char path[MAX_PATH + 16];
    DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
    SYSTEMTIME st; GetLocalTime(&st);
    if (lines >= 300 || n <= 4) return;
    strcpy(path + n - 4, "_stalls.txt");
    { WIN32_FILE_ATTRIBUTE_DATA fa; if (GetFileAttributesExA(path, GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh || fa.nFileSizeLow > 2u * 1024 * 1024)) return; }
    FILE *fp = fopen(path, "ab");
    if (!fp) return;
    lines++;
    fprintf(fp, "%04d-%02d-%02d %02d:%02d:%02d pid %lu: %.0f ms without a frame, before game frame %lld (%s) | render thread at 150 ms: %s | workers: foreground %lld queued / %lld done, background %lld / %lld, preparation %lld / %lld (state %d) | barrier holds so far %lld, holds at a draw so far %lld | %lu page faults and %.0f ms of CPU (all threads) in the gap\n%s",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, (unsigned long)GetCurrentProcessId(), ms, (long long)frame, fight ? "a fight is near" : "no fight near",
            where == 1 ? "in the loading barrier (waits for the workers)" : where == 2 ? "in vkAcquireNextImageKHR" : where == 3 ? "in blit and submit" : where == 4 ? "in vkQueuePresentKHR" : "not in a present (drawing, or waiting for the game)",
            (long long)g_jq_queued, (long long)g_jq_done, (long long)g_bq_queued, (long long)g_bq_done, (long long)g_pq_queued, (long long)g_pq_done, g_prep_state, (long long)g_bar_n, (long long)holds, (unsigned long)faults, cpu_ms, sample);
    fclose(fp);
}
static void wd_proc(DWORD *faults, double *cpu_ms) {
    PROCESS_MEMORY_COUNTERS pmc; FILETIME c, e, k, u;
    memset(&pmc, 0, sizeof pmc); pmc.cb = sizeof pmc;
    GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
    *faults = pmc.PageFaultCount; *cpu_ms = 0;
    if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) *cpu_ms = (double)((((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime)) / 10000.0;
}
static LONG64 g_wd_stalls, g_wd_stall_max;
static DWORD WINAPI wd_main(void *arg) {
    double limit = *(double *)arg, next = limit, reported = 0;
    LONG64 seen = 0, try0 = 0;
    int dumps = 0, sampled = 0, s_where = 0, s_fight = 0, stall_on = !(getenv("SSBU_VK_STALLLOG") && !atoi(getenv("SSBU_VK_STALLLOG")));
    static char sample[9000];
    DWORD f_prev = 0, f_seen = 0; double c_prev = 0, c_seen = 0;
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    while (!g_wd_quit) {
        Sleep(50);
        LONG64 b = g_wd_beat;
        if (!b || !V.alive || g_wd_quit) continue;  /* armed by the first frame that reaches the window */
        if (b != seen) {
            double gap = seen ? (double)(b - seen) * 1000.0 / (double)fq.QuadPart : 0;
            if (reported > 0) { printf("nvn_vk_watchdog: frames reach the window again (the stall lasted between %.1f and %.1f s)\n", reported, reported + (double)(b - seen) / (double)fq.QuadPart); fflush(stdout); }
            if (stall_on && sampled && gap > 250.0) {
                DWORD f_now; double c_now; LONG64 holds = 0;
                wd_proc(&f_now, &c_now);
                for (int i = 0; i < H_N; i++) holds += g_hold_n[i];
                g_wd_stalls++; if ((LONG64)gap > g_wd_stall_max) g_wd_stall_max = (LONG64)gap;
                wd_stall_write(gap, nvn_front_frame_next(), sample, s_where, s_fight, f_now - f_seen, c_now - c_seen, holds);
            }
            seen = b; try0 = g_wd_try; next = limit; reported = 0; sampled = 0;
            f_seen = f_prev; c_seen = c_prev;
            wd_proc(&f_prev, &c_prev);              /* the counters about 0-50 ms after a frame: the base of the next gap */
            f_seen = f_prev; c_seen = c_prev;
            continue;
        }
        double s = (double)(tk() - b) / (double)fq.QuadPart;
        {   /* Splat2nRecomp (E018, 2026-11-26): SPLAT_HANG_S=<seconds>: no frame for that long ends the run (hang.txt, exit 7) */
            static double hang = -1; if (hang < 0) { const char *h = getenv("SPLAT_HANG_S"); hang = h ? atof(h) : 0; }
            if (hang > 0 && s >= hang && !IsIconic((HWND)nvn_front_hwnd())) { extern void rt_write_hang(void); extern void report_and_exit(int);
                printf("nvn_vk_watchdog: SPLAT_HANG_S: no frame for %.0f s: ending the run (hang.txt)%s", s, "\n"); fflush(stdout); rt_write_hang(); report_and_exit(7); }
        }
        if (stall_on && !sampled && s > 0.150) {
            sampled = 1;
            if (IsIconic((HWND)nvn_front_hwnd())) sampled = 0, seen = 0;      /* minimised: no frames by design */
            else { s_where = g_wd_where; s_fight = fight_recent(); wd_stall_sample(sample, sizeof sample); }
        }
        static int dumps_short;                     /* reports of stalls under 5 s (loading screens can make them) have their own limit of 6 */
        if (s < next || dumps >= 6 || (s < 4.0 && dumps_short >= 6)) continue;
        if (IsIconic((HWND)nvn_front_hwnd()) && g_wd_try != try0) { next = s + limit; continue; }      /* a minimised window: presents are skipped, the game runs */
        if (s < 4.0) dumps_short++; else dumps++;
        wd_dump(s, g_wd_try - try0);
        if (s >= 4.0) { static int minidumps; if (minidumps < 2) minidumps += diag_minidump(NULL, "freeze"); }      /* only with SSBU_MINIDUMP=freeze, never for the 1 s reports */
        reported = s; next = s < 4.0 ? 5.0 : s * 4;      /* session 13: 1 s, then 5 s, 20 s, 80 s, ... */
    }
    return 0;
}
/* Splat2nRecomp (2026-11-27, perf item 3), TEST: SPLAT_CPUPROF=<from frame>:<to frame>. A sampling CPU profiler: about once a
 * millisecond between those frames every thread is suspended for its unwind (nothing allocated meanwhile). Per thread: the
 * samples, how many were in a wait (leaf in ntdll), the costliest functions by self time (leaf; lifted game code as
 * "guest f_<address>") and the guest functions by inclusive time (anywhere on the stack). Report: logs/cpuprof.txt, a
 * summary on stdout. Game-agnostic. */
#ifdef _WIN32
#include <psapi.h>
#define CP_THR 96
#define CP_HASH (1 << 18)
typedef struct { uint64_t key; uint32_t t, n; } CpEnt;
typedef struct { void *fn; uint64_t addr; } CpFn;
static CpEnt *g_cp_self, *g_cp_inc;
/* 2026-12-02: host leaf functions with their two callers (who calls memcpy), per thread */
#define CP_CHAINS 8192
static struct { uint64_t a[3]; uint32_t t, n; } g_cp_chain[CP_CHAINS]; static int g_cp_nchain;
static void cp_chain_add(const uint64_t *pcs, int n, uint32_t t) {
    uint64_t a0 = pcs[0], a1 = n > 1 ? pcs[1] : 0, a2 = n > 2 ? pcs[2] : 0;
    for (int i = 0; i < g_cp_nchain; i++) if (g_cp_chain[i].t == t && g_cp_chain[i].a[0] == a0 && g_cp_chain[i].a[1] == a1 && g_cp_chain[i].a[2] == a2) { g_cp_chain[i].n++; return; }
    if (g_cp_nchain < CP_CHAINS) { int i = g_cp_nchain++; g_cp_chain[i].a[0] = a0; g_cp_chain[i].a[1] = a1; g_cp_chain[i].a[2] = a2; g_cp_chain[i].t = t; g_cp_chain[i].n = 1; }
}
static CpFn *g_cp_fn; static int g_cp_nfn;
static struct { DWORD tid; HANDLE h; uint32_t samples, waits; } g_cp_thr[CP_THR];
static int g_cp_nthr;
static long long g_cp_from, g_cp_to;
static int g_cp_key;
static int cp_fn_cmp(const void *a, const void *b) { uintptr_t x = (uintptr_t)((const CpFn *)a)->fn, y = (uintptr_t)((const CpFn *)b)->fn; return x < y ? -1 : x > y; }
static uint64_t cp_guest(uint64_t pc) {           /* the guest address of the lifted function holding pc, 0 when none */
    int lo = 0, hi = g_cp_nfn - 1, at = -1;
    while (lo <= hi) { int mid = (lo + hi) / 2; if ((uint64_t)(uintptr_t)g_cp_fn[mid].fn <= pc) { at = mid; lo = mid + 1; } else hi = mid - 1; }
    return at >= 0 && pc - (uint64_t)(uintptr_t)g_cp_fn[at].fn < 0x400000 ? g_cp_fn[at].addr : 0;
}
static void cp_add(CpEnt *tab, uint64_t key, uint32_t t) {
    uint64_t h = (key * 0x9e3779b97f4a7c15ULL ^ t) & (CP_HASH - 1);
    for (int k = 0; k < CP_HASH; k++, h = (h + 1) & (CP_HASH - 1)) {
        if (tab[h].n && tab[h].key == key && tab[h].t == t) { tab[h].n++; return; }
        if (!tab[h].n) { tab[h].key = key; tab[h].t = t; tab[h].n = 1; return; }
    }
}
static void cp_threads(void) {                     /* adds the process's threads not yet known (except this one) */
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te; te.dwSize = sizeof te;
    if (snap == INVALID_HANDLE_VALUE) return;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        int i; for (i = 0; i < g_cp_nthr && g_cp_thr[i].tid != te.th32ThreadID; i++) {}
        if (i < g_cp_nthr || g_cp_nthr == CP_THR) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        g_cp_thr[g_cp_nthr].tid = te.th32ThreadID; g_cp_thr[g_cp_nthr].h = h; g_cp_nthr++;
    }
    CloseHandle(snap);
}
typedef struct { char name[160]; uint32_t n; } CpRow;
static int cp_row_cmp(const void *a, const void *b) { uint32_t x = ((const CpRow *)a)->n, y = ((const CpRow *)b)->n; return x < y ? 1 : x > y ? -1 : 0; }
static void cp_name(uint64_t key, char *nm, size_t n) {      /* a function's name without the offset */
    if (key >> 63) { snprintf(nm, n, "guest f_%llx", (unsigned long long)(key & ~(1ULL << 63))); return; }
    char full[240];
    wd_addr(key, full, sizeof full);
    char *br = strchr(full, '[');
    if (br) { char *q = strstr(br, "+0x"); if (q) *q = 0; char *e = strchr(br, ']'); if (e) *e = 0; snprintf(nm, n, "%s", br + 1); }
    else { char *pl = strstr(full, "+0x"); if (pl) *pl = 0; snprintf(nm, n, "%s", full); }
}
static void cp_report(void) {
    FILE *o = fopen("logs/cpuprof.txt", "w");
    static CpRow rows[CP_HASH];
    printf("splat_cpuprof: frames %lld..%lld, %d threads seen; full report logs/cpuprof.txt\n", g_cp_from, g_cp_to, g_cp_nthr);
    for (int t = 0; t < g_cp_nthr; t++) {
        uint32_t run = g_cp_thr[t].samples - g_cp_thr[t].waits;
        if (run < 20) continue;
        char tb[64]; const char *tn = wd_tname(g_cp_thr[t].tid, tb, sizeof tb);
        if (o) fprintf(o, "\n===== thread %lu %s: %u samples, %u in a wait, %u running\n", (unsigned long)g_cp_thr[t].tid, tn, g_cp_thr[t].samples, g_cp_thr[t].waits, run);
        printf("splat_cpuprof: thread %lu %s: %u running samples (%.0f %% of its samples)\n", (unsigned long)g_cp_thr[t].tid, tn, run, g_cp_thr[t].samples ? 100.0 * run / g_cp_thr[t].samples : 0.0);
        for (int pass = 0; pass < 2; pass++) {
            CpEnt *tab = pass ? g_cp_inc : g_cp_self;
            int nr = 0;
            for (int h = 0; h < CP_HASH; h++) if (tab[h].n && tab[h].t == (uint32_t)t) {
                char nm[200];
                cp_name(tab[h].key, nm, sizeof nm);
                int r; for (r = 0; r < nr && strcmp(rows[r].name, nm); r++) {}
                if (r == nr) { snprintf(rows[nr].name, sizeof rows[nr].name, "%s", nm); rows[nr].n = 0; nr++; }
                rows[r].n += tab[h].n;
            }
            qsort(rows, (size_t)nr, sizeof *rows, cp_row_cmp);
            if (o) fprintf(o, "--- %s\n", pass ? "inclusive (guest functions anywhere on the stack)" : "self (leaf function)");
            if (pass == 1) {      /* 2026-12-02: host leaves with their two callers (who calls memcpy) */
                static CpRow ch[CP_CHAINS]; int nc = 0;
                for (int i = 0; i < g_cp_nchain; i++) if (g_cp_chain[i].t == (uint32_t)t) {
                    char n0[200], n1[200], n2[200], nm[600];
                    cp_name(g_cp_chain[i].a[0], n0, sizeof n0); cp_name(g_cp_chain[i].a[1], n1, sizeof n1); cp_name(g_cp_chain[i].a[2], n2, sizeof n2);
                    snprintf(nm, sizeof nm, "%s <- %s <- %s", n0, n1, n2);
                    int r; for (r = 0; r < nc && strncmp(ch[r].name, nm, sizeof ch[r].name - 1); r++) {}
                    if (r == nc) { snprintf(ch[nc].name, sizeof ch[nc].name, "%s", nm); ch[nc].n = 0; nc++; }
                    ch[r].n += g_cp_chain[i].n;
                }
                qsort(ch, (size_t)nc, sizeof *ch, cp_row_cmp);
                if (o) { fprintf(o, "--- host leaf <- caller <- caller\n"); for (int r = 0; r < nc && r < 30; r++) fprintf(o, "%6.2f %%  %6u  %s\n", run ? 100.0 * ch[r].n / run : 0.0, ch[r].n, ch[r].name); }
            }
            for (int r = 0; r < nr && r < 40; r++) {
                if (o) fprintf(o, "%6.2f %%  %6u  %s\n", run ? 100.0 * rows[r].n / run : 0.0, rows[r].n, rows[r].name);
                if (r < (pass ? 6 : 8) && run >= 200) printf("splat_cpuprof:   %s %5.1f %%  %s\n", pass ? "incl" : "self", run ? 100.0 * rows[r].n / run : 0.0, rows[r].name);
            }
        }
    }
    if (o) fclose(o);
}
static DWORD WINAPI cp_main(void *arg) {
    (void)arg;
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    MODULEINFO mi; memset(&mi, 0, sizeof mi);
    if (nt) K32GetModuleInformation(GetCurrentProcess(), nt, &mi, sizeof mi);
    uint64_t nt_lo = (uint64_t)(uintptr_t)nt, nt_hi = nt_lo + mi.SizeOfImage;
    while (nvn_front_frame_next() < g_cp_from) {
        if (g_cp_key && (GetAsyncKeyState(VK_F9) & 0x8000)) {      /* SPLAT_CPUPROF=key: F9 profiles the next 600 frames */
            g_cp_from = nvn_front_frame_next() + 1; g_cp_to = g_cp_from + 600;
            printf("splat_cpuprof: F9 pressed: profiling frames %lld..%lld%c", g_cp_from, g_cp_to, 10); fflush(stdout);
            Beep(880, 120);
        }
        Sleep(50);
    }
    cp_threads();
    static CONTEXT ctx; static uint64_t pcs[48];
    int refresh = 0;
    while (nvn_front_frame_next() < g_cp_to && !g_wd_quit) {
        if (++refresh % 200 == 0) cp_threads();
        for (int t = 0; t < g_cp_nthr; t++) {
            int n = 0;
            if (SuspendThread(g_cp_thr[t].h) == (DWORD)-1) continue;
            memset(&ctx, 0, sizeof ctx); ctx.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(g_cp_thr[t].h, &ctx)) n = wd_walk(&ctx, pcs, 48);
            ResumeThread(g_cp_thr[t].h);
            if (!n) continue;
            g_cp_thr[t].samples++;
            if (pcs[0] >= nt_lo && pcs[0] < nt_hi) { g_cp_thr[t].waits++; continue; }
            uint64_t g0 = cp_guest(pcs[0]);
            cp_add(g_cp_self, g0 ? g0 | 1ULL << 63 : pcs[0], (uint32_t)t);
            if (!g0) cp_chain_add(pcs, n, (uint32_t)t);
            uint64_t seen[48]; int ns = 0;
            for (int k = 0; k < n; k++) {
                uint64_t g = cp_guest(pcs[k]); if (!g) continue;
                int d; for (d = 0; d < ns && seen[d] != g; d++) {}
                if (d < ns) continue;
                seen[ns++] = g; cp_add(g_cp_inc, g | 1ULL << 63, (uint32_t)t);
            }
        }
        Sleep(1);
    }
    cp_report();
    return 0;
}
static void cp_start(void) {
    const char *e = getenv("SPLAT_CPUPROF");
    if (e && !_stricmp(e, "key")) { g_cp_key = 1; g_cp_from = g_cp_to = 1ll << 60; }      /* 2026-11-28: armed, F9 starts it */
    else if (!e || sscanf(e, "%lld:%lld", &g_cp_from, &g_cp_to) != 2) return;
    g_cp_self = calloc(CP_HASH, sizeof *g_cp_self); g_cp_inc = calloc(CP_HASH, sizeof *g_cp_inc);
    g_cp_fn = malloc(sizeof *g_cp_fn * (size_t)fn_table_count);
    for (int i = 0; i < fn_table_count; i++) { g_cp_fn[i].fn = (void *)fn_table[i].fn; g_cp_fn[i].addr = fn_table[i].addr; }
    g_cp_nfn = fn_table_count;
    qsort(g_cp_fn, (size_t)g_cp_nfn, sizeof *g_cp_fn, cp_fn_cmp);
    HANDLE h = CreateThread(NULL, 0, cp_main, NULL, 0, NULL);
    if (h) { SetThreadPriority(h, THREAD_PRIORITY_HIGHEST); CloseHandle(h); }
    printf("splat_cpuprof: sampling every thread from frame %lld to %lld\n", g_cp_from, g_cp_to);
}
/* 2026-12-09 (dip report, user: "split the game threads dips"): an always-on light sampler for the dip report. About once a
 * millisecond each GAME thread (one with a guest name) that ran since the last look is suspended for its unwind; the game's
 * present thread is looked at always, so its waits show too. Each sample: thread, leaf kind (game code / our code / a wait),
 * the leaf function, and the nearest game function on the stack. dip_frame asks for a frame's samples (nvn_dip_prof) when
 * the "game" part of a dip is big. SPLAT_DIPPROF=0: off. Guest names: SPLAT_FUNC_NAMES (';' list of tsv files: address,
 * name in the first two columns; later files win), default analysis/ghidra_main_functions.tsv;analysis/names_main.tsv. */
typedef struct { LONG64 t; uint64_t leaf, guest, guest2; uint32_t cyc; uint16_t thr; uint8_t kind; } DpSmp;      /* cyc: the thread's CPU cycles since its previous sample / 1024 */      /* kind 0 game code, 1 our code, 2 waiting */
#define DP_RING (1 << 18)
static DpSmp *g_dps; static volatile LONG64 g_dps_n;
/* 2026-12-11 (hub dips): SPLAT_DIPSTACKS=<ms>: each running sample also keeps its whole chain of game functions (from the
 * host stack: lifted functions call each other directly), and every frame whose game part is over <ms> writes its samples
 * to logs/play/dipstacks.txt ("# dip" line, then "thread<TAB>f_inner f_caller ..."). tools/60_dipstacks.py sums them. */
#define DPST_DEPTH 24
#define DPST_RING (1 << 15)
typedef struct { LONG64 t; uint16_t thr; uint8_t kind, n; uint64_t g[DPST_DEPTH]; } DpSt;
static DpSt *g_dpst; static volatile LONG64 g_dpst_n; static double g_dpst_ms; static FILE *g_dpst_f;
static struct { DWORD tid; HANDLE h; ULONG64 cyc; } g_dp_thr[CP_THR]; static int g_dp_nthr;
typedef struct { uint64_t addr; char *name; int ord; } DpName;
static DpName *g_dp_names; static int g_dp_nnames; static volatile LONG g_dp_names_ready;
static int dp_name_cmp(const void *a, const void *b) { const DpName *p = a, *q = b; return p->addr < q->addr ? -1 : p->addr > q->addr ? 1 : p->ord - q->ord; }
static void dp_names_load(void) {
    const char *e = getenv("SPLAT_FUNC_NAMES"); char list[1024];
    snprintf(list, sizeof list, "%s", e ? e : "analysis/ghidra_main_functions.tsv;analysis/names_main.tsv");
    int cap = 0; char ln[1024];
    for (char *f = strtok(list, ";"); f; f = strtok(NULL, ";")) {
        FILE *fp = fopen(f, "rb"); if (!fp) continue;
        int col = 1;                                   /* the name column: "name" or "new_name" in a # header line, else the second */
        while (fgets(ln, sizeof ln, fp)) {
            if (ln[0] == '#') { int c = 0; for (char *p = ln + 1; p && *p; c++) { char *e = strpbrk(p, "\t\r\n"); size_t L = e ? (size_t)(e - p) : strlen(p);
                    if ((L == 4 && !strncmp(p, "name", 4)) || (L == 8 && !strncmp(p, "new_name", 8))) col = c; p = e && *e == '\t' ? e + 1 : NULL; } continue; }
            uint64_t a = strtoull(ln, NULL, 16); if (!a) continue;
            char *nm = ln; for (int c = 0; c < col && nm; c++) { nm = strchr(nm, '\t'); if (nm) nm++; }
            if (!nm) continue;
            char *end = strpbrk(nm, "\t\r\n"); if (end) *end = 0;
            if (!*nm || !strncmp(nm, "FUN_", 4)) continue;
            if (g_dp_nnames == cap) { cap = cap ? cap * 2 : 65536; DpName *nn = realloc(g_dp_names, (size_t)cap * sizeof *nn); if (!nn) break; g_dp_names = nn; }
            g_dp_names[g_dp_nnames].addr = a; g_dp_names[g_dp_nnames].name = _strdup(nm); g_dp_names[g_dp_nnames].ord = g_dp_nnames; g_dp_nnames++;
        }
        fclose(fp);
    }
    if (g_dp_nnames) {      /* stable: a later file's name for the same address wins (it comes later after the sort by address + index) */
        qsort(g_dp_names, (size_t)g_dp_nnames, sizeof *g_dp_names, dp_name_cmp);
    }
    InterlockedExchange(&g_dp_names_ready, 1);
}
static const char *dp_guest_name(uint64_t a) {
    if (!g_dp_names_ready) return NULL;
    int lo = 0, hi = g_dp_nnames - 1, at = -1;
    while (lo <= hi) { int mid = (lo + hi) / 2; if (g_dp_names[mid].addr <= a) { at = mid; lo = mid + 1; } else hi = mid - 1; }      /* the LAST entry at a: the later file wins */
    return at >= 0 && g_dp_names[at].addr == a ? g_dp_names[at].name : NULL;
}
static void dp_threads(void) {                     /* the process's threads not yet known (game and host; not the render thread) */
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te; te.dwSize = sizeof te;
    if (snap == INVALID_HANDLE_VALUE) return;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        if (te.th32ThreadID == g_render_tid) continue;      /* its time is in the dip line already */
        int i; for (i = 0; i < g_dp_nthr && g_dp_thr[i].tid != te.th32ThreadID; i++) {}
        if (i < g_dp_nthr || g_dp_nthr == CP_THR) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        g_dp_thr[g_dp_nthr].tid = te.th32ThreadID; g_dp_thr[g_dp_nthr].h = h; g_dp_thr[g_dp_nthr].cyc = 0; g_dp_nthr++;
    }
    CloseHandle(snap);
}
static DWORD WINAPI dp_main(void *arg) {
    (void)arg;
    dp_names_load();
    uint64_t lo[6], hi[6]; const char *mods[6] = {"ntdll.dll", "KERNELBASE.dll", "kernel32.dll", "win32u.dll", "user32.dll", "SDL3.dll"};      /* a leaf in these = a wait (or the OS) */
    for (int m = 0; m < 6; m++) { HMODULE h = GetModuleHandleA(mods[m]); MODULEINFO mi; memset(&mi, 0, sizeof mi); if (h) K32GetModuleInformation(GetCurrentProcess(), h, &mi, sizeof mi); lo[m] = (uint64_t)(uintptr_t)h; hi[m] = lo[m] + mi.SizeOfImage; }
    static CONTEXT ctx; uint64_t pcs[40];
    int refresh = 0;
    while (!g_wd_quit) {
        if (refresh++ % 500 == 0) dp_threads();
        DWORD main_tid = (DWORD)nvn_front_present_tid();
        for (int t = 0; t < g_dp_nthr; t++) {
            ULONG64 cyc = 0; QueryThreadCycleTime(g_dp_thr[t].h, &cyc);
            ULONG64 dc = g_dp_thr[t].cyc ? cyc - g_dp_thr[t].cyc : 0; g_dp_thr[t].cyc = cyc;
            if (!dc && g_dp_thr[t].tid != main_tid && refresh % 10) continue;      /* idle: looked at every 10th tick only (what it waits in) */
            int n = 0;
            if (SuspendThread(g_dp_thr[t].h) == (DWORD)-1) continue;
            memset(&ctx, 0, sizeof ctx); ctx.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(g_dp_thr[t].h, &ctx)) n = wd_walk(&ctx, pcs, 40);
            ResumeThread(g_dp_thr[t].h);
            if (!n) continue;
            DpSmp s; memset(&s, 0, sizeof s);
            LARGE_INTEGER now; QueryPerformanceCounter(&now); s.t = now.QuadPart; s.thr = (uint16_t)t; s.cyc = (uint32_t)((dc >> 10) > 0xffffffffull ? 0xffffffffull : dc >> 10);
            int k = 0, os = 0;
            for (int m = 0; m < 6; m++) if (pcs[0] >= lo[m] && pcs[0] < hi[m]) os = 1;
            if (os) { s.kind = 2; while (k < n) { int in = 0; for (int m = 0; m < 6; m++) if (pcs[k] >= lo[m] && pcs[k] < hi[m]) in = 1; if (!in) break; k++; } }      /* the first frame outside the OS: who waits */
            uint64_t g0 = k < n ? cp_guest(pcs[k]) : 0;
            if (!os) s.kind = g0 ? 0 : 1;
            s.leaf = g0 ? g0 | 1ULL << 63 : k < n ? pcs[k] : 0;
            for (int q = k + (g0 ? 1 : 0); q < n; q++) { uint64_t g = cp_guest(pcs[q]); if (g && g != g0) { if (!s.guest) s.guest = g; else if (g != s.guest) { s.guest2 = g; break; } } }      /* the game functions it is working for (two callers) */
            LONG64 i = g_dps_n; g_dps[i & (DP_RING - 1)] = s; g_dps_n = i + 1;
            if (g_dpst) {      /* SPLAT_DIPSTACKS: the whole chain of game functions (innermost first), waits included (kind 2) */
                DpSt st; memset(&st, 0, sizeof st); st.t = s.t; st.thr = s.thr; st.kind = s.kind;
                for (int q = k; q < n && st.n < DPST_DEPTH; q++) { uint64_t g = cp_guest(pcs[q]); if (g && (!st.n || st.g[st.n - 1] != g)) st.g[st.n++] = g; }
                if (st.n) { LONG64 j = g_dpst_n; g_dpst[j & (DPST_RING - 1)] = st; g_dpst_n = j + 1; }
            }
        }
        Sleep(1);
    }
    return 0;
}
static double g_dp_cyc_per_qpc;                    /* thread cycles (TSC) per QPC tick */
static void dp_start(void) {
    const char *e = getenv("SPLAT_DIPPROF"); if (e && !atoi(e)) return;
    const char *d = getenv("SPLAT_DIP_MS"); if (d && atof(d) <= 0) return;      /* the dip report is off */
    g_dps = calloc(DP_RING, sizeof *g_dps); if (!g_dps) return;
    { const char *st = getenv("SPLAT_DIPSTACKS"); if (st && atof(st) > 0) { g_dpst_ms = atof(st); g_dpst = calloc(DPST_RING, sizeof *g_dpst); } }
    if (!g_cp_fn) {
        g_cp_fn = malloc(sizeof *g_cp_fn * (size_t)fn_table_count);
        for (int i = 0; i < fn_table_count; i++) { g_cp_fn[i].fn = (void *)fn_table[i].fn; g_cp_fn[i].addr = fn_table[i].addr; }
        g_cp_nfn = fn_table_count;
        qsort(g_cp_fn, (size_t)g_cp_nfn, sizeof *g_cp_fn, cp_fn_cmp);
    }
    { LARGE_INTEGER q0, q1; QueryPerformanceCounter(&q0); ULONG64 c0 = __rdtsc(); Sleep(30); QueryPerformanceCounter(&q1); ULONG64 c1 = __rdtsc(); g_dp_cyc_per_qpc = (double)(c1 - c0) / (double)(q1.QuadPart - q0.QuadPart); }
    HANDLE h = CreateThread(NULL, 0, dp_main, NULL, 0, NULL);
    if (h) { SetThreadPriority(h, THREAD_PRIORITY_HIGHEST); CloseHandle(h); }
}
static void dp_label(uint64_t key, char *out, size_t n) {      /* a sample key as text: game functions with their name */
    if (!key) { snprintf(out, n, "?"); return; }
    if (key >> 63) { uint64_t a = key & ~(1ULL << 63); const char *nm = dp_guest_name(a); if (nm) snprintf(out, n, "%.70s (f_%llx)", nm, (unsigned long long)a); else snprintf(out, n, "f_%llx", (unsigned long long)a); return; }
    cp_name(key, out, n);
}
typedef struct { uint64_t leaf, guest, guest2; int kind, n; } DpRow;
static int dp_row_cmp(const void *a, const void *b) { return ((const DpRow *)b)->n - ((const DpRow *)a)->n; }
/* The samples between two QPC times, as text for a dip line: the three threads that RAN the most (share of the frame's
 * ~1 ms ticks, with their top two functions: game functions by name, "<- caller" = the game function it works for), then
 * what the game's present thread waited in. Returns the length written. */
int nvn_dip_prof(LONG64 t0, LONG64 t1, char *out, int cap) {
    if (!g_dps || cap < 64 || t1 <= t0) return 0;
    LONG64 end = g_dps_n, beg = end - DP_RING; if (beg < 0) beg = 0;
    DWORD main_tid = (DWORD)nvn_front_present_tid();
    if (g_dpst) {      /* SPLAT_DIPSTACKS: this frame's chains */
        static double qf; if (!qf) { LARGE_INTEGER q; QueryPerformanceFrequency(&q); qf = (double)q.QuadPart; }
        double ms = (double)(t1 - t0) * 1000.0 / qf;
        if (ms >= g_dpst_ms) {
            if (!g_dpst_f) g_dpst_f = fopen("logs/play/dipstacks.txt", "w");
            if (g_dpst_f) {
                fprintf(g_dpst_f, "# dip %.1f ms frame %lld\n", ms, (long long)nvn_front_frame_next());
                LONG64 e2 = g_dpst_n, b2 = e2 - DPST_RING; if (b2 < 0) b2 = 0;
                for (LONG64 i = b2; i < e2; i++) {
                    const DpSt *s = &g_dpst[i & (DPST_RING - 1)];
                    if (s->t < t0 || s->t > t1) continue;
                    char tb[64]; fprintf(g_dpst_f, "%s%s%s\t", wd_tname(g_dp_thr[s->thr].tid, tb, sizeof tb), g_dp_thr[s->thr].tid == main_tid ? " (presents)" : "", s->kind == 2 ? " WAIT" : "");
                    for (int q = 0; q < s->n; q++) fprintf(g_dpst_f, "%s%llx", q ? " " : "", (unsigned long long)s->g[q]);
                    fputc('\n', g_dpst_f);
                }
                fflush(g_dpst_f);
            }
        }
    }
    static double cpu[CP_THR]; static int waits[CP_THR]; memset(cpu, 0, sizeof cpu); memset(waits, 0, sizeof waits);
    double span = (double)(t1 - t0) * g_dp_cyc_per_qpc / 1024.0;      /* the frame in cycles/1024 */
    int any = 0;
    for (LONG64 i = end - 1; i >= beg; i--) {
        const DpSmp *s = &g_dps[i & (DP_RING - 1)];
        if (s->t < t0) break; if (s->t > t1) continue;
        cpu[s->thr] += s->cyc; if (s->kind == 2) waits[s->thr]++; any++;
    }
    if (!any || span <= 0) return 0;
    int o = snprintf(out, (size_t)cap, " || CPU:");
    int shown = 0;
    for (int pass = 0; pass < 3 && o < cap - 300; pass++) {      /* the three threads that used the most CPU in the frame */
        int bt = -1; for (int t = 0; t < g_dp_nthr; t++) if (cpu[t] > 0 && (bt < 0 || cpu[t] > cpu[bt])) bt = t;
        if (bt < 0 || cpu[bt] < 0.10 * span) break;      /* under 10 % of the frame: not a cause */
        static DpRow tr[512]; int nt = 0, tot = 0;
        for (LONG64 i = end - 1; i >= beg; i--) {
            const DpSmp *s = &g_dps[i & (DP_RING - 1)];
            if (s->t < t0) break; if (s->t > t1 || s->thr != bt || s->kind == 2) continue;
            tot++;
            int r; for (r = 0; r < nt && !(tr[r].leaf == s->leaf && tr[r].guest == s->guest && tr[r].guest2 == s->guest2); r++) {}
            if (r == nt && nt < 512) { tr[nt].leaf = s->leaf; tr[nt].guest = s->guest; tr[nt].guest2 = s->guest2; tr[nt].kind = s->kind; tr[nt].n = 0; nt++; }
            if (r < nt) tr[r].n++;
        }
        qsort(tr, (size_t)nt, sizeof *tr, dp_row_cmp);
        char tb[64]; const char *tn = wd_tname(g_dp_thr[bt].tid, tb, sizeof tb);
        o += snprintf(out + o, (size_t)(cap - o), " [%.28s %.0f%%:", tn, 100.0 * cpu[bt] / span);
        for (int r = 0; r < nt && r < 2 && o < cap - 260; r++) {
            char a[110], b[110], b2[110]; dp_label(tr[r].leaf, a, sizeof a); dp_label(tr[r].guest ? tr[r].guest | 1ULL << 63 : 0, b, sizeof b); dp_label(tr[r].guest2 ? tr[r].guest2 | 1ULL << 63 : 0, b2, sizeof b2);
            o += snprintf(out + o, (size_t)(cap - o), " %d%% %s%s%s%s%s;", 100 * tr[r].n / (tot ? tot : 1), a, tr[r].guest ? " <- " : "", tr[r].guest ? b : "", tr[r].guest2 ? " <- " : "", tr[r].guest2 ? b2 : "");
        }
        o += snprintf(out + o, (size_t)(cap - o), "]");
        cpu[bt] = 0; shown++;
    }
    if (!shown) o += snprintf(out + o, (size_t)(cap - o), " no thread over 10%% (all waiting)");
    o += snprintf(out + o, (size_t)(cap - o), " | WAITS:");
    for (int pass = 0; pass < 6 && o < cap - 220; pass++) {      /* the game threads' waits (present thread first), their commonest wait each */
        int bt = -1;
        for (int t = 0; t < g_dp_nthr; t++) { if (!waits[t] || !guest_thread_name_of(g_dp_thr[t].tid)) continue; if (g_dp_thr[t].tid == main_tid) { bt = t; break; } if (bt < 0 || waits[t] > waits[bt]) bt = t; }
        if (bt < 0) break;
        static DpRow tr[256]; int nt = 0;
        for (LONG64 i = end - 1; i >= beg; i--) {
            const DpSmp *s = &g_dps[i & (DP_RING - 1)];
            if (s->t < t0) break; if (s->t > t1 || s->thr != bt || s->kind != 2) continue;
            int r; for (r = 0; r < nt && !(tr[r].leaf == s->leaf && tr[r].guest == s->guest); r++) {}
            if (r == nt && nt < 256) { tr[nt].leaf = s->leaf; tr[nt].guest = s->guest; tr[nt].kind = 2; tr[nt].n = 0; nt++; }
            if (r < nt) tr[r].n++;
        }
        qsort(tr, (size_t)nt, sizeof *tr, dp_row_cmp);
        char tb[64], a[110], b[110]; const char *tn = wd_tname(g_dp_thr[bt].tid, tb, sizeof tb);
        dp_label(tr[0].leaf, a, sizeof a); dp_label(tr[0].guest ? tr[0].guest | 1ULL << 63 : 0, b, sizeof b);
        o += snprintf(out + o, (size_t)(cap - o), " %.24s%s: %s%s%s;", tn, g_dp_thr[bt].tid == main_tid ? " (presents)" : "", a, tr[0].guest ? " <- " : "", tr[0].guest ? b : "");
        waits[bt] = 0;
    }
    return o;
}
#else
static void cp_start(void) {}
static double g_dp_cyc_per_qpc;                    /* thread cycles (TSC) per QPC tick */
static void dp_start(void) {}
int nvn_dip_prof(LONG64 t0, LONG64 t1, char *out, int cap) { (void)t0; (void)t1; (void)out; (void)cap; return 0; }
#endif
static void wd_start(void) {
    static double limit = 1.0;                      /* session 13: was 5 s; the owner's freezes left no report */
    cp_start();                                    /* SPLAT_CPUPROF (TEST) */
    dp_start();                                    /* the dip report's sampler (SPLAT_DIPPROF=0: off) */
    const char *e = getenv("SSBU_VK_WATCHDOG");
    if (e) limit = atof(e);
    if (limit <= 0 || g_offline) { printf("nvn_vk_watchdog: off (SSBU_VK_WATCHDOG=0)\n"); return; }
    if (limit < 1) limit = 1;
    g_wd_thread = CreateThread(NULL, 0, wd_main, &limit, 0, NULL);
    if (g_wd_thread) SetThreadPriority(g_wd_thread, THREAD_PRIORITY_ABOVE_NORMAL);
    printf("nvn_vk_watchdog: on: a report of every thread (locks, waits, call stacks) is written to the log and to <exe>_freeze.txt when no frame reaches the window for %.0f s (SSBU_VK_WATCHDOG=<seconds>, 0 = off; SSBU_MINIDUMP=freeze: also a minidump from 5 s)\n", limit);
}
/* Session 13, TEST ONLY (SSBU_STACKS_AT=<seconds>, read in nvn_gl.c): the report of every thread once, with either renderer
 * (found with it: why SSBU_RENDERER=gl stood still at its start). The Vulkan fields of the report are zero under OpenGL. */
static DWORD WINAPI wd_once(void *a) { Sleep((DWORD)(uintptr_t)a * 1000); wd_dump(0, 0); return 0; }
void nvn_vk_stacks_at(int seconds) { HANDLE h = CreateThread(NULL, 0, wd_once, (void *)(uintptr_t)seconds, 0, NULL); if (h) CloseHandle(h); }
static void wd_stop(void) {
    g_wd_quit = 1;
    if (g_wd_thread) { WaitForSingleObject(g_wd_thread, 3000); CloseHandle(g_wd_thread); g_wd_thread = NULL; }
}
