/* SPDX-License-Identifier: GPL-3.0-or-later
 * nn::os threads and synchronisation on Win32 (game-agnostic). Trimmed port of OpenSmash-Ultimate/ssbu-recomp
 * runtime/os_threads.c (GPL-3.0): every guest object (ThreadType, MutexType, EventType, ...) is identified by its guest
 * address and backed by a host record in a side table, so the guest struct layouts never have to be known.
 * Guest threads are real host threads with a big host stack (lifted calls nest on it) and the guest stack the game
 * passed to CreateThread. No fibers, no core pinning yet. */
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

typedef struct Obj {
    uint64_t key;
    struct Obj *next;
    CRITICAL_SECTION cs;                 /* mutexes (recursive, like nn::os recursive mutexes) and every object's own lock */
    CONDITION_VARIABLE cv;
    int signaled, autoclear;             /* events */
    int count, max;                      /* semaphores */
    uint64_t *buf, cap, len, head;       /* message queues */
    HANDLE thread;                       /* threads */
    uint64_t fn, arg, stack, stack_size;
    char name[32];
    int priority, finished;
    int core;                            /* E018: ideal core (CreateThread idealCore / SetThreadCoreMask); 0 = the default */
    Ctx *ctx;
} Obj;

#define BUCKETS 65536
static Obj *g_table[BUCKETS];
static SRWLOCK g_table_lock = SRWLOCK_INIT;
static Obj *obj(uint64_t key) {
    unsigned h = (unsigned)((key >> 3) * 2654435761u) & (BUCKETS - 1);
    Obj *f = *(Obj *volatile *)&g_table[h];              /* records are never removed: lock-free hit */
    while (f && f->key != key) f = f->next;
    if (f) return f;
    AcquireSRWLockExclusive(&g_table_lock);
    Obj *o = g_table[h];
    while (o && o->key != key) o = o->next;
    if (!o) {
        o = calloc(1, sizeof *o);
        o->key = key;
        InitializeCriticalSection(&o->cs);
        InitializeConditionVariable(&o->cv);
        o->next = g_table[h];
        InterlockedExchangePointer((void *volatile *)&g_table[h], o);
    }
    ReleaseSRWLockExclusive(&g_table_lock);
    return o;
}
static void obj_reset(Obj *o) {
    EnterCriticalSection(&o->cs);
    o->signaled = o->autoclear = o->count = o->max = 0;
    o->len = o->head = 0;
    LeaveCriticalSection(&o->cs);
}
static DWORD ns_to_ms(int64_t ns) { return ns <= 0 ? 0 : (DWORD)((ns + 999999) / 1000000); }

/* ---------------------------------------------------------------- threads */
static uint8_t g_main_thread[0x200];                    /* the main thread's ThreadType (the SDK made it before nnMain) */
static __declspec(thread) uint64_t t_thread;            /* guest ThreadType* of this host thread; 0 = main */
/* The guest's ThreadType is filled as the SDK fills it (nnheaders os_ThreadTypes.h, SDK < 6.0 layout with _lockHistory):
 * +0x40 u8 state (1 initialized, 2 started), +0x44 basePriority, +0x48 originalStack, +0x50 stack, +0x58 stackSize,
 * +0x60 argument, +0x68 function, +0x188 name[32], +0x1a8 namePointer. Game code reads these directly: sead's "is
 * this pointer on a thread's stack" (0x7101aa7e60) uses +0x50; with it zero, sead never copied names built on the
 * stack, so the UI part registry kept dangling names and "/L_ItemBtn_00" was never found (E003). */
