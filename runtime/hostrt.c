/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host runtime (game-agnostic): image loader + relocation, indirect-call dispatch, import dispatch with an
 * unimplemented tracker, traps and the crash report. Ported and trimmed from OpenSmash-Ultimate/ssbu-recomp
 * runtime/hostrt.c (GPL-3.0). The main layout comes from the ELF (program headers + dynamic section). */
#include <io.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <windows.h>
#include <psapi.h>
#include "runtime.h"
#include "hostrt.h"

MainLayout g_main;
RtConfig g_cfg;

/* ---------------------------------------------------------------- logging */
static FILE *g_summary, *g_implog;
static CRITICAL_SECTION g_log_lock;
#define MAX_CHAN 16
static struct { char name[16]; FILE *f; } g_chan[MAX_CHAN];
static int g_nchan;

static FILE *open_log(const char *name) {
    char p[MAX_PATH];
    snprintf(p, sizeof p, "%s\\%s", g_cfg.log_dir, name);
    FILE *f = fopen(p, "w");
    if (!f) { fprintf(stderr, "cannot write %s\n", p); exit(1); }
    return f;
}
static int g_log_sync = -1;
static DWORD WINAPI log_flusher(LPVOID p);
static FILE *chan_file(const char *chan) {
    for (int i = 0; i < g_nchan; i++) if (!strcmp(g_chan[i].name, chan)) return g_chan[i].f;
    if (g_nchan == MAX_CHAN) return g_summary;
    char n[32];
    snprintf(n, sizeof n, "%s.log", chan);
    strncpy(g_chan[g_nchan].name, chan, 15);
    FILE *nf = open_log(n);
    if (nf && nf != g_summary && !g_log_sync) setvbuf(nf, NULL, _IOFBF, 1 << 16);
    return g_chan[g_nchan++].f = nf;
}
/* 2026-11-28 (perf): a log line no longer flushes its file (every file the game opened, e.g. a sound bank mid-game, cost a
 * disk write on the game thread under this lock). A background thread flushes once a second; exits and crashes flush all
 * (report_and_exit). SPLAT_LOG_SYNC=1: flush every line, as before. */
static DWORD WINAPI log_flusher(LPVOID p) {
    (void)p;
    for (;;) {
        Sleep(1000);
        EnterCriticalSection(&g_log_lock);
        for (int i = 0; i < g_nchan; i++) if (g_chan[i].f) fflush(g_chan[i].f);
        LeaveCriticalSection(&g_log_lock);
    }
}
static void vlog(int warn, const char *chan, const char *fmt, va_list ap) {
    char line[1024];
    vsnprintf(line, sizeof line, fmt, ap);
    Ctx *c = current_ctx();
    EnterCriticalSection(&g_log_lock);
    if (g_log_sync < 0) { const char *e = getenv("SPLAT_LOG_SYNC"); g_log_sync = e && atoi(e); if (!g_log_sync) CloseHandle(CreateThread(NULL, 0, log_flusher, NULL, 0, NULL)); }
    FILE *f = chan_file(chan);
    if (c) fprintf(f, "[%llx] %s\n", (unsigned long long)c->fn, line); else fprintf(f, "%s\n", line);
    if (g_log_sync || warn) fflush(f);
    if (warn) {
        if (c) fprintf(g_summary, "%s: %s  (guest fn %llx, lr %llx)\n", chan, line, (unsigned long long)c->fn, (unsigned long long)c->x[30]);
        else fprintf(g_summary, "%s: %s\n", chan, line);
        fflush(g_summary);
        fprintf(stderr, "%s: %s\n", chan, line);
    }
    LeaveCriticalSection(&g_log_lock);
}
void rt_log(const char *chan, const char *fmt, ...) { va_list ap; va_start(ap, fmt); vlog(0, chan, fmt, ap); va_end(ap); }
void rt_warn(const char *chan, const char *fmt, ...) { va_list ap; va_start(ap, fmt); vlog(1, chan, fmt, ap); va_end(ap); }

static __declspec(thread) Ctx *t_ctx;
Ctx *current_ctx(void) { return t_ctx; }
void set_current_ctx(Ctx *c) { t_ctx = c; }

/* ---------------------------------------------------------------- function lookup */
static struct { uint64_t addr; void (*fn)(Ctx *); } *g_fn_hash;
static unsigned g_fn_mask;
static FnEntry *g_by_host;
static inline unsigned fn_hash(uint64_t a) { return (unsigned)(((a >> 2) * 0x9E3779B97F4A7C15ULL) >> 40); }
static void fn_hash_build(void) {
    unsigned size = 1024;
    while (size < (unsigned)fn_table_count * 2u) size <<= 1;
    g_fn_hash = calloc(size, sizeof *g_fn_hash);
    for (int i = 0; i < fn_table_count; i++) {
        unsigned h = fn_hash(fn_table[i].addr) & (size - 1);
        while (g_fn_hash[h].addr) h = (h + 1) & (size - 1);
        g_fn_hash[h].addr = fn_table[i].addr;
        g_fn_hash[h].fn = fn_table[i].fn;
    }
    g_fn_mask = size - 1;
}
static void (*lookup_guest(uint64_t addr))(Ctx *) {
    for (unsigned h = fn_hash(addr) & g_fn_mask;; h = (h + 1) & g_fn_mask) {
        if (g_fn_hash[h].addr == addr) return g_fn_hash[h].fn;
        if (!g_fn_hash[h].addr) return NULL;
    }
}
/* rt_replace_indirect(addr, fn): indirect calls to the guest function at addr run fn instead (a game's own fix-ups;
 * direct calls inside the recompiled code are not affected). Returns 0 when addr is not a known function. */
/* rt_hook_indirect: as rt_replace_indirect, but returns the function that ran before (the wrapper calls it); NULL = unknown.
 * rt_guest_fn: the lifted function at addr (to call a game function from host code), NULL = unknown. */
void (*rt_hook_indirect(uint64_t addr, void (*fn)(Ctx *)))(Ctx *) {
    void (*old)(Ctx *) = lookup_guest(addr);
    return old && rt_replace_indirect(addr, fn) ? old : NULL;
}
void (*rt_guest_fn(uint64_t addr))(Ctx *) { return lookup_guest(addr); }
/* rt_replace_direct(addr, fn) (2026-12-11): every call of the lifted function at addr runs fn instead, direct calls
 * from other lifted code included: its first bytes become "mov rax, fn; jmp rax". The original can no longer be called,
 * so fn must do all of its work. Call it at start-up, before game threads run. Returns 0 when addr is not a known function. */
/* rt_hook_direct(addr, fn) (2026-12-11): as rt_replace_direct, but returns a callable copy of the original (NULL when its
 * start is not a plain prologue: only push reg / push r8-r15 / sub rsp,imm are moved into the copy, until 12 bytes are
 * covered, then a jump to the rest of the original). For check modes that run the game's function and compare. */
