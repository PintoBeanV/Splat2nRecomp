/* SPDX-License-Identifier: GPL-3.0-or-later
 * First, single-threaded HLE of nn::os / nn::mem (NintendoSDK 3.x names; game-agnostic). Enough for start-up:
 * memory heap/blocks, ticks, random bytes, nn::mem::StandardAllocator. Threads and sync objects: os_threads.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <windows.h>
#include "hostrt.h"


#define TICK_HZ 19200000ULL                                /* the Switch's system tick */
static uint64_t ticks_now(void) {
    static LARGE_INTEGER f, t0;
    LARGE_INTEGER t;
    if (!f.QuadPart) { QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0); }
    QueryPerformanceCounter(&t);
    uint64_t d = (uint64_t)(t.QuadPart - t0.QuadPart);
    uint64_t q = (uint64_t)f.QuadPart;      /* no 128-bit division on MSVC targets */
    return d / q * TICK_HZ + d % q * TICK_HZ / q;
}
/* 2026-12-04, game clock while recording / replaying input (hle_hid.c hid_game_frames): once the player is active the
 * system tick advances exactly 1/60 s per game frame (player 1's pad reads), so game code that measures time sees the same
 * values at any frame rate; while not active (loading) it follows the wall clock. Each thread adds 1 tick per call of its
 * own, so the clock never stands still for a caller. Opt-in (SPLAT_REC_GAMECLOCK=1): it did not remove the level 3 drift. */
int hid_game_frames(int64_t *frames);
static uint64_t game_tick(void) {
    static int on = -1; static SRWLOCK lk = SRWLOCK_INIT; static uint64_t gt, last_real; static int64_t last_fr = -1;
    static __declspec(thread) uint64_t seen_gt, step;
    if (on < 0) on = getenv("SPLAT_REC_GAMECLOCK") && atoi(getenv("SPLAT_REC_GAMECLOCK"));
    uint64_t real = ticks_now();
    int64_t fr; int live = hid_game_frames(&fr);
    if (!on || live < 0) return real;
    AcquireSRWLockExclusive(&lk);
    if (!last_real) { gt = real; last_real = real; }
    if (live) { if (last_fr >= 0 && fr > last_fr) gt += (uint64_t)(fr - last_fr) * (TICK_HZ / 60); }
    else gt += real - last_real;
    last_real = real; last_fr = live ? fr : -1;
    uint64_t t = gt;
    ReleaseSRWLockExclusive(&lk);
    if (t != seen_gt) { seen_gt = t; step = 0; }
    if (step < TICK_HZ / 240) step++;
    return t + step;
}
static void o_tick(Ctx *c) { c->x[0] = game_tick(); }
static void o_tickfreq(Ctx *c) { c->x[0] = TICK_HZ; }
static void o_tick2span(Ctx *c) { uint64_t t = c->x[0]; c->x[0] = t / 12 * 625 + t % 12 * 625 / 12; }
static void o_span2tick(Ctx *c) { uint64_t n = c->x[0]; c->x[0] = n / 625 * 12 + n % 625 * 12 / 625; }

/* memory */
/* The memory heap as on the console: QueryMemoryInfo reports an application pool; the game sets the heap to
 * (available - used) & ~2 MB in nninitStartup, then carves 2 MB-granular blocks out of it with AllocateMemoryBlock.
 * The heap is one reserved host range; blocks are committed on allocation and decommitted on free (first-fit list).
 * MemoryInfo (56 bytes): totalAvailable, totalUsed, totalHeap, allocatedHeap, programSize, totalThreadStack, s32 threads. */
#define APP_POOL   0xCD500000ULL        /* 3285 MB: the application pool of a standard (non-extended) title */
#define HEAP_ALIGN 0x200000ULL
#define RESULT_OS_OOM 0x1601ULL         /* placeholder failure Result; TODO: the real nn::os out-of-memory value */
static uint64_t g_heap_base, g_heap_size, g_heap_alloc;
#define MAX_FREE 1024
static struct { uint64_t a, n; } g_free[MAX_FREE];
static int g_nfree;
static SRWLOCK g_heap_lock = SRWLOCK_INIT;
static uint64_t program_used(void) { return g_main.image_size + 0x800000ULL /* sdk + rtld, approx. */ + g_cfg.main_stack_size; }

