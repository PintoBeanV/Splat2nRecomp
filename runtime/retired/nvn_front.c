/* SPDX-License-Identifier: GPL-3.0-or-later
 * NVN front end, headless backend (game-agnostic). Structure and device-info values from OpenSmash-Ultimate/ssbu-recomp
 * runtime/nvn_stub.c (GPL-3.0). nvnBootstrapLoader / nvnDeviceGetProcAddress hand out a host function per NVN name.
 * Implemented for real: device info, memory pools and buffers (the game supplies the memory, so mapping must work).
 * Everything else is a PLACEHOLDER while there is no renderer: "...Initialize" answers true (NVNboolean), the rest 0;
 * each placeholder name is logged once (gfx.log) and counted (nvn_calls.txt at exit). SPLAT_NVN_STRICT=1 stops at the
 * first placeholder call instead (exit 6). Also here: nn::vi (display / layer / vsync) and nv:: graphics init. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "hostrt.h"

#define A0 (c->x[0])
#define A1 (c->x[1])
#define A2 (c->x[2])
#define A3 (c->x[3])
#define RET(v) (c->x[0] = (uint64_t)(v))

/* ---------------------------------------------------------------- placeholders */
#define MAX_NAMES 2048
static struct { const char *name; volatile LONG64 calls; } g_ph[MAX_NAMES];
static volatile LONG g_nph;
static SRWLOCK g_ph_lock = SRWLOCK_INIT;
static int strict_mode(void) { static int m = -1; if (m < 0) { const char *e = getenv("SPLAT_NVN_STRICT"); m = e && e[0] == '1'; } return m; }
static int ph_index(const char *name) {
    AcquireSRWLockExclusive(&g_ph_lock);
    int i;
    for (i = 0; i < g_nph; i++) if (!strcmp(g_ph[i].name, name)) break;
    if (i == g_nph && i < MAX_NAMES) { g_ph[i].name = _strdup(name); g_nph = i + 1; }
    ReleaseSRWLockExclusive(&g_ph_lock);
    return i < MAX_NAMES ? i : -1;
}
static void placeholder(Ctx *c, int truthy) {
    const char *name = c->in_import ? c->in_import : "?";
    int i = ph_index(name);
    if (i >= 0 && InterlockedIncrement64(&g_ph[i].calls) == 1)
        rt_log("gfx", "PLACEHOLDER %s (x0=%llx x1=%llx x2=%llx) -> %d", name, (unsigned long long)A0, (unsigned long long)A1, (unsigned long long)A2, truthy);
    if (strict_mode()) { rt_warn("gfx", "SPLAT_NVN_STRICT: %s has no implementation", name); report_and_exit(6); }
    RET(truthy);
}
static void ph_zero(Ctx *c) { placeholder(c, 0); }
static void ph_true(Ctx *c) { placeholder(c, 1); }
static void nvn_write_report(const char *log_dir) {
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s\\nvn_calls.txt", log_dir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    int called = 0;
    for (int i = 0; i < g_nph; i++) if (g_ph[i].calls) { fprintf(f, "%12lld %s\n", (long long)g_ph[i].calls, g_ph[i].name); called++; }
    fclose(f);
    rt_log("gfx", "NVN placeholders: %d names called, %d fetched without a real implementation", called, (int)g_nph);
}

/* ---------------------------------------------------------------- device info (NVNdeviceInfo order; a console's values) */
static const int g_devinfo[0x62] = {
    53, 312, 14, 65536, 256, 8, 16, 4, 16, 32, 16, 4, 4, 4, 16, 32,
    32, 256, 256, 4, 8, 512, 256, 2, 256, 4096, 131072, 16, 1536, 1024, 64, 1536,
    65535, 65535, 65535, 8, 1048576, 4096, 16, 4096, 1, 1, 1, 262144, 15, 2048, 1, 1,
    15, 5, 1, 8, 8, 4, 32, 128, 32, 128, 65536, 1, 4, 16384, 134217728, 2048,
    16384, 16384, 1, 1, 1, 1, 5, 1, 1, 1, 1, 1, 1, 16, 1024, 32,
    4096, 65536, 65536, 256, 16384, 262144, 4096, 1, 4, 2, 1, 4096, 16384, 4096, 128, 32,
    65535, 1,
};
static void dev_get_integer(Ctx *c) {                   /* (device, pname, int *out) */
    uint32_t p = (uint32_t)A1;
    int v = p < 0x62 ? g_devinfo[p] : 0;
    static volatile LONG seen[256];
    if (p < 256 && InterlockedIncrement(&seen[p]) == 1) rt_log("gfx", "nvnDeviceGetInteger(0x%x) -> %d", p, v);
    if (A2) wr32(A2, (uint32_t)v);
}