void (*rt_hook_direct(uint64_t addr, void (*fn)(Ctx *)))(Ctx *) {
    void (*orig)(Ctx *) = lookup_guest(addr);
    if (!orig || !fn) return NULL;
    const uint8_t *p = (const uint8_t *)orig; int n = 0;
    while (n < 12) {
        if (p[n] >= 0x50 && p[n] <= 0x57) n += 1;
        else if (p[n] == 0x41 && p[n + 1] >= 0x50 && p[n + 1] <= 0x57) n += 2;
        else if (p[n] == 0x48 && p[n + 1] == 0x83 && p[n + 2] == 0xec) n += 4;
        else if (p[n] == 0x48 && p[n + 1] == 0x81 && p[n + 2] == 0xec) n += 7;
        else return NULL;
    }
    uint8_t *t = VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!t) return NULL;
    memcpy(t, p, (size_t)n);
    uint64_t back = (uint64_t)(uintptr_t)(p + n);
    t[n] = 0xFF; t[n + 1] = 0x25; memset(t + n + 2, 0, 4); memcpy(t + n + 6, &back, 8);      /* jmp [rip+0] -> back */
    FlushInstructionCache(GetCurrentProcess(), t, 64);
    if (!rt_replace_direct(addr, fn)) return NULL;
    return (void (*)(Ctx *))(void *)t;
}
int rt_replace_direct(uint64_t addr, void (*fn)(Ctx *)) {
    void (*orig)(Ctx *) = lookup_guest(addr);
    if (!orig || !fn) return 0;
    uint8_t code[12] = {0x48, 0xB8}; uint64_t imm = (uint64_t)(uintptr_t)fn;
    memcpy(code + 2, &imm, 8); code[10] = 0xFF; code[11] = 0xE0;
    DWORD old;
    if (!VirtualProtect((void *)orig, sizeof code, PAGE_EXECUTE_READWRITE, &old)) return 0;
    memcpy((void *)orig, code, sizeof code);
    VirtualProtect((void *)orig, sizeof code, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void *)orig, sizeof code);
    rt_replace_indirect(addr, fn);
    return 1;
}
int rt_replace_indirect(uint64_t addr, void (*fn)(Ctx *)) {
    for (unsigned h = fn_hash(addr) & g_fn_mask;; h = (h + 1) & g_fn_mask) {
        if (g_fn_hash[h].addr == addr) { g_fn_hash[h].fn = fn; return 1; }
        if (!g_fn_hash[h].addr) return 0;
    }
}
static int cmp_host(const void *a, const void *b) {
    uintptr_t x = (uintptr_t)((const FnEntry *)a)->fn, y = (uintptr_t)((const FnEntry *)b)->fn;
    return x < y ? -1 : x > y;
}
uint64_t guest_function_of(uint64_t rip) {
    if (rip < (uintptr_t)g_by_host[0].fn || rip > (uintptr_t)g_by_host[fn_table_count - 1].fn + 0x100000) return 0;   /* not lifted code (CRT, OS, host) */
    int lo = 0, hi = fn_table_count - 1, best = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if ((uintptr_t)g_by_host[mid].fn <= rip) { best = mid; lo = mid + 1; } else hi = mid - 1;
    }
    if (best < 0 || rip - (uintptr_t)g_by_host[best].fn > 0x400000) return 0;
    return g_by_host[best].addr;
}

/* ---------------------------------------------------------------- host functions handed to the guest */
typedef struct { char name[72]; ImportFn fn; volatile LONG64 calls; } HostFn;
#define MAX_HOSTFN 16384
static HostFn g_hostfn[MAX_HOSTFN];
static volatile LONG g_hostfn_count;
static __declspec(thread) HostFn *t_hostfn;            /* the host function running on this thread (NVN names for logs) */
const char *hostfn_current_name(void) { return t_hostfn ? t_hostfn->name : "?"; }
unsigned long long hostfn_current_calls(void) { return t_hostfn ? (unsigned long long)t_hostfn->calls : 0; }
static SRWLOCK g_hostfn_lock = SRWLOCK_INIT;
uint64_t hostfn_address(const char *name, ImportFn fn) {
    AcquireSRWLockExclusive(&g_hostfn_lock);
    int i;
    for (i = 0; i < g_hostfn_count; i++) if (g_hostfn[i].fn == fn && !strcmp(g_hostfn[i].name, name)) break;
    if (i == g_hostfn_count) {
        if (i == MAX_HOSTFN) { ReleaseSRWLockExclusive(&g_hostfn_lock); guest_trap("too many host functions", 0); }
        strncpy(g_hostfn[i].name, name, sizeof g_hostfn[i].name - 1);
        g_hostfn[i].fn = fn;
        g_hostfn_count = i + 1;
    }
    ReleaseSRWLockExclusive(&g_hostfn_lock);
    return HOSTFN_BASE + (uint64_t)i * 16;
}

/* ---------------------------------------------------------------- imports */
static ImportFn *g_handlers;
/* E087 (2026-12-23, crash after Hero level 14): host_import called through g_handlers[strcmp] and jumped to a non-canonical
 * address: something overwrote that heap array (a stray write into the host heap; writer unknown). The handlers are now
 * dispatched from g_hmaster, a VirtualAlloc'd table that is read-only except inside register_imports. g_handlers stays
 * where it was, with the same contents, as a TRIPWIRE: host_import compares its entry with the master's and, the first
 * times one differs, logs what was written (stdout "splat_impguard: E087") and repairs it, so play goes on. */
static ImportFn *g_hmaster;
static size_t g_hsize;
long long nvn_front_frame_next(void);
const char *rt_log_dir(void) { return g_cfg.log_dir && g_cfg.log_dir[0] ? g_cfg.log_dir : "logs/play"; }      /* the run's log folder (nvn: stagemiss.txt) */
static volatile LONG g_hguard_n;
static void import_guard_report(int sym, ImportFn bad) {
    LONG n = InterlockedIncrement(&g_hguard_n);
    if (n <= 8) {
        int lo = sym, hi = sym, total = 0;
        for (int i = 0; i < dyn_sym_count; i++) if (g_handlers[i] != g_hmaster[i]) { total++; if (i < lo) lo = i; if (i > hi) hi = i; }
        char line[600]; int k = snprintf(line, sizeof line, "splat_impguard: E087: import table entry %d (%s) at %p was overwritten with %016llx (frame %lld); %d entries differ (%d..%d); words around it:",
                                         sym, dyn_syms[sym].name, (void *)&g_handlers[sym], (unsigned long long)(uintptr_t)bad, (long long)nvn_front_frame_next(), total, lo, hi);
        for (int i = sym - 4; i <= sym + 4 && k < (int)sizeof line - 20; i++) if (i >= 0 && i < dyn_sym_count) k += snprintf(line + k, sizeof line - (size_t)k, " %016llx", (unsigned long long)(uintptr_t)g_handlers[i]);
        printf("%s\n", line); fflush(stdout);
        rt_warn("impguard", "%s", line);
        for (int i = 0; i < dyn_sym_count; i++) g_handlers[i] = g_hmaster[i];      /* repaired: the next change is reported again */
    }
}
static volatile LONG64 *g_import_calls;
static uint64_t *g_import_first_from;
#define RING 64
static struct { int sym; uint64_t from; } g_ring[RING];
static volatile LONG g_ring_pos;

void register_imports(const ImportDef *defs, int count) {
    static SRWLOCK lk = SRWLOCK_INIT;
    DWORD old;
    AcquireSRWLockExclusive(&lk);
    VirtualProtect(g_hmaster, g_hsize, PAGE_READWRITE, &old);
    for (int k = 0; k < count; k++) {
        int found = 0;
        for (int i = 0; i < dyn_sym_count; i++)
            if (!dyn_syms[i].defined && !strcmp(dyn_syms[i].name, defs[k].name)) { g_hmaster[i] = g_handlers[i] = defs[k].fn; found = 1; }
        if (!found) rt_log("rt", "handler for %s: main does not import it", defs[k].name);
    }
    VirtualProtect(g_hmaster, g_hsize, PAGE_READONLY, &old);
    ReleaseSRWLockExclusive(&lk);
}
/* Data imports (variables the SDK would export) resolve to a zeroed IMPORT_SLOT-byte placeholder; this returns it so a
 * handler can give the variable its value. NULL when the game does not import that name. */