void os_heap_range(uint64_t *base, uint64_t *size) { *base = g_heap_base; *size = g_heap_size; }      /* test aids (memory scans) */
static void o_set_heap(Ctx *c) {
    uint64_t size = c->x[0];
    rt_log("os", "SetMemoryHeapSize(%#llx)", (unsigned long long)size);
    AcquireSRWLockExclusive(&g_heap_lock);
    if (g_heap_base && size != g_heap_size) {
        ReleaseSRWLockExclusive(&g_heap_lock);
        rt_warn("os", "SetMemoryHeapSize(%#llx) after a heap of %#llx: resizing is not implemented", (unsigned long long)size, (unsigned long long)g_heap_size);
        c->x[0] = 0;
        return;
    }
    if (!g_heap_base && size) {
        /* 2026-11-28 (perf): reserved with MEM_WRITE_WATCH, so the renderer's texture check (nvn_gl.c ww_newest) can ask
         * which pages the game wrote instead of hashing every bound texture every frame (~380 static textures per tutorial
         * frame were hashed: ~30% of the render thread). SPLAT_HEAP_WW=0: plain reserve as before. */
        const char *ww = getenv("SPLAT_HEAP_WW");
        void *p = VirtualAlloc(NULL, size, MEM_RESERVE | (ww && !atoi(ww) ? 0 : MEM_WRITE_WATCH), PAGE_READWRITE);
        if (!p) { ReleaseSRWLockExclusive(&g_heap_lock); rt_warn("os", "cannot reserve a heap of %#llx", (unsigned long long)size); c->x[0] = RESULT_OS_OOM; return; }
        g_heap_base = (uint64_t)(uintptr_t)p; g_heap_size = size;
        g_free[0].a = g_heap_base; g_free[0].n = size; g_nfree = 1;
    }
    ReleaseSRWLockExclusive(&g_heap_lock);
    c->x[0] = 0;
}
static void o_alloc_block(Ctx *c) {                       /* (uintptr_t *out, size_t size) */
    uint64_t size = c->x[1], got = 0;
    if (size && !(size & (HEAP_ALIGN - 1))) {
        AcquireSRWLockExclusive(&g_heap_lock);
        for (int i = 0; i < g_nfree; i++)
            if (g_free[i].n >= size) {
                got = g_free[i].a; g_free[i].a += size; g_free[i].n -= size;
                if (!g_free[i].n) g_free[i] = g_free[--g_nfree];
                break;
            }
        if (got) g_heap_alloc += size;
        ReleaseSRWLockExclusive(&g_heap_lock);
        if (got && !VirtualAlloc((void *)(uintptr_t)got, size, MEM_COMMIT, PAGE_READWRITE)) { rt_warn("os", "cannot commit %#llx bytes", (unsigned long long)size); got = 0; }
    }
    rt_log("os", "AllocateMemoryBlock(%#llx) -> %llx", (unsigned long long)size, (unsigned long long)got);
    if (!got) {
        rt_warn("os", "AllocateMemoryBlock(%#llx) failed (heap %#llx, allocated %#llx%s)", (unsigned long long)size,
                (unsigned long long)g_heap_size, (unsigned long long)g_heap_alloc, size & (HEAP_ALIGN - 1) ? ", size not 2 MB-aligned" : "");
        c->x[0] = RESULT_OS_OOM;
        return;
    }
    wr64(c->x[0], got);
    c->x[0] = 0;
}
static void o_free_block(Ctx *c) {                        /* (uintptr_t address, size_t size) */
    uint64_t a = c->x[0], n = c->x[1];
    if (!n || a < g_heap_base || a + n > g_heap_base + g_heap_size) { rt_warn("os", "FreeMemoryBlock(%llx, %#llx) outside the heap", (unsigned long long)a, (unsigned long long)n); return; }
    VirtualFree((void *)(uintptr_t)a, n, MEM_DECOMMIT);
    AcquireSRWLockExclusive(&g_heap_lock);
    g_heap_alloc -= n;
    for (int i = 0; i < g_nfree; i++) {                    /* merge with neighbours */
        int merged = 0;
        if (g_free[i].a + g_free[i].n == a) { a = g_free[i].a; n += g_free[i].n; merged = 1; }
        else if (a + n == g_free[i].a) { n += g_free[i].n; merged = 1; }
        if (merged) { g_free[i] = g_free[--g_nfree]; i = -1; }   /* rescan: the grown range may now touch an earlier one */
    }
    if (g_nfree < MAX_FREE) { g_free[g_nfree].a = a; g_free[g_nfree].n = n; g_nfree++; }
    ReleaseSRWLockExclusive(&g_heap_lock);
}
static void o_query_mem(Ctx *c) {
    uint64_t o = c->x[0];
    memset((void *)(uintptr_t)o, 0, 56);
    wr64(o, APP_POOL); wr64(o + 8, program_used() + g_heap_size);
    wr64(o + 16, g_heap_size); wr64(o + 24, g_heap_alloc);
    wr64(o + 32, g_main.image_size); wr64(o + 40, g_cfg.main_stack_size); wr32(o + 48, 1);
}
static void o_nop(Ctx *c) { (void)c; }