/* ---------------------------------------------------------------- memory pools and buffers (side table keyed by address) */
typedef struct NvnObj { uint64_t key, memory, size, pool, offset, flags; struct NvnObj *next; } NvnObj;
static NvnObj *g_objs[4096];
static SRWLOCK g_objs_lock = SRWLOCK_INIT;
static NvnObj *nobj(uint64_t key) {
    unsigned h = (unsigned)((key >> 3) * 2654435761u) & 4095;
    AcquireSRWLockExclusive(&g_objs_lock);
    NvnObj *o = g_objs[h];
    while (o && o->key != key) o = o->next;
    if (!o) { o = calloc(1, sizeof *o); o->key = key; o->next = g_objs[h]; g_objs[h] = o; }
    ReleaseSRWLockExclusive(&g_objs_lock);
    return o;
}
static void nobj_drop(uint64_t key) {
    unsigned h = (unsigned)((key >> 3) * 2654435761u) & 4095;
    AcquireSRWLockExclusive(&g_objs_lock);
    for (NvnObj **pp = &g_objs[h]; *pp; pp = &(*pp)->next)
        if ((*pp)->key == key) { NvnObj *o = *pp; *pp = o->next; free(o); break; }
    ReleaseSRWLockExclusive(&g_objs_lock);
}
static uint64_t g_device;
static void builder_defaults(Ctx *c) { NvnObj *b = nobj(A0); b->memory = b->size = b->pool = b->offset = b->flags = 0; }
static void builder_set_device(Ctx *c) { if (A1) g_device = A1; }
static void builder_get_device(Ctx *c) { RET(g_device); }
static void pb_storage(Ctx *c) { NvnObj *b = nobj(A0); b->memory = A1; b->size = A2; }      /* (builder, memory, size) */
static void pb_flags(Ctx *c) { nobj(A0)->flags = A1; }
static void pb_get_memory(Ctx *c) { RET(nobj(A0)->memory); }
static void pb_get_size(Ctx *c) { RET(nobj(A0)->size); }
static void pb_get_flags(Ctx *c) { RET(nobj(A0)->flags); }
static void pool_init(Ctx *c) {                         /* (pool, builder) */
    NvnObj *p = nobj(A0), *b = nobj(A1);
    p->memory = b->memory; p->size = b->size; p->flags = b->flags;
    rt_log("gfx", "memory pool %llx: %#llx bytes at %llx flags %llx", (unsigned long long)A0, (unsigned long long)p->size, (unsigned long long)p->memory, (unsigned long long)p->flags);
    RET(1);
}
static void pool_map(Ctx *c) { RET(nobj(A0)->memory); }
static void pool_size(Ctx *c) { RET(nobj(A0)->size); }
static void pool_flags(Ctx *c) { RET(nobj(A0)->flags); }
static void obj_finalize(Ctx *c) { nobj_drop(A0); }
static void obj_nop(Ctx *c) { (void)c; }
static void obj_debug_id(Ctx *c) { RET(A0); }
static void bb_storage(Ctx *c) { NvnObj *b = nobj(A0); b->pool = A1; b->offset = A2; b->size = A3; }   /* (builder, pool, offset, size) */
static void bb_get_pool(Ctx *c) { RET(nobj(A0)->pool); }
static void bb_get_offset(Ctx *c) { RET(nobj(A0)->offset); }
static void bb_get_size(Ctx *c) { RET(nobj(A0)->size); }
static void buf_init(Ctx *c) {                          /* (buffer, builder) */
    NvnObj *buf = nobj(A0), *b = nobj(A1);
    buf->memory = nobj(b->pool)->memory + b->offset;
    buf->size = b->size; buf->pool = b->pool; buf->offset = b->offset;
    RET(1);
}
static void buf_map(Ctx *c) { RET(nobj(A0)->memory); }
static void buf_size(Ctx *c) { RET(nobj(A0)->size); }
static void buf_pool(Ctx *c) { RET(nobj(A0)->pool); }
static void buf_offset(Ctx *c) { RET(nobj(A0)->offset); }