static uint64_t *g_data_imp;                     /* load_sdk_data: sdk copies of data imports */
void *rt_import_data(const char *name) {
    for (int i = 0; i < dyn_sym_count; i++)
        if (!dyn_syms[i].defined && !strcmp(dyn_syms[i].name, name)) return (void *)(uintptr_t)(g_data_imp && g_data_imp[i] ? g_data_imp[i] : IMPORT_BASE + (uint64_t)i * IMPORT_SLOT);
    return NULL;
}
uint64_t main_export(const char *name) {
    for (int i = 0; i < dyn_sym_count; i++)
        if (dyn_syms[i].defined && !strcmp(dyn_syms[i].name, name)) return GUEST_BASE + dyn_syms[i].value;
    return 0;
}

static uint64_t g_probe_lr[4] = {~0ULL, ~0ULL, ~0ULL, ~0ULL}; static void (*g_probe_fn[4])(Ctx *c); static int g_probe_n;
void rt_set_import_probe(uint64_t lr, void (*fn)(Ctx *c)) { if (g_probe_n < 4) { g_probe_fn[g_probe_n] = fn; g_probe_lr[g_probe_n++] = lr; } }
void host_import(Ctx *c, int sym) {
    for (int pi = 0; pi < g_probe_n; pi++) if (c->x[30] == g_probe_lr[pi]) g_probe_fn[pi](c);
    uint64_t from = c->x[30] - 4;
    LONG64 n = InterlockedIncrement64(&g_import_calls[sym]);
    LONG p = InterlockedIncrement(&g_ring_pos) % RING;
    g_ring[p].sym = sym; g_ring[p].from = from;
    ImportFn fn = g_hmaster[sym];
    if (g_handlers[sym] != fn) import_guard_report(sym, g_handlers[sym]);      /* E087 tripwire */
    if (n == 1) {
        g_import_first_from[sym] = from;
        EnterCriticalSection(&g_log_lock);
        fprintf(g_implog, "%s %s  x0=%llx x1=%llx x2=%llx  from=%llx\n", fn ? "call" : "STUB", dyn_syms[sym].name,
                (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)from);
        fflush(g_implog);
        LeaveCriticalSection(&g_log_lock);
    }
    const char *saved_name = c->in_import;
    uint64_t saved_from = c->import_from;
    c->in_import = dyn_syms[sym].name;
    c->import_from = from;
    if (fn) fn(c);
    else {
        if (n == 1) rt_warn("import", "no handler: %s (from %llx)", dyn_syms[sym].name, (unsigned long long)from);
        if (g_cfg.strict) { guest_trap("call to an import without a handler (strict mode)", from); }
        c->x[0] = 0;
    }
    c->in_import = saved_name;
    c->import_from = saved_from;
}

/* ---------------------------------------------------------------- dispatch */
/* Diagnostic: SPLAT_TRACE_LR=<hex guest address> logs (rt.log) the first 400 indirect calls whose return address is that
 * value: target, x0..x2 before, x0 after. Costs one compare per indirect call when unset. */
static uint64_t g_trace_lr = ~0ULL;
static volatile LONG g_trace_n;
static int g_trace_reg = -1; static uint64_t g_trace_off;
static uint64_t g_trace_probe;                              /* SPLAT_TRACE_PROBE=<guest fn>: log fn(guest sp) at each traced call */   /* SPLAT_TRACE_MEM=xN+off: also log the u64 at xN+off (before the call) */
static int readable(uint64_t a) {
    MEMORY_BASIC_INFORMATION mi;
    return a && VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi) && mi.State == MEM_COMMIT &&
           !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && a + 8 <= (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize;
}
/* Diagnostic: rt_set_call_probe(lr, fn): fn(c, target) runs before every indirect call whose return address is lr
 * (up to 32 probes; one compare per indirect call when none is set) */