#define TT_STATE 0x40
#define TT_PRIO 0x44
#define TT_ORIG_STACK 0x48
#define TT_STACK 0x50
#define TT_STACK_SIZE 0x58
#define TT_ARG 0x60
#define TT_FN 0x68
#define TT_NAME 0x188
#define TT_NAME_PTR 0x1a8
static void tt_fill(uint64_t t, uint64_t fn, uint64_t arg, uint64_t stack, uint64_t size, int prio, int state) {
    wr8(t + TT_STATE, (uint8_t)state); wr32(t + TT_PRIO, (uint32_t)prio);
    wr64(t + TT_ORIG_STACK, stack); wr64(t + TT_STACK, stack); wr64(t + TT_STACK_SIZE, size);
    wr64(t + TT_ARG, arg); wr64(t + TT_FN, fn);
}
static void tt_name(uint64_t t, const char *name) {
    char *buf = (char *)(uintptr_t)(t + TT_NAME);
    snprintf(buf, 32, "%s", name);
    wr64(t + TT_NAME_PTR, t + TT_NAME);
}
static uint64_t cur_thread(void) {
    static volatile LONG main_filled;
    if (t_thread) return t_thread;
    if (!InterlockedExchange(&main_filled, 1)) {          /* the main thread: the stack boot.c gave nnMain */
        extern uint64_t g_main_stack_base, g_main_stack_size;
        uint64_t t = (uint64_t)(uintptr_t)g_main_thread;
        tt_fill(t, 0, 0, g_main_stack_base, g_main_stack_size, 16, 2);
        tt_name(t, "MainThread");
    }
    return (uint64_t)(uintptr_t)g_main_thread;
}
static Obj *g_threads[256];
static volatile LONG g_nthreads;

