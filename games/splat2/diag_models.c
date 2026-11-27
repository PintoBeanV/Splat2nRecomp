/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2PC TEST ONLY (2026-11-26, E020 Inkling body never drawn): SPLAT_MODELDUMP=1 dumps the model draw lists the renderer
 * builds its per-view draw list from, to see why the body model is left out.
 *
 * Found by reading the game: 0x710183de78 (renderer object in x19) calls GetTlsValue first (return address 0x710183ded8)
 * and later fills the draw list with 0x71016c2cb4(mgr = [x19+40], view, list index, mask). That function walks the list
 * head [mgr + 176 + 8*index], next pointer at object+464, and appends an object only if
 *   (obj.u32[72] & view.u32[0]) && (obj.u32[560] & mask) && obj.u8[11].
 * The sort key uses the position at obj+144 (four floats). The probe prints every object of every list a few times. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <windows.h>
#include "hostrt.h"

static int ok_ptr(uint64_t a) {
    MEMORY_BASIC_INFORMATION mi;
    return a >= 0x10000 && VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi) && mi.State == MEM_COMMIT &&
           !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && a + 600 <= (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize;
}
static uint64_t r64(uint64_t a) { uint64_t v; memcpy(&v, (void *)(uintptr_t)a, 8); return v; }
static uint32_t r32(uint64_t a) { uint32_t v; memcpy(&v, (void *)(uintptr_t)a, 4); return v; }
static float rf(uint64_t a) { float v; memcpy(&v, (void *)(uintptr_t)a, 4); return v; }

static long long g_at;
long long nvn_front_frame_next(void);
static void probe(Ctx *c) {
    {   /* E020 pass table (found with Ryujinx): renderer = [[0x7102e92be0]+0x20]; 0x71017ff76c draws its extra model pass only if
         * 0x7101852eb4(pass object, 0x200000) is true: (+68 >= 1 && +36 & mask) || (+132 >= 1 && +100 & (mask|0x91)).
         * pass object = [rend+22136] + s8 view index * 952 + 760. Ryujinx (tutorial): +36 30000000 +68 16 +100 20000010 +132 2 */
        static volatile LONG once;
        uint64_t g = r64(0x7102e92be0ULL), rend = ok_ptr(g) ? r64(g + 0x20) : 0;
        if (nvn_front_frame_next() >= g_at && ok_ptr(rend) && !InterlockedExchange(&once, 1)) {
            uint64_t base = r64(rend + 22136); uint32_t nv = r32(rend + 22128);
            printf("splat_models: renderer %llx flag [[r+280]+2248] %u views %u\n", (unsigned long long)rend,
                   ok_ptr(r64(rend + 280)) ? ((uint8_t *)(uintptr_t)r64(rend + 280))[2248] : 255u, nv);
            for (uint32_t v = 0; v < nv && v < 4 && ok_ptr(base); v++) {
                uint64_t e = base + v * 952ULL + 760;
                printf("splat_models:   view %u pass object %llx: +36 %08x +68 %d +100 %08x +132 %d\n", v, (unsigned long long)e,
                       r32(e + 36), (int)r32(e + 68), r32(e + 100), (int)r32(e + 132));
            }
        }
    }
    /* every distinct manager once, from frame SPLAT_MODELDUMP on: per list a count, and in full only the units near the
     * player (the skinned gear draws of run 22 use the model matrix translation -389.4 120.3 735.9) */
    static uint64_t seen[16]; static volatile LONG nseen, busy;
    if (nvn_front_frame_next() < g_at || nseen >= 16 || InterlockedExchange(&busy, 1)) return;
    uint64_t r = c->x[19], mgr = ok_ptr(r) ? r64(r + 40) : 0;
    int dup = 0; for (int i = 0; i < nseen; i++) dup |= seen[i] == mgr;
    if (!dup && ok_ptr(mgr)) {
        seen[nseen++] = mgr;
        printf("splat_models: frame %lld renderer %llx manager %llx\n", nvn_front_frame_next(), (unsigned long long)r, (unsigned long long)mgr);
        for (int li = 0; li < 64; li++) {
            int n = 0, hid = 0, nnear = 0;
            for (uint64_t o = r64(mgr + 176 + 8 * (uint64_t)li); o && n < 5000 && ok_ptr(o); o = r64(o + 464), n++) {
                float x = rf(o + 144), y = rf(o + 148), z = rf(o + 152);
                hid += !((uint8_t *)(uintptr_t)o)[11];
                if (x > -460 && x < -320 && y > 60 && y < 200 && z > 660 && z < 810) {
                    nnear++;
                    printf("splat_models:   list %d obj %llx vt %llx vis %u view %08x pass %08x pos %.1f %.1f %.1f r %.1f\n", li, (unsigned long long)o,
                           (unsigned long long)r64(o), ((uint8_t *)(uintptr_t)o)[11], r32(o + 72), r32(o + 560), x, y, z, rf(o + 156));
                }
            }
            if (n) printf("splat_models:   list %d: %d units, %d with the visible byte 0, %d near the player\n", li, n, hid, nnear);
        }
        fflush(stdout);
    }
    busy = 0;
}
void splat2_diag_models_init(void) {
    const char *e = getenv("SPLAT_MODELDUMP");
    if (e && atoi(e)) { g_at = atoll(e); rt_set_import_probe(0x710183ded8ULL, probe); printf("splat_models: SPLAT_MODELDUMP on\n"); }
}