static uint64_t g_cp_lr[32]; static void (*g_cp_fn[32])(Ctx *, uint64_t); static int g_cp_n;
void rt_set_call_probe(uint64_t lr, void (*fn)(Ctx *, uint64_t)) { if (g_cp_n < 32) { g_cp_lr[g_cp_n] = lr; g_cp_fn[g_cp_n++] = fn; } else { printf("rt_set_call_probe: table full (32), LR %llx not probed\n", (unsigned long long)lr); fflush(stdout); } }
void call_indirect(Ctx *c, uint64_t addr) {
    if (addr - GUEST_BASE < g_main.image_size) {
        void (*fn)(Ctx *) = lookup_guest(addr);
        if (!fn) guest_trap("indirect call to an address that is not a known function", addr);
        for (int i = 0; i < g_cp_n; i++) if (c->x[30] == g_cp_lr[i]) g_cp_fn[i](c, addr);
        {   /* Diagnostic: SPLAT_ICALL_NEW=<s>: learn every (target, caller) pair of indirect calls for <s> seconds, then print
             * each pair seen for the first time after that (time, target, lr, call chain; at most 400) - what a new
             * input or event starts (e.g. with SPLAT_AUTOPRESS_AFTER) */
            static int in_on = -1; static uint64_t in_t0, in_learn; static uint64_t *in_tab; static CRITICAL_SECTION in_cs; static int in_printed;
            if (in_on < 0) { const char *e = getenv("SPLAT_ICALL_NEW"); in_on = e ? 1 : 0;
                if (in_on) { in_learn = (uint64_t)atoi(e) * 1000; in_t0 = GetTickCount64(); in_tab = calloc((size_t)1 << 20, 16); InitializeCriticalSection(&in_cs); } }
            if (in_on && in_printed < 400) {
                uint64_t lr = c->x[30], h = (addr * 0x9E3779B97F4A7C15ULL ^ lr * 0xC2B2AE3D27D4EB4FULL) >> 44; int isnew = 0;
                EnterCriticalSection(&in_cs);
                for (;; h = (h + 1) & ((1 << 20) - 1)) {
                    if (in_tab[2 * h] == addr && in_tab[2 * h + 1] == lr) break;
                    if (!in_tab[2 * h]) { in_tab[2 * h] = addr; in_tab[2 * h + 1] = lr; isnew = 1; break; }
                }
                LeaveCriticalSection(&in_cs);
                uint64_t t = GetTickCount64() - in_t0;
                if (isnew && t >= in_learn) {
                    in_printed++;
                    printf("icall-new %llu ms: %llx lr %llx x0 %llx chain", (unsigned long long)t, (unsigned long long)addr, (unsigned long long)lr, (unsigned long long)c->x[0]);
                    uint64_t fp = c->x[29];
                    for (int k = 0; k < 10 && fp && readable(fp) && readable(fp + 8); k++) { printf(" %llx", (unsigned long long)rd64(fp + 8)); fp = rd64(fp); }
                    printf("\n"); fflush(stdout);
                }
            }
        }
        {   /* Diagnostic: SPLAT_TARGETPROBE=<hex addr>: the guest call chain (frame records) of the first 4 indirect calls to it */
            static uint64_t tp = 1; static volatile LONG tpn;
            if (tp == 1) { const char *e = getenv("SPLAT_TARGETPROBE"); tp = e ? strtoull(e, NULL, 16) : 0; }
            LONG tpk = tp && addr == tp ? InterlockedIncrement(&tpn) : 0;
            if (tpk && (tpk <= 4 || tpk % 500 == 0)) {
                printf("target-probe %llx (call %ld): x0 %llx x1 %llx lr %llx chain", (unsigned long long)addr, (long)tpk, (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[30]);
                uint64_t fp = c->x[29];
                for (int k = 0; k < 16 && fp && readable(fp) && readable(fp + 8); k++) { printf(" %llx", (unsigned long long)rd64(fp + 8)); fp = rd64(fp); }
                const char *de = getenv("SPLAT_TARGETPROBE_DEREF");      /* <hex off>: also the 16 words at [x0 + off] */
                if (de) { uint64_t o = rd64(c->x[0] + strtoull(de, NULL, 16)); printf(" | [x0+%s] = %llx:", de, (unsigned long long)o);
                    for (int k = 0; k < 16 && readable(o + 8 * k); k++) printf(" %llx", (unsigned long long)rd64(o + 8 * k)); }
                printf("\n"); fflush(stdout);
            }
            /* SPLAT_TARGETPROBE_WATCH=<hex off>,<hex len>,<call #>: at that call, watch [x0 + off] (a pointer) for len bytes
             * (with SPLAT_WATCH_READ=1 / SPLAT_WATCH_MASK: who reads what the target writes there) */
            static int tw_n = -2; static unsigned tw_off, tw_len;
            if (tw_n == -2) { const char *e = getenv("SPLAT_TARGETPROBE_WATCH"); tw_n = -1; if (e && sscanf(e, "%x,%x,%d", &tw_off, &tw_len, &tw_n) < 3) tw_n = -1; }
            if (tpk && tpk == tw_n && readable(c->x[0] + tw_off)) {
                uint64_t w = rd64(c->x[0] + tw_off);
                printf("target-probe watch: [x0 %llx + %x] = %llx, %x bytes\n", (unsigned long long)c->x[0], tw_off, (unsigned long long)w, tw_len); fflush(stdout);
                rt_watch_arm(w, tw_len, 200);
            }
        }
        if (c->x[30] == g_trace_lr && InterlockedIncrement(&g_trace_n) <= 400) {
            uint64_t a0 = c->x[0], a1 = c->x[1], a2 = c->x[2], m = 0, ma = g_trace_reg >= 0 ? c->x[g_trace_reg] + g_trace_off : 0;
            if (g_trace_reg >= 0 && readable(ma)) m = rd64(ma);
            if (g_trace_probe) {
                uint64_t save[32]; memcpy(save, c->x, sizeof save);
                uint64_t sp = c->x[31];
                c->x[0] = sp; call_guest(c, g_trace_probe);
                uint64_t pr = c->x[0];
                memcpy(c->x, save, sizeof save);
                rt_log("rt", "trace probe %llx(sp %llx) -> %llx", (unsigned long long)g_trace_probe, (unsigned long long)sp, (unsigned long long)pr);
                static volatile LONG once;
                if (getenv("SPLAT_TRACE_HEAPS") && !InterlockedExchange(&once, 1)) {
                    /* the walk of Splatoon 2's 0x7101aa7e60 (sead heap containment): root = [[0x7102cfe000 + 0xe08]],
                     * heap h: start [[h+224]+80], size s32 [h+136]; first [root+128], then the list at root+40 (next at +8, heap at +16) */
                    uint64_t root = rd64(rd64(0x7102cfe000ULL + 3592));
                    uint64_t h = root ? rd64(root + 128) : 0;
                    if (h) rt_log("rt", "heap first %llx: start %llx size %d", (unsigned long long)h, (unsigned long long)rd64(rd64(h + 224) + 80), (int32_t)rd32(h + 136));
                    for (uint64_t it = root ? rd64(root + 48) : 0; it && it != root + 40; it = rd64(it + 8)) {
                        uint64_t hh = rd64(it + 16);
                        rt_log("rt", "heap %llx: start %llx size %d (%#x)", (unsigned long long)hh, (unsigned long long)rd64(rd64(hh + 224) + 80), (int32_t)rd32(hh + 136), rd32(hh + 136));
                    }
                }
            }
            fn(c);
            rt_log("rt", "trace lr %llx: call %llx(%llx, %llx, %llx) -> %llx mem %016llx", (unsigned long long)g_trace_lr, (unsigned long long)addr,
                   (unsigned long long)a0, (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)c->x[0], (unsigned long long)m);
            return;
        }
        fn(c);
        return;
    }
    if (addr >= IMPORT_BASE && addr < IMPORT_BASE + (uint64_t)dyn_sym_count * IMPORT_SLOT && (addr & (IMPORT_SLOT - 1)) == 0) {
        host_import(c, (int)((addr - IMPORT_BASE) / IMPORT_SLOT));
        return;
    }
    if (addr >= HOSTFN_BASE && addr < HOSTFN_BASE + (uint64_t)g_hostfn_count * 16) {
        HostFn *h = &g_hostfn[(addr - HOSTFN_BASE) / 16];
        for (int i = 0; i < g_cp_n; i++) if (c->x[30] == g_cp_lr[i]) g_cp_fn[i](c, addr);      /* probes also before host functions (E026: NVN pointers) */
        InterlockedIncrement64(&h->calls);
        const char *saved = c->in_import;
        HostFn *saved_h = t_hostfn;
        c->in_import = h->name; t_hostfn = h;
        h->fn(c);
        c->in_import = saved; t_hostfn = saved_h;
        return;
    }
    guest_trap("indirect call outside every known module", addr);
}
void call_guest(Ctx *c, uint64_t addr) {
    Ctx *saved = t_ctx;
    t_ctx = c;
    call_indirect(c, addr);
    t_ctx = saved;
}

/* ---------------------------------------------------------------- reports */
static int cmp_calls(const void *a, const void *b) {
    LONG64 x = g_import_calls[*(const int *)a], y = g_import_calls[*(const int *)b];
    return x < y ? 1 : x > y ? -1 : 0;
}
static void write_import_reports(void) {
    int *idx = malloc(sizeof(int) * (size_t)dyn_sym_count), n = 0;
    for (int i = 0; i < dyn_sym_count; i++) if (g_import_calls[i]) idx[n++] = i;
    qsort(idx, (size_t)n, sizeof(int), cmp_calls);
    FILE *u = open_log("unimplemented.txt"), *a = open_log("import_counts.txt");
    int unimpl = 0;
    for (int k = 0; k < n; k++) {
        int i = idx[k];
        fprintf(a, "%12lld %s %s\n", (long long)g_import_calls[i], g_handlers[i] ? "    " : "STUB", dyn_syms[i].name);
        if (!g_handlers[i]) { fprintf(u, "%12lld %s  (first from %llx)\n", (long long)g_import_calls[i], dyn_syms[i].name, (unsigned long long)g_import_first_from[i]); unimpl++; }
    }
    fclose(u); fclose(a);
    fprintf(g_summary, "imports called: %d distinct, %d without a handler (unimplemented.txt)\n", n, unimpl);
    printf("imports called: %d distinct, %d without a handler\n", n, unimpl);
    free(idx);
}
static void (*g_exit_fns[8])(const char *);
static int g_nexit;
void rt_at_exit(void (*fn)(const char *)) { if (g_nexit < 8) g_exit_fns[g_nexit++] = fn; }
static void out_drain(void);
void report_and_exit(int code) {
    static volatile LONG once;
    if (InterlockedExchange(&once, 1)) ExitProcess((UINT)code);
    write_import_reports();
    for (int i = 0; i < g_nexit; i++) g_exit_fns[i](g_cfg.log_dir);
    fprintf(g_summary, "exit code %d\n", code);
    fflush(NULL);
    out_drain();                                      /* stdout pipe (rt_stdout_async): write what is still in it */
    ExitProcess((UINT)code);
}
/* 2026-11-28: the guest's call chain from its frame pointers (x29 -> [fp] previous fp, [fp+8] return address), for
 * debug logs ("lr 7101... <- 7101..."). The current thread's context; stops at 16 frames or a bad pointer. */
int rt_guest_backtrace(char *buf, size_t n) {
    Ctx *c = t_ctx; size_t o = 0; int k = 0;
    if (!c || !n) return 0;
    buf[0] = 0;
    o += (size_t)snprintf(buf + o, n - o, "lr %llx", (unsigned long long)c->x[30]);
    uint64_t fp = c->x[29];
    for (; k < 16 && fp && !(fp & 7) && o < n - 24; k++) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)(uintptr_t)fp, &mi, sizeof mi) || mi.State != MEM_COMMIT) break;
        uint64_t lr = *(uint64_t *)(uintptr_t)(fp + 8), nfp = *(uint64_t *)(uintptr_t)fp;
        if (!lr) break;
        o += (size_t)snprintf(buf + o, n - o, " <- %llx", (unsigned long long)lr);
        if (nfp <= fp) break;
        fp = nfp;
    }
    return k;
}
/* 2026-11-29 (save freeze): is return address `ret` in the guest's call chain (lr + up to `depth` frames)? For hot paths: one
 * VirtualQuery for the stack region instead of one per frame (rt_guest_backtrace's 16 per call made each in-game save ~4 s). */