static DWORD WINAPI thread_main(LPVOID arg) {
    Obj *o = arg;
    t_thread = o->key;
    { ULONG g = 64 << 10; SetThreadStackGuarantee(&g); }      /* 2026-12-09: room for the crash report after a stack overflow (a silent exit in an Octo mission) */
    Ctx *c = _aligned_malloc(sizeof *c, 16);
    memset(c, 0, sizeof *c);
    c->x[31] = (o->stack + o->stack_size) & ~15ULL;
    c->tpidr = (uint64_t)(uintptr_t)VirtualAlloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    o->ctx = c;
    c->x[0] = o->arg;
    c->x[30] = 0;
    rt_log("os", "thread %s started (entry %llx)", o->name, (unsigned long long)o->fn);
    call_guest(c, o->fn);
    rt_log("os", "thread %s finished", o->name);
    EnterCriticalSection(&o->cs);
    o->finished = 1;
    WakeAllConditionVariable(&o->cv);
    LeaveCriticalSection(&o->cs);
    return 0;
}
/* 2026-12-09: the game's name of a host thread (reports: the dip sampler, the watchdog); NULL = not a game thread */
DWORD g_guest_main_tid;
const char *os_thread_name_of(DWORD tid) {
    if (tid && tid == g_guest_main_tid) return "MainThread";
    LONG n = g_nthreads; if (n > 256) n = 256;
    for (LONG i = 0; i < n; i++) { Obj *o = g_threads[i]; if (o && o->thread && GetThreadId(o->thread) == tid) return o->name[0] ? o->name : "(game thread)"; }
    return NULL;
}
static void th_create(Ctx *c) {                         /* (ThreadType*, fn, arg, stack, stackSize, priority[, idealCore]) */
    Obj *o = obj(A0);
    o->fn = A1; o->arg = A2; o->stack = A3; o->stack_size = A4; o->priority = (int)c->x[5];
    o->finished = 0; o->thread = NULL;
    if (!o->name[0]) snprintf(o->name, sizeof o->name, "thread_%llx", (unsigned long long)o->fn);
    tt_fill(A0, A1, A2, A3, A4, o->priority, 1);
    tt_name(A0, o->name);
    rt_log("os", "CreateThread(%llx) entry %llx stack %#llx prio %d", (unsigned long long)A0, (unsigned long long)A1, (unsigned long long)A4, o->priority);
    RET(0);
}
static int host_priority(int p) {                       /* nn::os 0 (highest) .. 31; 16 is normal */
    return p < 12 ? THREAD_PRIORITY_ABOVE_NORMAL : p > 24 ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_NORMAL;
}
static void th_start(Ctx *c) {
    Obj *o = obj(A0);
    LONG i = InterlockedIncrement(&g_nthreads) - 1;
    if (i < 256) g_threads[i] = o;
    o->thread = CreateThread(NULL, (SIZE_T)256 << 20, thread_main, o, STACK_SIZE_PARAM_IS_A_RESERVATION | CREATE_SUSPENDED, NULL);
    if (!o->thread) { rt_warn("os", "StartThread %s: CreateThread failed (%lu)", o->name, GetLastError()); return; }
    wr8(A0 + TT_STATE, 2);
    SetThreadPriority(o->thread, host_priority(o->priority));
    ResumeThread(o->thread);
}
static void th_wait(Ctx *c) { Obj *o = obj(A0); if (o->thread) WaitForSingleObject(o->thread, INFINITE); }
static void th_destroy(Ctx *c) { Obj *o = obj(A0); if (o->thread) { WaitForSingleObject(o->thread, INFINITE); CloseHandle(o->thread); o->thread = NULL; } }
static void th_current(Ctx *c) { RET(cur_thread()); }
static void th_set_name(Ctx *c) {                       /* the guest string may be a temporary: keep a copy */
    Obj *o = obj(A0);
    snprintf(o->name, sizeof o->name, "%s", A1 ? (const char *)(uintptr_t)A1 : "");
    tt_name(A0, o->name);
    rt_log("os", "thread %llx named %s", (unsigned long long)A0, o->name);
}
static void th_name_ptr(Ctx *c) { Obj *o = obj(A0); if (!o->name[0]) strcpy(o->name, A0 == (uint64_t)(uintptr_t)g_main_thread ? "MainThread" : "?"); RET((uint64_t)(uintptr_t)o->name); }
static void th_get_prio(Ctx *c) { RET(A0 == (uint64_t)(uintptr_t)g_main_thread ? 16 : obj(A0)->priority); }
static void th_change_prio(Ctx *c) { Obj *o = obj(A0); int old = o->priority; o->priority = (int)A1; if (o->thread) SetThreadPriority(o->thread, host_priority(o->priority)); RET(old); }
static void th_id(Ctx *c) { Obj *o = obj(A0); RET(o->thread ? GetThreadId(o->thread) : GetCurrentThreadId()); }
static void th_sleep(Ctx *c) {
    int64_t ns = (int64_t)A0;
    static __declspec(thread) HANDLE timer;
    if (ns <= 0) { SwitchToThread(); return; }
    if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    if (!timer) { Sleep(ns_to_ms(ns)); return; }
    LARGE_INTEGER due; due.QuadPart = -((ns + 99) / 100);
    SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
    WaitForSingleObject(timer, INFINITE);
}
static void th_yield(Ctx *c) { (void)c; SwitchToThread(); }
/* E018 (2026-11-26): GetCurrentCoreNumber is the calling thread's ideal core, as on the console where a thread pinned with
 * SetThreadCoreMask stays on its core. Engines index per-core data with it and expect two threads pinned to different
 * cores to get different numbers (agl's layer renderer on WorkerMgr workers: host CPU % 3 made two workers share one slot,
 * corrupting its lists: hang / crash after scene loads). SPLAT_CORE_HOST=1: the old answer (host CPU % 3). */
static void th_core(Ctx *c) {
    static int host = -1; if (host < 0) host = getenv("SPLAT_CORE_HOST") && atoi(getenv("SPLAT_CORE_HOST"));
    RET(host ? GetCurrentProcessorNumber() % 3 : (unsigned)obj(cur_thread())->core);
}
static void set_core(uint64_t t, int ideal, uint64_t mask, const char *how) {   /* ideal: -1 keep, -2 default (0), -3 no update */
    Obj *o = obj(t); int old = o->core;
    if (ideal >= 0 && ideal < 3) o->core = ideal;
    else if (ideal == -2) o->core = 0;
    if (mask && mask < 8 && !(mask >> o->core & 1)) { for (int k = 0; k < 3; k++) if (mask >> k & 1) { o->core = k; break; } }
    rt_log("os", "%s(%llx %s) ideal %d mask %#llx -> core %d (was %d)", how, (unsigned long long)t, o->name, ideal, (unsigned long long)mask, o->core, old);
}
static void th_set_core_mask(Ctx *c) { set_core(A0, (int)c->x[1], c->x[2], "SetThreadCoreMask"); }
static void th_create_core(Ctx *c) { int ideal = (int)c->x[6]; uint64_t t = A0; th_create(c); set_core(t, ideal, 0, "CreateThread"); }
static void th_cores(Ctx *c) { RET(7); }
static void th_nop(Ctx *c) { (void)c; }
static void th_stack_info(Ctx *c) {                     /* (uintptr_t *stack, size_t *size) */
    extern uint64_t g_main_stack_base, g_main_stack_size;
    Obj *o = t_thread ? obj(t_thread) : NULL;
    wr64(A0, o ? o->stack : g_main_stack_base);
    wr64(A1, o ? o->stack_size : g_main_stack_size);
}