/* nn::lmem frame heaps: a bump allocator over memory the game gives. The handle is the region's start (the console puts
 * its HeapHead there); the first 0x100 bytes stay reserved for it. Positive alignment allocates from the bottom,
 * negative from the top. Option bit 0 (ZeroClear) clears allocations. Bookkeeping is host-side, keyed by the handle. */
typedef struct { uint64_t handle, lo, hi, end; int opt; } FrameHeap;
static FrameHeap g_fh[64];
static SRWLOCK g_fh_lock = SRWLOCK_INIT;
static FrameHeap *frame_heap(uint64_t h) { for (int i = 0; i < 64; i++) if (g_fh[i].handle == h) return &g_fh[i]; return NULL; }
static void lm_create(Ctx *c) {                           /* CreateFrameHeap(void *addr, size_t size, int option) -> HeapHandle */
    uint64_t a = c->x[0], n = c->x[1];
    AcquireSRWLockExclusive(&g_fh_lock);
    FrameHeap *f = frame_heap(0);
    if (f && a && n > 0x100) { f->handle = a; f->lo = a + 0x100; f->hi = f->end = a + n; f->opt = (int)c->x[2]; }
    else f = NULL;
    ReleaseSRWLockExclusive(&g_fh_lock);
    rt_log("os", "CreateFrameHeap(%llx, %#llx, %d) -> %llx", (unsigned long long)a, (unsigned long long)n, (int)c->x[2], f ? (unsigned long long)a : 0ULL);
    c->x[0] = f ? a : 0;
}
static void lm_destroy(Ctx *c) { AcquireSRWLockExclusive(&g_fh_lock); FrameHeap *f = frame_heap(c->x[0]); if (f) memset(f, 0, sizeof *f); ReleaseSRWLockExclusive(&g_fh_lock); }
static void lm_alloc(Ctx *c) {                            /* AllocateFromFrameHeap(HeapHandle, size_t size, int alignment) -> void * */
    uint64_t size = c->x[1], p = 0;
    int al = (int)c->x[2];
    uint64_t a = (uint64_t)(al < 0 ? -al : al);
    if (a < 4) a = 4;
    AcquireSRWLockExclusive(&g_fh_lock);
    FrameHeap *f = frame_heap(c->x[0]);
    if (f) {
        if (al >= 0) { uint64_t q = (f->lo + a - 1) & ~(a - 1); if (q + size <= f->hi) { p = q; f->lo = q + size; } }
        else if (f->hi >= size) { uint64_t q = (f->hi - size) & ~(a - 1); if (q >= f->lo) { p = q; f->hi = q; } }
    }
    int zero = f && (f->opt & 1);
    ReleaseSRWLockExclusive(&g_fh_lock);
    if (!p) rt_warn("os", "AllocateFromFrameHeap(%llx, %#llx, %d) failed", (unsigned long long)c->x[0], (unsigned long long)size, al);
    else if (zero) memset((void *)(uintptr_t)p, 0, size);
    c->x[0] = p;
}