int rt_guest_called_from(uint64_t ret, int depth) {
    Ctx *c = t_ctx;
    if (!c) return 0;
    if (c->x[30] == ret) return 1;
    uint64_t fp = c->x[29];
    MEMORY_BASIC_INFORMATION mi;
    if (!fp || (fp & 7) || !VirtualQuery((void *)(uintptr_t)fp, &mi, sizeof mi) || mi.State != MEM_COMMIT) return 0;
    uint64_t lo = (uint64_t)(uintptr_t)mi.BaseAddress, hi = lo + mi.RegionSize;
    for (int k = 0; k < depth && fp >= lo && fp + 16 <= hi && !(fp & 7); k++) {
        uint64_t lr = *(uint64_t *)(uintptr_t)(fp + 8), nfp = *(uint64_t *)(uintptr_t)fp;
        if (lr == ret) return 1;
        if (!lr || nfp <= fp) break;
        fp = nfp;
    }
    return 0;
}
static void write_crash(const char *what, uint64_t addr, const CONTEXT *hc) {
    FILE *f = open_log("crash.txt");
    Ctx *c = t_ctx;
    fprintf(f, "%s (0x%llx)\n", what, (unsigned long long)addr);
    if (hc) {
        uint64_t g = guest_function_of(hc->Rip);
        if (g) fprintf(f, "host rip %llx is in lifted function %llx\n", (unsigned long long)hc->Rip, (unsigned long long)g);
        HMODULE mod = NULL;                                 /* for llvm-objdump: the rip as an offset inside its module image */
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)hc->Rip, &mod) && mod) {
            char mn[MAX_PATH] = ""; GetModuleFileNameA(mod, mn, sizeof mn);
            fprintf(f, "rip rva %llx in %s\n", (unsigned long long)(hc->Rip - (uintptr_t)mod), mn);
            /* the fault may be in a small shared helper (rd32 ...): host stack words that point into the same module are
             * candidate return addresses into the real caller */
            fprintf(f, "host stack code pointers (rva: lifted function):");
            const uint64_t *sp = (const uint64_t *)(uintptr_t)hc->Rsp;
            MODULEINFO mi; int shown = 0;
            if (GetModuleInformation(GetCurrentProcess(), mod, &mi, sizeof mi))
                for (int i = 0; i < 64 && shown < 8; i++)
                    if (sp[i] >= (uintptr_t)mod && sp[i] < (uintptr_t)mod + mi.SizeOfImage) {
                        fprintf(f, " %llx:%llx", (unsigned long long)(sp[i] - (uintptr_t)mod), (unsigned long long)guest_function_of(sp[i]));
                        shown++;
                    }
            fprintf(f, "\n");
        }
        if (!g) fprintf(f, "host rip %llx is outside the lifted code (CRT/OS/host: an inline memory access or an import handler)\n", (unsigned long long)hc->Rip);
        fprintf(f, "host regs: rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx rbp=%llx rsp=%llx\n           r8=%llx r9=%llx r10=%llx r11=%llx r12=%llx r13=%llx r14=%llx r15=%llx\n",      /* E087: the bad call target was in r12 and not shown */
                (unsigned long long)hc->Rax, (unsigned long long)hc->Rbx, (unsigned long long)hc->Rcx, (unsigned long long)hc->Rdx, (unsigned long long)hc->Rsi, (unsigned long long)hc->Rdi, (unsigned long long)hc->Rbp, (unsigned long long)hc->Rsp,
                (unsigned long long)hc->R8, (unsigned long long)hc->R9, (unsigned long long)hc->R10, (unsigned long long)hc->R11, (unsigned long long)hc->R12, (unsigned long long)hc->R13, (unsigned long long)hc->R14, (unsigned long long)hc->R15);
        fflush(f);
    }
    /* SPLAT_PEEK=addr,off1,off2,...:len (hex addr): p = addr; for each off: p = [p] + off; dump len bytes at p.
     * The same chain as tools/15_gdb_probe.py --chain, for comparing a structure with the Ryujinx run. */
    const char *pk = getenv("SPLAT_PEEK");
    if (pk) {
        char *e; uint64_t p = strtoull(pk, &e, 16);
        while (*e == ',') { uint64_t off = strtoull(e + 1, &e, 0); p = (readable(p) ? rd64(p) : 0) + off; fprintf(f, "peek -> %llx\n", (unsigned long long)p); }
        size_t n = *e == ':' ? (size_t)strtoull(e + 1, NULL, 0) : 0x20;
        fprintf(f, "peek %llx:", (unsigned long long)p);
        for (size_t i = 0; i < n && readable(p + (i & ~7u)); i++) fprintf(f, " %02x", rd8(p + i));
        fprintf(f, "\n");
    }
    if (c) {
        fprintf(f, "last guest function ENTERED: %llx (may have returned already: the live caller contains lr)\nin import: %s (called from %llx)\n", (unsigned long long)c->fn,
                c->in_import ? c->in_import : "-", (unsigned long long)c->import_from);
        for (int i = 0; i < 32; i++) fprintf(f, "%s%2d=%016llx%s", i == 31 ? "sp" : " x", i, (unsigned long long)c->x[i], i % 4 == 3 ? "\n" : "  ");
        fprintf(f, "NZCV=%u%u%u%u\n", c->N, c->Z, c->C, c->V);
    }
    os_dump_threads(f);
    os_dump_regs(f);
    fprintf(f, "last %d import calls (newest last):\n", RING);
    for (int k = 1; k <= RING; k++) {
        int p = (int)((g_ring_pos + k) % RING);
        if (g_ring[p].from) fprintf(f, "  %llx  %s\n", (unsigned long long)g_ring[p].from, dyn_syms[g_ring[p].sym].name);
    }
    fclose(f);
    fprintf(g_summary, "CRASH: %s (0x%llx), guest fn %llx (crash.txt)\n", what, (unsigned long long)addr, c ? (unsigned long long)c->fn : 0ULL);
    fprintf(stderr, "CRASH: %s (0x%llx), guest fn %llx (crash.txt)\n", what, (unsigned long long)addr, c ? (unsigned long long)c->fn : 0ULL);
}
/* Watchdog report for a run that neither crashes nor exits: three thread samples one second apart (a thread whose
 * entry changes between samples is busy; one stuck on the same import is waiting), then the import ring. */