/* TLS slots */
#define MAX_TLS 64
static volatile LONG g_tls_used;
static __declspec(thread) uint64_t t_tls[MAX_TLS];
static void tls_alloc(Ctx *c) {
    LONG i = InterlockedIncrement(&g_tls_used) - 1;
    if (i >= MAX_TLS) { rt_warn("os", "out of TLS slots"); RET(0x1a01); return; }
    wr32(A0, (uint32_t)i);
    RET(0);
}
static void tls_get(Ctx *c) { RET((uint32_t)A0 < MAX_TLS ? t_tls[(uint32_t)A0] : 0); }
static void tls_set(Ctx *c) { if ((uint32_t)A0 < MAX_TLS) t_tls[(uint32_t)A0] = A1; }

/* ---------------------------------------------------------------- mutexes, condition variables */
static void mtx_init(Ctx *c) { (void)obj(A0); }
static void mtx_lock(Ctx *c) { EnterCriticalSection(&obj(A0)->cs); }
static void mtx_unlock(Ctx *c) { LeaveCriticalSection(&obj(A0)->cs); }
static void mtx_trylock(Ctx *c) { RET(TryEnterCriticalSection(&obj(A0)->cs) ? 1 : 0); }
static void cv_wait(Ctx *c) { SleepConditionVariableCS(&obj(A0)->cv, &obj(A1)->cs, INFINITE); }
static void cv_timedwait(Ctx *c) { RET(SleepConditionVariableCS(&obj(A0)->cv, &obj(A1)->cs, ns_to_ms((int64_t)A2)) ? 1 : 0); }   /* 1 = signalled, 0 = timeout */
static void cv_signal(Ctx *c) { WakeConditionVariable(&obj(A0)->cv); }
static void cv_broadcast(Ctx *c) { WakeAllConditionVariable(&obj(A0)->cv); }

/* ---------------------------------------------------------------- events (Event, LightEvent, SystemEvent) */
static void ev_init(Ctx *c) { Obj *o = obj(A0); obj_reset(o); o->signaled = (int)(A1 & 1); o->autoclear = (int)A2 == 1; }  /* EventClearMode: 0 manual, 1 auto */
static void ev_signal(Ctx *c) { Obj *o = obj(A0); EnterCriticalSection(&o->cs); o->signaled = 1; WakeAllConditionVariable(&o->cv); LeaveCriticalSection(&o->cs); }
static void ev_clear(Ctx *c) { Obj *o = obj(A0); EnterCriticalSection(&o->cs); o->signaled = 0; LeaveCriticalSection(&o->cs); }
static int ev_wait_ms(Obj *o, DWORD ms) {
    int ok = 1;
    EnterCriticalSection(&o->cs);
    while (!o->signaled)
        if (!SleepConditionVariableCS(&o->cv, &o->cs, ms)) { ok = o->signaled; break; }
    if (ok && o->autoclear) o->signaled = 0;
    LeaveCriticalSection(&o->cs);
    return ok;
}
static void ev_wait(Ctx *c) { ev_wait_ms(obj(A0), INFINITE); }
static void ev_trywait(Ctx *c) { RET(ev_wait_ms(obj(A0), 0)); }
static void ev_timedwait(Ctx *c) { RET(ev_wait_ms(obj(A0), ns_to_ms((int64_t)A1))); }
/* host side: an event the runtime signals itself (vsync and friends) */
void os_event_init(uint64_t key, int autoclear) { Obj *o = obj(key); obj_reset(o); o->autoclear = autoclear; }
void os_event_signal(uint64_t key) { Obj *o = obj(key); EnterCriticalSection(&o->cs); o->signaled = 1; WakeAllConditionVariable(&o->cv); LeaveCriticalSection(&o->cs); }

