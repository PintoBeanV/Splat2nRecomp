/* SPDX-License-Identifier: GPL-3.0-or-later
 * Boot driver (game-agnostic): runs the module's own start-up the way the SDK's crt0 does: nninitStartup, the static
 * constructors (DT_INIT_ARRAY), then nnMain. Sequence as in ssbu-recomp runtime/boot.c (GPL-3.0).
 * The guest main thread runs on a host thread with a big host stack (lifted functions nest as host calls), and has a
 * guest stack of the npdm's size with no-access pages on both sides. */
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include "hostrt.h"

uint64_t g_main_stack_base, g_main_stack_size;
static int g_phase_limit;

static void run_phase(Ctx *c, const char *what, uint64_t addr) {
    printf("[boot] %s (%llx)\n", what, (unsigned long long)addr);
    rt_log("boot", "=== %s %llx", what, (unsigned long long)addr);
    c->x[30] = 0;
    call_guest(c, addr);
    rt_log("boot", "=== %s returned, x0=%llx", what, (unsigned long long)c->x[0]);
}

Ctx *g_main_ctx;
static DWORD WINAPI guest_main(LPVOID arg) {
    (void)arg;
    static Ctx c;
    { extern DWORD g_guest_main_tid; g_guest_main_tid = GetCurrentThreadId(); } { ULONG g = 64 << 10; SetThreadStackGuarantee(&g); }      /* thread names for reports (os_threads.c guest_thread_name_of) */
    g_main_ctx = &c;                                     /* E018: hang/crash reports dump its registers */
    size_t size = (size_t)g_cfg.main_stack_size;
    uint8_t *res = VirtualAlloc(NULL, size + 0x20000, MEM_RESERVE, PAGE_NOACCESS);
    uint8_t *stack = res ? VirtualAlloc(res + 0x10000, size, MEM_COMMIT, PAGE_READWRITE) : NULL;
    if (!stack) { fprintf(stderr, "cannot allocate the guest main stack\n"); report_and_exit(1); }
    g_main_stack_base = (uint64_t)(uintptr_t)stack;
    g_main_stack_size = size;
    c.x[31] = (uint64_t)(uintptr_t)(stack + size);
    c.tpidr = (uint64_t)(uintptr_t)VirtualAlloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    set_current_ctx(&c);

    uint64_t init = main_export("nninitStartup"), nnmain = main_export("nnMain");
    if (!nnmain) { rt_warn("boot", "main exports no nnMain"); report_and_exit(1); }
    if (init) run_phase(&c, "nninitStartup", init);
    if (g_phase_limit == 1) report_and_exit(0);
    uint64_t n = g_main.init_arraysz / 8;
    printf("[boot] %llu static constructors\n", (unsigned long long)n);
    for (uint64_t i = 0; i < n; i++) {
        uint64_t fn = rd64(GUEST_BASE + g_main.init_array + i * 8);
        if (!fn) continue;
        rt_log("boot", "ctor %llu/%llu: %llx", (unsigned long long)i + 1, (unsigned long long)n, (unsigned long long)fn);
        c.x[30] = 0;
        call_guest(&c, fn);
    }
    rt_log("boot", "=== static constructors done");
    if (g_phase_limit == 2) report_and_exit(0);
    run_phase(&c, "nnMain", nnmain);
    printf("[boot] nnMain returned\n");
    report_and_exit(0);
    return 0;
}

/* phase_limit: 0 = run everything, 1 = stop after nninitStartup, 2 = stop after the constructors */
static DWORD WINAPI watchdog(LPVOID arg) {             /* SPLAT_WATCHDOG=<seconds>: report and exit (code 7) on a hang */
    Sleep((DWORD)(uintptr_t)arg * 1000);
    rt_write_hang();
    report_and_exit(7);
    return 0;
}
int boot_run(int phase_limit) {
    g_phase_limit = phase_limit;
    const char *w = getenv("SPLAT_WATCHDOG");
    if (w && atoi(w) > 0) CreateThread(NULL, 0, watchdog, (LPVOID)(uintptr_t)atoi(w), 0, NULL);
    HANDLE t = CreateThread(NULL, 512u << 20, guest_main, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!t) { fprintf(stderr, "cannot create the guest main thread\n"); return 1; }
    WaitForSingleObject(t, INFINITE);
    return 0;
}