void rt_write_hang(void) {
    FILE *f = open_log("hang.txt");
    for (int s = 0; s < 3; s++) { fprintf(f, "-- sample %d\n", s + 1); os_dump_threads(f); fflush(f); if (s < 2) Sleep(1000); }
    os_dump_regs(f);
    fprintf(f, "last %d import calls (newest last):\n", RING);
    for (int k = 1; k <= RING; k++) {
        int p = (int)((g_ring_pos + k) % RING);
        if (g_ring[p].from) fprintf(f, "  %llx  %s\n", (unsigned long long)g_ring[p].from, dyn_syms[g_ring[p].sym].name);
    }
    fclose(f);
    fprintf(g_summary, "WATCHDOG: no exit before the deadline (hang.txt)\n");
    printf("WATCHDOG: no exit before the deadline (hang.txt)\n");
}
void guest_trap(const char *what, uint64_t addr) { write_crash(what, addr, NULL); report_and_exit(2); }
void guest_unimpl(uint64_t pc, uint32_t insn, const char *what) {
    char m[128];
    snprintf(m, sizeof m, "unimplemented instruction %08x (%s)", insn, what);
    write_crash(m, pc, NULL);
    report_and_exit(3);
}
void guest_svc(Ctx *c, uint32_t number) { (void)c; guest_trap("svc in main (main has none; expected only in sdk)", number); }
void stx_diag(Ctx *c, uint64_t a, uint64_t expected, uint64_t seen, uint64_t v, int bits) {
    (void)expected; (void)seen; (void)v;
    if (++c->ex_fail == 1000000) rt_warn("cpu", "STXR%d at %llx failed 1,000,000 times in a row", bits, (unsigned long long)a);
}
static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep) {
    char m[96];
    const EXCEPTION_RECORD *r = ep->ExceptionRecord;
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION)
        snprintf(m, sizeof m, "access violation (%s) at", r->ExceptionInformation[0] == 1 ? "write" : r->ExceptionInformation[0] == 8 ? "execute" : "read");
    else snprintf(m, sizeof m, "exception %08lx at", (unsigned long)r->ExceptionCode);
    write_crash(m, r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ? (uint64_t)r->ExceptionInformation[1] : (uint64_t)(uintptr_t)r->ExceptionAddress, ep->ContextRecord);
    report_and_exit(4);
    return EXCEPTION_EXECUTE_HANDLER;
}

/* ---------------------------------------------------------------- loader */
/* Data imports from the sdk module: an undefined OBJECT symbol of main named nn::... that the sdk ELF (RtConfig.sdk_elf)
 * defines with a size gets a copy of the sdk's initial bytes (constant tables such as nn::util's SinCosSampleTable and
 * FloatPi; with a zeroed placeholder every rotation came out as sin = cos = 0). Only nn:: names: those are plain
 * constants (no pointers to relocate). g_data_imp[sym] = the copy's address, 0 = the usual placeholder. */