/* ---------------------------------------------------------------- semaphores */
static void sem_init(Ctx *c) { Obj *o = obj(A0); obj_reset(o); o->count = (int)A1; o->max = (int)A2; }
static void sem_acquire(Ctx *c) {
    Obj *o = obj(A0);
    EnterCriticalSection(&o->cs);
    while (o->count <= 0) SleepConditionVariableCS(&o->cv, &o->cs, INFINITE);
    o->count--;
    LeaveCriticalSection(&o->cs);
}
static void sem_tryacquire(Ctx *c) {
    Obj *o = obj(A0); int ok = 0;
    EnterCriticalSection(&o->cs);
    if (o->count > 0) { o->count--; ok = 1; }
    LeaveCriticalSection(&o->cs);
    RET(ok);
}
static void sem_release(Ctx *c) {
    Obj *o = obj(A0);
    EnterCriticalSection(&o->cs);
    if (o->count < o->max) o->count++;
    WakeConditionVariable(&o->cv);
    LeaveCriticalSection(&o->cs);
}

/* ---------------------------------------------------------------- message queues of 64-bit values (host-side storage) */
static void mq_init(Ctx *c) {                           /* (queue, buffer, count) */
    Obj *o = obj(A0);
    obj_reset(o);
    free(o->buf);
    o->cap = A2 ? A2 : 1;
    o->buf = calloc((size_t)o->cap, 8);
}
static int mq_put(Obj *o, uint64_t v, int front, DWORD ms) {
    int ok = 1;
    EnterCriticalSection(&o->cs);
    while (o->len == o->cap)
        if (!SleepConditionVariableCS(&o->cv, &o->cs, ms)) { ok = o->len < o->cap; break; }
    if (ok) {
        if (front) { o->head = (o->head + o->cap - 1) % o->cap; o->buf[o->head] = v; }
        else o->buf[(o->head + o->len) % o->cap] = v;
        o->len++;
        WakeAllConditionVariable(&o->cv);
    }
    LeaveCriticalSection(&o->cs);
    return ok;
}
static int mq_get(Obj *o, uint64_t out, DWORD ms, int peek) {
    int ok = 1;
    EnterCriticalSection(&o->cs);
    while (o->len == 0)
        if (!SleepConditionVariableCS(&o->cv, &o->cs, ms)) { ok = o->len > 0; break; }
    if (ok) {
        wr64(out, o->buf[o->head]);
        if (!peek) { o->head = (o->head + 1) % o->cap; o->len--; WakeAllConditionVariable(&o->cv); }
    }
    LeaveCriticalSection(&o->cs);
    return ok;
}
static void mq_send(Ctx *c) { mq_put(obj(A0), A1, 0, INFINITE); }
static void mq_trysend(Ctx *c) { RET(mq_put(obj(A0), A1, 0, 0)); }
static void mq_jam(Ctx *c) { mq_put(obj(A0), A1, 1, INFINITE); }
static void mq_tryjam(Ctx *c) { RET(mq_put(obj(A0), A1, 1, 0)); }
static void mq_receive(Ctx *c) { mq_get(obj(A1), A0, INFINITE, 0); }     /* (uintptr_t *out, queue) */
static void mq_tryreceive(Ctx *c) { RET(mq_get(obj(A1), A0, 0, 0)); }
static void mq_peek(Ctx *c) { mq_get(obj(A1), A0, INFINITE, 1); }
static void mq_trypeek(Ctx *c) { RET(mq_get(obj(A1), A0, 0, 1)); }
static void mq_finalize(Ctx *c) { Obj *o = obj(A0); EnterCriticalSection(&o->cs); free(o->buf); o->buf = NULL; o->cap = 1; o->len = 0; LeaveCriticalSection(&o->cs); }

