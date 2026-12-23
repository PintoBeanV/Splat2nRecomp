/* Splat2nRecomp games/splat2/e087_watch.c (2026-12-23): E087 hunt. Off unless SPLAT_E087_WATCH=1.
 *
 * Replay mission_19 crashes ~1.5 min in (twice, same place): FUN_71017068b0 (sead list erase) writes through a node's
 * "next" pointer whose HIGH 32 bits became 0x00000001 (0x23b0f024888 -> 0x10f024888). The node is at object+712 (0x2C8)
 * of an object kept in a list by FUN_7101956424 (link: list owner x0, list at owner+48, count owner+64; object x1, node
 * x1+712, owner pointer x1+736) / FUN_7101956498 (unlink). Someone writes a u32 1 at object+0x2D4: a stray write, the same
 * kind that hit the import table in E087.
 *
 * This file hooks link and unlink and:
 *   1. checks every node of that list after each call (high halves of prev/next must match the node's own): the first
 *      bad one is printed with the frame ("splat_e087: BAD");
 *   2. puts a hardware write watchpoint (debug registers DR0-3, all threads) on object+0x2D0 (8 bytes: the node's next)
 *      of the last 4 objects linked; each hit prints the writing host code, guest function and lr, thread, the value
 *      written ("splat_e087: write"; the list's own link/unlink writes are marked "own").
 */
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdint.h>
#include "hostrt.h"

#define LINK   0x7101956424ull
#define UNLINK 0x7101956498ull
#define NODE_OFF 712
long long nvn_front_frame_next(void);

static void (*g_link)(Ctx *c), (*g_unlink)(Ctx *c);
static volatile LONG g_in_own;                     /* a link/unlink of ours is running (its writes are the list's own) */
static uint64_t g_watch[4]; static int g_watch_next;
static SRWLOCK g_lk = SRWLOCK_INIT;
static volatile LONG g_hits, g_bad;
static int g_mode;                                 /* 1 list check + watchpoints, 2 list check only (watchpoints suspend every thread: the replay drifts) */

static uint64_t rd(uint64_t a) { uint64_t v = 0; SIZE_T n = 0; ReadProcessMemory(GetCurrentProcess(), (const void *)(uintptr_t)a, &v, 8, &n); return n == 8 ? v : 0; }

typedef struct { DWORD caller; uint64_t addr[4]; } DrJob;
static DWORD WINAPI dr_apply(LPVOID p) {           /* sets DR0-3 + DR7 on every thread of the process except this one */
    DrJob *j = p;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te; te.dwSize = sizeof te;
    DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    if (snap != INVALID_HANDLE_VALUE && Thread32First(snap, &te)) do {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, te.th32ThreadID);
        if (!h) continue;
        if (SuspendThread(h) != (DWORD)-1) {
            CONTEXT cx; memset(&cx, 0, sizeof cx); cx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(h, &cx)) {
                cx.Dr0 = j->addr[0]; cx.Dr1 = j->addr[1]; cx.Dr2 = j->addr[2]; cx.Dr3 = j->addr[3];
                DWORD64 d7 = 0;
                for (int i = 0; i < 4; i++) if (j->addr[i]) d7 |= (1ull << (i * 2)) | (1ull << (16 + i * 4)) | (2ull << (18 + i * 4));      /* local enable, R/W = 01 write, LEN = 10 (8 bytes) */
                cx.Dr7 = d7;
                SetThreadContext(h, &cx);
            }
            ResumeThread(h);
        }
        CloseHandle(h);
    } while (Thread32Next(snap, &te));
    if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
    return 0;
}
static void watch_add(uint64_t obj) {
    DrJob j; memset(&j, 0, sizeof j);
    AcquireSRWLockExclusive(&g_lk);
    uint64_t a = obj + NODE_OFF + 8;               /* the node's next: 8 bytes, aligned */
    int have = 0;
    for (int i = 0; i < 4; i++) if (g_watch[i] == a) have = 1;
    if (!have) { g_watch[g_watch_next] = a; g_watch_next = (g_watch_next + 1) & 3; }
    memcpy(j.addr, g_watch, sizeof j.addr);
    ReleaseSRWLockExclusive(&g_lk);
    if (have) return;
    HANDLE t = CreateThread(NULL, 0, dr_apply, &j, 0, NULL);      /* another thread: this one is suspended and changed too */
    if (t) { WaitForSingleObject(t, 5000); CloseHandle(t); }
}
static LONG CALLBACK veh(EXCEPTION_POINTERS *ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT *cx = ep->ContextRecord;
    DWORD64 d6 = cx->Dr6;
    if (!(d6 & 15)) return EXCEPTION_CONTINUE_SEARCH;
    for (int i = 0; i < 4; i++) if (d6 & (1ull << i)) {
        uint64_t a = i == 0 ? cx->Dr0 : i == 1 ? cx->Dr1 : i == 2 ? cx->Dr2 : cx->Dr3, v = rd(a), node = a - 8;
        int own = g_in_own > 0, bad = (v >> 32) != (node >> 32) && v != 0;
        LONG n = InterlockedIncrement(&g_hits);
        if (bad || n <= 300) {
            Ctx *c = current_ctx();
            HMODULE m = NULL; char mn[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)cx->Rip, &m) && m) { GetModuleFileNameA(m, mn, sizeof mn); char *s = strrchr(mn, '\\'); if (s) memmove(mn, s + 1, strlen(s)); }
            printf("splat_e087: write%s%s frame %lld: [%llx] (object %llx +0x2d0) = %016llx | host %s+%llx, guest fn %llx (lifted %llx), lr %llx, in import %s, thread %lu\n",
                   bad ? " <-- BAD" : "", own ? " (own)" : "", nvn_front_frame_next(), (unsigned long long)a, (unsigned long long)(node - NODE_OFF), (unsigned long long)v, mn, (unsigned long long)(cx->Rip - (uintptr_t)m),
                   (unsigned long long)(c ? c->fn : 0), (unsigned long long)guest_function_of(cx->Rip), (unsigned long long)(c ? c->x[30] : 0), c && c->in_import ? c->in_import : "-", GetCurrentThreadId());
            fflush(stdout);
        }
    }
    cx->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}