static void load_sdk_data(void) {
    if (!g_cfg.sdk_elf) return;
    FILE *f = fopen(g_cfg.sdk_elf, "rb");
    if (!f) { rt_warn("rt", "sdk data imports: cannot open %s (nn:: data imports stay zero)", g_cfg.sdk_elf); return; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc((size_t)n);
    if (!d || fread(d, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(d); return; }
    fclose(f);
    uint64_t shoff, phoff; uint16_t shes, shn, phn;
    memcpy(&phoff, d + 0x20, 8); memcpy(&shoff, d + 0x28, 8); memcpy(&phn, d + 0x38, 2); memcpy(&shes, d + 0x3a, 2); memcpy(&shn, d + 0x3c, 2);
    uint64_t sym_off = 0, sym_size = 0, str_off = 0;
    for (int i = 0; i < shn; i++) {
        const uint8_t *s = d + shoff + (uint64_t)i * shes; uint32_t type, link; memcpy(&type, s + 4, 4);
        if (type != 11) continue;                                   /* SHT_DYNSYM */
        memcpy(&sym_off, s + 0x18, 8); memcpy(&sym_size, s + 0x20, 8); memcpy(&link, s + 0x28, 4);
        memcpy(&str_off, d + shoff + (uint64_t)link * shes + 0x18, 8);
    }
    if (!sym_off) { rt_warn("rt", "sdk data imports: %s has no .dynsym", g_cfg.sdk_elf); free(d); return; }
    g_data_imp = calloc((size_t)dyn_sym_count, sizeof *g_data_imp);
    uint8_t *pool = VirtualAlloc(NULL, 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    size_t used = 0; int got = 0;
    for (uint64_t k = 0; k < sym_size / 24; k++) {
        const uint8_t *e = d + sym_off + k * 24; uint32_t nm; uint16_t sec; uint64_t val, sz;
        memcpy(&nm, e, 4); memcpy(&sec, e + 6, 2); memcpy(&val, e + 8, 8); memcpy(&sz, e + 16, 8);
        const char *name = (const char *)d + str_off + nm;
        if ((e[4] & 15) != 1 || !sec || !sz || strncmp(name, "_ZN2nn", 6)) continue;      /* defined OBJECT, nn:: */
        int i;
        for (i = 0; i < dyn_sym_count; i++) if (!dyn_syms[i].defined && !strcmp(dyn_syms[i].name, name)) break;
        if (i == dyn_sym_count) continue;
        uint64_t fo = 0;                                            /* vaddr -> file offset through the PT_LOADs */
        for (int p = 0; p < phn; p++) {
            const uint8_t *ph = d + phoff + (uint64_t)p * 56; uint32_t pt; uint64_t off, va, fsz;
            memcpy(&pt, ph, 4); memcpy(&off, ph + 8, 8); memcpy(&va, ph + 16, 8); memcpy(&fsz, ph + 32, 8);
            if (pt == 1 && val >= va && val + sz <= va + fsz) fo = off + (val - va);
        }
        if (!fo || used + ((sz + 15) & ~15ULL) > (1 << 20)) { rt_warn("rt", "sdk data import %s: not in a loaded segment of the sdk", name); continue; }
        memcpy(pool + used, d + fo, (size_t)sz);
        g_data_imp[i] = (uint64_t)(uintptr_t)(pool + used); used += (sz + 15) & ~15ULL; got++;
        rt_log("rt", "sdk data import %s: %llu bytes from sdk +%#llx", name, (unsigned long long)sz, (unsigned long long)val);
    }
    printf("sdk data imports: %d nn:: objects copied from %s (%zu bytes)\n", got, g_cfg.sdk_elf, used);
    free(d);
}
static void load_image(void) {
    FILE *f = fopen(g_cfg.elf, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", g_cfg.elf); exit(1); }
    uint8_t eh[64];
    if (fread(eh, 1, 64, f) != 64 || memcmp(eh, "\x7f" "ELF", 4)) { fprintf(stderr, "%s is not an ELF file\n", g_cfg.elf); exit(1); }
    uint64_t phoff, load[8][4], dyn = 0;      /* offset, vaddr, filesz, memsz */
    uint16_t phnum;
    int n = 0;
    memcpy(&phoff, eh + 0x20, 8); memcpy(&phnum, eh + 0x38, 2);
    for (int i = 0; i < phnum; i++) {
        uint8_t ph[56]; uint32_t type;
        fseek(f, (long)(phoff + (uint64_t)i * 56), SEEK_SET);
        if (fread(ph, 1, 56, f) != 56) break;
        memcpy(&type, ph, 4);
        if (type == 1 && n < 8) { memcpy(&load[n][0], ph + 8, 8); memcpy(&load[n][1], ph + 16, 8); memcpy(&load[n][2], ph + 32, 8); memcpy(&load[n][3], ph + 40, 8); n++; }
        if (type == 2) memcpy(&dyn, ph + 16, 8);
    }
    if (n != 3 || !dyn) { fprintf(stderr, "%s: %d PT_LOAD segments and %s dynamic section (3 + 1 expected)\n", g_cfg.elf, n, dyn ? "a" : "no"); exit(1); }
    g_main.text_size = load[0][2]; g_main.ro_start = load[1][1]; g_main.data_start = load[2][1];
    g_main.image_size = (load[2][1] + load[2][3] + 0xffff) & ~0xffffULL;
    void *mem = VirtualAlloc((void *)GUEST_BASE, g_main.image_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (mem != (void *)GUEST_BASE) { fprintf(stderr, "cannot map the guest image at 0x%llx (error %lu)\n", GUEST_BASE, GetLastError()); exit(1); }
    for (int i = 0; i < n; i++) {
        fseek(f, (long)load[i][0], SEEK_SET);
        if (fread((void *)(uintptr_t)(GUEST_BASE + load[i][1]), 1, load[i][2], f) != load[i][2]) { fprintf(stderr, "short read on segment %d\n", i); exit(1); }
    }
    fclose(f);
    for (uint64_t d = GUEST_BASE + dyn;; d += 16) {
        int64_t tag = (int64_t)rd64(d); uint64_t v = rd64(d + 8);
        if (tag == 0) break;
        if (tag == 7) g_main.rela = v; else if (tag == 8) g_main.relasz = v; else if (tag == 23) g_main.jmprel = v; else if (tag == 2) g_main.pltrelsz = v;
        else if (tag == 6) g_main.symtab = v; else if (tag == 5) g_main.strtab = v; else if (tag == 25) g_main.init_array = v; else if (tag == 27) g_main.init_arraysz = v;
    }
    void *imp = VirtualAlloc((void *)IMPORT_BASE, (SIZE_T)dyn_sym_count * IMPORT_SLOT, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (imp != (void *)IMPORT_BASE) { fprintf(stderr, "cannot map the import area\n"); exit(1); }
    load_sdk_data();

    unsigned long long rel = 0, own = 0, ext = 0, weak = 0, other = 0;
    const uint64_t tabs[2][2] = {{g_main.rela, g_main.relasz}, {g_main.jmprel, g_main.pltrelsz}};
    for (int t = 0; t < 2; t++)
        for (uint64_t i = 0; i < tabs[t][1] / 24; i++) {
            uint64_t e = GUEST_BASE + tabs[t][0] + i * 24, off = rd64(e), info = rd64(e + 8);
            int64_t add = (int64_t)rd64(e + 16);
            uint32_t type = (uint32_t)info, sym = (uint32_t)(info >> 32);
            if (type == 0x403) { wr64(GUEST_BASE + off, GUEST_BASE + (uint64_t)add); rel++; }          /* RELATIVE */
            else if (type == 0x101 || type == 0x401 || type == 0x402) {                                 /* ABS64, GLOB_DAT, JUMP_SLOT */
                uint64_t s;
                if ((int)sym < dyn_sym_count && dyn_syms[sym].defined) { s = GUEST_BASE + dyn_syms[sym].value; own++; }
                else if ((rd8(GUEST_BASE + g_main.symtab + (uint64_t)sym * 24 + 4) >> 4) == 2) { s = 0; weak++; }  /* undefined weak: null */
                else if (g_data_imp && (int)sym < dyn_sym_count && g_data_imp[sym]) { s = g_data_imp[sym]; ext++; }   /* sdk constant */
                else { s = IMPORT_BASE + (uint64_t)sym * IMPORT_SLOT; ext++; }
                wr64(GUEST_BASE + off, s + (type == 0x101 ? (uint64_t)add : 0));
            } else other++;
        }
    DWORD old;
    if (!VirtualProtect((void *)GUEST_BASE, g_main.data_start, PAGE_READONLY, &old)) { fprintf(stderr, "cannot protect text/rodata\n"); exit(1); }
    rt_log("rt", "image %#llx bytes at %#llx: text %#llx, rodata %#llx, data %#llx; RELA %#llx/%#llx JMPREL %#llx/%#llx INIT_ARRAY %#llx/%#llx",
           (unsigned long long)g_main.image_size, GUEST_BASE, (unsigned long long)g_main.text_size, (unsigned long long)g_main.ro_start,
           (unsigned long long)g_main.data_start, (unsigned long long)g_main.rela, (unsigned long long)g_main.relasz,
           (unsigned long long)g_main.jmprel, (unsigned long long)g_main.pltrelsz, (unsigned long long)g_main.init_array, (unsigned long long)g_main.init_arraysz);
    printf("image mapped: %llu relative, %llu own-symbol, %llu import, %llu weak-null, %llu unhandled relocations\n", rel, own, ext, weak, other);
    if (other) rt_warn("rt", "%llu relocations of an unhandled type", other);
}

/* Diagnostic write watchpoint (rt_watch_arm): the pages holding [addr, addr+len) become read-only; a write into the
 * range is logged (rt.log, channel "watch": guest function of the writing host code, guest functions found on the host
 * stack, the u32/float now at the written word), then single-stepped and the pages protected again, up to `hits` logs.
 * Writes elsewhere on those pages are let through the same way, unlogged. Other threads may slip past while a write
 * steps (diagnostic only). */
static volatile uint64_t g_w_lo, g_w_hi, g_w_plo, g_w_phi;
static volatile LONG g_w_left;
static __declspec(thread) uint64_t t_w_addr;      /* 0: no step pending; 1: unlogged write; else the logged address */
static __declspec(thread) char t_w_msg[400];
static int g_w_nz;                                 /* SPLAT_WATCH_NZ=1: log only writes that leave a non-zero word */
/* SPLAT_WATCH_READ=1: reads too (pages no-access), each reading guest function logged once; SPLAT_WATCH_MASK=<hex>:
 * log only while the accessed word has one of those bits set */
static int g_w_read; static uint32_t g_w_mask; static DWORD g_w_prot = PAGE_READONLY;
static uint64_t g_w_fns[128]; static volatile LONG g_w_nfns;
static void watch_protect(DWORD prot) { DWORD old; VirtualProtect((void *)(uintptr_t)g_w_plo, (size_t)(g_w_phi - g_w_plo), prot, &old); }
static LONG WINAPI watch_veh(EXCEPTION_POINTERS *ep) {
    const EXCEPTION_RECORD *r = ep->ExceptionRecord;
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && (r->ExceptionInformation[0] == 1 || (g_w_read && r->ExceptionInformation[0] == 0)) && g_w_phi) {
        uint64_t a = (uint64_t)r->ExceptionInformation[1];
        if (a < g_w_plo || a >= g_w_phi) return EXCEPTION_CONTINUE_SEARCH;
        watch_protect(PAGE_READWRITE);
        int log_it = a >= g_w_lo && a < g_w_hi && g_w_left > 0;
        if (log_it && g_w_mask && !(*(volatile uint32_t *)(uintptr_t)(a & ~3ULL) & g_w_mask)) log_it = 0;
        if (log_it && g_w_read) {      /* reads: each guest function once */
            uint64_t g = guest_function_of((uint64_t)ep->ContextRecord->Rip); LONG n = g_w_nfns;
            for (LONG k = 0; k < n && log_it; k++) if (g_w_fns[k] == g) log_it = 0;
            if (log_it && n < 128) { g_w_fns[n] = g; g_w_nfns = n + 1; }
        }
        if (log_it) {
            uint64_t rip = (uint64_t)ep->ContextRecord->Rip, *sp = (uint64_t *)(uintptr_t)ep->ContextRecord->Rsp, seen[8]; int ns = 0;
            char st[256]; int o = 0;
            MEMORY_BASIC_INFORMATION mi; int lim = 4096;       /* stay inside the stack's region (run 26 read past its end) */
            if (VirtualQuery(sp, &mi, sizeof mi)) {
                uint64_t end = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize, room = (end - (uint64_t)(uintptr_t)sp) / 8;
                if (room < (uint64_t)lim) lim = (int)room;
            }
            for (int i = 0; i < lim && ns < 8; i++) {
                uint64_t g = guest_function_of(sp[i]); int dup = 0;
                if (!g) continue;
                for (int k = 0; k < ns; k++) dup |= seen[k] == g;
                if (!dup) { seen[ns++] = g; o += snprintf(st + o, sizeof st - (size_t)o, " %llx", (unsigned long long)g); }
            }
            snprintf(t_w_msg, sizeof t_w_msg, "%s +0x%llx by guest fn %llx (host rip %llx), stack fns:%s", r->ExceptionInformation[0] ? "write" : "read", (unsigned long long)(a - g_w_lo),
                   (unsigned long long)guest_function_of(rip), (unsigned long long)rip, ns ? st : " -");
            t_w_addr = a;
        } else t_w_addr = 1;
        ep->ContextRecord->EFlags |= 0x100;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (r->ExceptionCode == EXCEPTION_SINGLE_STEP && t_w_addr) {
        if (t_w_addr > 1) {
            uint32_t v = *(volatile uint32_t *)(uintptr_t)(t_w_addr & ~3ULL); float f; memcpy(&f, &v, 4);
            if (g_w_nz && !v) { t_w_addr = 0; watch_protect(g_w_prot); return EXCEPTION_CONTINUE_EXECUTION; }
            rt_log("watch", "%s", t_w_msg);
            rt_log("watch", "  -> word +0x%llx now %08x (%g)", (unsigned long long)((t_w_addr & ~3ULL) - g_w_lo), v, f);
            if (InterlockedDecrement(&g_w_left) <= 0) { g_w_phi = 0; rt_log("watch", "watch done"); t_w_addr = 0; return EXCEPTION_CONTINUE_EXECUTION; }
        }
        t_w_addr = 0;
        watch_protect(g_w_prot);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
void rt_watch_arm(uint64_t addr, uint64_t len, int hits) {
    static int added;
    if (g_w_phi || !addr || !len) return;
    if (!added) { AddVectoredExceptionHandler(1, watch_veh); added = 1; g_w_nz = getenv("SPLAT_WATCH_NZ") && atoi(getenv("SPLAT_WATCH_NZ"));
                  g_w_read = getenv("SPLAT_WATCH_READ") && atoi(getenv("SPLAT_WATCH_READ")); if (g_w_read) g_w_prot = PAGE_NOACCESS;
                  if (getenv("SPLAT_WATCH_MASK")) g_w_mask = (uint32_t)strtoul(getenv("SPLAT_WATCH_MASK"), NULL, 16); }
    g_w_lo = addr; g_w_hi = addr + len; g_w_left = hits;
    g_w_plo = addr & ~0xfffULL; g_w_phi = (addr + len + 0xfff) & ~0xfffULL;
    rt_log("watch", "armed: %llx + 0x%llx, %d hits", (unsigned long long)addr, (unsigned long long)len, hits);
    watch_protect(g_w_prot);
}

void runtime_init(const RtConfig *cfg) {
    g_cfg = *cfg;
    InitializeCriticalSection(&g_log_lock);
    if (getenv("SPLAT_TRACE_LR")) g_trace_lr = strtoull(getenv("SPLAT_TRACE_LR"), NULL, 16);
    if (getenv("SPLAT_TRACE_PROBE")) g_trace_probe = strtoull(getenv("SPLAT_TRACE_PROBE"), NULL, 16);
    const char *tm = getenv("SPLAT_TRACE_MEM");                     /* "x2+0x28" */
    if (tm && tm[0] == 'x') { char *e; g_trace_reg = (int)strtol(tm + 1, &e, 10); g_trace_off = *e == '+' ? strtoull(e + 1, NULL, 0) : 0; }
    CreateDirectoryA(g_cfg.log_dir, NULL);
    g_summary = open_log("summary.log");
    g_implog = open_log("imports.log");
    SetUnhandledExceptionFilter(crash_filter);
    g_handlers = calloc((size_t)dyn_sym_count, sizeof *g_handlers);      /* E087: now only the tripwire (see host_import) */
    g_hsize = ((size_t)dyn_sym_count * sizeof *g_hmaster + 0xFFFF) & ~(size_t)0xFFFF;
    g_hmaster = VirtualAlloc(NULL, g_hsize, MEM_RESERVE | MEM_COMMIT, PAGE_READONLY);
    if (!g_hmaster) { fprintf(stderr, "no memory for the import table\n"); ExitProcess(1); }
    g_import_calls = calloc((size_t)dyn_sym_count, sizeof *g_import_calls);
    g_import_first_from = calloc((size_t)dyn_sym_count, sizeof *g_import_first_from);
    g_by_host = malloc((size_t)fn_table_count * sizeof *g_by_host);
    memcpy(g_by_host, fn_table, (size_t)fn_table_count * sizeof *g_by_host);
    qsort(g_by_host, (size_t)fn_table_count, sizeof *g_by_host, cmp_host);
    fn_hash_build();
    printf("lifted functions: %d, dynamic symbols: %d\n", fn_table_count, dyn_sym_count);
    load_image();
}

/* 2026-11-28 (perf: 0.3 s hitch every 300 frames): stdout went straight to the log file, unbuffered, one small write at a
 * time; a 300-frame report (a dozen lines) held the render thread 75-430 ms. Now stdout is a pipe (8 MB) and a background
 * thread writes it to the real stdout in big chunks: printf costs microseconds unless the pipe is full. At exit the pipe is
 * closed and drained (atexit). SPLAT_STDOUT_SYNC=1: the old direct writes. A crash (ExitProcess) may lose the last lines;
 * crash.txt is written separately. */
static HANDLE g_out_real, g_out_pump;
static DWORD WINAPI out_pump(LPVOID rd) {
    static char buf[1 << 16]; DWORD n, w;
    while (ReadFile((HANDLE)rd, buf, sizeof buf, &n, NULL) && n) WriteFile(g_out_real, buf, n, &w, NULL);
    return 0;
}
static void out_drain(void) {
    if (!g_out_pump) return;
    HANDLE pump = g_out_pump; g_out_pump = NULL;
    fflush(stdout); _close(1);                       /* the last write end: the pump reads to EOF */
    WaitForSingleObject(pump, 3000);
}
void rt_stdout_async(void) {
    const char *e = getenv("SPLAT_STDOUT_SYNC");
    if (e && atoi(e)) return;
    HANDLE rd, wr;
    g_out_real = (HANDLE)_get_osfhandle(1);
    if (g_out_real == INVALID_HANDLE_VALUE || !CreatePipe(&rd, &wr, NULL, 8u << 20)) return;
    int fd = _open_osfhandle((intptr_t)wr, _O_WRONLY | _O_TEXT);
    if (fd < 0) { CloseHandle(rd); CloseHandle(wr); return; }
    fflush(stdout);
    HANDLE dup = NULL;                               /* keep the real handle alive after fd 1 is replaced */
    DuplicateHandle(GetCurrentProcess(), g_out_real, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS);
    if (!dup) { _close(fd); CloseHandle(rd); return; }
    g_out_real = dup;
    if (_dup2(fd, 1) != 0) { _close(fd); CloseHandle(rd); return; }
    _close(fd);
    SetStdHandle(STD_OUTPUT_HANDLE, (HANDLE)_get_osfhandle(1));
    g_out_pump = CreateThread(NULL, 0, out_pump, rd, 0, NULL);
    atexit(out_drain);
}