/* ---------------------------------------------------------------- C++ static-init guards (thread-safe)
 * One global recursive lock held across the initialiser. TODO: an initialiser that waits on another thread which needs a
 * guard of its own would deadlock (libc++ uses a per-guard pending flag); revisit if a hang shows up here. */
static CRITICAL_SECTION g_guard_cs;
static void guard_acquire(Ctx *c) {                     /* returns 1 = caller runs the initialiser (and holds the lock) */
    if (rd8(A0)) { RET(0); return; }
    EnterCriticalSection(&g_guard_cs);
    if (rd8(A0)) { LeaveCriticalSection(&g_guard_cs); RET(0); return; }
    RET(1);
}
static void guard_release(Ctx *c) { wr8(A0, 1); LeaveCriticalSection(&g_guard_cs); }
static void guard_abort(Ctx *c) { (void)c; LeaveCriticalSection(&g_guard_cs); }

void os_dump_threads(FILE *f) {
    fprintf(f, "guest threads (last function entered, lr, import it is in):\n");
    for (LONG i = 0; i < g_nthreads && i < 256; i++) {
        Obj *o = g_threads[i]; Ctx *c = o->ctx;
        fprintf(f, "  %-24s %s", o->name, o->finished ? "finished" : "running ");
        if (c) fprintf(f, "  f_%llx  lr=%llx  %s", (unsigned long long)c->fn, (unsigned long long)c->x[30], c->in_import ? c->in_import : "(guest code)");
        fputc('\n', f);
    }
}
/* E018 (2026-11-26): registers of every guest thread that is in guest code (not waiting in an import), plus a short
 * probe of what its x0-x3 / x19-x23 point at: the first word (a vtable for objects) and a walk of next pointers at +8 / +16
 * that says whether the chain comes back on itself (a corrupted intrusive list). Reads are checked with VirtualQuery. */