static uint64_t g_rng = 0x853c49e6748fea9bULL;          /* deterministic */
static void o_random(Ctx *c) {
    uint8_t *p = (uint8_t *)(uintptr_t)c->x[0];
    for (uint64_t i = 0; i < c->x[1]; i++) { g_rng = g_rng * 6364136223846793005ULL + 1442695040888963407ULL; p[i] = (uint8_t)(g_rng >> 56); }
}

/* nn::mem::StandardAllocator on the host heap (the region given to Initialize is not used) */
static void m_alloc(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)_aligned_malloc(c->x[1] ? c->x[1] : 1, 16); }
static void m_alloc_al(Ctx *c) { uint64_t al = c->x[2] < 16 ? 16 : c->x[2]; c->x[0] = (uint64_t)(uintptr_t)_aligned_malloc(c->x[1] ? c->x[1] : 1, al); }
static void m_free(Ctx *c) { _aligned_free((void *)(uintptr_t)c->x[1]); }
static void m_realloc(Ctx *c) { c->x[0] = (uint64_t)(uintptr_t)_aligned_realloc((void *)(uintptr_t)c->x[1], c->x[2] ? c->x[2] : 1, 16); }

static const ImportDef defs[] = {
    {"_ZN2nn2os13GetSystemTickEv", o_tick},
    {"_ZN2nn2os22GetSystemTickFrequencyEv", o_tickfreq},
    {"_ZN2nn2os17ConvertToTimeSpanENS0_4TickE", o_tick2span},
    {"_ZN2nn2os13ConvertToTickENS_8TimeSpanE", o_span2tick},
    {"_ZN2nn2os17SetMemoryHeapSizeEm", o_set_heap},
    {"_ZN2nn2os19AllocateMemoryBlockEPmm", o_alloc_block},
    {"_ZN2nn2os15FreeMemoryBlockEmm", o_free_block},
    {"_ZN2nn2os15QueryMemoryInfoEPNS0_10MemoryInfoE", o_query_mem},
    {"_ZN2nn2os14FlushDataCacheEPKvm", o_nop},
    {"_ZN2nn2os19GenerateRandomBytesEPvm", o_random},
    {"_ZN2nn4lmem15CreateFrameHeapEPvmi", lm_create}, {"_ZN2nn4lmem16DestroyFrameHeapEPNS0_6detail8HeapHeadE", lm_destroy},
    {"_ZN2nn4lmem21AllocateFromFrameHeapEPNS0_6detail8HeapHeadEmi", lm_alloc},
    {"_ZN2nn4util11ReferSymbolEPKv", o_nop},
    {"_ZN2nn3mem17StandardAllocatorC1Ev", o_nop},
    {"_ZN2nn3mem17StandardAllocatorC1EPvm", o_nop},
    {"_ZN2nn3mem17StandardAllocator10InitializeEPvm", o_nop},
    {"_ZN2nn3mem17StandardAllocator8FinalizeEv", o_nop},
    {"_ZN2nn3mem17StandardAllocator8AllocateEm", m_alloc},
    {"_ZN2nn3mem17StandardAllocator8AllocateEmm", m_alloc_al},
    {"_ZN2nn3mem17StandardAllocator4FreeEPv", m_free},
    {"_ZN2nn3mem17StandardAllocator10ReallocateEPvm", m_realloc},
};
void hle_os_register(void) { register_imports(defs, (int)(sizeof defs / sizeof defs[0])); }