static void check_list(uint64_t owner, const char *what) {
    uint64_t head = owner + 48, p = rd(head + 8);
    for (int k = 0; p && p != head && k < 4096; k++) {
        uint64_t pv = rd(p), nx = rd(p + 8);
        int okp = pv == head || (pv >> 32) == (p >> 32), okn = nx == head || nx == 0 || (nx >> 32) == (p >> 32);
        if (!okp || !okn) {
            if (InterlockedIncrement(&g_bad) <= 20) { printf("splat_e087: BAD node %llx (object %llx) in list %llx after %s, frame %lld: prev %016llx next %016llx\n", (unsigned long long)p, (unsigned long long)(p - NODE_OFF), (unsigned long long)owner, what, nvn_front_frame_next(), (unsigned long long)pv, (unsigned long long)nx); fflush(stdout); }
            return;
        }
        p = nx;
    }
}
/* the game's two list helpers, natively (same writes, same order): 0x7101706898 insert node before `at`, 0x71017068b0 erase */
static void l_insert(uint64_t at, uint64_t node) { uint64_t *a = (uint64_t *)(uintptr_t)at, *n = (uint64_t *)(uintptr_t)node; uint64_t prev = a[0]; a[0] = node; n[0] = prev; n[1] = at; if (prev) ((uint64_t *)(uintptr_t)prev)[1] = node; }
static void l_erase(uint64_t node) { uint64_t *n = (uint64_t *)(uintptr_t)node; uint64_t prev = n[0], next = n[1]; if (prev) ((uint64_t *)(uintptr_t)prev)[1] = next; if (n[1]) ((uint64_t *)(uintptr_t)n[1])[0] = n[0]; n[0] = n[1] = 0; }
/* 0x7101956424 link(owner x0, object x1) and 0x7101956498 unlink(owner x0, object x1), natively */
static void link_hook(Ctx *c) {
    uint64_t owner = c->x[0], obj = c->x[1], node = obj + NODE_OFF, old = rd(obj + 736);
    InterlockedIncrement(&g_in_own);
    if (old) { *(uint64_t *)(uintptr_t)(obj + 736) = 0; l_erase(node); *(int32_t *)(uintptr_t)(old + 16) -= 1; }
    *(uint64_t *)(uintptr_t)(obj + 736) = owner + 48;
    l_insert(owner + 48, node);
    *(int32_t *)(uintptr_t)(owner + 64) += 1;
    InterlockedDecrement(&g_in_own);
    c->x[0] = owner + 48;
    static volatile LONG n; if (InterlockedIncrement(&n) <= 40) { printf("splat_e087: link object %llx into list %llx, frame %lld\n", (unsigned long long)obj, (unsigned long long)owner, nvn_front_frame_next()); fflush(stdout); }
    check_list(owner, "link");
    if (owner == 0x7102d8a468ull) { static volatile LONG k; if (InterlockedIncrement(&k) <= 300) { printf("splat_e087: link into 7102d8a468: object %llx frame %lld\n", (unsigned long long)obj, nvn_front_frame_next()); fflush(stdout); } }
    if (g_mode == 1 || (g_mode == 3 && owner == 0x7102d8a468ull) || (g_mode == 4 && owner == 0x7102d8a468ull && (obj & 0xFFFF) == 0x3cb8)) watch_add(obj);      /* 4: the pool slot that broke (address ends 3cb8 in every run) */      /* 3: only the list that broke in replay mission_19 */
}
static void unlink_hook(Ctx *c) {
    uint64_t owner = c->x[0], obj = c->x[1], node = obj + NODE_OFF;
    check_list(owner, "unlink (before)");
    InterlockedIncrement(&g_in_own);
    if (rd(obj + 736)) { *(uint64_t *)(uintptr_t)(obj + 736) = 0; l_erase(node); *(int32_t *)(uintptr_t)(owner + 64) -= 1; }
    InterlockedDecrement(&g_in_own);
    c->x[0] = node;
}void splat2_e087_watch_init(void) {
    const char *e = getenv("SPLAT_E087_WATCH");
    if (!e || !atoi(e)) return;
    g_mode = atoi(e);
    g_link = rt_replace_direct(LINK, link_hook) ? link_hook : NULL;      /* replaced: their prologues cannot be moved for a hook */
    g_unlink = rt_replace_direct(UNLINK, unlink_hook) ? unlink_hook : NULL;
    AddVectoredExceptionHandler(1, veh);
    printf("splat_e087: watch on (link %s, unlink %s)\n", g_link ? "hooked" : "NOT FOUND", g_unlink ? "hooked" : "NOT FOUND");
    fflush(stdout);
}