/* ---------------------------------------------------------------- name -> handler */
static ImportFn pick(const char *name);
static void get_proc(Ctx *c) { const char *n = (const char *)(uintptr_t)A1; RET(n ? hostfn_address(n, pick(n)) : 0); }  /* (device, name) */
static void bootstrap(Ctx *c) { const char *n = (const char *)(uintptr_t)A0; RET(n ? hostfn_address(n, pick(n)) : 0); }  /* (name) */
static ImportFn pick(const char *name) {
    static const struct { const char *name; ImportFn fn; } real[] = {
        {"nvnDeviceGetProcAddress", get_proc}, {"nvnDeviceGetInteger", dev_get_integer},
        {"nvnMemoryPoolBuilderSetDefaults", builder_defaults}, {"nvnMemoryPoolBuilderSetDevice", builder_set_device},
        {"nvnMemoryPoolBuilderGetDevice", builder_get_device}, {"nvnMemoryPoolBuilderSetStorage", pb_storage},
        {"nvnMemoryPoolBuilderSetFlags", pb_flags}, {"nvnMemoryPoolBuilderGetMemory", pb_get_memory},
        {"nvnMemoryPoolBuilderGetSize", pb_get_size}, {"nvnMemoryPoolBuilderGetFlags", pb_get_flags},
        {"nvnMemoryPoolInitialize", pool_init}, {"nvnMemoryPoolMap", pool_map}, {"nvnMemoryPoolGetSize", pool_size},
        {"nvnMemoryPoolGetFlags", pool_flags}, {"nvnMemoryPoolGetBufferAddress", pool_map}, {"nvnMemoryPoolFinalize", obj_finalize},
        {"nvnMemoryPoolSetDebugLabel", obj_nop}, {"nvnMemoryPoolFlushMappedRange", obj_nop}, {"nvnMemoryPoolInvalidateMappedRange", obj_nop},
        {"nvnBufferBuilderSetDefaults", builder_defaults}, {"nvnBufferBuilderSetDevice", builder_set_device},
        {"nvnBufferBuilderGetDevice", builder_get_device}, {"nvnBufferBuilderSetStorage", bb_storage},
        {"nvnBufferBuilderGetMemoryPool", bb_get_pool}, {"nvnBufferBuilderGetMemoryOffset", bb_get_offset}, {"nvnBufferBuilderGetSize", bb_get_size},
        {"nvnBufferInitialize", buf_init}, {"nvnBufferMap", buf_map}, {"nvnBufferGetAddress", buf_map}, {"nvnBufferGetSize", buf_size},
        {"nvnBufferGetMemoryPool", buf_pool}, {"nvnBufferGetMemoryOffset", buf_offset}, {"nvnBufferFinalize", obj_finalize},
        {"nvnBufferSetDebugLabel", obj_nop}, {"nvnBufferFlushMappedRange", obj_nop}, {"nvnBufferInvalidateMappedRange", obj_nop},
        {"nvnBufferGetDebugID", obj_debug_id},
    };
    for (size_t i = 0; i < sizeof real / sizeof real[0]; i++) if (!strcmp(name, real[i].name)) return real[i].fn;
    ImportFn nvn_tex_pick(const char *name);                 /* nvn_tex.c: textures, handles, queue/window images */
    ImportFn t = nvn_tex_pick(name);
    if (t) return t;
    (void)ph_index(name);                                /* fetched, no real implementation: counted in nvn_calls.txt if called */
    size_t n = strlen(name);
    return n > 10 && !strcmp(name + n - 10, "Initialize") ? ph_true : ph_zero;
}

/* ---------------------------------------------------------------- nn::vi, nv:: */
static uint8_t g_display[0x100], g_layer[0x100], g_native_window[0x100];
static uint64_t g_vsync_event;
static DWORD WINAPI vsync_thread(LPVOID arg) {
    (void)arg;
    void os_event_signal(uint64_t key);
    HANDLE t = CreateWaitableTimerExW(NULL, NULL, 0x00000002, TIMER_ALL_ACCESS);
    LARGE_INTEGER due; due.QuadPart = -166667;           /* 16.67 ms */
    for (;;) {
        if (t) { SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE); WaitForSingleObject(t, INFINITE); } else Sleep(16);
        os_event_signal(g_vsync_event);
    }
    return 0;
}
static void vi_ret0(Ctx *c) { RET(0); }
static void vi_open_display(Ctx *c) { wr64(A0, (uint64_t)(uintptr_t)g_display); RET(0); }   /* (Display **) */
static void vi_create_layer(Ctx *c) { wr64(A0, (uint64_t)(uintptr_t)g_layer); RET(0); }     /* (Layer **, Display *) */
static void vi_native_window(Ctx *c) { wr64(A0, (uint64_t)(uintptr_t)g_native_window); RET(0); }   /* (void **, Layer *) */
static void vi_vsync_event(Ctx *c) {                    /* (SystemEventType *, Display *) */
    void os_event_init(uint64_t key, int autoclear);
    if (!g_vsync_event) {
        g_vsync_event = A0;
        os_event_init(A0, 1);
        CreateThread(NULL, 0, vsync_thread, NULL, 0, NULL);
        rt_log("gfx", "vsync event %llx: signalled at 60 Hz by a host timer", (unsigned long long)A0);
    }
    RET(0);
}
static void nv_keep(Ctx *c) { (void)c; }

static const ImportDef defs[] = {
    {"nvnBootstrapLoader", bootstrap},
    {"_ZN2nv18InitializeGraphicsEPvm", nv_keep},
    {"_ZN2nv20SetGraphicsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", nv_keep},
    {"_ZN2nv28SetGraphicsDevtoolsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", nv_keep},
    {"_ZN2nn2vi10InitializeEv", vi_ret0}, {"_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE", vi_open_display},
    {"_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE", vi_create_layer},
    {"_ZN2nn2vi19SetLayerScalingModeEPNS0_5LayerENS0_11ScalingModeE", vi_ret0},
    {"_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE", vi_native_window},
    {"_ZN2nn2vi20GetDisplayVsyncEventEPNS_2os15SystemEventTypeEPNS0_7DisplayE", vi_vsync_event},
};
void nvn_front_register(void) { register_imports(defs, (int)(sizeof defs / sizeof defs[0])); rt_at_exit(nvn_write_report); }