static int readable(uint64_t a, size_t n) {
    MEMORY_BASIC_INFORMATION mi;
    if (a < 0x10000 || !VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi) || mi.State != MEM_COMMIT) return 0;
    if (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return 0;
    return a + n <= (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize;
}
static void walk(FILE *f, uint64_t p, int off) {
    uint64_t seen[64]; int n = 0;
    fprintf(f, "  +%d:", off);
    for (int k = 0; k < 64; k++) {
        if (!readable(p + off, 8)) { fprintf(f, " %llx(unreadable)", (unsigned long long)p); return; }
        for (int j = 0; j < n; j++) if (seen[j] == p) { fprintf(f, " %llx -> CYCLE back to step %d", (unsigned long long)p, j); return; }
        seen[n++] = p;
        if (k < 6) fprintf(f, " %llx", (unsigned long long)p);
        uint64_t q; memcpy(&q, (void *)(uintptr_t)(p + off), 8); p = q;
        if (!p) { fprintf(f, " -> null after %d", k + 1); return; }
    }
    fprintf(f, " ... 64+ steps");
}
void os_dump_regs(FILE *f) {
    static const int probe[] = {0, 1, 2, 3, 19, 20, 21, 22, 23};
    fprintf(f, "guest threads in guest code: registers (racy snapshot; lifted code may keep some in host registers)\n");
    for (LONG i = -1; i < g_nthreads && i < 256; i++) {           /* -1: the guest main thread (not made by StartThread) */
        Obj *o = i >= 0 ? g_threads[i] : NULL; Ctx *c = o ? o->ctx : g_main_ctx;
        if (!c || (o && o->finished) || c->in_import) continue;
        fprintf(f, "  %s  f_%llx\n", o ? o->name : "MainThread", (unsigned long long)c->fn);
        for (int r = 0; r < 31; r++) {
            fprintf(f, "%s x%-2d=%016llx", r % 4 ? "" : "    ", r, (unsigned long long)c->x[r]);
            if (r % 4 == 3 || r == 30) fputc('\n', f);
        }
        for (int k = 0; k < 9; k++) {
            uint64_t a = c->x[probe[k]], w0;
            if (!readable(a, 8)) continue;
            memcpy(&w0, (void *)(uintptr_t)a, 8);
            fprintf(f, "    x%d -> [0]=%llx", probe[k], (unsigned long long)w0);
            walk(f, a, 8); walk(f, a, 16); fputc('\n', f);
        }
    }
}

static const ImportDef defs[] = {
    {"_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mi", th_create}, {"_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mii", th_create_core},
    {"_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE", th_start}, {"_ZN2nn2os10WaitThreadEPNS0_10ThreadTypeE", th_wait},
    {"_ZN2nn2os13DestroyThreadEPNS0_10ThreadTypeE", th_destroy}, {"_ZN2nn2os16GetCurrentThreadEv", th_current},
    {"_ZN2nn2os13SetThreadNameEPNS0_10ThreadTypeEPKc", th_set_name}, {"_ZN2nn2os20SetThreadNamePointerEPNS0_10ThreadTypeEPKc", th_set_name},
    {"_ZN2nn2os20GetThreadNamePointerEPKNS0_10ThreadTypeE", th_name_ptr},
    {"_ZN2nn2os17GetThreadPriorityEPKNS0_10ThreadTypeE", th_get_prio}, {"_ZN2nn2os20ChangeThreadPriorityEPNS0_10ThreadTypeEi", th_change_prio},
    {"_ZN2nn2os11GetThreadIdEPKNS0_10ThreadTypeE", th_id}, {"_ZN2nn2os11SleepThreadENS_8TimeSpanE", th_sleep},
    {"_ZN2nn2os11YieldThreadEv", th_yield}, {"_ZN2nn2os20GetCurrentCoreNumberEv", th_core},
    {"_ZN2nn2os26GetThreadAvailableCoreMaskEv", th_cores}, {"_ZN2nn2os17SetThreadCoreMaskEPNS0_10ThreadTypeEim", th_set_core_mask},
    {"_ZN2nn2os19GetCurrentStackInfoEPmS1_", th_stack_info},
    {"_ZN2nn2os15AllocateTlsSlotEPNS0_7TlsSlotEPFvmE", tls_alloc}, {"_ZN2nn2os18SdkAllocateTlsSlotEPNS0_7TlsSlotEPFvmE", tls_alloc},
    {"_ZN2nn2os11FreeTlsSlotENS0_7TlsSlotE", th_nop}, {"_ZN2nn2os11GetTlsValueENS0_7TlsSlotE", tls_get}, {"_ZN2nn2os11SetTlsValueENS0_7TlsSlotEm", tls_set},
    {"_ZN2nn2os15InitializeMutexEPNS0_9MutexTypeEbi", mtx_init}, {"_ZN2nn2os13FinalizeMutexEPNS0_9MutexTypeE", th_nop},
    {"_ZN2nn2os9LockMutexEPNS0_9MutexTypeE", mtx_lock}, {"_ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE", mtx_unlock},
    {"_ZN2nn2os12TryLockMutexEPNS0_9MutexTypeE", mtx_trylock},
    {"_ZN2nn2os27InitializeConditionVariableEPNS0_21ConditionVariableTypeE", th_nop},
    {"_ZN2nn2os25FinalizeConditionVariableEPNS0_21ConditionVariableTypeE", th_nop},
    {"_ZN2nn2os21WaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeE", cv_wait},
    {"_ZN2nn2os26TimedWaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeENS_8TimeSpanE", cv_timedwait},
    {"_ZN2nn2os23SignalConditionVariableEPNS0_21ConditionVariableTypeE", cv_signal},
    {"_ZN2nn2os26BroadcastConditionVariableEPNS0_21ConditionVariableTypeE", cv_broadcast},
    {"_ZN2nn2os15InitializeEventEPNS0_9EventTypeEbNS0_14EventClearModeE", ev_init}, {"_ZN2nn2os13FinalizeEventEPNS0_9EventTypeE", th_nop},
    {"_ZN2nn2os11SignalEventEPNS0_9EventTypeE", ev_signal}, {"_ZN2nn2os10ClearEventEPNS0_9EventTypeE", ev_clear},
    {"_ZN2nn2os9WaitEventEPNS0_9EventTypeE", ev_wait}, {"_ZN2nn2os12TryWaitEventEPNS0_9EventTypeE", ev_trywait},
    {"_ZN2nn2os14TimedWaitEventEPNS0_9EventTypeENS_8TimeSpanE", ev_timedwait},
    {"_ZN2nn2os20InitializeLightEventEPNS0_14LightEventTypeEbNS0_14EventClearModeE", ev_init},
    {"_ZN2nn2os18FinalizeLightEventEPNS0_14LightEventTypeE", th_nop}, {"_ZN2nn2os16SignalLightEventEPNS0_14LightEventTypeE", ev_signal},
    {"_ZN2nn2os15ClearLightEventEPNS0_14LightEventTypeE", ev_clear}, {"_ZN2nn2os14WaitLightEventEPNS0_14LightEventTypeE", ev_wait},
    {"_ZN2nn2os19TimedWaitLightEventEPNS0_14LightEventTypeENS_8TimeSpanE", ev_timedwait},
    {"_ZN2nn2os15WaitSystemEventEPNS0_15SystemEventTypeE", ev_wait}, {"_ZN2nn2os18TryWaitSystemEventEPNS0_15SystemEventTypeE", ev_trywait},
    {"_ZN2nn2os20TimedWaitSystemEventEPNS0_15SystemEventTypeENS_8TimeSpanE", ev_timedwait},
    {"_ZN2nn2os16ClearSystemEventEPNS0_15SystemEventTypeE", ev_clear}, {"_ZN2nn2os18DestroySystemEventEPNS0_15SystemEventTypeE", th_nop},
    {"_ZN2nn2os19InitializeSemaphoreEPNS0_13SemaphoreTypeEii", sem_init}, {"_ZN2nn2os17FinalizeSemaphoreEPNS0_13SemaphoreTypeE", th_nop},
    {"_ZN2nn2os16AcquireSemaphoreEPNS0_13SemaphoreTypeE", sem_acquire}, {"_ZN2nn2os19TryAcquireSemaphoreEPNS0_13SemaphoreTypeE", sem_tryacquire},
    {"_ZN2nn2os16ReleaseSemaphoreEPNS0_13SemaphoreTypeE", sem_release},
    {"_ZN2nn2os22InitializeMessageQueueEPNS0_16MessageQueueTypeEPmm", mq_init}, {"_ZN2nn2os20FinalizeMessageQueueEPNS0_16MessageQueueTypeE", mq_finalize},
    {"_ZN2nn2os16SendMessageQueueEPNS0_16MessageQueueTypeEm", mq_send}, {"_ZN2nn2os19TrySendMessageQueueEPNS0_16MessageQueueTypeEm", mq_trysend},
    {"_ZN2nn2os15JamMessageQueueEPNS0_16MessageQueueTypeEm", mq_jam}, {"_ZN2nn2os18TryJamMessageQueueEPNS0_16MessageQueueTypeEm", mq_tryjam},
    {"_ZN2nn2os19ReceiveMessageQueueEPmPNS0_16MessageQueueTypeE", mq_receive}, {"_ZN2nn2os22TryReceiveMessageQueueEPmPNS0_16MessageQueueTypeE", mq_tryreceive},
    {"_ZN2nn2os16PeekMessageQueueEPmPKNS0_16MessageQueueTypeE", mq_peek}, {"_ZN2nn2os19TryPeekMessageQueueEPmPKNS0_16MessageQueueTypeE", mq_trypeek},
    {"__cxa_guard_acquire", guard_acquire}, {"__cxa_guard_release", guard_release}, {"__cxa_guard_abort", guard_abort},
};
void os_threads_register(void) {
    InitializeCriticalSection(&g_guard_cs);
    register_imports(defs, (int)(sizeof defs / sizeof defs[0]));
}
