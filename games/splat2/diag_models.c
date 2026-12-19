/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp TEST ONLY (2026-11-26, E020 Inkling body never drawn): SPLAT_MODELDUMP=1 dumps the model draw lists the renderer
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
static int g_pw;                                   /* SPLAT_PASSWATCH=<hits>: write watch on view 0's pass object +32..+136 */
long long nvn_front_frame_next(void);
static void probe(Ctx *c) {
    if (g_pw) {   /* E020: who adds entries to the pass lists (+56/+120, counts +68/+132)? armed once, as early as the renderer exists */
        static uint64_t armed;
        uint64_t g = r64(0x7102e92be0ULL), rend = ok_ptr(g) ? r64(g + 0x20) : 0, base = ok_ptr(rend) ? r64(rend + 22136) : 0;
        if (!armed && ok_ptr(base)) {
            armed = base + 760;
            printf("splat_models: passwatch frame %lld renderer %llx view0 pass object %llx: +36 %08x +68 %d +100 %08x +132 %d\n",
                   nvn_front_frame_next(), (unsigned long long)rend, (unsigned long long)armed, r32(armed + 36), (int)r32(armed + 68),
                   r32(armed + 100), (int)r32(armed + 132));
            fflush(stdout);
            rt_watch_arm(armed + 32, 104, g_pw);
        }
        if (!g_at) return;
    }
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
/* E020 step 2 (SPLAT_JOBDUMP=<first frame>): 0x7101862944(job obj, mode, part, start, end) adds the models of list
 * [obj+272] (count obj+264; mode 0) or node list [obj+312] (count +304; mode 1) to the per-view pass lists through
 * 0x71018305e8. A model is skipped when 0x71017e04c8 fails: u8[161] bit0 or u8[160] bit4. Shapes: +56 count, +64 array,
 * shape u8[30] (bit3 skips). Hooked on mode 1's GetTlsValue call (lr 0x71018629ac), x19 = job object. */
/* names: printable strings reachable from obj within 2 pointer levels (first 0x180 bytes per level) */
static int str_at(uint64_t a, char *out, int n) {
    if (!ok_ptr(a)) return 0;
    const unsigned char *p = (const unsigned char *)(uintptr_t)a; int k = 0;
    while (k < n - 1 && p[k] >= 0x20 && p[k] < 0x7f) { out[k] = (char)p[k]; k++; }
    out[k] = 0; return k >= 4 && p[k] == 0 ? k : 0;
}
static void names_of(uint64_t o, char *buf, int cap) {
    int b = 0; buf[0] = 0;
    for (int i = 0; i < 0x180 / 8 && b < cap - 80; i++) {
        uint64_t p = r64(o + 8ULL * i); char s[64];
        if (str_at(p, s, sizeof s)) { b += snprintf(buf + b, cap - b, " +%x'%s'", i * 8, s); continue; }
        if (!ok_ptr(p)) continue;
        for (int k = 0; k < 0x100 / 8 && b < cap - 80; k++) { uint64_t q = r64(p + 8ULL * k); if (str_at(q, s, sizeof s)) b += snprintf(buf + b, cap - b, " +%x.%x'%s'", i * 8, k * 8, s); }
    }
}
static long long g_job_at;
static long long g_sd_at;   /* SPLAT_SLOTDRAW first frame (also set by SPLAT_P00LOG) */
static void job_probe(Ctx *c) {
    static volatile LONG busy; static long long next; static int ndump;
    long long f = nvn_front_frame_next();
    {   /* SPLAT_KEYFIX=1 (TEST, E020): body slots have sort key [slot+16] low word 0x02a0xxxx, every other slot 0x0220xxxx.
         * Clear bit 23 on every slot of every listed model: does the body then draw? */
        static int kf = -1; if (kf < 0) kf = getenv("SPLAT_KEYFIX") ? atoi(getenv("SPLAT_KEYFIX")) : 0;
        uint64_t o = c->x[19];
        if (kf && ok_ptr(o)) {
            uint32_t n0 = r32(o + 264); uint64_t a0 = r64(o + 272); static volatile LONG said;
            for (uint32_t i = 0; i < n0 && i < 400 && ok_ptr(a0); i++) {
                uint64_t m = r64(a0 + 8ULL * i); if (!ok_ptr(m)) continue;
                int ns = (int)r32(m + 56); uint64_t sa = r64(m + 64);
                for (int k = 0; k < ns && k < 16 && ok_ptr(sa); k++) {
                    uint64_t x = r64(r64(sa + 8ULL * k)); if (!ok_ptr(x)) continue;
                    uint64_t sl = r64(x + 32); int nsl = *(uint16_t *)(uintptr_t)(x + 22);
                    for (int q = 0; q < nsl && q < 64 && ok_ptr(sl); q++) {
                        uint64_t ob = r64(sl + 8ULL * q); if (!ok_ptr(ob)) continue;
                        uint32_t *key = (uint32_t *)(uintptr_t)(ob + 16);
                        if ((*key & 0x0ff00000u) == 0x02a00000u) { *key &= ~0x00800000u; if (InterlockedIncrement(&said) <= 3) printf("splat_keyfix: slot %llx key -> %08x\n", (unsigned long long)ob, *key); }
                    }
                }
            }
        }
    }
    {   /* SPLAT_P00WATCH=<hits>: the first time a model named Player00 is in list0, print its shapes' view masks (+12) and
         * watch shape 1's +12 (who hides the body shapes?) */
        static volatile LONG done, scan; const char *pw = getenv("SPLAT_P00WATCH"), *pl = getenv("SPLAT_P00LOG");   /* P00LOG=<delay frames>: start SPLAT_DRAWLOG + SLOTDRAW then */
        uint64_t o = c->x[19];
        if (((pw && atoi(pw)) || (pl && atoi(pl))) && !done && ok_ptr(o) && !InterlockedExchange(&scan, 1)) {
            uint32_t n0 = r32(o + 264); uint64_t a0 = r64(o + 272);
            for (uint32_t i = 0; i < n0 && i < 400 && ok_ptr(a0) && !done; i++) {
                uint64_t m = r64(a0 + 8ULL * i); char nb[1200];
                if (!ok_ptr(m)) continue;
                names_of(m, nb, sizeof nb);
                if (!strstr(nb, "'Player00'") && !strstr(nb, "'Player01'")) continue;
                int ns = (int)r32(m + 56); uint64_t sa = r64(m + 64), w = 0;
                if (ns < 2) continue;                  /* the body model gets its 7 shapes later (frame 976: 1) */
                done = 1;
                printf("splat_p00: frame %lld Player00 model %llx shapes %d:", f, (unsigned long long)m, ns);
                for (int k = 0; k < ns && k < 16 && ok_ptr(sa); k++) { uint64_t x = r64(r64(sa + 8ULL * k)); if (!ok_ptr(x)) continue;
                    printf(" [%d %llx %04x]", k, (unsigned long long)x, *(uint16_t *)(uintptr_t)(x + 12)); if (k == 1) w = x; }
                printf("\n"); fflush(stdout);
                if (w && pw && atoi(pw)) rt_watch_arm(w + 12, 2, atoi(pw));
                if (pl && atoi(pl)) { nvn_drawlog_start_at(f + atoi(pl)); g_sd_at = f + atoi(pl); printf("splat_p00: draw log from frame %lld\n", f + atoi(pl)); }
            }
            scan = 0;
        }
    }
    if (f < g_job_at || f < next || ndump >= 10 || InterlockedExchange(&busy, 1)) return;
    uint64_t o = c->x[19];
    if (ok_ptr(o)) {
        next = f + 1500; ndump++;
        uint32_t n0 = r32(o + 264), n1 = r32(o + 304); uint64_t a0 = r64(o + 272), a1 = r64(o + 312);
        int rej = 0, sh = 0, sh8 = 0;
        for (uint32_t i = 0; i < n0 && i < 4000 && ok_ptr(a0); i++) {
            uint64_t m = r64(a0 + 8ULL * i); if (!ok_ptr(m)) continue;
            uint8_t *b = (uint8_t *)(uintptr_t)m; int bad = (b[161] & 1) || (b[160] & 16); rej += bad;
            int ns = (int)r32(m + 56); uint64_t sa = r64(m + 64); sh += ns > 0 ? ns : 0;
            for (int k = 0; k < ns && k < 256 && ok_ptr(sa); k++) { uint64_t s2 = r64(sa + 8ULL * k); if (ok_ptr(s2)) sh8 += !!(((uint8_t *)(uintptr_t)s2)[30] & 8); }
            if (i < 60 && getenv("SPLAT_JOBNAMES")) { char nb[1200]; names_of(m, nb, sizeof nb); printf("splat_jobs:   m%u names:%s\n", i, nb);
                for (int k = 0; k < ns && k < 8 && ok_ptr(sa); k++) { uint64_t s2 = r64(sa + 8ULL * k); if (!ok_ptr(s2)) continue; uint64_t xx = r64(s2); if (!ok_ptr(xx)) continue;
                    uint64_t t88 = r64(xx + 88), t104 = r64(xx + 104); uint8_t *xb = (uint8_t *)(uintptr_t)xx; uint16_t *xh = (uint16_t *)(uintptr_t)xx;
                    char fl[200]; int fk = 0;
                    for (int q = 0; q < xh[11] && q < 6 && ok_ptr(t88) && ok_ptr(t104); q++)
                        fk += snprintf(fl + fk, sizeof fl - fk, " [%04x/%02x rs %08x %04x %02x]", *(uint16_t *)(uintptr_t)(t88 + 12 * q), ((uint8_t *)(uintptr_t)t88)[12 * q + 4],
                                       r32(t104 + 12 * q), *(uint16_t *)(uintptr_t)(t104 + 12 * q + 6), ((uint8_t *)(uintptr_t)t104)[12 * q + 10]);
                    if (!fk) fl[0] = 0;
                    {   uint64_t sl = r64(xx + 32); char so[300]; int sk = 0;   /* slot objects [shape+32][q]: vtable, +16, +20, +24 */
                        for (int q = 0; q < xh[11] && q < 6 && ok_ptr(sl); q++) { uint64_t ob = r64(sl + 8ULL * q); if (!ok_ptr(ob)) continue;
                            sk += snprintf(so + sk, sizeof so - sk, " {vt %llx +16 %llx +20 %04x +24 %02x}", (unsigned long long)r64(ob), (unsigned long long)r64(ob + 16),
                                           *(uint16_t *)(uintptr_t)(ob + 20), ((uint8_t *)(uintptr_t)ob)[24]); }
                        if (sk) printf("splat_jobs:     m%u shape %llx svt %llx slotobj:%s\n", i, (unsigned long long)xx, (unsigned long long)r64(xx), so); }
                    printf("splat_jobs:     m%u shape %llx view %04x pass %04x vis %04x f8 %02x f30 %02x slots %u:%s\n", i, (unsigned long long)xx, xh[6], xh[9], xh[10], xb[8], xb[30], xh[11], fl); } }
            if (i < 60)
                printf("splat_jobs:   m%u %llx vt %llx f160 %02x f161 %02x f163 %02x shapes %d%s\n", i, (unsigned long long)m,
                       (unsigned long long)r64(m), b[160], b[161], b[163], ns, bad ? " REJECTED" : "");
        }
        /* mode 1: per node, 0x71018305e8(x22 = [node], w1 = obj+320, x2 = [obj+296], w3 = u16 obj+328, x20 = [obj+280], node+32):
         * returns at once if u16[x22+12] == 0; view mask = u16[x22+12] & u32[x20+23996]; pass mask = u16[x22+18] & w1;
         * the culling call (pmf table) leaves the visible-view mask in u16[x22+20]; 0 = not added to any pass */
        uint64_t rnd = r64(o + 280);
        printf("splat_jobs:   obj+320 %08x u16 obj+328 %u rend %llx [rend+23996] %08x\n", r32(o + 320), *(uint16_t *)(uintptr_t)(o + 328),
               (unsigned long long)rnd, ok_ptr(rnd) ? r32(rnd + 23996) : 0xdeadu);
        int nn = 0, nvis = 0;
        for (uint32_t i = 0; i < n1 && i < 4000 && ok_ptr(a1); i++)
            for (uint64_t nd = r64(a1 + 8ULL * i); nd && ok_ptr(nd) && nn < 100000; nd = r64(nd + 16)) {
                uint64_t x = r64(nd); nn++;
                if (!ok_ptr(x)) continue;
                uint8_t *b = (uint8_t *)(uintptr_t)x; uint16_t *h = (uint16_t *)(uintptr_t)x;
                nvis += h[10] != 0;
                if (nn <= 100)
                    printf("splat_jobs:   n%d %llx vt %llx f8 %02x view %04x pass %04x vis %04x f28 %04x f30 %02x | node f30 %02x\n", nn - 1,
                           (unsigned long long)x, (unsigned long long)r64(x), b[8], h[6], h[9], h[10], h[14], b[30], ((uint8_t *)(uintptr_t)nd)[30]);
            }
        printf("splat_jobs:   %d of %d nodes have a visible-view mask\n", nvis, nn);
        /* 0x710182f4f4(x0 = shape, x1 = view list = [obj+296], chained through +80 (view ctx at +32)): per pass slot
         * j < u16[shape+22] (slot = [[shape+32]+8j]) a 12-byte entry from [shape+88]: u16 flags (+0), u8 (+4), u32 (+8).
         * Added to the pass object (view ctx + 760, lists +56/+120) only if flags bit 2 or u8[view+40]. Histogram of flag
         * bits over the first 32 entries of every shape. */
        uint64_t vl = r64(o + 296);
        if (ok_ptr(vl)) { uint64_t po = vl + 760;   /* last frame's extra-pass object of view 0 (counts +68 / +132) */
            printf("splat_jobs:   view0 pass object: +36 %08x +68 %d +100 %08x +132 %d\n", r32(po + 36), (int)r32(po + 68), r32(po + 100), (int)r32(po + 132)); }
        {   /* SPLAT_JOBWATCH=<hits>: watch view element 0 +0..+48 (who writes the masks at +8/+12?) once it has 74+ models */
            static int armed; const char *jw = getenv("SPLAT_JOBWATCH");
            if (jw && atoi(jw) && !armed && n0 >= 20 && ok_ptr(vl)) { armed = 1; rt_watch_arm(vl, 48, atoi(jw)); printf("splat_jobs:   watch armed on %llx\n", (unsigned long long)vl); }
        }
        if (ok_ptr(vl)) printf("splat_jobs:   view list %llx +8 %08x +12 %08x +24 %08x +40 %u ctx %llx\n", (unsigned long long)vl,
                               r32(vl + 8), r32(vl + 12), r32(vl + 24), ((uint8_t *)(uintptr_t)vl)[40], (unsigned long long)r64(vl + 32));
        {   /* SPLAT_TABWATCH=<hits>: watch the first 3 pass entries of the shape with the most slots (who sets flag bit 2?) */
            static int armed; const char *tw = getenv("SPLAT_TABWATCH"); uint64_t best = 0; int bs = 0;
            for (uint32_t i = 0; tw && atoi(tw) && !armed && n0 >= 20 && i < n1 && i < 4000 && ok_ptr(a1); i++)
                for (uint64_t nd = r64(a1 + 8ULL * i); nd && ok_ptr(nd); nd = r64(nd + 16)) {
                    uint64_t x = r64(nd); if (!ok_ptr(x)) continue;
                    int ns2 = *(uint16_t *)(uintptr_t)(x + 22); if (ns2 > bs) { bs = ns2; best = x; }
                }
            if (best && ok_ptr(r64(best + 88))) { armed = 1; rt_watch_arm(r64(best + 88), 36, atoi(tw));
                printf("splat_jobs:   tab watch on shape %llx (%d slots) table %llx\n", (unsigned long long)best, bs, (unsigned long long)r64(best + 88)); }
        }
        int bits[16] = {0}, ne = 0, nd2 = 0;
        for (uint32_t i = 0; i < n1 && i < 4000 && ok_ptr(a1); i++)
            for (uint64_t nd = r64(a1 + 8ULL * i); nd && ok_ptr(nd); nd = r64(nd + 16)) {
                uint64_t x = r64(nd), t = ok_ptr(x) ? r64(x + 88) : 0; if (!ok_ptr(t)) continue;
                int nsl = *(uint16_t *)(uintptr_t)(x + 22);
                if (nd2++ < 12) {
                    char ln[400]; int k = 0;
                    k += snprintf(ln + k, sizeof ln - k, "splat_jobs:   shape %llx f9 %u slots %d tab %llx:", (unsigned long long)x,
                                  ((uint8_t *)(uintptr_t)x)[9], nsl, (unsigned long long)t);
                    for (int q = 0; q < 10; q++) k += snprintf(ln + k, sizeof ln - k, " %04x/%02x/%x", *(uint16_t *)(uintptr_t)(t + 12 * q),
                                                              ((uint8_t *)(uintptr_t)t)[12 * q + 4], r32(t + 12 * q + 8));
                    printf("%s\n", ln);
                }
                /* opacity per slot (vfunc +400 = 0x71017ec4b4): slot = [shape+296] + 128j, mat = [slot], idx = s16 [[mat+136]+14]
                 * (-1: 1.0), param = [mat+88] + 32 idx (type u8 +16, offset u16 +18), value f32 [[slot+72] + offset]; flag builder
                 * 0x710182b0xx: >= 1 -> flags 1, 0 < a < 1 and u16[[shape+104]+12j+6] bit 3 -> 4 (extra pass), else 0 */
                if (nd2 <= 40) {   /* gates of 0x71018305e8 (returns before the dirty rebuild if u16[+12] == 0; rebuild 0x710182b354 when u8[+8] bit0) */
                    uint8_t *sb = (uint8_t *)(uintptr_t)x; uint16_t *sh = (uint16_t *)(uintptr_t)x;
                    printf("splat_jobs:     shape %llx vt %llx f8 %02x f9 %02x f10 %02x f11 %02x view %04x pass %04x vis %04x slots %u f28 %04x f30 %02x f31 %02x node %llx\n",
                           (unsigned long long)x, (unsigned long long)r64(x), sb[8], sb[9], sb[10], sb[11], sh[6], sh[9], sh[10], sh[11], sh[14], sb[30], sb[31],
                           (unsigned long long)nd);
                }
                if (nd2 <= 40) {
                    uint64_t sl0 = r64(x + 296), t104 = r64(x + 104);
                    for (int j = 0; j < nsl && j < 4 && ok_ptr(sl0); j++) {
                        uint64_t sl = sl0 + 128ULL * j, mat = r64(sl), desc = ok_ptr(mat) ? r64(mat + 136) : 0;
                        int16_t idx = ok_ptr(desc) ? *(int16_t *)(uintptr_t)(desc + 14) : -2;
                        float a = 1.0f; int ty = -1, of = -1;
                        if (idx >= 0 && ok_ptr(r64(mat + 88))) { uint64_t pp = r64(mat + 88) + 32ULL * idx; ty = ((uint8_t *)(uintptr_t)pp)[16];
                            of = *(uint16_t *)(uintptr_t)(pp + 18); uint64_t buf = r64(sl + 72); if (ok_ptr(buf)) a = rf(buf + of); }
                        /* render state [shape+104] + 12j: u32 +0, u16 +6 (bit1 dirty, bit3 xlu), u8 +10 (&7 = mode; 6/7 -> no pass) */
                        uint64_t rs = t104 + 12ULL * j; int okr = ok_ptr(t104);
                        printf("splat_jobs:     shape %llx slot %d flags %04x alpha idx %d type %d off %d value %g | rs %08x +4 %04x +6 %04x +8 %04x +10 %02x +11 %02x\n",
                               (unsigned long long)x, j, *(uint16_t *)(uintptr_t)(t + 12 * j), idx, ty, of, a, okr ? r32(rs) : 0,
                               okr ? *(uint16_t *)(uintptr_t)(rs + 4) : 0, okr ? *(uint16_t *)(uintptr_t)(rs + 6) : 0, okr ? *(uint16_t *)(uintptr_t)(rs + 8) : 0,
                               okr ? ((uint8_t *)(uintptr_t)rs)[10] : 0, okr ? ((uint8_t *)(uintptr_t)rs)[11] : 0);
                    }
                }
                for (int q = 0; q < 32; q++) { uint16_t fl = *(uint16_t *)(uintptr_t)(t + 12 * q); ne++; for (int b2 = 0; b2 < 16; b2++) bits[b2] += (fl >> b2) & 1; }
            }
        printf("splat_jobs:   flag bits over %d entries: b0 %d b1 %d b2 %d b3 %d b4 %d b5 %d b6 %d b7 %d\n", ne, bits[0], bits[1], bits[2], bits[3],
               bits[4], bits[5], bits[6], bits[7]);
        printf("splat_jobs: frame %lld obj %llx mode %d part %d: list0 %u models (%d rejected, %d shapes, %d with bit3) | list1 %u heads %d nodes\n",
               f, (unsigned long long)o, (int)c->x[1], (int)c->x[20], n0, rej, sh, sh8, n1, nn);
        fflush(stdout);
    }
    busy = 0;
}
/* E020 step 3 (SPLAT_ADDDUMP=<first frame>): 0x71018305e8 first runs a culling function (pmf table 0x7102ca2480) that fills
 * a local array of 48-byte per-view elements (sp+16), then calls the add function (pmf table 0x7102ca2580, e.g.
 * 0x710182f4f4) with x0 = shape, x1 = that array (return address 0x71018309b8). Element: f32 +0, u32 +8 (ANDed with the
 * pass entry's u8 +4), u32 +12 (ANDed with (1 << u8[shape+9]) | 2), +24, ctx +32 (view struct; 0 ends), u8 +40. */
static long long g_add_at; static volatile LONG g_add_lines;
static int g_force_extra;   /* SPLAT_FORCE_EXTRA=1 (TEST): set u8[el+40] = 1 in every element, so every pass entry with
                             * flags bit 0 also goes to the view+760 extra model pass (is the body drawn by that pass?) */
static void add_probe(Ctx *c, uint64_t target) {
    if (g_force_extra && ok_ptr(c->x[1]))
        for (int e = 0; e < 8; e++) { uint64_t el = c->x[1] + 48ULL * e; if (!r64(el + 32)) break; ((uint8_t *)(uintptr_t)el)[40] = 1; }
    if (!g_add_at) return;
    long long f = nvn_front_frame_next();
    if (f < g_add_at || f > g_add_at + 2 || g_add_lines > 400) return;
    uint64_t x = c->x[0], a = c->x[1];
    if (!ok_ptr(x) || !ok_ptr(a)) return;
    char ln[900]; int k = 0;
    k += snprintf(ln + k, sizeof ln - k, "splat_add: f%lld fn %llx shape %llx f9 %u vis %04x slots %u:", f, (unsigned long long)target,
                  (unsigned long long)x, ((uint8_t *)(uintptr_t)x)[9], *(uint16_t *)(uintptr_t)(x + 20), *(uint16_t *)(uintptr_t)(x + 22));
    for (int e = 0; e < 8; e++) {
        uint64_t el = a + 48ULL * e, ctx = r64(el + 32);
        if (!ctx) break;
        k += snprintf(ln + k, sizeof ln - k, " [%d %g %08x %08x %08x %08x v%u b%u]", e, rf(el), r32(el + 8), r32(el + 12), r32(el + 16), r32(el + 24),
                      ok_ptr(ctx) ? *(uint16_t *)(uintptr_t)ctx : 0xffffu, ((uint8_t *)(uintptr_t)el)[40]);
        if (k > 800) break;
    }
    InterlockedIncrement(&g_add_lines);
    printf("%s\n", ln);
}
/* E020 step 4 (SPLAT_SHAPESEL=1): 0x7100192314(this, idx) shows shape i (i >= 1) of a model only if the shape's name equals a
 * target name: target = [x20 + 192] with x20 = 0x710008a174([[0x7102cfc4c0]]+48, idx) (sead SafeString at x20+184); shape name =
 * SafeString from shape vfunc +40, cstr at [sp + 8]. Probe on the blr at 0x71001923d0 (return address 0x71001923d4). */
static void str_loose(uint64_t p0, char *o, int n) { const unsigned char *p = (const unsigned char *)(uintptr_t)p0; int k = 0; while (k < n - 8 && p[k] >= 0x20 && p[k] < 0x7f) { o[k] = (char)p[k]; k++; } snprintf(o + k, (size_t)(n - k), "|%02x", p[k]); }
/* E020 step 5 (SPLAT_SLOTDRAW=1): the slot draw vfunc +104 (0x71017f5520, x0 = slot object, x1 = ctx, w2 = pass, w3)
 * is called from 0x71017f1f40 (return address 0x71017f1f44). It skips the draw if u8[slot+51] <= pass, or if the gate
 * 0x71017f0710(ctx, slot) fails: idx = (s8[ctx+56] != -1) ? s8[ctx+56] : ([slot+536 + ((u8[slot+33]>>1)&0x7c)] >> ((u8[ctx? +33]&7)*2)) & 3,
 * rec = [slot + 56 + 8*(idx + 4*u8[ctx+33])], program = [rec]; null program -> no draw. Print each distinct slot once. */
static volatile LONG g_sd_n; static uint64_t g_sd_seen[256]; static long long g_sd_at;
static void slotdraw_probe(Ctx *c, uint64_t target) {
    uint64_t s = c->x[0], x = c->x[1];
    nvn_set_diag_tag(s, ok_ptr(s) ? r32(s + 16) : 0);
    {   /* draws the previous slot draw on this thread emitted (count since its call) */
        static __declspec(thread) uint64_t prev_s, prev_n, prev_key; static volatile LONG nd; static uint64_t dseen[256];
        uint64_t now = nvn_tls_draw_count();
        if (prev_s && nvn_front_frame_next() >= g_sd_at && nd < 200 && now > prev_n) {   /* first call of each slot that emitted draws */
            int fresh = 1;
            for (int i = 0; i < 256; i++) { if (dseen[i] == prev_s) { fresh = 0; break; } if (!dseen[i]) { dseen[i] = prev_s; break; } }
            if (fresh) { InterlockedIncrement(&nd); printf("splat_sdd: slot %llx key %08llx draws %llu\n", (unsigned long long)prev_s, (unsigned long long)prev_key, (unsigned long long)(now - prev_n)); }
        }
        prev_s = s; prev_n = now; prev_key = ok_ptr(s) ? r32(s + 16) : 0;
    }
    if (!ok_ptr(s) || !ok_ptr(x) || g_sd_n >= 200 || nvn_front_frame_next() < g_sd_at) return;
    for (int i = 0; i < 256; i++) { if (g_sd_seen[i] == s) return; if (!g_sd_seen[i]) { if (InterlockedCompareExchange64((volatile LONG64 *)&g_sd_seen[i], (LONG64)s, 0) == 0) break; else if (g_sd_seen[i] == s) return; } }
    InterlockedIncrement(&g_sd_n);
    uint8_t *xb = (uint8_t *)(uintptr_t)x, *sb = (uint8_t *)(uintptr_t)s;
    int8_t i56 = (int8_t)xb[56]; uint8_t b33 = xb[33];
    uint32_t w536 = r32(s + 536 + ((b33 >> 1) & 0x7c));
    int idx = i56 != -1 ? i56 : (int)((w536 >> ((b33 & 7) * 2)) & 3);
    uint64_t rec = r64(s + 56 + 8ULL * (idx + 4 * b33)), prog = ok_ptr(rec) ? r64(rec) : 0;
    printf("splat_sd: f%lld fn %llx slot %llx (+16 %08x) ctx %llx pass %llu w3 %llu u51 %u u50 %02x | i56 %d b33 %u w536 %08x idx %d rec %llx prog %llx rec+8 %llx ctx432 %llx\n",
           nvn_front_frame_next(), (unsigned long long)target, (unsigned long long)s, r32(s + 16), (unsigned long long)x,
           (unsigned long long)c->x[2], (unsigned long long)c->x[3], sb[51], sb[50], i56, b33, w536, idx,
           (unsigned long long)rec, (unsigned long long)prog, ok_ptr(rec) ? (unsigned long long)r64(rec + 8) : 0ULL, (unsigned long long)r64(x + 432));
}
static volatile LONG g_sel_lines;
static void sel_probe(Ctx *c, uint64_t target) {
    (void)target;
    if (InterlockedIncrement(&g_sel_lines) > 300) return;
    uint64_t sp = c->x[31], nm = ok_ptr(sp) ? r64(sp + 8) : 0, tg = ok_ptr(c->x[20]) ? r64(c->x[20] + 192) : 0;
    char a[80] = "?", b[80] = "?";
    if (ok_ptr(nm)) str_loose(nm, a, sizeof a);
    if (ok_ptr(tg)) str_loose(tg, b, sizeof b);
    printf("splat_sel: f%lld this %llx idx %d shape#%llu name '%s' target '%s' (x20 %llx)\n", nvn_front_frame_next(), (unsigned long long)c->x[19],
           (int)r32(sp + 28), (unsigned long long)c->x[24], a, b, (unsigned long long)c->x[20]);
}
/* TEST ONLY (E022): SPLAT_IMPORTCHAIN=<hex lr>: for imports called with that return address, the first 12 distinct guest
 * call chains (frame records, 8 deep) with x0-x2 */
static void importchain_probe(Ctx *c) {
    static uint64_t seen[40][8]; static int n; static volatile LONG lock;
    static int fx = -2; if (fx == -2) { const char *v = getenv("SPLAT_ICHAIN_X1"); fx = v ? (int)strtol(v, NULL, 16) : -1; }   /* only this x1 */
    if (fx >= 0 && c->x[1] != (uint64_t)fx) return;
    if (getenv("SPLAT_ICHAIN_ALL")) {                       /* every call, no chain: lr, engine, x1-x3 (first 4000) */
        static volatile LONG na; if (InterlockedIncrement(&na) > 4000) return;
        printf("splat_icall: lr %llx x0 %llx x1 %llx x2 %llx x3 %llx\n", (unsigned long long)c->x[30], (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)c->x[3]);
        return;
    }
    uint64_t ch[8] = {0}, fp = c->x[29];
    for (int k = 0; k < 6 && fp && ok_ptr(fp) && ok_ptr(fp + 8); k++) { ch[k] = *(uint64_t *)(uintptr_t)(fp + 8); fp = *(uint64_t *)(uintptr_t)fp; }
    ch[6] = c->x[30]; ch[7] = c->x[1] ^ (c->x[0] << 20);                 /* distinct per lr, x1 and engine */
    while (InterlockedExchange(&lock, 1)) ;
    int dup = 0; for (int i = 0; i < n; i++) if (!memcmp(seen[i], ch, sizeof ch)) dup = 1;
    if (!dup && n < 40) {
        memcpy(seen[n++], ch, sizeof ch);
        printf("splat_ichain: lr %llx x0 %llx x1 %llx x2 %llx x20 %llx x21 %llx chain", (unsigned long long)c->x[30], (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)c->x[20], (unsigned long long)c->x[21]);
        for (int k = 0; k < 6 && ch[k]; k++) printf(" %llx", (unsigned long long)ch[k]);
        printf("\n"); fflush(stdout);
    }
    InterlockedExchange(&lock, 0);
}
/* TEST ONLY (E022): SPLAT_GLYPHQ=1: at the glyph plot call (0x7101864d8c via lr 0x7101733358): the texture cache
 * [obj+256], its plot queue (+80 sentinel, +88 first) and the words +48..+120 (glyph tree), every 120th call */
static void glyphq_probe(Ctx *c, uint64_t target) {
    static volatile LONG n; LONG k = InterlockedIncrement(&n);
    if (target != 0x7101864d8cULL) return;
    printf("splat_glyphq: worker %llx msg %llx -> plot, pending %u\n", (unsigned long long)c->x[0], (unsigned long long)c->x[1], ok_ptr(c->x[0]) ? *(uint8_t *)(uintptr_t)(c->x[0] + 264) : 999u);
    uint64_t o = c->x[0], tc = ok_ptr(o + 256) ? r64(o + 256) : 0;
    printf("splat_glyphq: call %ld obj %llx cache %llx", (long)k, (unsigned long long)o, (unsigned long long)tc);
    if (tc && ok_ptr(tc)) { printf(" q %s |", r64(tc + 88) == tc + 80 ? "EMPTY" : "has nodes"); for (int i = 6; i < 16; i++) printf(" %llx", (unsigned long long)r64(tc + 8 * i)); }
    printf("\n"); fflush(stdout);
}
/* the font manager's plot request (worker vtable +24 at 0x71018647a8): worker byte +264 = plot pending */
static void glyphreq_probe(Ctx *c, uint64_t target) {
    static volatile LONG n; LONG k = InterlockedIncrement(&n);
    if (k > 6 && k % 200) return;
    uint64_t o = c->x[0];
    uint64_t m = c->x[19];
    printf("splat_glyphreq: call %ld target %llx worker %llx pending %u quitmsg %llx state %u blocking %u | mgr %llx b84-86 %u %u %u x1 %llx x2 %llx\n", (long)k,
           (unsigned long long)target, (unsigned long long)o, ok_ptr(o) ? (unsigned)*(uint8_t *)(uintptr_t)(o + 264) : 999u,
           ok_ptr(o) ? (unsigned long long)r64(o + 200) : 0ULL, ok_ptr(o) ? r32(o + 212) : 0u, ok_ptr(o) ? r32(o + 192) : 0u, (unsigned long long)m,
           ok_ptr(m) ? *(uint8_t *)(uintptr_t)(m + 84) : 0, ok_ptr(m) ? *(uint8_t *)(uintptr_t)(m + 85) : 0, ok_ptr(m) ? *(uint8_t *)(uintptr_t)(m + 86) : 0,
           (unsigned long long)c->x[1], (unsigned long long)c->x[2]); fflush(stdout);
}
/* TEST ONLY (E022): SPLAT_PANEDRAW=1: nn::ui2d Pane::Draw (0x7101a908fc) -> DrawSelf (vtable +168, lr 0x7101a9095c): the
 * first 300 distinct panes that reach it, with DrawSelf's address and the printable names in the pane's first 0xd0 bytes */
static void panedraw_probe(Ctx *c, uint64_t target) {
    static uint64_t seen[300]; static int n; static volatile LONG lk;
    uint64_t p = c->x[0];
    static int trace = -1; if (trace < 0) trace = getenv("SPLAT_PANETRACE") != NULL;     /* cheap per call: no getenv, no VirtualQuery */
    if (p < 0x10000) return;
#undef ok_ptr
#define ok_ptr(a) ((a) >= 0x10000)
    if (trace) {      /* every DrawSelf of panes named <prefix>*, with ms, flags and alpha bytes */
        static const char *pre; static size_t pl; static volatile LONG nt;
        if (!pre) { pre = getenv("SPLAT_PANETRACE"); pl = strlen(pre); }
        static uint64_t tb[4]; static int ntb;
        if (!memcmp((const void *)(uintptr_t)(p + 0xb8), "T_Btn_00", 8)) { int have = 0; for (int i = 0; i < ntb; i++) if (tb[i] == p) have = 1; if (!have && ntb < 4) tb[ntb++] = p; }
        if (!memcmp((const void *)(uintptr_t)(p + 0xb8), "L_Btn_0", 7)) {      /* each label pane's flags/alpha as its button part draws */
            static volatile LONG nlb; static uint32_t lastf[4] = {1, 1, 1, 1};
            static uint64_t lastl[4][4];
            for (int i = 0; i < ntb; i++) if (ok_ptr(tb[i])) {           /* links: +8 node (prev/next), +24 parent?, +32 child list */
                uint64_t l[4] = {r64(tb[i] + 8), r64(tb[i] + 16), r64(tb[i] + 24), r64(p + 40)};
                if (memcmp(l, lastl[i], sizeof l) && InterlockedIncrement(&nlb) <= 200) {
                    memcpy(lastl[i], l, sizeof l);
                    printf("splat_tlink: %llu ms label %llx +8 %llx +16 %llx +24 %llx | drawing %.12s %llx first child node %llx\n", (unsigned long long)GetTickCount64(),
                           (unsigned long long)tb[i], (unsigned long long)l[0], (unsigned long long)l[1], (unsigned long long)l[2], (const char *)(uintptr_t)(p + 0xb8),
                           (unsigned long long)p, (unsigned long long)l[3]);
                }
            }
            for (int i = 0; i < ntb; i++) if (ok_ptr(tb[i]) && r32(tb[i] + 88) != lastf[i] && InterlockedIncrement(&nlb) <= 200) {
                lastf[i] = r32(tb[i] + 88);
                printf("splat_tlabel: %llu ms label %llx flags %08x next %08x %08x %08x\n", (unsigned long long)GetTickCount64(), (unsigned long long)tb[i],
                       r32(tb[i] + 88), r32(tb[i] + 92), r32(tb[i] + 96), r32(tb[i] + 100));
            }
        }
        if (!memcmp((const void *)(uintptr_t)(p + 0xb9), pre, pl) && InterlockedIncrement(&nt) <= 600)     /* name from its 2nd char */
            printf("splat_ptrace: %llu ms %.16s %llx flags %08x %08x\n", (unsigned long long)GetTickCount64(), (const char *)(uintptr_t)(p + 0xb8),
                   (unsigned long long)p, r32(p + 88), r32(p + 92));
    }
    if (target == 0x710186fe8cULL && ok_ptr(p)) {          /* the game's text box: state +360 (2 = drawn), saved counter +364, live counter */
        static uint64_t last[64][2]; static int nl; static volatile LONG lk2; static int lines;
        uint64_t m = r64(p + 352), m2 = ok_ptr(m) ? r64(m + 88) : 0;
        uint32_t st = r32(p + 360), sv = r32(p + 364), cn = ok_ptr(m2) ? r32(m2 + 80) : 0xffffffffu;
        uint64_t key = ((uint64_t)st << 62) ^ ((uint64_t)sv << 32) ^ cn;
        while (InterlockedExchange(&lk2, 1)) {}
        int i = 0; for (; i < nl && last[i][0] != p; i++) {}
        if (i == nl && nl < 64) { last[nl][0] = p; last[nl][1] = ~key; nl++; }
        int changed = i < 64 && last[i][1] != key; if (changed) last[i][1] = key;
        InterlockedExchange(&lk2, 0);
        {   /* every 90th draw of a text box: the base DrawSelf / RectDrawer conditions */
            static volatile LONG nd; LONG k = InterlockedIncrement(&nd);
            uint64_t buf = r64(p + 336), di = c->x[1], dr = ok_ptr(di) ? r64(di + 184) + 128 : 0;
            static volatile LONG nb; int is_btn = !memcmp((const void *)(uintptr_t)(p + 0xb8), "T_Btn", 5);
            if (((is_btn && InterlockedIncrement(&nb) % 25 == 1 && nb < 1500) || (!is_btn && k % 90 == 0 && k < 90 * 60)) && ok_ptr(buf))
                printf("splat_tdraw: %.16s len %u font %llx c328 %llx buf %llx chars %d stamp %d flag %02x | drawer %llx stamp %d\n", (const char *)(uintptr_t)(p + 0xb8),
                       (unsigned)*(uint16_t *)(uintptr_t)(p + 282), (unsigned long long)r64(p + 248), (unsigned long long)r64(p + 328), (unsigned long long)buf,
                       (int)r32(buf + 152), (int)r32(buf + 156), ok_ptr(r64(buf + 176)) ? *(uint8_t *)(uintptr_t)r64(buf + 176) : 0xee,
                       (unsigned long long)dr, ok_ptr(dr) ? (int)r32(dr + 140) : -1);
        }
        if (changed && lines++ < 400) { printf("splat_tbox: %llx %.24s state %u saved %u counter %u\n", (unsigned long long)p, (const char *)(uintptr_t)(p + 0xb8), st, sv, cn); fflush(stdout); }
    }
    while (InterlockedExchange(&lk, 1)) {}
    int dup = 0; for (int i = 0; i < n; i++) if (seen[i] == p) dup = 1;
    if (!dup && n < 300) seen[n++] = p; else dup = 1;
    InterlockedExchange(&lk, 0);
    if (dup || !ok_ptr(p)) return;
    char s[256]; int k = 0; const uint8_t *b = (const uint8_t *)(uintptr_t)p;
    for (int i = 0; i < 0xd0 && k < 240; i++) {
        int run = 0; while (i + run < 0xd0 && b[i + run] >= 0x21 && b[i + run] < 0x7f) run++;
        if (run >= 4) { k += snprintf(s + k, sizeof s - k, "%s+%x:%.*s", k ? " " : "", i, run, (const char *)b + i); i += run; }
    }
    s[k] = 0;
    printf("splat_pane: %llx fn %llx flags %08x | %s\n", (unsigned long long)p, (unsigned long long)target, r32(p + 88), s); fflush(stdout);
}
#undef ok_ptr
/* children's virtual Draw (vtable +160, lr 0x7101a90994) for panes named T_Btn_00 */
void splat_passlog_request(void);
static void childdraw_probe(Ctx *c, uint64_t target) {
    uint64_t p = c->x[0];
    if (p < 0x10000 || memcmp((const void *)(uintptr_t)(p + 0xb8), "T_Btn_00", 8)) return;
    static volatile LONG n; LONG k = InterlockedIncrement(&n);
    if (k == 1 && getenv("SPLAT_PASSLOG_ON_LABEL")) splat_passlog_request();      /* pass log of the frames the label is captured in */
    if (k <= 6 || k % 50 == 0) { printf("splat_cdraw: %ld %llu ms %llx Draw %llx\n", (long)k, (unsigned long long)GetTickCount64(), (unsigned long long)p, (unsigned long long)target); fflush(stdout); }
}
/* TEST aid (E026), SPLAT_SHPROBE=1: the environment UBO filler 0x71000ee798 writes member 27 (7 vec4s: the SH ambient,
 * fragment c8 vec4s 32..38) through 0x71017658ac. At that writer's indirect call (lr 0x71017658f8): x23 = member,
 * x19 = count, x20 = source. Logs the source and its 28 floats (first 3 times, then every 600th) and arms a write watch on
 * the source once (rt.log / watch.log "watch"), to find who fills (or should fill) the CPU-side SH. */
static void shsrc_probe(Ctx *c, uint64_t target) {
    (void)target;
    if ((uint32_t)c->x[23] != 27 || (uint32_t)c->x[19] != 7) return;
    static volatile LONG n; LONG k = InterlockedIncrement(&n);
    uint64_t src = c->x[20], caller = rd64(c->x[29] + 8);
    if (k <= 3 || k % 600 == 0) {
        const float *f = (const float *)(uintptr_t)src;
        printf("splat_sh: %ld src %llx (caller lr %llx):", (long)k, (unsigned long long)src, (unsigned long long)caller);
        for (int i = 0; i < 28; i++) printf(" %g", f[i]);
        printf("\n"); fflush(stdout);
    }
    if (k == 2) rt_watch_arm(src, 112, 40);
}
/* E026: 0x710011a658 reads SH texels on the CPU: nvnMemoryPoolMap(pool) + texture offset, RGBA16F (lr 0x710011a6dc,
 * offset x24, texel byte offset x21) or RGBA32F (lr 0x710011a768, offset x27, texel byte offset x22). x8 = texture info. */
uint64_t nvn_pool_memory(uint64_t pool);
void nvn_front_describe_addr(uint64_t a, const char *who);
static void shread_probe(Ctx *c, uint64_t target) {
    (void)target;
    static volatile LONG n; LONG k = InterlockedIncrement(&n);
    if (!(k <= 16 || k % 2000 == 0)) return;
    int f32 = c->x[30] == 0x710011a768ULL;
    uint64_t pool = c->x[20], off = f32 ? (uint32_t)c->x[27] : (uint32_t)c->x[24], toff = f32 ? (uint32_t)c->x[22] : (uint32_t)c->x[21];
    uint64_t base = nvn_pool_memory(pool), a = base + off + toff;
    printf("splat_shread: %ld %s pool %llx mem %llx off %llx texel +%llx fmt %u w %u:", (long)k, f32 ? "rgba32f" : "rgba16f", (unsigned long long)pool,
           (unsigned long long)base, (unsigned long long)off, (unsigned long long)toff, (unsigned)rd16(c->x[8] + 84), (unsigned)rd16(c->x[8] + 48));
    if (base) { const uint32_t *w = (const uint32_t *)(uintptr_t)a; for (int i = 0; i < 4; i++) printf(" %08x", w[i]); }
    printf("\n"); fflush(stdout);
    if (base && k <= 2) nvn_front_describe_addr(a, "shread");
}
void splat2_diag_models_init(void) {
    if (getenv("SPLAT_SHPROBE")) { rt_set_call_probe(0x71017658f8ULL, shsrc_probe); rt_set_call_probe(0x710011a6dcULL, shread_probe); rt_set_call_probe(0x710011a768ULL, shread_probe); }
    if (getenv("SPLAT_PANEDRAW")) { rt_set_call_probe(0x7101a9095cULL, panedraw_probe); rt_set_call_probe(0x7101a90994ULL, childdraw_probe); }
    if (getenv("SPLAT_GLYPHQ")) { rt_set_call_probe(0x7101733358ULL, glyphq_probe); rt_set_call_probe(0x71018647acULL, glyphreq_probe); }
    if (getenv("SPLAT_IMPORTCHAIN")) { const char *q = getenv("SPLAT_IMPORTCHAIN"); char *e2;          /* up to 4 lrs, separated by + */
        for (;;) { rt_set_import_probe(strtoull(q, &e2, 16), importchain_probe); if (*e2 != '+') break; q = e2 + 1; } }
    if (getenv("SPLAT_SLOTDRAW") && atoi(getenv("SPLAT_SLOTDRAW"))) { g_sd_at = atoll(getenv("SPLAT_SLOTDRAW")); rt_set_call_probe(0x71017f1f44ULL, slotdraw_probe); rt_set_call_probe(0x71017f1a1cULL, slotdraw_probe); rt_set_call_probe(0x71017f1aecULL, slotdraw_probe); rt_set_call_probe(0x71017f1bacULL, slotdraw_probe); rt_set_call_probe(0x71017f1c88ULL, slotdraw_probe); printf("splat_sd: on\n"); }
    if (getenv("SPLAT_SHAPESEL") && atoi(getenv("SPLAT_SHAPESEL"))) { rt_set_call_probe(0x71001923d4ULL, sel_probe); printf("splat_sel: on\n"); }
    const char *e = getenv("SPLAT_MODELDUMP"), *w = getenv("SPLAT_PASSWATCH"), *j = getenv("SPLAT_JOBDUMP"), *ad = getenv("SPLAT_ADDDUMP");
    if (getenv("SPLAT_FORCE_EXTRA") && atoi(getenv("SPLAT_FORCE_EXTRA"))) { g_force_extra = 1; if (!(ad && atoll(ad))) rt_set_call_probe(0x71018309b8ULL, add_probe); printf("splat_add: SPLAT_FORCE_EXTRA on (test)\n"); }
    if (ad && atoll(ad)) { g_add_at = atoll(ad); rt_set_call_probe(0x71018309b8ULL, add_probe); printf("splat_add: SPLAT_ADDDUMP on\n"); }
    if (j && atoll(j)) { g_job_at = atoll(j); rt_set_import_probe(0x71018629acULL, job_probe); printf("splat_jobs: SPLAT_JOBDUMP on\n"); return; }
    if (w && atoi(w) && !(e && atoi(e))) { g_pw = atoi(w); rt_set_import_probe(0x710183ded8ULL, probe); printf("splat_models: SPLAT_PASSWATCH on\n"); return; }
    if (w) g_pw = atoi(w);
    if (e && atoi(e)) { g_at = atoll(e); rt_set_import_probe(0x710183ded8ULL, probe); printf("splat_models: SPLAT_MODELDUMP on\n"); }
}
